/*
 * QTest testcase for the CXL Switch Mailbox CCI and PBR components
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "libqtest.h"
#include "libqos/libqos-pc.h"
#include "libqos/cxl-mbox.h"

/* cxl-switch-mailbox-cci, hw/cxl/switch-mailbox-cci.c */
#define SWCCI_VENDOR_ID     0x19e5
#define SWCCI_DEVICE_ID     0xa123
#define SWCCI_BAR           0

/* cxl-upstream and cxl-type3 */
#define USP_VENDOR_ID       0x19e5
#define USP_SN              0x1234
#define T3_VENDOR_ID        0x8086
#define T3_SN               0x3

/*
 * An HBR switch with two DSPs, a Type 3 device below DSP port 0 and
 * nothing below DSP port 1.
 *
 * qtest runs no firmware and libqos neither reaches the pxb-cxl root bus
 * nor programs bridge windows, so the Switch Mailbox CCI function is put
 * on pcie.0, where libqos can map its BAR. Its target, the USP, stays in
 * the CXL hierarchy.
 */
#define QEMU_HBR_SWITCH \
    "-machine q35,cxl=on " \
    "-object memory-backend-ram,id=vmem0,size=256M " \
    "-device pxb-cxl,id=cxl.1,bus=pcie.0,bus_nr=12 " \
    "-device cxl-rp,id=rp0,bus=cxl.1,port=0,chassis=0,slot=2 " \
    "-device cxl-upstream,id=us0,bus=rp0,port=2,sn=" stringify(USP_SN) " " \
    "-device cxl-downstream,id=dsp0,bus=us0,port=0,chassis=0,slot=4 " \
    "-device cxl-downstream,id=dsp1,bus=us0,port=1,chassis=0,slot=5 " \
    "-device cxl-type3,id=t3a,bus=dsp0,volatile-memdev=vmem0," \
    "sn=" stringify(T3_SN) " " \
    "-device cxl-switch-mailbox-cci,id=swcci0,bus=pcie.0,addr=0x5," \
    "target=us0 " \
    "-M cxl-fmw.0.targets.0=cxl.1,cxl-fmw.0.size=4G"

/* CXL r4.0 Table 8-215 and Table 8-397 */
#define CXL_OP_IDENTIFY                 0x0001
#define CXL_OP_GET_TIMESTAMP            0x0300
#define CXL_OP_SET_TIMESTAMP            0x0301
#define CXL_OP_IDENTIFY_PBR_COMPONENT   0x0700
#define CXL_OP_READ_CDAT                0x0702
#define CXL_OP_IDENTIFY_SWITCH_DEVICE   0x5100

/* CXL r4.0 Table 8-303: PID field value for none assigned or no FM */
#define CXL_PBR_PID_NONE                0xfff

typedef struct SwitchState {
    QOSState *qs;
    QCXLMbox mb;
} SwitchState;

static void switch_boot(SwitchState *s, const char *cmdline)
{
    s->qs = qtest_pc_boot("%s", cmdline);
    cxl_mbox_init(&s->mb, s->qs->pcibus, SWCCI_VENDOR_ID, SWCCI_DEVICE_ID,
                  SWCCI_BAR);
}

static void switch_shutdown(SwitchState *s)
{
    cxl_mbox_uninit(&s->mb);
    qtest_shutdown(s->qs);
}

/* CXL r4.0 Section 8.2.10.1.1: Identify (Opcode 0001h), Table 8-216 */
static void check_identify(const uint8_t *out, size_t outlen, uint16_t vid,
                           uint64_t sn, uint8_t component_type)
{
    g_assert_cmpuint(outlen, ==, 0x12);
    g_assert_cmphex(lduw_le_p(out + 0x0), ==, vid);
    g_assert_cmphex(ldq_le_p(out + 0x8), ==, sn);
    g_assert_cmphex(out[0x11], ==, component_type);
}

static void test_hbr_identify(void)
{
    SwitchState s;
    uint8_t out[0x12];
    size_t outlen = sizeof(out);

    switch_boot(&s, QEMU_HBR_SWITCH);

    g_assert_cmphex(cxl_mbox_cmd(&s.mb, CXL_OP_IDENTIFY, NULL, 0,
                                 out, &outlen), ==, CXL_MBOX_RC_SUCCESS);
    check_identify(out, outlen, USP_VENDOR_ID, USP_SN, 0x0 /* Switch */);

    switch_shutdown(&s);
}

/*
 * CXL r4.0 Section 7.6.7.1.1: Identify Switch Device (Opcode 5100h),
 * Table 7-18
 */
static void test_hbr_identify_switch_device(void)
{
    SwitchState s;
    uint8_t out[0x49];
    size_t outlen = sizeof(out);

    switch_boot(&s, QEMU_HBR_SWITCH);

    g_assert_cmphex(cxl_mbox_cmd(&s.mb, CXL_OP_IDENTIFY_SWITCH_DEVICE,
                                 NULL, 0, out, &outlen),
                    ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmpuint(outlen, ==, 0x49);
    /* Number of Physical Ports: the USP and two DSPs */
    g_assert_cmpuint(out[0x2], ==, 3);
    /* Number of VCSs */
    g_assert_cmpuint(out[0x3], ==, 1);
    /* Active Port Bitmask: DSP ports 0 and 1, USP port 2 */
    g_assert_cmphex(out[0x4], ==, 0x7);
    /* Active VCS Bitmask */
    g_assert_cmphex(out[0x24], ==, 0x1);

    switch_shutdown(&s);
}

/*
 * CXL r4.0 Section 8.2.10.4: Get Timestamp (Opcode 0300h) and Set
 * Timestamp (Opcode 0301h), optional on a switch (Table 8-215).
 */
static void test_hbr_timestamp(void)
{
    const uint64_t ts = 0x1000000000ULL;
    uint8_t in[8], out[8];
    size_t outlen = sizeof(out);
    SwitchState s;
    uint16_t rc;

    switch_boot(&s, QEMU_HBR_SWITCH);

    /* Never set: 0 */
    g_assert_cmphex(cxl_mbox_cmd(&s.mb, CXL_OP_GET_TIMESTAMP, NULL, 0,
                                 out, &outlen), ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmpuint(outlen, ==, 8);
    g_assert_cmphex(ldq_le_p(out), ==, 0);

    stq_le_p(in, ts);
    g_assert_cmphex(cxl_mbox_cmd(&s.mb, CXL_OP_SET_TIMESTAMP, in, sizeof(in),
                                 NULL, NULL), ==, CXL_MBOX_RC_SUCCESS);

    /* The value set plus the time elapsed since */
    qtest_clock_step(s.qs->qts, 1000);
    outlen = sizeof(out);
    g_assert_cmphex(cxl_mbox_cmd(&s.mb, CXL_OP_GET_TIMESTAMP, NULL, 0,
                                 out, &outlen), ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmpuint(outlen, ==, 8);
    g_assert_cmpuint(ldq_le_p(out), >=, ts + 1000);

    /* The Type 3 device below has a timestamp of its own, never set */
    outlen = sizeof(out);
    g_assert_cmphex(cxl_mbox_tunnel(&s.mb, 0, CXL_OP_GET_TIMESTAMP, NULL, 0,
                                    out, &outlen, &rc),
                    ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmphex(rc, ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmpuint(outlen, ==, 8);
    g_assert_cmphex(ldq_le_p(out), ==, 0);

    switch_shutdown(&s);
}

/*
 * The PBR Component Command Set (CXL r4.0 Section 8.2.10.8) is not
 * implemented on the CCI of an HBR switch.
 */
static void test_hbr_no_pbr_commands(void)
{
    uint8_t read_cdat_in[0x14] = { 0 };
    SwitchState s;

    switch_boot(&s, QEMU_HBR_SWITCH);

    g_assert_cmphex(cxl_mbox_cmd(&s.mb, CXL_OP_IDENTIFY_PBR_COMPONENT,
                                 NULL, 0, NULL, NULL),
                    ==, CXL_MBOX_RC_UNSUPPORTED);
    g_assert_cmphex(cxl_mbox_cmd(&s.mb, CXL_OP_READ_CDAT,
                                 read_cdat_in, sizeof(read_cdat_in),
                                 NULL, NULL),
                    ==, CXL_MBOX_RC_UNSUPPORTED);

    switch_shutdown(&s);
}

/* CXL r4.0 Section 7.6.7.3.1: Tunnel Management Command (Opcode 5300h) */
static void test_hbr_tunnel(void)
{
    SwitchState s;
    uint8_t out[0x12];
    size_t outlen = sizeof(out);
    uint16_t rc;

    switch_boot(&s, QEMU_HBR_SWITCH);

    /* The Type 3 device below DSP port 0 */
    g_assert_cmphex(cxl_mbox_tunnel(&s.mb, 0, CXL_OP_IDENTIFY, NULL, 0,
                                    out, &outlen, &rc),
                    ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmphex(rc, ==, CXL_MBOX_RC_SUCCESS);
    check_identify(out, outlen, T3_VENDOR_ID, T3_SN, 0x3 /* Type 3 */);

    /* Nothing below DSP port 1 */
    g_assert_cmphex(cxl_mbox_tunnel(&s.mb, 1, CXL_OP_IDENTIFY, NULL, 0,
                                    NULL, NULL, &rc),
                    ==, CXL_MBOX_RC_INVALID_INPUT);
    /* No port 9 */
    g_assert_cmphex(cxl_mbox_tunnel(&s.mb, 9, CXL_OP_IDENTIFY, NULL, 0,
                                    NULL, NULL, &rc),
                    ==, CXL_MBOX_RC_INVALID_INPUT);

    switch_shutdown(&s);
}

/*
 * CXL r4.0 Section 8.2.10.8.1: Identify PBR Component (Opcode 0700h).
 * A Type 3 device is not a PBR component: no PID, no FM registered.
 */
static void test_hbr_tunnel_t3_identify_pbr(void)
{
    SwitchState s;
    uint8_t out[0x26];
    uint8_t zero[0x10] = { 0 };
    size_t outlen = sizeof(out);
    uint16_t rc;

    switch_boot(&s, QEMU_HBR_SWITCH);

    g_assert_cmphex(cxl_mbox_tunnel(&s.mb, 0, CXL_OP_IDENTIFY_PBR_COMPONENT,
                                    NULL, 0, out, &outlen, &rc),
                    ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmphex(rc, ==, CXL_MBOX_RC_SUCCESS);
    /* Table 8-303 */
    g_assert_cmpuint(outlen, ==, 0x26);
    g_assert_cmphex(lduw_le_p(out + 0x0), ==, CXL_PBR_PID_NONE);
    g_assert_cmphex(lduw_le_p(out + 0x2), ==, CXL_PBR_PID_NONE);
    g_assert_cmpmem(out + 0x4, 0x10, zero, sizeof(zero));
    g_assert_cmphex(lduw_le_p(out + 0x14), ==, CXL_PBR_PID_NONE);
    g_assert_cmpmem(out + 0x16, 0x10, zero, sizeof(zero));

    switch_shutdown(&s);
}

/*
 * CXL r4.0 Section 8.2.10.8.3: Read CDAT (Opcode 0702h), Tables 8-306 and
 * 8-307. Returns the return code of the tunnelled command.
 */
static uint16_t tunnel_read_cdat(SwitchState *s, uint8_t port,
                                 uint64_t start, uint64_t num,
                                 uint64_t *total, uint8_t *buf,
                                 uint64_t *got)
{
    uint8_t in[0x14] = { 0 };
    size_t outlen = s->mb.payload_max;
    g_autofree uint8_t *out = g_malloc0(outlen);
    uint16_t rc;

    stw_le_p(in + 0x0, CXL_PBR_PID_NONE);
    stq_le_p(in + 0x4, start);
    stq_le_p(in + 0xc, num);

    g_assert_cmphex(cxl_mbox_tunnel(&s->mb, port, CXL_OP_READ_CDAT,
                                    in, sizeof(in), out, &outlen, &rc),
                    ==, CXL_MBOX_RC_SUCCESS);
    if (rc != CXL_MBOX_RC_SUCCESS) {
        return rc;
    }

    g_assert_cmpuint(outlen, >=, 0x10);
    *total = ldq_le_p(out + 0x0);
    *got = ldq_le_p(out + 0x8);
    g_assert_cmpuint(outlen, ==, 0x10 + *got);
    g_assert_cmpuint(*got, <=, num);
    if (buf) {
        memcpy(buf, out + 0x10, *got);
    }

    return rc;
}

static void test_hbr_tunnel_t3_read_cdat(void)
{
    /* Small enough for several reads, so Start Byte is exercised */
    const uint64_t chunk = 0x40;
    g_autofree uint8_t *cdat = NULL;
    uint64_t total, got, pos;
    uint8_t sum = 0;
    SwitchState s;
    int i;

    switch_boot(&s, QEMU_HBR_SWITCH);

    g_assert_cmphex(tunnel_read_cdat(&s, 0, 0, 0, &total, NULL, &got),
                    ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmpuint(got, ==, 0);
    /* At least the CDAT header */
    g_assert_cmpuint(total, >, 0x10);
    g_assert_cmpuint(total, >, chunk);

    cdat = g_malloc0(total);
    for (pos = 0; pos < total; pos += got) {
        uint64_t t;

        g_assert_cmphex(tunnel_read_cdat(&s, 0, pos, chunk, &t,
                                         cdat + pos, &got),
                        ==, CXL_MBOX_RC_SUCCESS);
        g_assert_cmpuint(t, ==, total);
        g_assert_cmpuint(got, ==, MIN(chunk, total - pos));
    }

    /* CDAT header: Length is the whole table, and all bytes sum to 0 */
    g_assert_cmpuint(ldl_le_p(cdat), ==, total);
    for (i = 0; i < total; i++) {
        sum += cdat[i];
    }
    g_assert_cmpuint(sum, ==, 0);

    /* Start Byte at the end returns nothing; past it is Invalid Input */
    g_assert_cmphex(tunnel_read_cdat(&s, 0, total, chunk, &pos, NULL, &got),
                    ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmpuint(got, ==, 0);
    g_assert_cmphex(tunnel_read_cdat(&s, 0, total + 1, chunk, &pos, NULL,
                                     &got),
                    ==, CXL_MBOX_RC_INVALID_INPUT);

    switch_shutdown(&s);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);

    qtest_add_func("/cxl/pbr/hbr/identify", test_hbr_identify);
    qtest_add_func("/cxl/pbr/hbr/identify-switch-device",
                   test_hbr_identify_switch_device);
    qtest_add_func("/cxl/pbr/hbr/timestamp", test_hbr_timestamp);
    qtest_add_func("/cxl/pbr/hbr/no-pbr-commands", test_hbr_no_pbr_commands);
    qtest_add_func("/cxl/pbr/hbr/tunnel", test_hbr_tunnel);
    qtest_add_func("/cxl/pbr/hbr/tunnel-t3-identify-pbr",
                   test_hbr_tunnel_t3_identify_pbr);
    qtest_add_func("/cxl/pbr/hbr/tunnel-t3-read-cdat",
                   test_hbr_tunnel_t3_read_cdat);

    return g_test_run();
}
