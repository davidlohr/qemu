/*
 * libqos driver for the CXL mailbox of a PCI function
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/bitops.h"
#include "qemu/bswap.h"
#include "cxl-mbox.h"

/*
 * CXL r4.0 Section 8.2.9.1: CXL Device Capabilities Array Register, at the
 * start of the CXL Device Register block, followed by one CXL Device
 * Capability Header (Section 8.2.9.2) of 16 bytes per capability.
 */
#define CXL_DEV_CAP_ARRAY               0x0
#define CXL_DEV_CAP_ARRAY_ID(x)         extract64(x, 0, 16)
#define CXL_DEV_CAP_ARRAY_COUNT(x)      extract64(x, 32, 16)
#define CXL_DEV_CAP_HDR(n)              (0x10 * ((n) + 1))
#define CXL_DEV_CAP_HDR_ID(x)           extract64(x, 0, 16)
#define CXL_DEV_CAP_HDR_OFFSET(x)       extract64(x, 32, 32)

/* CXL r4.0 Table 8-202: CXL-defined Capability Identifiers */
#define CXL_DEV_CAP_ID_PRIMARY_MBOX     0x0002

/* CXL r4.0 Sections 8.2.9.4.3 to 8.2.9.4.8: Mailbox Registers */
#define CXL_MBOX_CAP                    0x00
#define CXL_MBOX_CAP_PAYLOAD_SIZE(x)    extract32(x, 0, 5)
#define CXL_MBOX_CTRL                   0x04
#define CXL_MBOX_CTRL_DOORBELL          BIT(0)
#define CXL_MBOX_CMD                    0x08
#define CXL_MBOX_CMD_LEN(x)             extract64(x, 16, 21)
#define CXL_MBOX_STS                    0x10
#define CXL_MBOX_STS_RC(x)              extract64(x, 32, 16)
#define CXL_MBOX_PAYLOAD                0x20

/* Bound on doorbell polling; QEMU completes commands synchronously */
#define CXL_MBOX_POLL_MAX               1000

static void save_fn(QPCIDevice *dev, int devfn, void *data)
{
    QPCIDevice **pdev = data;

    g_assert_null(*pdev);
    *pdev = dev;
}

/* Enable mb->dev, map BAR @barno and locate the Primary Mailbox */
static void cxl_mbox_setup(QCXLMbox *mb, int barno)
{
    uint64_t barsize, cap;
    int i, count;

    qpci_device_enable(mb->dev);
    mb->bar = qpci_iomap(mb->dev, barno, &barsize);

    /*
     * The CXL Device Register block is taken to start at offset 0 of the
     * BAR, as the Register Locator DVSEC of QEMU's devices places it.
     */
    cap = qpci_io_readq(mb->dev, mb->bar, CXL_DEV_CAP_ARRAY);
    g_assert_cmphex(CXL_DEV_CAP_ARRAY_ID(cap), ==, 0);
    count = CXL_DEV_CAP_ARRAY_COUNT(cap);

    for (i = 0; i < count; i++) {
        uint64_t hdr = qpci_io_readq(mb->dev, mb->bar, CXL_DEV_CAP_HDR(i));

        if (CXL_DEV_CAP_HDR_ID(hdr) == CXL_DEV_CAP_ID_PRIMARY_MBOX) {
            mb->off = CXL_DEV_CAP_HDR_OFFSET(hdr);
            break;
        }
    }
    g_assert_cmpint(i, <, count);
    g_assert_cmpuint(mb->off, <, barsize);

    mb->payload_max = 1 << CXL_MBOX_CAP_PAYLOAD_SIZE(
        qpci_io_readl(mb->dev, mb->bar, mb->off + CXL_MBOX_CAP));
    /* Payload Size is 2^n bytes; the tests need at least 256 */
    g_assert_cmpuint(mb->payload_max, >=, 256);
    g_assert_cmpuint(mb->off + CXL_MBOX_PAYLOAD + mb->payload_max, <=,
                     barsize);
}

void cxl_mbox_init(QCXLMbox *mb, QPCIBus *bus, int vendor_id, int device_id,
                   int barno)
{
    memset(mb, 0, sizeof(*mb));
    qpci_device_foreach(bus, vendor_id, device_id, save_fn, &mb->dev);
    g_assert_nonnull(mb->dev);
    cxl_mbox_setup(mb, barno);
}

void cxl_mbox_init_at(QCXLMbox *mb, QPCIBus *bus, int devfn, int barno)
{
    memset(mb, 0, sizeof(*mb));
    mb->dev = qpci_device_find(bus, devfn);
    g_assert_nonnull(mb->dev);
    cxl_mbox_setup(mb, barno);
}

void cxl_mbox_uninit(QCXLMbox *mb)
{
    qpci_iounmap(mb->dev, mb->bar);
    g_free(mb->dev);
    mb->dev = NULL;
}

uint16_t cxl_mbox_cmd(QCXLMbox *mb, uint16_t opcode,
                      const void *in, size_t inlen,
                      void *out, size_t *outlen)
{
    uint64_t cmd, sts;
    size_t len;
    int i;

    g_assert_cmpuint(inlen, <=, mb->payload_max);
    g_assert(!(qpci_io_readl(mb->dev, mb->bar, mb->off + CXL_MBOX_CTRL) &
               CXL_MBOX_CTRL_DOORBELL));

    if (inlen) {
        qpci_memwrite(mb->dev, mb->bar, mb->off + CXL_MBOX_PAYLOAD, in,
                      inlen);
    }
    qpci_io_writeq(mb->dev, mb->bar, mb->off + CXL_MBOX_CMD,
                   opcode | ((uint64_t)inlen << 16));
    qpci_io_writel(mb->dev, mb->bar, mb->off + CXL_MBOX_CTRL,
                   CXL_MBOX_CTRL_DOORBELL);

    for (i = 0; i < CXL_MBOX_POLL_MAX; i++) {
        if (!(qpci_io_readl(mb->dev, mb->bar, mb->off + CXL_MBOX_CTRL) &
              CXL_MBOX_CTRL_DOORBELL)) {
            break;
        }
        g_usleep(1000);
    }
    g_assert_cmpint(i, <, CXL_MBOX_POLL_MAX);

    sts = qpci_io_readq(mb->dev, mb->bar, mb->off + CXL_MBOX_STS);
    cmd = qpci_io_readq(mb->dev, mb->bar, mb->off + CXL_MBOX_CMD);
    len = CXL_MBOX_CMD_LEN(cmd);
    g_assert_cmpuint(len, <=, mb->payload_max);

    if (outlen) {
        if (out) {
            qpci_memread(mb->dev, mb->bar, mb->off + CXL_MBOX_PAYLOAD, out,
                         MIN(len, *outlen));
        }
        *outlen = len;
    }

    return CXL_MBOX_STS_RC(sts);
}

uint16_t cxl_mbox_tunnel(QCXLMbox *mb, uint8_t port, uint16_t opcode,
                         const void *in, size_t inlen,
                         void *out, size_t *outlen, uint16_t *inner_rc)
{
    /* CXL r4.0 Table 7-39 and Table 7-40: request and response headers */
    const size_t hdr = 4;
    size_t req_len = hdr + CXL_CCI_MSG_HDR_LEN + inlen;
    size_t rsp_len = mb->payload_max;
    g_autofree uint8_t *req = g_malloc0(req_len);
    g_autofree uint8_t *rsp = g_malloc0(rsp_len);
    uint8_t *msg = req + hdr;
    uint32_t pl_len;
    uint16_t rc;

    req[0] = port;
    req[1] = 0;                 /* Target Type: port based */
    stw_le_p(req + 2, CXL_CCI_MSG_HDR_LEN + inlen);

    /* CXL r4.0 Table 7-16: CCI Message Format */
    msg[0] = 0;                 /* Message Category: request */
    msg[1] = 0;                 /* Message Tag */
    stw_le_p(msg + 3, opcode);
    st24_le_p(msg + 5, inlen);
    if (inlen) {
        memcpy(msg + CXL_CCI_MSG_HDR_LEN, in, inlen);
    }

    rc = cxl_mbox_cmd(mb, 0x5300, req, req_len, rsp, &rsp_len);
    if (rc != CXL_MBOX_RC_SUCCESS) {
        return rc;
    }

    g_assert_cmpuint(rsp_len, >=, hdr + CXL_CCI_MSG_HDR_LEN);
    msg = rsp + hdr;
    pl_len = lduw_le_p(msg + 5) | (msg[7] & 0x1f) << 16;
    g_assert_cmpuint(lduw_le_p(rsp), ==, CXL_CCI_MSG_HDR_LEN + pl_len);
    g_assert_cmpuint(rsp_len, ==, hdr + CXL_CCI_MSG_HDR_LEN + pl_len);
    g_assert_cmpuint(msg[0] & 0xf, ==, 1);  /* Message Category: response */
    g_assert_cmphex(lduw_le_p(msg + 3), ==, opcode);

    *inner_rc = lduw_le_p(msg + 8);
    if (outlen) {
        if (out) {
            memcpy(out, msg + CXL_CCI_MSG_HDR_LEN, MIN(pl_len, *outlen));
        }
        *outlen = pl_len;
    }

    return rc;
}

#define CXL_OP_TUNNEL                   0x5300
#define CXL_OP_FABRIC_CRAWL_OUT         0x5701

/* A CCI request message for @opcode with @in (CXL r4.0 Table 7-16) */
static GByteArray *cci_request(uint16_t opcode, const void *in, size_t inlen)
{
    GByteArray *msg = g_byte_array_sized_new(CXL_CCI_MSG_HDR_LEN + inlen);
    uint8_t hdr[CXL_CCI_MSG_HDR_LEN] = { 0 };

    hdr[0] = 0;                 /* Message Category: request */
    hdr[1] = 0;                 /* Message Tag */
    stw_le_p(hdr + 3, opcode);
    st24_le_p(hdr + 5, inlen);
    g_byte_array_append(msg, hdr, sizeof(hdr));
    if (inlen) {
        g_byte_array_append(msg, in, inlen);
    }

    return msg;
}

/* The input payload of tunnelling command @t carrying @msg */
static GByteArray *tunnel_request(const QCXLTunnel *t, GByteArray *msg)
{
    GByteArray *in = g_byte_array_new();
    uint8_t hdr[6] = { 0 };

    switch (t->opcode) {
    case CXL_OP_TUNNEL:
        /* CXL r4.0 Table 7-39 */
        hdr[0] = t->target;
        hdr[1] = t->target_type;
        stw_le_p(hdr + 2, msg->len);
        g_byte_array_append(in, hdr, 4);
        break;
    case CXL_OP_FABRIC_CRAWL_OUT:
        /* CXL r4.0 Table 7-115 */
        stw_le_p(hdr, t->target);
        hdr[2] = t->target_type;
        stw_le_p(hdr + 4, msg->len);
        g_byte_array_append(in, hdr, 6);
        break;
    default:
        g_assert_not_reached();
    }
    g_byte_array_append(in, msg->data, msg->len);

    return in;
}

uint16_t cxl_mbox_tunnel_via(QCXLMbox *mb, const QCXLTunnel *via, int n,
                             uint16_t opcode, const void *in, size_t inlen,
                             void *out, size_t *outlen, int *level)
{
    g_autoptr(GByteArray) req = NULL;
    g_autofree uint8_t *rsp = g_malloc0(mb->payload_max);
    size_t rsp_len = mb->payload_max;
    const uint8_t *pl = rsp;
    size_t pl_len;
    uint16_t rc;
    int i;

    g_assert_cmpint(n, >, 0);

    /* From the innermost request out */
    req = cci_request(opcode, in, inlen);
    for (i = n - 1; i >= 0; i--) {
        GByteArray *tin = tunnel_request(&via[i], req);

        g_byte_array_unref(req);
        if (i == 0) {
            req = tin;
            break;
        }
        req = cci_request(via[i].opcode, tin->data, tin->len);
        g_byte_array_unref(tin);
    }

    rc = cxl_mbox_cmd(mb, via[0].opcode, req->data, req->len, rsp, &rsp_len);
    pl_len = rsp_len;
    for (i = 0; rc == 0 && i < n; i++) {
        uint16_t inner_op = i + 1 < n ? via[i + 1].opcode : opcode;
        const uint8_t *msg = pl + 4;
        uint32_t msg_pl_len;

        /* CXL r4.0 Tables 7-40 and 7-116: the response, in a message */
        g_assert_cmpuint(pl_len, >=, 4 + CXL_CCI_MSG_HDR_LEN);
        g_assert_cmpuint(lduw_le_p(pl), ==, pl_len - 4);
        g_assert_cmphex(lduw_le_p(pl + 2), ==, 0);
        msg_pl_len = lduw_le_p(msg + 5) | (msg[7] & 0x1f) << 16;
        g_assert_cmpuint(pl_len, ==, 4 + CXL_CCI_MSG_HDR_LEN + msg_pl_len);
        g_assert_cmpuint(msg[0] & 0xf, ==, 1);  /* Message Category */
        g_assert_cmphex(lduw_le_p(msg + 3), ==, inner_op);

        rc = lduw_le_p(msg + 8);
        pl = msg + CXL_CCI_MSG_HDR_LEN;
        pl_len = msg_pl_len;
    }
    *level = i;

    if (outlen) {
        if (out) {
            memcpy(out, pl, MIN(pl_len, *outlen));
        }
        *outlen = pl_len;
    }

    return rc;
}
