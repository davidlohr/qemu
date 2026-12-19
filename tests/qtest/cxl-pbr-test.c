/*
 * QTest testcase for the CXL Switch Mailbox CCI and PBR components
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "libqtest.h"
#include "qobject/qdict.h"
#include "hw/pci/pci_regs.h"
#include "libqos/libqos-pc.h"
#include "libqos/cxl-mbox.h"

/* cxl-switch-mailbox-cci, hw/cxl/switch-mailbox-cci.c */
#define SWCCI_VENDOR_ID     0x19e5
#define SWCCI_DEVICE_ID     0xa123
#define SWCCI_BAR           0

/* cxl-upstream and cxl-type3 */
#define USP_VENDOR_ID       0x19e5
#define USP_DEVICE_ID       0xa128
#define USP_SN              0x1234
#define T3_VENDOR_ID        0x8086
#define T3_SN               0x3

/*
 * A switch with two DSPs, a Type 3 device below DSP port 0 and nothing
 * below DSP port 1. @usp_opts are added to the options of the USP.
 *
 * qtest runs no firmware and libqos neither reaches the pxb-cxl root bus
 * nor programs bridge windows, so the Switch Mailbox CCI function is put
 * on pcie.0, where libqos can map its BAR. Its target, the USP, stays in
 * the CXL hierarchy.
 */
#define QEMU_SWITCH_NO_MBOX(usp_opts) \
    "-machine q35,cxl=on " \
    "-object memory-backend-ram,id=vmem0,size=256M " \
    "-device pxb-cxl,id=cxl.1,bus=pcie.0,bus_nr=12 " \
    "-device cxl-rp,id=rp0,bus=cxl.1,port=0,chassis=0,slot=2 " \
    "-device cxl-upstream,id=us0,bus=rp0,port=2,sn=" stringify(USP_SN) \
    usp_opts " " \
    "-device cxl-downstream,id=dsp0,bus=us0,port=0,chassis=0,slot=4 " \
    "-device cxl-downstream,id=dsp1,bus=us0,port=1,chassis=0,slot=5 " \
    "-device cxl-type3,id=t3a,bus=dsp0,volatile-memdev=vmem0," \
    "sn=" stringify(T3_SN) " " \
    "-M cxl-fmw.0.targets.0=cxl.1,cxl-fmw.0.size=4G"

#define QEMU_SWITCH(usp_opts) \
    QEMU_SWITCH_NO_MBOX(usp_opts) " " \
    "-device cxl-switch-mailbox-cci,id=swcci0,bus=pcie.0,addr=0x5," \
    "target=us0"

#define QEMU_HBR_SWITCH QEMU_SWITCH("")

/*
 * The same switch as a PBR switch. The cxl-pbr-switch must come before the
 * USP that refers to it.
 */
#define PBR_SN              0x5000
#define QEMU_PBR_SWITCH_DEV "-device cxl-pbr-switch,id=pbr0,sn=" \
    stringify(PBR_SN)
#define QEMU_PBR_SWITCH \
    QEMU_PBR_SWITCH_DEV " " QEMU_SWITCH(",pbr-switch=pbr0")

/*
 * The PBR switch with the PBR Switch Command Set (opcodes 57xxh) on its
 * Switch Mailbox CCI, for testing, and @sw_opts added to its options.
 */
#define QEMU_PBR_SWITCH_FMAPI(sw_opts) \
    QEMU_PBR_SWITCH_DEV ",x-mailbox-fmapi=on" sw_opts " " \
    QEMU_SWITCH(",pbr-switch=pbr0")

/*
 * A PBR switch that no port refers to. It is not part of the topology, so
 * the HBR switch tests must pass with it as without it.
 */
#define QEMU_HBR_SWITCH_UNLINKED_PBR \
    QEMU_HBR_SWITCH " " QEMU_PBR_SWITCH_DEV

/* Two more PBR switches, which no host sees */
#define PBR1_SN             0x5001
#define PBR2_SN             0x5002
#define QEMU_PBR_SWITCH1_DEV "-device cxl-pbr-switch,id=pbr1,sn=" \
    stringify(PBR1_SN)
#define QEMU_PBR_SWITCH2_DEV "-device cxl-pbr-switch,id=pbr2,sn=" \
    stringify(PBR2_SN)

/* A PBR link (ISL) between port @ap of switch @a and port @bp of @b */
#define QEMU_PBR_LINK(id, a, ap, b, bp) \
    "-device cxl-pbr-link,id=" id ",a=" a ",a-port=" stringify(ap) \
    ",b=" b ",b-port=" stringify(bp)

/* The Fabric Ports of the PBR switches */
#define PBR0_FPORT1         8
#define PBR0_FPORT2         9
#define PBR1_FPORT0         0
#define PBR1_FPORT2         1
#define PBR2_FPORT0         0
#define PBR2_FPORT1         1

/*
 * The PBR switch with the PBR Switch Command Set, as
 * QEMU_PBR_SWITCH_FMAPI(), in a fabric with two switches no host sees,
 * pbr1 and pbr2, each linked to the other and to the PBR switch.
 */
#define QEMU_PBR_FABRIC(sw_opts) \
    QEMU_PBR_SWITCH_FMAPI(sw_opts) " " \
    QEMU_PBR_SWITCH1_DEV " " QEMU_PBR_SWITCH2_DEV " " \
    QEMU_PBR_LINK("isl0", "pbr0", PBR0_FPORT1, "pbr1", PBR1_FPORT0) " " \
    QEMU_PBR_LINK("isl1", "pbr0", PBR0_FPORT2, "pbr2", PBR2_FPORT0) " " \
    QEMU_PBR_LINK("isl2", "pbr1", PBR1_FPORT2, "pbr2", PBR2_FPORT1)

/* CXL r4.0 Table 8-215 and Table 8-397 */
#define CXL_OP_IDENTIFY                 0x0001
#define CXL_OP_GET_TIMESTAMP            0x0300
#define CXL_OP_SET_TIMESTAMP            0x0301
#define CXL_OP_GET_SUPPORTED_LOGS       0x0400
#define CXL_OP_GET_LOG                  0x0401
#define CXL_OP_IDENTIFY_PBR_COMPONENT   0x0700
#define CXL_OP_CLAIM_OWNERSHIP          0x0701
#define CXL_OP_READ_CDAT                0x0702
#define CXL_OP_IDENTIFY_SWITCH_DEVICE   0x5100
#define CXL_OP_GET_PHYSICAL_PORT_STATE  0x5101
#define CXL_OP_PHYSICAL_PORT_CONTROL    0x5102
#define CXL_OP_GET_VCS_INFO             0x5200
#define CXL_OP_TUNNEL                   0x5300
#define CXL_OP_IDENTIFY_PBR_SWITCH      0x5700
#define CXL_OP_FABRIC_CRAWL_OUT         0x5701
#define CXL_OP_GET_PBR_LINK_PARTNER     0x5702
#define CXL_OP_GET_PID_TARGET_LIST      0x5703
#define CXL_OP_CONFIGURE_PID_ASSIGNMENT 0x5704
#define CXL_OP_GET_PID_BINDING          0x5705
#define CXL_OP_CONFIGURE_PID_BINDING    0x5706
#define CXL_OP_GET_TABLE_DESCRIPTORS    0x5707
#define CXL_OP_GET_DRT                  0x5708
#define CXL_OP_SET_DRT                  0x5709
#define CXL_OP_GET_RGT                  0x570a
#define CXL_OP_SET_RGT                  0x570b

/*
 * Number of VCSs that Identify Switch Device reports for a PBR switch, the
 * most it supports (CXL r4.0 Table 7-18)
 */
#define PBR_MAX_VCS                     16

/* CXL r4.0 Table 8-303: PID field value for none assigned or no FM */
#define CXL_PBR_PID_NONE                0xfff

typedef struct SwitchState {
    QOSState *qs;
    QCXLMbox mb;
    /*
     * The tunnelling commands, outermost first, that carry commands from
     * the mailbox to the switch, when it is not the switch of the mailbox
     */
    const QCXLTunnel *via;
    int nvia;
} SwitchState;

static void switch_boot(SwitchState *s, const char *cmdline)
{
    s->via = NULL;
    s->nvia = 0;
    s->qs = qtest_pc_boot("%s", cmdline);
    cxl_mbox_init(&s->mb, s->qs->pcibus, SWCCI_VENDOR_ID, SWCCI_DEVICE_ID,
                  SWCCI_BAR);
}

/*
 * As switch_boot(), for a machine with several Switch Mailbox CCIs on
 * pcie.0: that of the switch is the one at @devfn
 */
static void switch_boot_at(SwitchState *s, const char *cmdline, int devfn)
{
    s->via = NULL;
    s->nvia = 0;
    s->qs = qtest_pc_boot("%s", cmdline);
    cxl_mbox_init_at(&s->mb, s->qs->pcibus, devfn, SWCCI_BAR);
}

/*
 * Send @opcode to the switch @s as cxl_mbox_cmd() does, through the
 * tunnelling commands of @s if any, which must succeed
 */
static uint16_t switch_cmd(SwitchState *s, uint16_t opcode,
                           const void *in, size_t inlen,
                           void *out, size_t *outlen)
{
    uint16_t rc;
    int level;

    if (!s->nvia) {
        return cxl_mbox_cmd(&s->mb, opcode, in, inlen, out, outlen);
    }

    rc = cxl_mbox_tunnel_via(&s->mb, s->via, s->nvia, opcode, in, inlen,
                             out, outlen, &level);
    g_assert_cmpint(level, ==, s->nvia);

    return rc;
}

static void switch_shutdown(SwitchState *s)
{
    cxl_mbox_uninit(&s->mb);
    qtest_shutdown(s->qs);
}

/* A switch for the tests that run on HBR and PBR switches alike */
typedef struct SwitchConfig {
    const char *cmdline;
    /*
     * Claim the switch as the primary FM once booted: a PBR switch
     * accepts only a few commands until then (CXL r4.0 Section 7.7.12.2).
     */
    bool claim;
    /* The Number of VCSs that Identify Switch Device reports */
    uint8_t num_vcss;
} SwitchConfig;

static void claim_primary(SwitchState *s);

static void switch_boot_config(SwitchState *s, const SwitchConfig *c)
{
    switch_boot(s, c->cmdline);
    if (c->claim) {
        claim_primary(s);
    }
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

static void test_hbr_identify(const void *data)
{
    SwitchState s;
    uint8_t out[0x12];
    size_t outlen = sizeof(out);

    switch_boot_config(&s, data);

    g_assert_cmphex(cxl_mbox_cmd(&s.mb, CXL_OP_IDENTIFY, NULL, 0,
                                 out, &outlen), ==, CXL_MBOX_RC_SUCCESS);
    check_identify(out, outlen, USP_VENDOR_ID, USP_SN, 0x0 /* Switch */);

    switch_shutdown(&s);
}

/*
 * CXL r4.0 Section 7.6.7.1.1: Identify Switch Device (Opcode 5100h),
 * Table 7-18
 */
static void test_hbr_identify_switch_device(const void *data)
{
    SwitchState s;
    uint8_t out[0x49];
    size_t outlen = sizeof(out);

    switch_boot_config(&s, data);

    g_assert_cmphex(cxl_mbox_cmd(&s.mb, CXL_OP_IDENTIFY_SWITCH_DEVICE,
                                 NULL, 0, out, &outlen),
                    ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmpuint(outlen, ==, 0x49);
    /* Number of Physical Ports: the USP and two DSPs */
    g_assert_cmpuint(out[0x2], ==, 3);
    /* Number of VCSs, the most the switch supports */
    g_assert_cmpuint(out[0x3], ==, ((const SwitchConfig *)data)->num_vcss);
    /* Active Port Bitmask: DSP ports 0 and 1, USP port 2 */
    g_assert_cmphex(out[0x4], ==, 0x7);
    /* Active VCS Bitmask */
    g_assert_cmphex(out[0x24], ==, 0x1);

    switch_shutdown(&s);
}

/*
 * CXL r4.0 Section 7.6.7.1.2: Get Physical Port State (Opcode 5101h),
 * Tables 7-19 to 7-21: the Port Information Block of @port in @info.
 */
static void get_port_state(SwitchState *s, uint8_t port, uint8_t *info)
{
    uint8_t in[2] = { 1, port };
    uint8_t out[4 + 0x10];
    size_t outlen = sizeof(out);

    g_assert_cmphex(switch_cmd(s, CXL_OP_GET_PHYSICAL_PORT_STATE,
                               in, sizeof(in), out, &outlen),
                    ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmpuint(outlen, ==, sizeof(out));
    g_assert_cmpuint(out[0], ==, 1);
    g_assert_cmpuint(out[4], ==, port);
    memcpy(info, out + 4, 0x10);
}

/*
 * The request of Get Physical Port State is Number of Ports, then as
 * many port IDs (CXL r4.0 Table 7-19): one of another length is Invalid
 * Payload Length, a shorter one included, whose port IDs are not there.
 */
static void check_port_state_length(SwitchState *s)
{
    uint8_t in[64] = { 63 };

    g_assert_cmphex(cxl_mbox_cmd(&s->mb, CXL_OP_GET_PHYSICAL_PORT_STATE,
                                 in, 1, NULL, NULL),
                    ==, CXL_MBOX_RC_INVALID_PAYLOAD_LEN);
    in[0] = 2;
    g_assert_cmphex(cxl_mbox_cmd(&s->mb, CXL_OP_GET_PHYSICAL_PORT_STATE,
                                 in, 2, NULL, NULL),
                    ==, CXL_MBOX_RC_INVALID_PAYLOAD_LEN);
    in[0] = 1;
    g_assert_cmphex(cxl_mbox_cmd(&s->mb, CXL_OP_GET_PHYSICAL_PORT_STATE,
                                 in, 3, NULL, NULL),
                    ==, CXL_MBOX_RC_INVALID_PAYLOAD_LEN);
}

/* Table 7-21 */
#define PORT_STATE_DSP                  0x3
#define PORT_STATE_USP                  0x4
#define PORT_STATE_FABRIC_PORT          0x5
#define PORT_DEV_NONE                   0x00
#define PORT_DEV_TYPE_3_SLD             0x04
#define PORT_DEV_TYPE_3_MLD             0x05
#define PORT_GAE_SUPPORT                0x10
#define PORT_SUPPORTS_256B              0x04
#define PORT_SUPPORTS_PBR               0x10

/*
 * The ports of an HBR switch are not PBR capable. The Type 3 device below
 * DSP port 0 is taken to be an MLD, and each DSP to support 3 LDs more.
 */
static void test_hbr_port_state(const void *data)
{
    uint8_t info[0x10];
    SwitchState s;
    int port;

    switch_boot_config(&s, data);

    for (port = 0; port <= 2; port++) {
        get_port_state(&s, port, info);
        g_assert_cmphex(info[0x1] & 0xf, ==,
                        port == 2 ? PORT_STATE_USP : PORT_STATE_DSP);
        g_assert_cmphex(info[0x1] & PORT_GAE_SUPPORT, ==, 0);
        g_assert_cmphex(info[0x5] & PORT_SUPPORTS_PBR, ==, 0);
    }
    get_port_state(&s, 0, info);
    g_assert_cmphex(info[0x4], ==, PORT_DEV_TYPE_3_MLD);
    g_assert_cmpuint(info[0xf], ==, 3);
    get_port_state(&s, 1, info);
    g_assert_cmphex(info[0x4], ==, PORT_DEV_NONE);
    g_assert_cmpuint(info[0xf], ==, 3);
    check_port_state_length(&s);

    switch_shutdown(&s);
}

/* An input payload of the wrong length is Invalid Payload Length */
static void test_hbr_payload_length(const void *data)
{
    uint8_t in[1] = { 0 };
    SwitchState s;

    switch_boot_config(&s, data);

    g_assert_cmphex(cxl_mbox_cmd(&s.mb, CXL_OP_IDENTIFY_SWITCH_DEVICE,
                                 in, sizeof(in), NULL, NULL),
                    ==, CXL_MBOX_RC_INVALID_PAYLOAD_LEN);

    switch_shutdown(&s);
}

/*
 * CXL r4.0 Section 8.2.10.4: Get Timestamp (Opcode 0300h) and Set
 * Timestamp (Opcode 0301h), optional on a switch (Table 8-215).
 */
static void test_hbr_timestamp(const void *data)
{
    const uint64_t ts = 0x1000000000ULL;
    uint8_t in[8], out[8];
    size_t outlen = sizeof(out);
    SwitchState s;

    switch_boot_config(&s, data);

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

    switch_shutdown(&s);
}

/* The Type 3 device below has a timestamp of its own, never set */
static void test_hbr_tunnel_t3_timestamp(const void *data)
{
    const uint64_t ts = 0x1000000000ULL;
    uint8_t in[8], out[8];
    size_t outlen = sizeof(out);
    SwitchState s;
    uint16_t rc;

    switch_boot_config(&s, data);

    stq_le_p(in, ts);
    g_assert_cmphex(cxl_mbox_cmd(&s.mb, CXL_OP_SET_TIMESTAMP, in, sizeof(in),
                                 NULL, NULL), ==, CXL_MBOX_RC_SUCCESS);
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
static void test_hbr_no_pbr_commands(const void *data)
{
    uint8_t claim_in[0x15] = { 0 };
    uint8_t read_cdat_in[0x14] = { 0 };
    SwitchState s;

    switch_boot_config(&s, data);

    g_assert_cmphex(cxl_mbox_cmd(&s.mb, CXL_OP_IDENTIFY_PBR_COMPONENT,
                                 NULL, 0, NULL, NULL),
                    ==, CXL_MBOX_RC_UNSUPPORTED);
    g_assert_cmphex(cxl_mbox_cmd(&s.mb, CXL_OP_CLAIM_OWNERSHIP,
                                 claim_in, sizeof(claim_in), NULL, NULL),
                    ==, CXL_MBOX_RC_UNSUPPORTED);
    g_assert_cmphex(cxl_mbox_cmd(&s.mb, CXL_OP_READ_CDAT,
                                 read_cdat_in, sizeof(read_cdat_in),
                                 NULL, NULL),
                    ==, CXL_MBOX_RC_UNSUPPORTED);

    switch_shutdown(&s);
}

/*
 * The PBR Switch Command Set, CXL r4.0 Section 7.7.13, but for the
 * commands a switch has only if it has RGTs
 */
static const uint16_t pbr_switch_ops[] = {
    CXL_OP_IDENTIFY_PBR_SWITCH,
    CXL_OP_FABRIC_CRAWL_OUT,
    CXL_OP_GET_PBR_LINK_PARTNER,
    CXL_OP_GET_PID_TARGET_LIST,
    CXL_OP_CONFIGURE_PID_ASSIGNMENT,
    CXL_OP_GET_TABLE_DESCRIPTORS,
    CXL_OP_GET_DRT,
    CXL_OP_SET_DRT,
};

/*
 * The commands of the PBR Switch Command Set on PID bindings, with the
 * Background Operation Command Effect (CXL r4.0 Sections 7.7.13.6 and
 * 7.7.13.7, Table 8-254)
 */
static const uint16_t pbr_switch_bind_ops[] = {
    CXL_OP_GET_PID_BINDING,
    CXL_OP_CONFIGURE_PID_BINDING,
};
#define CEL_EFFECT_BACKGROUND_OPERATION 0x40

/* The commands of the PBR Switch Command Set a switch has with RGTs */
static const uint16_t pbr_switch_rgt_ops[] = {
    CXL_OP_GET_RGT,
    CXL_OP_SET_RGT,
};

/*
 * The PBR Switch Command Set is "only supported by, and must be supported
 * by, PBR switches" (CXL r4.0 Section 7.7.13).
 */
static void test_hbr_no_pbr_switch_commands(const void *data)
{
    SwitchState s;
    int i;

    switch_boot_config(&s, data);

    for (i = 0; i < ARRAY_SIZE(pbr_switch_ops); i++) {
        g_assert_cmphex(cxl_mbox_cmd(&s.mb, pbr_switch_ops[i], NULL, 0,
                                     NULL, NULL),
                        ==, CXL_MBOX_RC_UNSUPPORTED);
    }
    for (i = 0; i < ARRAY_SIZE(pbr_switch_rgt_ops); i++) {
        g_assert_cmphex(cxl_mbox_cmd(&s.mb, pbr_switch_rgt_ops[i], NULL, 0,
                                     NULL, NULL),
                        ==, CXL_MBOX_RC_UNSUPPORTED);
    }
    for (i = 0; i < ARRAY_SIZE(pbr_switch_bind_ops); i++) {
        g_assert_cmphex(cxl_mbox_cmd(&s.mb, pbr_switch_bind_ops[i], NULL, 0,
                                     NULL, NULL),
                        ==, CXL_MBOX_RC_UNSUPPORTED);
    }

    switch_shutdown(&s);
}

/* CXL r4.0 Section 7.6.7.3.1: Tunnel Management Command (Opcode 5300h) */
static void test_hbr_tunnel(const void *data)
{
    SwitchState s;
    uint8_t out[0x12];
    size_t outlen = sizeof(out);
    uint16_t rc;

    switch_boot_config(&s, data);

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
 * The Message Payload Length of the tunnelled message (CXL r4.0 Table
 * 7-16) must be what Command Size leaves for its payload.
 */
static void test_hbr_tunnel_message_length(const void *data)
{
    uint8_t in[4 + CXL_CCI_MSG_HDR_LEN + 4] = { 0 };
    uint8_t *msg = in + 4;
    SwitchState s;

    switch_boot_config(&s, data);

    /* Identify for the Type 3 device below DSP port 0 */
    in[0] = 0;
    stw_le_p(in + 2, CXL_CCI_MSG_HDR_LEN);
    stw_le_p(msg + 3, CXL_OP_IDENTIFY);

    /* A payload longer than the message */
    st24_le_p(msg + 5, 4);
    g_assert_cmphex(cxl_mbox_cmd(&s.mb, CXL_OP_TUNNEL, in,
                                 4 + CXL_CCI_MSG_HDR_LEN, NULL, NULL),
                    ==, CXL_MBOX_RC_INVALID_PAYLOAD_LEN);
    /* A message longer than its header and payload */
    st24_le_p(msg + 5, 0);
    stw_le_p(in + 2, CXL_CCI_MSG_HDR_LEN + 4);
    g_assert_cmphex(cxl_mbox_cmd(&s.mb, CXL_OP_TUNNEL, in, sizeof(in),
                                 NULL, NULL),
                    ==, CXL_MBOX_RC_INVALID_PAYLOAD_LEN);

    switch_shutdown(&s);
}

/* A Tunnel Management Command to the device below switch port @port */
#define TUNNEL(port)        { CXL_OP_TUNNEL, 0, port }

/*
 * A switch tunnels to the FM-owned LD of the device below a port, which
 * tunnels in turn to its LD 0 (CXL r4.0 Section 7.6.7.3.1, Figure 7-23).
 * A third Tunnel Management Command is Unsupported at LD 0, which does
 * not have the command. No CCI that QEMU reaches through two layers has
 * it, so the limit of two layers (CXL r4.0 Section 7.7.13.2, PBR design,
 * section 7.5) never terminates it, and this test passes without that
 * limit: the Fabric Crawl Out tests show it.
 */
static void test_hbr_tunnel_layers(const void *data)
{
    const QCXLTunnel two[] = { TUNNEL(0), TUNNEL(0) };
    const QCXLTunnel three[] = { TUNNEL(0), TUNNEL(0), TUNNEL(0) };
    uint8_t out[0x12];
    size_t outlen = sizeof(out);
    SwitchState s;
    int level;

    switch_boot_config(&s, data);

    g_assert_cmphex(cxl_mbox_tunnel_via(&s.mb, two, ARRAY_SIZE(two),
                                        CXL_OP_IDENTIFY, NULL, 0, out,
                                        &outlen, &level),
                    ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmpint(level, ==, 2);
    check_identify(out, outlen, T3_VENDOR_ID, T3_SN, 0x3 /* Type 3 */);

    g_assert_cmphex(cxl_mbox_tunnel_via(&s.mb, three, ARRAY_SIZE(three),
                                        CXL_OP_IDENTIFY, NULL, 0, NULL, NULL,
                                        &level),
                    ==, CXL_MBOX_RC_UNSUPPORTED);
    g_assert_cmpint(level, ==, 2);

    switch_shutdown(&s);
}

/*
 * A component returns Invalid Payload Length for a request whose Message
 * Payload Length exceeds the Maximum Supported Message Size that its
 * Identify reports (CXL r4.0 Table 8-216). Through the switch, the
 * FM-owned LD of the Type 3 device below port 0 reports 2^9 bytes: a
 * Tunnel Management Command of one byte more, carrying a request to its
 * LD 0, fails there, where one of 2^9 bytes reaches LD 0.
 */
static void test_hbr_tunnel_request_size(const void *data)
{
    const QCXLTunnel one[] = { { CXL_OP_TUNNEL, 0, 0 } };
    const QCXLTunnel two[] = { { CXL_OP_TUNNEL, 0, 0 },
                               { CXL_OP_TUNNEL, 0, 0 } };
    /* Carried by a 5300h of 4 + 12 + sizeof(in) bytes */
    uint8_t in[512 - 4 - CXL_CCI_MSG_HDR_LEN + 1] = { 0 };
    uint8_t out[0x12];
    size_t outlen = sizeof(out);
    SwitchState s;
    int level;

    switch_boot_config(&s, data);

    g_assert_cmphex(cxl_mbox_tunnel_via(&s.mb, one, ARRAY_SIZE(one),
                                        CXL_OP_IDENTIFY, NULL, 0, out,
                                        &outlen, &level),
                    ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmpuint(out[0x10], ==, 9);

    g_assert_cmphex(cxl_mbox_tunnel_via(&s.mb, two, ARRAY_SIZE(two),
                                        CXL_OP_IDENTIFY, in, sizeof(in),
                                        NULL, NULL, &level),
                    ==, CXL_MBOX_RC_INVALID_PAYLOAD_LEN);
    g_assert_cmpint(level, ==, 1);
    /* LD 0 takes no payload with Identify */
    g_assert_cmphex(cxl_mbox_tunnel_via(&s.mb, two, ARRAY_SIZE(two),
                                        CXL_OP_IDENTIFY, in, sizeof(in) - 1,
                                        NULL, NULL, &level),
                    ==, CXL_MBOX_RC_INVALID_PAYLOAD_LEN);
    g_assert_cmpint(level, ==, 2);

    switch_shutdown(&s);
}

/*
 * CXL r4.0 Section 8.2.10.8.1: Identify PBR Component (Opcode 0700h).
 * A Type 3 device is not a PBR component: no PID, no FM registered.
 */
static void test_hbr_tunnel_t3_identify_pbr(const void *data)
{
    SwitchState s;
    uint8_t out[0x26];
    uint8_t zero[0x10] = { 0 };
    size_t outlen = sizeof(out);
    uint16_t rc;

    switch_boot_config(&s, data);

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

/* Read CDAT through the switch CCI itself, rather than tunnelled */
#define CDAT_DIRECT         -1

/*
 * CXL r4.0 Section 8.2.10.8.3: Read CDAT (Opcode 0702h), Tables 8-306 and
 * 8-307, sent to the switch CCI if @port is CDAT_DIRECT, else tunnelled to
 * the device below switch port @port. Returns the return code of the Read
 * CDAT.
 */
static uint16_t read_cdat(SwitchState *s, int port, uint16_t target_pid,
                          uint64_t start, uint64_t num, uint64_t *total,
                          uint8_t *buf, uint64_t *got)
{
    uint8_t in[0x14] = { 0 };
    size_t outlen = s->mb.payload_max;
    g_autofree uint8_t *out = g_malloc0(outlen);
    uint16_t rc;

    stw_le_p(in + 0x0, target_pid);
    stq_le_p(in + 0x4, start);
    stq_le_p(in + 0xc, num);

    if (port == CDAT_DIRECT) {
        rc = switch_cmd(s, CXL_OP_READ_CDAT, in, sizeof(in),
                        out, &outlen);
    } else {
        g_assert_cmphex(cxl_mbox_tunnel(&s->mb, port, CXL_OP_READ_CDAT,
                                        in, sizeof(in), out, &outlen, &rc),
                        ==, CXL_MBOX_RC_SUCCESS);
    }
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

/*
 * Read the whole CDAT with Read CDAT as read_cdat() does, in chunks, and
 * check that it is a well formed CDAT: its header's Length is the Total
 * CDAT Size and its bytes sum to 0. Returns the CDAT, *@total bytes.
 */
static uint8_t *read_check_cdat(SwitchState *s, int port, uint16_t target_pid,
                                uint64_t *total)
{
    /* Small enough for several reads, so Start Byte is exercised */
    const uint64_t chunk = 0x20;
    uint8_t *cdat;
    uint64_t got, pos;
    uint8_t sum = 0;
    int i;

    g_assert_cmphex(read_cdat(s, port, target_pid, 0, 0, total, NULL, &got),
                    ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmpuint(got, ==, 0);
    /* At least the CDAT header */
    g_assert_cmpuint(*total, >, 0x10);
    g_assert_cmpuint(*total, >, chunk);

    cdat = g_malloc0(*total);
    for (pos = 0; pos < *total; pos += got) {
        uint64_t t;

        g_assert_cmphex(read_cdat(s, port, target_pid, pos, chunk, &t,
                                  cdat + pos, &got),
                        ==, CXL_MBOX_RC_SUCCESS);
        g_assert_cmpuint(t, ==, *total);
        g_assert_cmpuint(got, ==, MIN(chunk, *total - pos));
    }

    /* CDAT header: Length is the whole table, and all bytes sum to 0 */
    g_assert_cmpuint(ldl_le_p(cdat), ==, *total);
    for (i = 0; i < *total; i++) {
        sum += cdat[i];
    }
    g_assert_cmpuint(sum, ==, 0);

    /* Start Byte at the end returns nothing; past it is Invalid Input */
    g_assert_cmphex(read_cdat(s, port, target_pid, *total, chunk, &pos,
                              NULL, &got),
                    ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmpuint(got, ==, 0);
    g_assert_cmphex(read_cdat(s, port, target_pid, *total + 1, chunk, &pos,
                              NULL, &got),
                    ==, CXL_MBOX_RC_INVALID_INPUT);

    return cdat;
}

static void test_hbr_tunnel_t3_read_cdat(const void *data)
{
    g_autofree uint8_t *cdat = NULL;
    g_autofree uint8_t *other = NULL;
    uint64_t total, other_total;
    SwitchState s;

    switch_boot_config(&s, data);

    cdat = read_check_cdat(&s, 0, CXL_PBR_PID_NONE, &total);

    /* Target PID is ignored by a device that is not a PBR switch */
    other = read_check_cdat(&s, 0, 0x123, &other_total);
    g_assert_cmpmem(other, other_total, cdat, total);

    switch_shutdown(&s);
}

/*
 * The HBR switch, with a Type 3 device whose CDAT, describing a volatile
 * and a persistent region, is larger than its smallest response.
 */
#define QEMU_HBR_SWITCH_T3_PMEM \
    "-machine q35,cxl=on " \
    "-object memory-backend-ram,id=vmem0,size=256M " \
    "-object memory-backend-ram,id=pmem0,size=256M " \
    "-object memory-backend-ram,id=lsa0,size=256M " \
    "-device pxb-cxl,id=cxl.1,bus=pcie.0,bus_nr=12 " \
    "-device cxl-rp,id=rp0,bus=cxl.1,port=0,chassis=0,slot=2 " \
    "-device cxl-upstream,id=us0,bus=rp0,port=2,sn=" stringify(USP_SN) " " \
    "-device cxl-downstream,id=dsp0,bus=us0,port=0,chassis=0,slot=4 " \
    "-device cxl-type3,id=t3a,bus=dsp0,volatile-memdev=vmem0," \
    "persistent-memdev=pmem0,lsa=lsa0,sn=" stringify(T3_SN) " " \
    "-M cxl-fmw.0.targets.0=cxl.1,cxl-fmw.0.size=4G " \
    "-device cxl-switch-mailbox-cci,id=swcci0,bus=pcie.0,addr=0x5," \
    "target=us0"

#define CXL_OP_SET_RESPONSE_MSG_LIMIT   0x0004

/*
 * Read CDAT returns at most what fits in a response of the CCI it is
 * sent to, whose size is set with Set Response Message Limit (CXL r4.0
 * Section 8.2.10.1.4).
 */
static void test_hbr_tunnel_t3_read_cdat_limit(void)
{
    const uint8_t limit = 8;
    const uint64_t max = (1 << limit) - 0x10;
    uint64_t total, t, got;
    SwitchState s;
    uint16_t rc;

    switch_boot(&s, QEMU_HBR_SWITCH_T3_PMEM);

    /* All of it, as it fits in a response */
    g_assert_cmphex(read_cdat(&s, 0, CXL_PBR_PID_NONE, 0, UINT64_MAX,
                              &total, NULL, &got), ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmpuint(total, >, max + 0x10);
    g_assert_cmpuint(got, ==, total);

    /* Then as much as fits in 2^8 bytes */
    g_assert_cmphex(cxl_mbox_tunnel(&s.mb, 0, CXL_OP_SET_RESPONSE_MSG_LIMIT,
                                    &limit, sizeof(limit), NULL, NULL, &rc),
                    ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmphex(rc, ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmphex(read_cdat(&s, 0, CXL_PBR_PID_NONE, 0, UINT64_MAX,
                              &t, NULL, &got), ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmpuint(t, ==, total);
    g_assert_cmpuint(got, ==, max);
    g_assert_cmphex(read_cdat(&s, 0, CXL_PBR_PID_NONE, 0x10, UINT64_MAX,
                              &t, NULL, &got), ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmpuint(got, ==, MIN(total - 0x10, max));

    switch_shutdown(&s);
}

static uint64_t qom_get_uint(QTestState *qts, const char *path,
                             const char *prop)
{
    QDict *rsp;
    uint64_t val;

    rsp = qtest_qmp(qts, "{ 'execute': 'qom-get', 'arguments': "
                    "{ 'path': %s, 'property': %s } }", path, prop);
    g_assert(qdict_haskey(rsp, "return"));
    val = qdict_get_uint(rsp, "return");
    qobject_unref(rsp);

    return val;
}

static void test_pbr_switch_create(void)
{
    QTestState *qts;

    qts = qtest_init("-machine q35 "
                     "-device cxl-pbr-switch,id=pbr0,sn=" stringify(PBR_SN) " "
                     "-device cxl-pbr-switch,id=pbr1");

    g_assert_cmphex(qom_get_uint(qts, "/machine/peripheral/pbr0", "sn"),
                    ==, PBR_SN);
    /* No serial number by default */
    g_assert_cmphex(qom_get_uint(qts, "/machine/peripheral/pbr1", "sn"),
                    ==, UINT64_MAX);
    /* One DRT, no RGT, one PID for the upstream port by default */
    g_assert_cmpuint(qom_get_uint(qts, "/machine/peripheral/pbr1",
                                  "num-drts"), ==, 1);
    g_assert_cmpuint(qom_get_uint(qts, "/machine/peripheral/pbr1",
                                  "num-rgts"), ==, 0);
    g_assert_cmpuint(qom_get_uint(qts, "/machine/peripheral/pbr1",
                                  "rgt-size"), ==, 256);
    g_assert_cmpuint(qom_get_uint(qts, "/machine/peripheral/pbr1",
                                  "host-pids"), ==, 1);
    /*
     * The PCIe IDs Identify reports on a CCI of the switch that is not a
     * function of its upstream port: by default those of the upstream port
     */
    g_assert_cmphex(qom_get_uint(qts, "/machine/peripheral/pbr1", "vid"),
                    ==, USP_VENDOR_ID);
    g_assert_cmphex(qom_get_uint(qts, "/machine/peripheral/pbr1", "did"),
                    ==, USP_DEVICE_ID);
    g_assert_cmphex(qom_get_uint(qts, "/machine/peripheral/pbr1", "ssvid"),
                    ==, 0);
    g_assert_cmphex(qom_get_uint(qts, "/machine/peripheral/pbr1", "ssid"),
                    ==, 0);

    qtest_quit(qts);
}

static void test_pbr_switch_bad_sn(void)
{
    if (g_test_subprocess()) {
        qtest_quit(qtest_init("-machine q35 "
                              "-device cxl-pbr-switch,id=pbr0,sn=foo"));
        return;
    }

    g_test_trap_subprocess(NULL, 0, 0);
    g_test_trap_assert_failed();
    g_test_trap_assert_stderr("*Parameter 'sn' expects*");
}

/* The switch is part of the topology, which is fixed at startup */
static void test_pbr_switch_no_hotplug(void)
{
    QTestState *qts;
    QDict *rsp;

    qts = qtest_init("-machine q35");

    rsp = qtest_qmp(qts, "{ 'execute': 'device_add', 'arguments': "
                    "{ 'driver': 'cxl-pbr-switch', 'id': 'pbr0' } }");
    g_assert(qdict_haskey(rsp, "error"));
    g_assert(strstr(qdict_get_str(qdict_get_qdict(rsp, "error"), "desc"),
                    "does not support hotplugging"));
    qobject_unref(rsp);

    rsp = qtest_qmp(qts, "{ 'execute': 'qom-list', 'arguments': "
                    "{ 'path': '/machine/peripheral/pbr0' } }");
    g_assert(qdict_haskey(rsp, "error"));
    qobject_unref(rsp);

    qtest_quit(qts);
}

/*
 * CXL r4.0 Section 8.2.10.5.1: Get Supported Logs (Opcode 0400h), and
 * Section 8.2.10.5.2: Get Log (Opcode 0401h) of the Command Effects Log
 * (Section 8.2.10.5.2.1). Returns the opcodes in the CEL.
 */
static GArray *get_cel(SwitchState *s)
{
    uint8_t logs[0x1c], in[0x18];
    size_t outlen = sizeof(logs);
    g_autofree uint8_t *cel = NULL;
    GArray *ops = g_array_new(false, false, sizeof(uint16_t));
    uint32_t size;
    int i;

    g_assert_cmphex(switch_cmd(s, CXL_OP_GET_SUPPORTED_LOGS, NULL, 0,
                               logs, &outlen), ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmpuint(outlen, ==, sizeof(logs));
    /* The CEL is the one log */
    g_assert_cmpuint(lduw_le_p(logs), ==, 1);
    size = ldl_le_p(logs + 0x18);
    g_assert_cmpuint(size % 4, ==, 0);
    g_assert_cmpuint(size, <=, s->mb.payload_max);

    memcpy(in, logs + 0x8, 0x10);
    stl_le_p(in + 0x10, 0);
    stl_le_p(in + 0x14, size);
    cel = g_malloc0(size);
    outlen = size;
    g_assert_cmphex(switch_cmd(s, CXL_OP_GET_LOG, in, sizeof(in),
                               cel, &outlen), ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmpuint(outlen, ==, size);

    /* Table 8-233: an Opcode and its Command Effect, 4 bytes each */
    for (i = 0; i < size; i += 4) {
        uint16_t op = lduw_le_p(cel + i);

        g_array_append_val(ops, op);
    }

    return ops;
}

static bool cel_has(GArray *ops, uint16_t op)
{
    int i;

    for (i = 0; i < ops->len; i++) {
        if (g_array_index(ops, uint16_t, i) == op) {
            return true;
        }
    }

    return false;
}

/* The PBR Component Command Set is not in the CEL of an HBR switch CCI */
static void test_hbr_cel(const void *data)
{
    g_autoptr(GArray) ops = NULL;
    SwitchState s;

    switch_boot_config(&s, data);

    ops = get_cel(&s);
    g_assert_true(cel_has(ops, CXL_OP_IDENTIFY));
    g_assert_true(cel_has(ops, CXL_OP_IDENTIFY_SWITCH_DEVICE));
    g_assert_false(cel_has(ops, CXL_OP_IDENTIFY_PBR_COMPONENT));
    g_assert_false(cel_has(ops, CXL_OP_CLAIM_OWNERSHIP));
    g_assert_false(cel_has(ops, CXL_OP_READ_CDAT));

    switch_shutdown(&s);
}

/* CXL r4.0 Table 8-250: Log Identifier UUIDs */
static const uint8_t cel_uuid[0x10] = {
    0x0d, 0xa9, 0xc0, 0xb5, 0xbf, 0x41, 0x4b, 0x78,
    0x8f, 0x79, 0x96, 0xb1, 0x62, 0x3b, 0x3f, 0x17,
};

/* CXL r4.0 Section 8.2.10.5.2: Get Log (Opcode 0401h), Table 8-251 */
static uint16_t get_log(SwitchState *s, const uint8_t *uuid, uint32_t offset,
                        uint32_t length, uint8_t *out, size_t *outlen)
{
    uint8_t in[0x18];

    memcpy(in, uuid, 0x10);
    stl_le_p(in + 0x10, offset);
    stl_le_p(in + 0x14, length);

    return switch_cmd(s, CXL_OP_GET_LOG, in, sizeof(in), out, outlen);
}

/*
 * CXL r4.0 Section 8.2.10.5.1: Get Supported Logs (Opcode 0400h), Table
 * 8-249. The CEL is the one log: returns its size.
 */
static uint32_t get_cel_size(SwitchState *s)
{
    uint8_t logs[0x1c];
    size_t outlen = sizeof(logs);

    g_assert_cmphex(switch_cmd(s, CXL_OP_GET_SUPPORTED_LOGS, NULL, 0,
                               logs, &outlen), ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmpuint(outlen, ==, sizeof(logs));
    g_assert_cmpuint(lduw_le_p(logs), ==, 1);
    g_assert_cmpmem(logs + 0x8, 0x10, cel_uuid, sizeof(cel_uuid));

    return ldl_le_p(logs + 0x18);
}

/* The CEL, read at once */
static uint8_t *read_cel(SwitchState *s, uint32_t *size)
{
    uint8_t *cel;
    size_t outlen;

    *size = get_cel_size(s);
    g_assert_cmpuint(*size % 4, ==, 0);
    g_assert_cmpuint(*size, <=, s->mb.payload_max);

    cel = g_malloc0(*size);
    outlen = *size;
    g_assert_cmphex(get_log(s, cel_uuid, 0, *size, cel, &outlen),
                    ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmpuint(outlen, ==, *size);

    return cel;
}

/* The CEL of @size bytes, read @chunk bytes at a time, is @cel */
static void check_cel_chunks(SwitchState *s, const uint8_t *cel,
                             uint32_t size, uint32_t chunk)
{
    g_autofree uint8_t *buf = g_malloc0(size);
    uint32_t off;

    for (off = 0; off < size; off += chunk) {
        uint32_t len = MIN(chunk, size - off);
        size_t outlen = len;

        g_assert_cmphex(get_log(s, cel_uuid, off, len, buf + off, &outlen),
                        ==, CXL_MBOX_RC_SUCCESS);
        g_assert_cmpuint(outlen, ==, len);
    }
    g_assert_cmpmem(buf, size, cel, size);
}

/*
 * CXL r4.0 Section 8.2.10.5.2: the Offset of Get Log is a byte offset in
 * the log, and "the device shall return Invalid Input if the Offset or
 * Length fields attempt to access beyond the size of the log as reported
 * by Get Supported Logs".
 */
static void test_hbr_cel_get_log(const void *data)
{
    g_autofree uint8_t *cel = NULL;
    uint8_t out[8];
    size_t outlen;
    uint32_t size;
    SwitchState s;

    switch_boot_config(&s, data);

    cel = read_cel(&s, &size);
    g_assert_cmpuint(size, >, 4);

    /* Read in parts, aligned or not on CEL entries */
    check_cel_chunks(&s, cel, size, 1);
    check_cel_chunks(&s, cel, size, 4);
    check_cel_chunks(&s, cel, size, 6);

    /* Nothing beyond the size reported by Get Supported Logs */
    outlen = 4;
    g_assert_cmphex(get_log(&s, cel_uuid, size - 4, 4, out, &outlen),
                    ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmpuint(outlen, ==, 4);
    g_assert_cmpmem(out, 4, cel + size - 4, 4);
    g_assert_cmphex(get_log(&s, cel_uuid, size - 2, 4, out, &outlen),
                    ==, CXL_MBOX_RC_INVALID_INPUT);
    g_assert_cmphex(get_log(&s, cel_uuid, size, 4, out, &outlen),
                    ==, CXL_MBOX_RC_INVALID_INPUT);
    g_assert_cmphex(get_log(&s, cel_uuid, 0x20000, 4, out, &outlen),
                    ==, CXL_MBOX_RC_INVALID_INPUT);

    switch_shutdown(&s);
}

/*
 * The HBR switch tests that do not involve the PBR Component Command Set
 * pass on the same switch as a PBR switch: the switch is seen the same
 * through its CCI, but for the commands added, and for the Type 3 device
 * below it, an SLD there, which the Tunnel Management Command does not
 * reach (see test_pbr_tunnel()). Most of these commands are
 * accepted only from the primary FM, so the switch is claimed first.
 */
static const struct {
    const char *name;
    void (*fn)(const void *data);
} hbr_pbr_tests[] = {
    { "identify", test_hbr_identify },
    { "identify-switch-device", test_hbr_identify_switch_device },
    { "payload-length", test_hbr_payload_length },
    { "timestamp", test_hbr_timestamp },
    { "tunnel-message-length", test_hbr_tunnel_message_length },
};

/* CXL r4.0 Section 8.2.10.8.1: Identify PBR Component, Table 8-303 */
typedef struct PBRIdentify {
    uint16_t pid;
    uint16_t primary_pid;
    uint8_t primary_uuid[0x10];
    uint16_t secondary_pid;
    uint8_t secondary_uuid[0x10];
} PBRIdentify;

static void identify_pbr(SwitchState *s, PBRIdentify *id)
{
    uint8_t out[0x26];
    size_t outlen = sizeof(out);

    g_assert_cmphex(switch_cmd(s, CXL_OP_IDENTIFY_PBR_COMPONENT,
                               NULL, 0, out, &outlen),
                    ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmpuint(outlen, ==, sizeof(out));
    id->pid = lduw_le_p(out + 0x0);
    id->primary_pid = lduw_le_p(out + 0x2);
    memcpy(id->primary_uuid, out + 0x4, 0x10);
    id->secondary_pid = lduw_le_p(out + 0x14);
    memcpy(id->secondary_uuid, out + 0x16, 0x10);
}

/* An unclaimed PBR switch: no PID, no FM */
static void check_unclaimed(SwitchState *s)
{
    const uint8_t zero[0x10] = { 0 };
    PBRIdentify id;

    identify_pbr(s, &id);
    g_assert_cmphex(id.pid, ==, CXL_PBR_PID_NONE);
    g_assert_cmphex(id.primary_pid, ==, CXL_PBR_PID_NONE);
    g_assert_cmpmem(id.primary_uuid, 0x10, zero, sizeof(zero));
    g_assert_cmphex(id.secondary_pid, ==, CXL_PBR_PID_NONE);
    g_assert_cmpmem(id.secondary_uuid, 0x10, zero, sizeof(zero));
}

static void test_pbr_identify(void)
{
    SwitchState s;

    switch_boot(&s, QEMU_PBR_SWITCH);
    check_unclaimed(&s);
    switch_shutdown(&s);
}

/*
 * The PBR Component Command Set is in the CEL (CXL r4.0 Table 8-215). The
 * CEL lists every command only for the primary FM (CXL r4.0 Section
 * 7.7.12.2), so the switch is claimed first.
 */
static void test_pbr_cel(void)
{
    g_autoptr(GArray) ops = NULL;
    SwitchState s;

    switch_boot(&s, QEMU_PBR_SWITCH);
    claim_primary(&s);

    ops = get_cel(&s);
    g_assert_true(cel_has(ops, CXL_OP_IDENTIFY));
    g_assert_true(cel_has(ops, CXL_OP_IDENTIFY_SWITCH_DEVICE));
    g_assert_true(cel_has(ops, CXL_OP_IDENTIFY_PBR_COMPONENT));
    g_assert_true(cel_has(ops, CXL_OP_CLAIM_OWNERSHIP));
    g_assert_true(cel_has(ops, CXL_OP_READ_CDAT));

    switch_shutdown(&s);
}

/*
 * Read CDAT on a PBR switch returns, for the switch itself, the CDAT of
 * its upstream port. Any other Target PID is invalid. Read CDAT is
 * accepted only from the primary FM.
 */
static void test_pbr_read_cdat(void)
{
    g_autofree uint8_t *cdat = NULL;
    g_autofree uint8_t *t3_cdat = NULL;
    uint64_t total, t3_total, got;
    SwitchState s;

    /*
     * The CDAT of the Type 3 device, which the Tunnel Management Command
     * reaches below the same switch as an HBR switch only
     */
    switch_boot(&s, QEMU_HBR_SWITCH);
    t3_cdat = read_check_cdat(&s, 0, CXL_PBR_PID_NONE, &t3_total);
    switch_shutdown(&s);

    switch_boot(&s, QEMU_PBR_SWITCH);
    claim_primary(&s);

    cdat = read_check_cdat(&s, CDAT_DIRECT, CXL_PBR_PID_NONE, &total);
    /* Not the Type 3 device's */
    g_assert_false(total == t3_total && !memcmp(cdat, t3_cdat, total));

    /* Bits[15:12] of Target PID are reserved (Table 8-306) */
    g_free(t3_cdat);
    t3_cdat = read_check_cdat(&s, CDAT_DIRECT, 0xf000 | CXL_PBR_PID_NONE,
                              &t3_total);
    g_assert_cmpmem(t3_cdat, t3_total, cdat, total);

    g_assert_cmphex(read_cdat(&s, CDAT_DIRECT, 0x123, 0, 0x10, &total, NULL,
                              &got), ==, CXL_MBOX_RC_INVALID_INPUT);
    g_assert_cmphex(read_cdat(&s, CDAT_DIRECT, 0, 0, 0x10, &total, NULL,
                              &got), ==, CXL_MBOX_RC_INVALID_INPUT);

    switch_shutdown(&s);
}

/* CXL r4.0 Section 8.2.10.8.2: Claim Ownership operations, Table 8-304 */
#define CLAIM_REGISTER_PRIMARY      0x0
#define CLAIM_REGISTER_SECONDARY    0x1
#define CLAIM_UPDATE_PID            0x2
#define CLAIM_PROMOTE_SECONDARY     0x3

#define FM_P_PID                    0x100
#define FM_S_PID                    0x200
#define SW_PID                      0x010
#define SW_PID2                     0x011

static const uint8_t fm_p_uuid[0x10] = {
    0x50, 0x52, 0x49, 0x4d, 0x41, 0x52, 0x59, 0x20,
    0x46, 0x4d, 0x20, 0x55, 0x55, 0x49, 0x44, 0x31,
};
static const uint8_t fm_s_uuid[0x10] = {
    0x53, 0x45, 0x43, 0x4f, 0x4e, 0x44, 0x41, 0x52,
    0x59, 0x20, 0x46, 0x4d, 0x55, 0x55, 0x49, 0x44,
};
static const uint8_t zero_uuid[0x10];

/*
 * Send Claim Ownership. On success, check that the response (Table 8-305)
 * reports the registrations that Identify PBR Component then reports.
 */
static uint16_t claim(SwitchState *s, uint8_t op, uint16_t fm_pid,
                      const uint8_t *uuid, uint16_t assigned_pid)
{
    uint8_t in[0x15] = { 0 }, out[0x24];
    size_t outlen = sizeof(out);
    PBRIdentify id;
    uint16_t rc;

    in[0x0] = op;
    stw_le_p(in + 0x1, fm_pid);
    if (uuid) {
        memcpy(in + 0x3, uuid, 0x10);
    }
    stw_le_p(in + 0x13, assigned_pid);

    rc = switch_cmd(s, CXL_OP_CLAIM_OWNERSHIP, in, sizeof(in),
                    out, &outlen);
    if (rc != CXL_MBOX_RC_SUCCESS) {
        return rc;
    }

    g_assert_cmpuint(outlen, ==, sizeof(out));
    identify_pbr(s, &id);
    g_assert_cmphex(lduw_le_p(out + 0x0), ==, id.primary_pid);
    g_assert_cmpmem(out + 0x2, 0x10, id.primary_uuid, 0x10);
    g_assert_cmphex(lduw_le_p(out + 0x12), ==, id.secondary_pid);
    g_assert_cmpmem(out + 0x14, 0x10, id.secondary_uuid, 0x10);

    return rc;
}

/* Check the state of the switch with Identify PBR Component */
static void check_pbr(SwitchState *s, uint16_t pid,
                      uint16_t primary_pid, const uint8_t *primary_uuid,
                      uint16_t secondary_pid, const uint8_t *secondary_uuid)
{
    PBRIdentify id;

    identify_pbr(s, &id);
    g_assert_cmphex(id.pid, ==, pid);
    g_assert_cmphex(id.primary_pid, ==, primary_pid);
    g_assert_cmpmem(id.primary_uuid, 0x10, primary_uuid, 0x10);
    g_assert_cmphex(id.secondary_pid, ==, secondary_pid);
    g_assert_cmpmem(id.secondary_uuid, 0x10, secondary_uuid, 0x10);
}

/* Claim the switch as FM P, assigning it SW_PID */
static void claim_primary(SwitchState *s)
{
    g_assert_cmphex(claim(s, CLAIM_REGISTER_PRIMARY, FM_P_PID, fm_p_uuid,
                          SW_PID), ==, CXL_MBOX_RC_SUCCESS);
    check_pbr(s, SW_PID, FM_P_PID, fm_p_uuid, CXL_PBR_PID_NONE, zero_uuid);
}

/*
 * Operation 0 registers the primary FM and assigns the PID, which then
 * apply to all the CCIs of the switch: Identify PBR Component reports
 * them. The Type 3 device below the switch, not a PBR component, is an
 * SLD, which the Tunnel Management Command does not reach to identify or
 * claim it.
 */
static void test_pbr_claim_primary(void)
{
    uint8_t in[0x15] = { 0 };
    SwitchState s;
    uint16_t rc;

    switch_boot(&s, QEMU_PBR_SWITCH);
    claim_primary(&s);

    g_assert_cmphex(cxl_mbox_tunnel(&s.mb, 0, CXL_OP_IDENTIFY_PBR_COMPONENT,
                                    NULL, 0, NULL, NULL, &rc),
                    ==, CXL_MBOX_RC_INVALID_INPUT);

    in[0x0] = CLAIM_REGISTER_PRIMARY;
    stw_le_p(in + 0x1, FM_P_PID);
    stw_le_p(in + 0x13, SW_PID);
    g_assert_cmphex(cxl_mbox_tunnel(&s.mb, 0, CXL_OP_CLAIM_OWNERSHIP,
                                    in, sizeof(in), NULL, NULL, &rc),
                    ==, CXL_MBOX_RC_INVALID_INPUT);

    switch_shutdown(&s);
}

/* Operation 0 fails with Invalid Input if a primary FM is registered */
static void test_pbr_claim_primary_twice(void)
{
    SwitchState s;

    switch_boot(&s, QEMU_PBR_SWITCH);
    claim_primary(&s);

    /* Neither the registration nor the PID changes */
    g_assert_cmphex(claim(&s, CLAIM_REGISTER_PRIMARY, FM_S_PID, fm_s_uuid,
                          SW_PID2), ==, CXL_MBOX_RC_INVALID_INPUT);
    g_assert_cmphex(claim(&s, CLAIM_REGISTER_PRIMARY, FM_P_PID, fm_p_uuid,
                          SW_PID2), ==, CXL_MBOX_RC_INVALID_INPUT);
    check_pbr(&s, SW_PID, FM_P_PID, fm_p_uuid, CXL_PBR_PID_NONE, zero_uuid);

    switch_shutdown(&s);
}

/*
 * Registering or assigning PID FFFh is Invalid Input, and the PID is
 * updated only if the registration succeeds. Bits[15:12] of the PIDs are
 * reserved, so PID FFFFh is PID FFFh.
 */
static void test_pbr_claim_pid_none(void)
{
    SwitchState s;

    switch_boot(&s, QEMU_PBR_SWITCH);

    g_assert_cmphex(claim(&s, CLAIM_REGISTER_PRIMARY, CXL_PBR_PID_NONE,
                          fm_p_uuid, SW_PID), ==, CXL_MBOX_RC_INVALID_INPUT);
    g_assert_cmphex(claim(&s, CLAIM_REGISTER_PRIMARY, 0xffff,
                          fm_p_uuid, SW_PID), ==, CXL_MBOX_RC_INVALID_INPUT);
    g_assert_cmphex(claim(&s, CLAIM_REGISTER_PRIMARY, FM_P_PID, fm_p_uuid,
                          CXL_PBR_PID_NONE), ==, CXL_MBOX_RC_INVALID_INPUT);
    g_assert_cmphex(claim(&s, CLAIM_REGISTER_PRIMARY, FM_P_PID, fm_p_uuid,
                          0xffff), ==, CXL_MBOX_RC_INVALID_INPUT);
    check_unclaimed(&s);

    /* Reserved bits are ignored */
    g_assert_cmphex(claim(&s, CLAIM_REGISTER_PRIMARY, 0xf000 | FM_P_PID,
                          fm_p_uuid, 0xf000 | SW_PID),
                    ==, CXL_MBOX_RC_SUCCESS);
    check_pbr(&s, SW_PID, FM_P_PID, fm_p_uuid, CXL_PBR_PID_NONE, zero_uuid);

    g_assert_cmphex(claim(&s, CLAIM_REGISTER_SECONDARY, CXL_PBR_PID_NONE,
                          fm_s_uuid, 0), ==, CXL_MBOX_RC_INVALID_INPUT);
    g_assert_cmphex(claim(&s, CLAIM_UPDATE_PID, 0, NULL, CXL_PBR_PID_NONE),
                    ==, CXL_MBOX_RC_INVALID_INPUT);
    check_pbr(&s, SW_PID, FM_P_PID, fm_p_uuid, CXL_PBR_PID_NONE, zero_uuid);

    switch_shutdown(&s);
}

/* The other encodings of Operation are reserved */
static void test_pbr_claim_reserved_op(void)
{
    SwitchState s;

    switch_boot(&s, QEMU_PBR_SWITCH);

    g_assert_cmphex(claim(&s, 0x4, FM_P_PID, fm_p_uuid, SW_PID),
                    ==, CXL_MBOX_RC_INVALID_INPUT);
    g_assert_cmphex(claim(&s, 0xff, FM_P_PID, fm_p_uuid, SW_PID),
                    ==, CXL_MBOX_RC_INVALID_INPUT);
    check_unclaimed(&s);

    switch_shutdown(&s);
}

/*
 * Operations 1, 2 and 3 are valid only from a registered FM: on an
 * unclaimed switch, the requester, whose PID is unknown, is none of them.
 *
 * Operations 1 and 2 from an FM other than a registered primary FM cannot
 * be tested yet: the switch has a single CCI, and once a primary FM is
 * registered, it is the FM using that CCI. That needs a second CCI.
 */
static void test_pbr_claim_unclaimed(void)
{
    SwitchState s;

    switch_boot(&s, QEMU_PBR_SWITCH);

    g_assert_cmphex(claim(&s, CLAIM_REGISTER_SECONDARY, FM_S_PID, fm_s_uuid,
                          0), ==, CXL_MBOX_RC_INVALID_INPUT);
    g_assert_cmphex(claim(&s, CLAIM_UPDATE_PID, 0, NULL, SW_PID),
                    ==, CXL_MBOX_RC_INVALID_INPUT);
    g_assert_cmphex(claim(&s, CLAIM_PROMOTE_SECONDARY, 0, NULL, 0),
                    ==, CXL_MBOX_RC_INVALID_INPUT);
    check_unclaimed(&s);

    switch_shutdown(&s);
}

/* Operation 2, from the primary FM, updates the PID */
static void test_pbr_claim_update_pid(void)
{
    SwitchState s;

    switch_boot(&s, QEMU_PBR_SWITCH);
    claim_primary(&s);

    g_assert_cmphex(claim(&s, CLAIM_UPDATE_PID, 0, NULL, SW_PID2),
                    ==, CXL_MBOX_RC_SUCCESS);
    check_pbr(&s, SW_PID2, FM_P_PID, fm_p_uuid, CXL_PBR_PID_NONE, zero_uuid);

    switch_shutdown(&s);
}

/*
 * Operation 1, from the primary FM, registers the secondary FM, and fails
 * with Invalid Input if a secondary FM is registered. Operation 3 from an
 * FM other than the secondary FM is Invalid Input.
 */
static void test_pbr_claim_secondary(void)
{
    SwitchState s;

    switch_boot(&s, QEMU_PBR_SWITCH);
    claim_primary(&s);

    g_assert_cmphex(claim(&s, CLAIM_REGISTER_SECONDARY, FM_S_PID, fm_s_uuid,
                          0), ==, CXL_MBOX_RC_SUCCESS);
    check_pbr(&s, SW_PID, FM_P_PID, fm_p_uuid, FM_S_PID, fm_s_uuid);

    g_assert_cmphex(claim(&s, CLAIM_REGISTER_SECONDARY, 0x300, fm_p_uuid,
                          0), ==, CXL_MBOX_RC_INVALID_INPUT);
    check_pbr(&s, SW_PID, FM_P_PID, fm_p_uuid, FM_S_PID, fm_s_uuid);

    /* The primary FM, FM P, is not the secondary FM */
    g_assert_cmphex(claim(&s, CLAIM_PROMOTE_SECONDARY, 0, NULL, 0),
                    ==, CXL_MBOX_RC_INVALID_INPUT);
    check_pbr(&s, SW_PID, FM_P_PID, fm_p_uuid, FM_S_PID, fm_s_uuid);

    switch_shutdown(&s);
}

/*
 * Operation 3 from the secondary FM promotes it, leaving the secondary FM
 * position unregistered.
 *
 * The FM using a CCI is identified by its PID, and the only CCI of the
 * switch is used by the primary FM. The secondary FM registered here has
 * the same PID as the primary FM, so that the requester is also the
 * secondary FM, and is told apart by its UUID. For the same reason, that
 * the promoted FM then uses the CCI it was promoted through cannot be
 * seen: that needs a second CCI.
 */
static void test_pbr_claim_promote(void)
{
    SwitchState s;

    switch_boot(&s, QEMU_PBR_SWITCH);
    claim_primary(&s);

    g_assert_cmphex(claim(&s, CLAIM_REGISTER_SECONDARY, FM_P_PID, fm_s_uuid,
                          0), ==, CXL_MBOX_RC_SUCCESS);
    check_pbr(&s, SW_PID, FM_P_PID, fm_p_uuid, FM_P_PID, fm_s_uuid);

    g_assert_cmphex(claim(&s, CLAIM_PROMOTE_SECONDARY, 0, NULL, 0),
                    ==, CXL_MBOX_RC_SUCCESS);
    check_pbr(&s, SW_PID, FM_P_PID, fm_s_uuid, CXL_PBR_PID_NONE, zero_uuid);

    /* There is no secondary FM left to promote */
    g_assert_cmphex(claim(&s, CLAIM_PROMOTE_SECONDARY, 0, NULL, 0),
                    ==, CXL_MBOX_RC_INVALID_INPUT);

    /* The promoted FM is the primary FM */
    g_assert_cmphex(claim(&s, CLAIM_UPDATE_PID, 0, NULL, SW_PID2),
                    ==, CXL_MBOX_RC_SUCCESS);
    check_pbr(&s, SW_PID2, FM_P_PID, fm_s_uuid, CXL_PBR_PID_NONE, zero_uuid);

    switch_shutdown(&s);
}

/*
 * The switch forgets its PID and FMs on machine reset, and the FM that
 * used the CCI with them.
 */
static void test_pbr_claim_reset(void)
{
    SwitchState s;

    switch_boot(&s, QEMU_PBR_SWITCH);
    claim_primary(&s);
    g_assert_cmphex(claim(&s, CLAIM_REGISTER_SECONDARY, FM_S_PID, fm_s_uuid,
                          0), ==, CXL_MBOX_RC_SUCCESS);

    /* Resetting the PCI functions resets their BARs: map them again */
    cxl_mbox_uninit(&s.mb);
    qtest_system_reset(s.qs->qts);
    cxl_mbox_init(&s.mb, s.qs->pcibus, SWCCI_VENDOR_ID, SWCCI_DEVICE_ID,
                  SWCCI_BAR);

    check_unclaimed(&s);
    g_assert_cmphex(claim(&s, CLAIM_UPDATE_PID, 0, NULL, SW_PID2),
                    ==, CXL_MBOX_RC_INVALID_INPUT);
    check_unclaimed(&s);

    /* The switch can be claimed again, by another FM */
    g_assert_cmphex(claim(&s, CLAIM_REGISTER_PRIMARY, FM_S_PID, fm_s_uuid,
                          SW_PID2), ==, CXL_MBOX_RC_SUCCESS);
    check_pbr(&s, SW_PID2, FM_S_PID, fm_s_uuid, CXL_PBR_PID_NONE, zero_uuid);

    switch_shutdown(&s);
}

/*
 * Read CDAT by the PID assigned to the switch returns the same CDAT as by
 * FFFh. Its former PID is no longer the switch.
 */
static void test_pbr_claim_read_cdat(void)
{
    g_autofree uint8_t *cdat = NULL;
    g_autofree uint8_t *own = NULL;
    uint64_t total, own_total, got;
    SwitchState s;

    switch_boot(&s, QEMU_PBR_SWITCH);
    claim_primary(&s);

    cdat = read_check_cdat(&s, CDAT_DIRECT, CXL_PBR_PID_NONE, &total);
    own = read_check_cdat(&s, CDAT_DIRECT, SW_PID, &own_total);
    g_assert_cmpmem(own, own_total, cdat, total);

    g_assert_cmphex(claim(&s, CLAIM_UPDATE_PID, 0, NULL, SW_PID2),
                    ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmphex(read_cdat(&s, CDAT_DIRECT, SW_PID, 0, 0x10, &total, NULL,
                              &got), ==, CXL_MBOX_RC_INVALID_INPUT);
    g_free(own);
    own = read_check_cdat(&s, CDAT_DIRECT, SW_PID2, &own_total);
    g_assert_cmpmem(own, own_total, cdat, total);

    switch_shutdown(&s);
}

/*
 * CXL r4.0 Section 7.7.12.2: from an FM that is not registered as the
 * primary FM, a PBR device accepts only Identify, Get Supported Logs, Get
 * Log, Identify PBR Component and Claim Ownership, and any other command
 * fails with Unsupported, whatever its payload: the check is made before
 * that of the payload length.
 */
static void check_gated(SwitchState *s)
{
    uint8_t in[0x14] = { 0 };
    uint16_t rc;

    /* Read CDAT of the switch itself, none of it */
    stw_le_p(in + 0x0, CXL_PBR_PID_NONE);

    g_assert_cmphex(switch_cmd(s, CXL_OP_IDENTIFY_SWITCH_DEVICE,
                               NULL, 0, NULL, NULL),
                    ==, CXL_MBOX_RC_UNSUPPORTED);
    g_assert_cmphex(switch_cmd(s, CXL_OP_IDENTIFY_SWITCH_DEVICE,
                               in, 1, NULL, NULL),
                    ==, CXL_MBOX_RC_UNSUPPORTED);
    g_assert_cmphex(switch_cmd(s, CXL_OP_GET_TIMESTAMP, NULL, 0,
                               NULL, NULL),
                    ==, CXL_MBOX_RC_UNSUPPORTED);
    g_assert_cmphex(switch_cmd(s, CXL_OP_READ_CDAT, in, sizeof(in),
                               NULL, NULL),
                    ==, CXL_MBOX_RC_UNSUPPORTED);
    g_assert_cmphex(switch_cmd(s, CXL_OP_READ_CDAT, NULL, 0,
                               NULL, NULL),
                    ==, CXL_MBOX_RC_UNSUPPORTED);
    /* Nor is the command tunnelled */
    g_assert_cmphex(cxl_mbox_tunnel(&s->mb, 0, CXL_OP_IDENTIFY, NULL, 0,
                                    NULL, NULL, &rc),
                    ==, CXL_MBOX_RC_UNSUPPORTED);
    g_assert_cmphex(switch_cmd(s, CXL_OP_TUNNEL, in, 1, NULL, NULL),
                    ==, CXL_MBOX_RC_UNSUPPORTED);
}

/* The commands check_gated() sends, accepted from the primary FM */
static void check_not_gated(SwitchState *s)
{
    uint8_t in[0x14] = { 0 };
    uint16_t rc;

    stw_le_p(in + 0x0, CXL_PBR_PID_NONE);

    g_assert_cmphex(switch_cmd(s, CXL_OP_IDENTIFY_SWITCH_DEVICE,
                               NULL, 0, NULL, NULL),
                    ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmphex(switch_cmd(s, CXL_OP_IDENTIFY_SWITCH_DEVICE,
                               in, 1, NULL, NULL),
                    ==, CXL_MBOX_RC_INVALID_PAYLOAD_LEN);
    g_assert_cmphex(switch_cmd(s, CXL_OP_GET_TIMESTAMP, NULL, 0,
                               NULL, NULL),
                    ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmphex(switch_cmd(s, CXL_OP_READ_CDAT, in, sizeof(in),
                               NULL, NULL),
                    ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmphex(switch_cmd(s, CXL_OP_READ_CDAT, NULL, 0,
                               NULL, NULL),
                    ==, CXL_MBOX_RC_INVALID_PAYLOAD_LEN);
    /* An SLD, not a valid target */
    g_assert_cmphex(cxl_mbox_tunnel(&s->mb, 0, CXL_OP_IDENTIFY, NULL, 0,
                                    NULL, NULL, &rc),
                    ==, CXL_MBOX_RC_INVALID_INPUT);
    g_assert_cmphex(switch_cmd(s, CXL_OP_TUNNEL, in, 1, NULL, NULL),
                    ==, CXL_MBOX_RC_INVALID_PAYLOAD_LEN);
}

/*
 * On an unclaimed switch no FM is the primary FM: only the five commands
 * are accepted, until an FM claims the switch.
 */
static void test_pbr_gate_unclaimed(void)
{
    g_autoptr(GArray) ops = NULL;
    uint8_t out[0x12];
    size_t outlen = sizeof(out);
    SwitchState s;

    switch_boot(&s, QEMU_PBR_SWITCH);

    check_gated(&s);

    /* Identify */
    g_assert_cmphex(cxl_mbox_cmd(&s.mb, CXL_OP_IDENTIFY, NULL, 0,
                                 out, &outlen), ==, CXL_MBOX_RC_SUCCESS);
    check_identify(out, outlen, USP_VENDOR_ID, USP_SN, 0x0 /* Switch */);
    /* Get Supported Logs and Get Log */
    ops = get_cel(&s);
    g_assert_true(cel_has(ops, CXL_OP_IDENTIFY));
    /* Identify PBR Component, which still checks the payload length */
    check_unclaimed(&s);
    g_assert_cmphex(cxl_mbox_cmd(&s.mb, CXL_OP_IDENTIFY_PBR_COMPONENT,
                                 out, 1, NULL, NULL),
                    ==, CXL_MBOX_RC_INVALID_PAYLOAD_LEN);
    /* Claim Ownership, here an operation that is not valid yet */
    g_assert_cmphex(claim(&s, CLAIM_UPDATE_PID, 0, NULL, SW_PID),
                    ==, CXL_MBOX_RC_INVALID_INPUT);
    check_gated(&s);

    claim_primary(&s);
    check_not_gated(&s);

    switch_shutdown(&s);
}

/*
 * The primary FM is still the primary FM once it has updated the PID of
 * the switch or registered a secondary FM.
 *
 * That the secondary FM is restricted as well, being "not registered as
 * the primary FM", cannot be tested yet: the switch has a single CCI, and
 * once a primary FM is registered, it is the FM using that CCI. That needs
 * a second CCI.
 */
static void test_pbr_gate_registrations(void)
{
    SwitchState s;

    switch_boot(&s, QEMU_PBR_SWITCH);
    claim_primary(&s);

    g_assert_cmphex(claim(&s, CLAIM_UPDATE_PID, 0, NULL, SW_PID2),
                    ==, CXL_MBOX_RC_SUCCESS);
    check_not_gated(&s);

    g_assert_cmphex(claim(&s, CLAIM_REGISTER_SECONDARY, FM_S_PID, fm_s_uuid,
                          0), ==, CXL_MBOX_RC_SUCCESS);
    check_pbr(&s, SW_PID2, FM_P_PID, fm_p_uuid, FM_S_PID, fm_s_uuid);
    check_not_gated(&s);

    switch_shutdown(&s);
}

/* Machine reset unregisters the primary FM, which then has to claim again */
static void test_pbr_gate_reset(void)
{
    SwitchState s;

    switch_boot(&s, QEMU_PBR_SWITCH);
    claim_primary(&s);
    check_not_gated(&s);

    cxl_mbox_uninit(&s.mb);
    qtest_system_reset(s.qs->qts);
    cxl_mbox_init(&s.mb, s.qs->pcibus, SWCCI_VENDOR_ID, SWCCI_DEVICE_ID,
                  SWCCI_BAR);

    check_unclaimed(&s);
    check_gated(&s);
    claim_primary(&s);
    check_not_gated(&s);

    switch_shutdown(&s);
}

/*
 * The FM preset to use the CCI is not the primary FM until it claims the
 * switch, even if it has the PID it then registers with.
 */
static void test_pbr_gate_ingress_fm_pid(void)
{
    SwitchState s;

    switch_boot(&s, QEMU_PBR_SWITCH_DEV " " QEMU_SWITCH(",pbr-switch=pbr0")
                " -global cxl-switch-mailbox-cci.x-ingress-fm-pid="
                stringify(FM_P_PID));
    check_gated(&s);
    claim_primary(&s);
    check_not_gated(&s);
    switch_shutdown(&s);
}

/* CXL r4.0 Table 8-250: Log Identifier UUIDs */
static const uint8_t vendor_debug_log_uuid[0x10] = {
    0x5e, 0x18, 0x19, 0xd9, 0x11, 0xa9, 0x40, 0x0c,
    0x81, 0x1f, 0xd6, 0x07, 0x19, 0x40, 0x3d, 0x86,
};

/* The Command Effect of @op in @cel, of @size bytes; -1 if not there */
static int cel_effect(const uint8_t *cel, uint32_t size, uint16_t op)
{
    uint32_t i;

    /* Table 8-254: an Opcode and its Command Effect, 4 bytes each */
    for (i = 0; i < size; i += 4) {
        if (lduw_le_p(cel + i) == op) {
            return lduw_le_p(cel + i + 2);
        }
    }

    return -1;
}

/*
 * Get Virtual CXL Switch Info (CXL r4.0 Section 7.6.7.2.1) is prohibited
 * on a Switch Host Mailbox (Table 8-397), of an HBR or a PBR switch
 */
static void test_hbr_no_vcs_info(const void *data)
{
    g_autofree uint8_t *cel = NULL;
    uint8_t in[4] = { 0, 1, 1, 0 };
    uint32_t size;
    SwitchState s;

    switch_boot_config(&s, data);

    g_assert_cmphex(cxl_mbox_cmd(&s.mb, CXL_OP_GET_VCS_INFO, in, sizeof(in),
                                 NULL, NULL), ==, CXL_MBOX_RC_UNSUPPORTED);
    cel = read_cel(&s, &size);
    g_assert_cmpint(cel_effect(cel, size, CXL_OP_GET_VCS_INFO), ==, -1);

    switch_shutdown(&s);
}

/*
 * CXL r4.0 Section 7.7.12.2: "A PBR device shall only advertise support
 * for the CEL and the CEL shall only advertise the commands in the above
 * list when the supported logs or CEL contents are queried by an FM that
 * is not registered as the primary FM." Their Command Effects are None
 * (Sections 8.2.10.1.1, 8.2.10.5.1, 8.2.10.5.2, 8.2.10.8.1, 8.2.10.8.2).
 *
 * The CEL is the only log of the switch: any other is Invalid Log, from
 * any FM.
 */
static void test_pbr_gate_logs(void)
{
    static const uint16_t allowed[] = {
        CXL_OP_IDENTIFY, CXL_OP_GET_SUPPORTED_LOGS, CXL_OP_GET_LOG,
        CXL_OP_IDENTIFY_PBR_COMPONENT, CXL_OP_CLAIM_OWNERSHIP,
    };
    g_autofree uint8_t *cel = NULL;
    g_autofree uint8_t *full = NULL;
    uint32_t size, full_size;
    uint8_t out[8];
    size_t outlen;
    SwitchState s;
    int i;

    switch_boot(&s, QEMU_PBR_SWITCH);

    cel = read_cel(&s, &size);
    g_assert_cmpuint(size, ==, 4 * ARRAY_SIZE(allowed));
    for (i = 0; i < ARRAY_SIZE(allowed); i++) {
        g_assert_cmpint(cel_effect(cel, size, allowed[i]), ==, 0);
    }

    /* Read in parts, aligned or not on CEL entries */
    check_cel_chunks(&s, cel, size, 1);
    check_cel_chunks(&s, cel, size, 4);
    check_cel_chunks(&s, cel, size, 6);

    /* Nothing beyond the size reported by Get Supported Logs */
    outlen = 4;
    g_assert_cmphex(get_log(&s, cel_uuid, size - 4, 4, out, &outlen),
                    ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmpuint(outlen, ==, 4);
    g_assert_cmpmem(out, 4, cel + size - 4, 4);
    g_assert_cmphex(get_log(&s, cel_uuid, size - 2, 4, out, &outlen),
                    ==, CXL_MBOX_RC_INVALID_INPUT);
    g_assert_cmphex(get_log(&s, cel_uuid, size, 4, out, &outlen),
                    ==, CXL_MBOX_RC_INVALID_INPUT);

    g_assert_cmphex(get_log(&s, vendor_debug_log_uuid, 0, 4, out, &outlen),
                    ==, CXL_MBOX_RC_INVALID_LOG);

    /* The primary FM gets every command, with the same effects */
    claim_primary(&s);

    full = read_cel(&s, &full_size);
    g_assert_cmpuint(full_size, >, size);
    for (i = 0; i < ARRAY_SIZE(allowed); i++) {
        g_assert_cmpint(cel_effect(full, full_size, allowed[i]), ==, 0);
    }
    g_assert_cmpint(cel_effect(full, full_size, CXL_OP_IDENTIFY_SWITCH_DEVICE),
                    >=, 0);
    g_assert_cmpint(cel_effect(full, full_size, CXL_OP_TUNNEL), >=, 0);
    g_assert_cmpint(cel_effect(full, full_size, CXL_OP_READ_CDAT), >=, 0);

    /* Read in parts, and bound by its own size */
    check_cel_chunks(&s, full, full_size, 4);
    check_cel_chunks(&s, full, full_size, 6);
    outlen = 4;
    g_assert_cmphex(get_log(&s, cel_uuid, full_size - 4, 4, out, &outlen),
                    ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmpuint(outlen, ==, 4);
    g_assert_cmpmem(out, 4, full + full_size - 4, 4);
    g_assert_cmphex(get_log(&s, cel_uuid, full_size, 4, out, &outlen),
                    ==, CXL_MBOX_RC_INVALID_INPUT);

    g_assert_cmphex(get_log(&s, vendor_debug_log_uuid, 0, 4, out, &outlen),
                    ==, CXL_MBOX_RC_INVALID_LOG);

    switch_shutdown(&s);
}

/*
 * Without x-mailbox-fmapi, the Switch Mailbox CCI of a PBR switch has no
 * PBR Switch Command Set, prohibited on a Switch Host Mailbox (CXL r4.0
 * Table 8-397), even to the primary FM.
 */
static void test_pbr_fmapi_off(void)
{
    g_autofree uint8_t *cel = NULL;
    uint32_t size;
    SwitchState s;
    int i;

    switch_boot(&s, QEMU_PBR_SWITCH);
    claim_primary(&s);

    cel = read_cel(&s, &size);
    for (i = 0; i < ARRAY_SIZE(pbr_switch_ops); i++) {
        g_assert_cmphex(cxl_mbox_cmd(&s.mb, pbr_switch_ops[i], NULL, 0,
                                     NULL, NULL),
                        ==, CXL_MBOX_RC_UNSUPPORTED);
        g_assert_cmpint(cel_effect(cel, size, pbr_switch_ops[i]), ==, -1);
    }
    for (i = 0; i < ARRAY_SIZE(pbr_switch_bind_ops); i++) {
        g_assert_cmphex(cxl_mbox_cmd(&s.mb, pbr_switch_bind_ops[i], NULL, 0,
                                     NULL, NULL),
                        ==, CXL_MBOX_RC_UNSUPPORTED);
        g_assert_cmpint(cel_effect(cel, size, pbr_switch_bind_ops[i]),
                        ==, -1);
    }

    switch_shutdown(&s);
}

/*
 * With x-mailbox-fmapi, the PBR Switch Command Set is accepted only from
 * the primary FM (CXL r4.0 Section 7.7.12.2), and only it sees it in the
 * CEL, each command with no Command Effect (Section 7.7.13), but for Get
 * PID Binding and Configure PID Binding, with the Background Operation
 * one (Sections 7.7.13.6 and 7.7.13.7).
 */
static void test_pbr_fmapi_gate(void)
{
    g_autofree uint8_t *cel = NULL;
    g_autofree uint8_t *full = NULL;
    uint32_t size, full_size;
    SwitchState s;
    int i;

    switch_boot(&s, QEMU_PBR_SWITCH_FMAPI(""));

    cel = read_cel(&s, &size);
    g_assert_cmpuint(size, ==, 4 * 5);
    for (i = 0; i < ARRAY_SIZE(pbr_switch_ops); i++) {
        g_assert_cmphex(cxl_mbox_cmd(&s.mb, pbr_switch_ops[i], NULL, 0,
                                     NULL, NULL),
                        ==, CXL_MBOX_RC_UNSUPPORTED);
        g_assert_cmpint(cel_effect(cel, size, pbr_switch_ops[i]), ==, -1);
    }
    for (i = 0; i < ARRAY_SIZE(pbr_switch_bind_ops); i++) {
        g_assert_cmphex(cxl_mbox_cmd(&s.mb, pbr_switch_bind_ops[i], NULL, 0,
                                     NULL, NULL),
                        ==, CXL_MBOX_RC_UNSUPPORTED);
        g_assert_cmpint(cel_effect(cel, size, pbr_switch_bind_ops[i]),
                        ==, -1);
    }

    claim_primary(&s);

    full = read_cel(&s, &full_size);
    for (i = 0; i < ARRAY_SIZE(pbr_switch_ops); i++) {
        g_assert_cmpint(cel_effect(full, full_size, pbr_switch_ops[i]),
                        ==, 0);
    }
    for (i = 0; i < ARRAY_SIZE(pbr_switch_bind_ops); i++) {
        g_assert_cmpint(cel_effect(full, full_size, pbr_switch_bind_ops[i]),
                        ==, CEL_EFFECT_BACKGROUND_OPERATION);
    }

    switch_shutdown(&s);
}

/*
 * A switch with no RGT has no RGT command, even for the primary FM: Get
 * RGT and Set RGT are optional (CXL r4.0 Table 8-397).
 */
static void test_pbr_fmapi_no_rgt(void)
{
    g_autofree uint8_t *cel = NULL;
    uint32_t size;
    SwitchState s;
    int i;

    switch_boot(&s, QEMU_PBR_SWITCH_FMAPI(""));
    claim_primary(&s);

    cel = read_cel(&s, &size);
    for (i = 0; i < ARRAY_SIZE(pbr_switch_rgt_ops); i++) {
        g_assert_cmphex(cxl_mbox_cmd(&s.mb, pbr_switch_rgt_ops[i], NULL, 0,
                                     NULL, NULL),
                        ==, CXL_MBOX_RC_UNSUPPORTED);
        g_assert_cmpint(cel_effect(cel, size, pbr_switch_rgt_ops[i]),
                        ==, -1);
    }

    switch_shutdown(&s);
}

/*
 * A switch with RGTs has the RGT commands, accepted from the primary FM
 * only and listed in the CEL to it only, with no Command Effect (CXL r4.0
 * Sections 7.7.13.11 and 7.7.13.12). Without x-mailbox-fmapi, it has
 * them on no CCI.
 */
static void test_pbr_fmapi_rgt_gate(void)
{
    g_autofree uint8_t *cel = NULL;
    g_autofree uint8_t *full = NULL;
    g_autofree uint8_t *off = NULL;
    uint32_t size, full_size, off_size;
    SwitchState s;
    int i;

    switch_boot(&s, QEMU_PBR_SWITCH_FMAPI(",num-rgts=1"));

    cel = read_cel(&s, &size);
    g_assert_cmpuint(size, ==, 4 * 5);
    for (i = 0; i < ARRAY_SIZE(pbr_switch_rgt_ops); i++) {
        g_assert_cmphex(cxl_mbox_cmd(&s.mb, pbr_switch_rgt_ops[i], NULL, 0,
                                     NULL, NULL),
                        ==, CXL_MBOX_RC_UNSUPPORTED);
        g_assert_cmpint(cel_effect(cel, size, pbr_switch_rgt_ops[i]),
                        ==, -1);
    }

    claim_primary(&s);

    full = read_cel(&s, &full_size);
    for (i = 0; i < ARRAY_SIZE(pbr_switch_rgt_ops); i++) {
        g_assert_cmpint(cel_effect(full, full_size, pbr_switch_rgt_ops[i]),
                        ==, 0);
    }

    switch_shutdown(&s);

    switch_boot(&s, QEMU_PBR_SWITCH_DEV ",num-rgts=1 "
                QEMU_SWITCH(",pbr-switch=pbr0"));
    claim_primary(&s);
    off = read_cel(&s, &off_size);
    for (i = 0; i < ARRAY_SIZE(pbr_switch_rgt_ops); i++) {
        g_assert_cmphex(cxl_mbox_cmd(&s.mb, pbr_switch_rgt_ops[i], NULL, 0,
                                     NULL, NULL),
                        ==, CXL_MBOX_RC_UNSUPPORTED);
        g_assert_cmpint(cel_effect(off, off_size, pbr_switch_rgt_ops[i]),
                        ==, -1);
    }
    switch_shutdown(&s);
}

/*
 * CXL r4.0 Section 7.7.13.1: Identify PBR Switch (Opcode 5700h), Table
 * 7-114. Checks the response against the switch's properties: the
 * number of DRTs and RGTs, and the Random dynamic routing mode supported
 * if it has RGTs.
 */
static void check_identify_pbr_switch(SwitchState *s, uint8_t num_drts,
                                      uint8_t num_rgts)
{
    uint8_t out[0x0c];
    size_t outlen = sizeof(out);

    g_assert_cmphex(switch_cmd(s, CXL_OP_IDENTIFY_PBR_SWITCH, NULL, 0,
                               out, &outlen), ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmpuint(outlen, ==, 0x0c);
    /* GAE Support Map: no GAE in the USP of VCS 0 */
    g_assert_cmphex(ldq_le_p(out + 0x0), ==, 0);
    g_assert_cmpuint(out[0x8], ==, num_drts);
    g_assert_cmpuint(out[0x9], ==, num_rgts);
    g_assert_cmphex(out[0xa], ==, 0);
    g_assert_cmphex(out[0xb], ==, num_rgts ? 0x1 : 0x0);
}

static void test_pbr_identify_switch(void)
{
    uint8_t in[1] = { 0 };
    SwitchState s;

    switch_boot(&s, QEMU_PBR_SWITCH_FMAPI(""));
    claim_primary(&s);

    check_identify_pbr_switch(&s, 1, 0);
    /* No input payload */
    g_assert_cmphex(cxl_mbox_cmd(&s.mb, CXL_OP_IDENTIFY_PBR_SWITCH,
                                 in, sizeof(in), NULL, NULL),
                    ==, CXL_MBOX_RC_INVALID_PAYLOAD_LEN);

    switch_shutdown(&s);
}

static void test_pbr_identify_switch_tables(void)
{
    SwitchState s;

    switch_boot(&s, QEMU_PBR_SWITCH_FMAPI(",num-drts=2,num-rgts=1,"
                                          "rgt-size=16"));
    claim_primary(&s);
    check_identify_pbr_switch(&s, 2, 1);
    switch_shutdown(&s);

    switch_boot(&s, QEMU_PBR_SWITCH_FMAPI(",num-drts=16,num-rgts=16"));
    claim_primary(&s);
    check_identify_pbr_switch(&s, 16, 16);
    switch_shutdown(&s);
}

/* CXL r4.0 Section 7.7.13.4, Table 7-122 */
#define PID_TARGET_FABRIC_PORT          0x0
#define PID_TARGET_HOST_EDGE_PORT       0x1
#define PID_TARGET_DS_EDGE_PORT         0x2

typedef struct PIDTarget {
    uint16_t id;
    uint8_t type;
    uint8_t instance;
    uint8_t vcs;
    uint8_t port;
    uint16_t pid;
} PIDTarget;

/*
 * CXL r4.0 Section 7.7.13.4: Get PID Target List (Opcode 5703h), Tables
 * 7-120 to 7-122. Returns the return code; on success, the targets from
 * @start, at most @num of them, in @t, their number in *@n, and the Total
 * Number of Targets in *@total.
 */
static uint16_t get_pid_targets(SwitchState *s, uint16_t start, uint16_t num,
                                uint16_t *total, PIDTarget *t, uint16_t *n)
{
    uint8_t in[4];
    size_t outlen = s->mb.payload_max;
    g_autofree uint8_t *out = g_malloc0(outlen);
    uint16_t rc;
    int i;

    stw_le_p(in + 0x0, start);
    stw_le_p(in + 0x2, num);
    rc = switch_cmd(s, CXL_OP_GET_PID_TARGET_LIST, in, sizeof(in),
                    out, &outlen);
    if (rc != CXL_MBOX_RC_SUCCESS) {
        return rc;
    }

    g_assert_cmpuint(outlen, >=, 4);
    *total = lduw_le_p(out + 0x0);
    *n = lduw_le_p(out + 0x2);
    g_assert_cmpuint(*n, <=, num);
    g_assert_cmpuint(outlen, ==, 4 + 8 * *n);
    for (i = 0; i < *n; i++) {
        const uint8_t *e = out + 4 + 8 * i;

        t[i].id = lduw_le_p(e + 0x0);
        /* Bits[7:3] of Target Type and [15:12] of PID are reserved */
        g_assert_cmphex(e[0x2] & ~0x7, ==, 0);
        t[i].type = e[0x2];
        t[i].instance = e[0x3];
        t[i].vcs = e[0x4];
        t[i].port = e[0x5];
        g_assert_cmphex(lduw_le_p(e + 0x6) & ~0xfff, ==, 0);
        t[i].pid = lduw_le_p(e + 0x6);
    }

    return rc;
}

static void check_pid_target(const PIDTarget *t, uint16_t id, uint8_t type,
                             uint8_t instance, uint8_t port, uint16_t pid)
{
    g_assert_cmpuint(t->id, ==, id);
    g_assert_cmpuint(t->type, ==, type);
    g_assert_cmpuint(t->instance, ==, instance);
    /* VCS ID is valid for a Host Edge Port only, of VCS 0 here */
    if (type == PID_TARGET_HOST_EDGE_PORT) {
        g_assert_cmpuint(t->vcs, ==, 0);
    }
    g_assert_cmpuint(t->port, ==, port);
    g_assert_cmphex(t->pid, ==, pid);
}

/*
 * The targets of the switch, in ascending physical port order: the
 * Downstream Edge Ports, DSP ports 0 and 1, and the Host Edge Port, USP
 * port 2, of VCS 0, with no PID assigned. The PID of the switch itself is
 * not a target.
 */
static void test_pbr_pid_targets(void)
{
    PIDTarget t[8];
    uint16_t total, n;
    uint8_t in[5] = { 0 };
    SwitchState s;

    switch_boot(&s, QEMU_PBR_SWITCH_FMAPI(""));
    claim_primary(&s);

    g_assert_cmphex(get_pid_targets(&s, 0, ARRAY_SIZE(t), &total, t, &n),
                    ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmpuint(total, ==, 3);
    g_assert_cmpuint(n, ==, 3);
    check_pid_target(&t[0], 0, PID_TARGET_DS_EDGE_PORT, 0, 0,
                     CXL_PBR_PID_NONE);
    check_pid_target(&t[1], 1, PID_TARGET_DS_EDGE_PORT, 0, 1,
                     CXL_PBR_PID_NONE);
    check_pid_target(&t[2], 2, PID_TARGET_HOST_EDGE_PORT, 0, 2,
                     CXL_PBR_PID_NONE);

    /* From Start Index, at most Number of Targets */
    g_assert_cmphex(get_pid_targets(&s, 1, 1, &total, t, &n),
                    ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmpuint(total, ==, 3);
    g_assert_cmpuint(n, ==, 1);
    check_pid_target(&t[0], 1, PID_TARGET_DS_EDGE_PORT, 0, 1,
                     CXL_PBR_PID_NONE);
    g_assert_cmphex(get_pid_targets(&s, 2, 0xffff, &total, t, &n),
                    ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmpuint(n, ==, 1);
    check_pid_target(&t[0], 2, PID_TARGET_HOST_EDGE_PORT, 0, 2,
                     CXL_PBR_PID_NONE);
    g_assert_cmphex(get_pid_targets(&s, 0, 0, &total, t, &n),
                    ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmpuint(total, ==, 3);
    g_assert_cmpuint(n, ==, 0);

    /* No target from Start Index on */
    g_assert_cmphex(get_pid_targets(&s, 3, 1, &total, t, &n),
                    ==, CXL_MBOX_RC_INVALID_INPUT);
    g_assert_cmphex(get_pid_targets(&s, 0xffff, 1, &total, t, &n),
                    ==, CXL_MBOX_RC_INVALID_INPUT);

    g_assert_cmphex(cxl_mbox_cmd(&s.mb, CXL_OP_GET_PID_TARGET_LIST,
                                 in, sizeof(in), NULL, NULL),
                    ==, CXL_MBOX_RC_INVALID_PAYLOAD_LEN);

    switch_shutdown(&s);
}

/*
 * A Host Edge Port that may be assigned several PIDs is one target with
 * one Instance ID per PID: it is listed once per instance, with the same
 * Target ID. The spec does not say how such a target is listed (PBR
 * design, section 17, S8).
 */
static void test_pbr_pid_targets_host_pids(void)
{
    PIDTarget t[8];
    uint16_t total, n;
    SwitchState s;

    switch_boot(&s, QEMU_PBR_SWITCH_FMAPI(",host-pids=2"));
    claim_primary(&s);

    g_assert_cmphex(get_pid_targets(&s, 0, ARRAY_SIZE(t), &total, t, &n),
                    ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmpuint(total, ==, 4);
    g_assert_cmpuint(n, ==, 4);
    check_pid_target(&t[0], 0, PID_TARGET_DS_EDGE_PORT, 0, 0,
                     CXL_PBR_PID_NONE);
    check_pid_target(&t[1], 1, PID_TARGET_DS_EDGE_PORT, 0, 1,
                     CXL_PBR_PID_NONE);
    check_pid_target(&t[2], 2, PID_TARGET_HOST_EDGE_PORT, 0, 2,
                     CXL_PBR_PID_NONE);
    check_pid_target(&t[3], 2, PID_TARGET_HOST_EDGE_PORT, 1, 2,
                     CXL_PBR_PID_NONE);

    /* Start Index counts instances */
    g_assert_cmphex(get_pid_targets(&s, 3, ARRAY_SIZE(t), &total, t, &n),
                    ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmpuint(n, ==, 1);
    check_pid_target(&t[0], 2, PID_TARGET_HOST_EDGE_PORT, 1, 2,
                     CXL_PBR_PID_NONE);
    g_assert_cmphex(get_pid_targets(&s, 4, 1, &total, t, &n),
                    ==, CXL_MBOX_RC_INVALID_INPUT);

    switch_shutdown(&s);
}

/* CXL r4.0 Section 7.7.13.5, Table 7-123: Operation */
#define PID_ASSIGN                      0x0
#define PID_CLEAR                       0x1

/* The targets of the PBR switch, by Target ID */
#define TARGET_DSP0                     0
#define TARGET_DSP1                     1
#define TARGET_USP                      2

/* CXL r4.0 Section 7.7.13.5, Table 7-124 */
typedef struct PIDAssignment {
    uint16_t pid;
    uint16_t id;
    uint8_t instance;
} PIDAssignment;

/*
 * CXL r4.0 Section 7.7.13.5: Configure PID Assignment (Opcode 5704h),
 * Table 7-123, with the @n assignments @a. Returns the return code.
 */
static uint16_t configure_pids(SwitchState *s, uint8_t op,
                               const PIDAssignment *a, uint16_t n)
{
    size_t inlen = 4 + 5 * n;
    g_autofree uint8_t *in = g_malloc0(inlen);
    size_t outlen = 0;
    uint16_t rc;
    int i;

    in[0x0] = op;
    stw_le_p(in + 0x2, n);
    for (i = 0; i < n; i++) {
        uint8_t *e = in + 4 + 5 * i;

        stw_le_p(e + 0x0, a[i].pid);
        stw_le_p(e + 0x2, a[i].id);
        e[0x4] = a[i].instance;
    }

    rc = switch_cmd(s, CXL_OP_CONFIGURE_PID_ASSIGNMENT, in, inlen,
                    NULL, &outlen);
    if (rc == CXL_MBOX_RC_SUCCESS) {
        /* No output payload */
        g_assert_cmpuint(outlen, ==, 0);
    }

    return rc;
}

/*
 * Check, with Get PID Target List, the PIDs of the DSP 0, DSP 1 and USP
 * targets, and if @host_pids is 2, of the second instance of the USP.
 */
static void check_target_pids(SwitchState *s, int host_pids, uint16_t dsp0,
                              uint16_t dsp1, uint16_t usp, uint16_t usp1)
{
    PIDTarget t[8];
    uint16_t total, n;

    g_assert_cmphex(get_pid_targets(s, 0, ARRAY_SIZE(t), &total, t, &n),
                    ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmpuint(n, ==, 2 + host_pids);
    g_assert_cmphex(t[0].pid, ==, dsp0);
    g_assert_cmphex(t[1].pid, ==, dsp1);
    g_assert_cmphex(t[2].pid, ==, usp);
    if (host_pids == 2) {
        g_assert_cmphex(t[3].pid, ==, usp1);
    }
}

#define PID_A                           0x020
#define PID_B                           0x021
#define PID_C                           0x022

/*
 * Assign and clear PIDs, several at once. The DRT is not touched (CXL
 * r4.0 Section 7.7.13.5), and is not modeled yet anyway.
 */
static void test_pbr_configure_pids(void)
{
    const PIDAssignment all[] = {
        { PID_A, TARGET_DSP0, 0 },
        { PID_B, TARGET_DSP1, 0 },
        { PID_C, TARGET_USP, 0 },
    };
    const PIDAssignment dsp1[] = { { 0, TARGET_DSP1, 0 } };
    const PIDAssignment reserved[] = {
        { 0xf000 | PID_B, TARGET_DSP1, 0 },
    };
    SwitchState s;

    switch_boot(&s, QEMU_PBR_SWITCH_FMAPI(""));
    claim_primary(&s);

    g_assert_cmphex(configure_pids(&s, PID_ASSIGN, all, ARRAY_SIZE(all)),
                    ==, CXL_MBOX_RC_SUCCESS);
    check_target_pids(&s, 1, PID_A, PID_B, PID_C, 0);
    /* Assigning a target the PID it has changes nothing */
    g_assert_cmphex(configure_pids(&s, PID_ASSIGN, all, 1),
                    ==, CXL_MBOX_RC_SUCCESS);
    check_target_pids(&s, 1, PID_A, PID_B, PID_C, 0);

    /* Clear ignores the PID given */
    g_assert_cmphex(configure_pids(&s, PID_CLEAR, dsp1, ARRAY_SIZE(dsp1)),
                    ==, CXL_MBOX_RC_SUCCESS);
    check_target_pids(&s, 1, PID_A, CXL_PBR_PID_NONE, PID_C, 0);
    g_assert_cmphex(configure_pids(&s, PID_CLEAR, dsp1, ARRAY_SIZE(dsp1)),
                    ==, CXL_MBOX_RC_SUCCESS);
    check_target_pids(&s, 1, PID_A, CXL_PBR_PID_NONE, PID_C, 0);

    /* Bits[15:12] of PID and Bits[7:3] of Operation are reserved */
    g_assert_cmphex(configure_pids(&s, 0xf8 | PID_ASSIGN, reserved,
                                   ARRAY_SIZE(reserved)),
                    ==, CXL_MBOX_RC_SUCCESS);
    check_target_pids(&s, 1, PID_A, PID_B, PID_C, 0);

    /* An empty list */
    g_assert_cmphex(configure_pids(&s, PID_CLEAR, NULL, 0),
                    ==, CXL_MBOX_RC_SUCCESS);
    check_target_pids(&s, 1, PID_A, PID_B, PID_C, 0);

    g_assert_cmphex(configure_pids(&s, PID_CLEAR, all, ARRAY_SIZE(all)),
                    ==, CXL_MBOX_RC_SUCCESS);
    check_target_pids(&s, 1, CXL_PBR_PID_NONE, CXL_PBR_PID_NONE,
                      CXL_PBR_PID_NONE, 0);

    switch_shutdown(&s);
}

/*
 * Configure PID Assignment "shall return Invalid Input" if the "specified
 * target is invalid" or the "PID has already been assigned to another
 * target within the switch" (CXL r4.0 Section 7.7.13.5), and then
 * changes no PID, even of the targets before the one that fails.
 */
static void test_pbr_configure_pids_invalid(void)
{
    const PIDAssignment dsp0[] = { { PID_A, TARGET_DSP0, 0 } };
    static const struct {
        uint8_t op;
        uint16_t n;
        PIDAssignment a[2];
    } bad[] = {
        /* Another target's PID, alone or after a valid assignment */
        { PID_ASSIGN, 1, { { PID_A, TARGET_DSP1, 0 } } },
        { PID_ASSIGN, 2, { { PID_B, TARGET_USP, 0 },
                           { PID_A, TARGET_DSP1, 0 } } },
        /* One PID twice in the same list */
        { PID_ASSIGN, 2, { { PID_B, TARGET_DSP1, 0 },
                           { PID_B, TARGET_USP, 0 } } },
        /* The switch's own PID (PBR design, section 17, S5) */
        { PID_ASSIGN, 2, { { PID_B, TARGET_USP, 0 },
                           { SW_PID, TARGET_DSP1, 0 } } },
        /* FFFh is reserved (Section 7.7.6.5) */
        { PID_ASSIGN, 2, { { PID_B, TARGET_USP, 0 },
                           { CXL_PBR_PID_NONE, TARGET_DSP1, 0 } } },
        { PID_ASSIGN, 1, { { 0xffff, TARGET_DSP1, 0 } } },
        /* No such target, or instance */
        { PID_ASSIGN, 2, { { PID_B, TARGET_USP, 0 }, { PID_C, 3, 0 } } },
        { PID_ASSIGN, 1, { { PID_B, 0xffff, 0 } } },
        { PID_ASSIGN, 1, { { PID_B, TARGET_DSP1, 1 } } },
        { PID_ASSIGN, 1, { { PID_B, TARGET_USP, 1 } } },
        { PID_CLEAR, 2, { { 0, TARGET_DSP1, 0 }, { 0, TARGET_DSP0, 1 } } },
        { PID_CLEAR, 2, { { 0, TARGET_DSP0, 0 }, { 0, 3, 0 } } },
        /* Reserved operations */
        { 0x2, 1, { { PID_B, TARGET_DSP1, 0 } } },
        { 0x7, 1, { { PID_B, TARGET_DSP1, 0 } } },
    };
    uint8_t in[4 + 5 + 1] = { 0 };
    SwitchState s;
    int i;

    switch_boot(&s, QEMU_PBR_SWITCH_FMAPI(""));
    claim_primary(&s);

    g_assert_cmphex(configure_pids(&s, PID_ASSIGN, dsp0, ARRAY_SIZE(dsp0)),
                    ==, CXL_MBOX_RC_SUCCESS);

    for (i = 0; i < ARRAY_SIZE(bad); i++) {
        g_assert_cmphex(configure_pids(&s, bad[i].op, bad[i].a, bad[i].n),
                        ==, CXL_MBOX_RC_INVALID_INPUT);
        check_target_pids(&s, 1, PID_A, CXL_PBR_PID_NONE, CXL_PBR_PID_NONE,
                          0);
    }

    /* The input payload is as long as Number of Targets says */
    stw_le_p(in + 0x2, 1);
    g_assert_cmphex(cxl_mbox_cmd(&s.mb, CXL_OP_CONFIGURE_PID_ASSIGNMENT,
                                 in, 4 + 5 + 1, NULL, NULL),
                    ==, CXL_MBOX_RC_INVALID_PAYLOAD_LEN);
    g_assert_cmphex(cxl_mbox_cmd(&s.mb, CXL_OP_CONFIGURE_PID_ASSIGNMENT,
                                 in, 4 + 5 - 1, NULL, NULL),
                    ==, CXL_MBOX_RC_INVALID_PAYLOAD_LEN);
    g_assert_cmphex(cxl_mbox_cmd(&s.mb, CXL_OP_CONFIGURE_PID_ASSIGNMENT,
                                 in, 4, NULL, NULL),
                    ==, CXL_MBOX_RC_INVALID_PAYLOAD_LEN);
    g_assert_cmphex(cxl_mbox_cmd(&s.mb, CXL_OP_CONFIGURE_PID_ASSIGNMENT,
                                 in, 3, NULL, NULL),
                    ==, CXL_MBOX_RC_INVALID_PAYLOAD_LEN);
    check_target_pids(&s, 1, PID_A, CXL_PBR_PID_NONE, CXL_PBR_PID_NONE, 0);

    /* Once cleared, the PID may be assigned to another target */
    g_assert_cmphex(configure_pids(&s, PID_CLEAR, dsp0, ARRAY_SIZE(dsp0)),
                    ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmphex(configure_pids(&s, PID_ASSIGN, bad[0].a, 1),
                    ==, CXL_MBOX_RC_SUCCESS);
    check_target_pids(&s, 1, CXL_PBR_PID_NONE, PID_A, CXL_PBR_PID_NONE, 0);

    switch_shutdown(&s);
}

/*
 * "A Host Edge Port may be assigned more than one PID, each of which must
 * be unique" (CXL r4.0 Section 7.7.13.4): one per instance.
 */
static void test_pbr_configure_pids_host_pids(void)
{
    const PIDAssignment same[] = {
        { PID_A, TARGET_USP, 0 },
        { PID_A, TARGET_USP, 1 },
    };
    const PIDAssignment two[] = {
        { PID_A, TARGET_USP, 0 },
        { PID_B, TARGET_USP, 1 },
    };
    const PIDAssignment usp1[] = { { 0, TARGET_USP, 1 } };
    SwitchState s;

    switch_boot(&s, QEMU_PBR_SWITCH_FMAPI(",host-pids=2"));
    claim_primary(&s);

    g_assert_cmphex(configure_pids(&s, PID_ASSIGN, same, ARRAY_SIZE(same)),
                    ==, CXL_MBOX_RC_INVALID_INPUT);
    check_target_pids(&s, 2, CXL_PBR_PID_NONE, CXL_PBR_PID_NONE,
                      CXL_PBR_PID_NONE, CXL_PBR_PID_NONE);

    g_assert_cmphex(configure_pids(&s, PID_ASSIGN, two, ARRAY_SIZE(two)),
                    ==, CXL_MBOX_RC_SUCCESS);
    check_target_pids(&s, 2, CXL_PBR_PID_NONE, CXL_PBR_PID_NONE,
                      PID_A, PID_B);

    g_assert_cmphex(configure_pids(&s, PID_CLEAR, usp1, ARRAY_SIZE(usp1)),
                    ==, CXL_MBOX_RC_SUCCESS);
    check_target_pids(&s, 2, CXL_PBR_PID_NONE, CXL_PBR_PID_NONE,
                      PID_A, CXL_PBR_PID_NONE);

    switch_shutdown(&s);
}

/*
 * Claim Ownership does not assign the switch a PID that a target has
 * (PBR design, section 17, S5), and leaves its PID unchanged.
 */
static void test_pbr_configure_pids_claim(void)
{
    const PIDAssignment dsp0[] = { { PID_A, TARGET_DSP0, 0 } };
    const PIDAssignment dsp1_b[] = { { PID_B, TARGET_DSP1, 0 } };
    SwitchState s;

    switch_boot(&s, QEMU_PBR_SWITCH_FMAPI(""));
    claim_primary(&s);

    g_assert_cmphex(configure_pids(&s, PID_ASSIGN, dsp0, ARRAY_SIZE(dsp0)),
                    ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmphex(claim(&s, CLAIM_UPDATE_PID, 0, NULL, PID_A),
                    ==, CXL_MBOX_RC_INVALID_INPUT);
    check_pbr(&s, SW_PID, FM_P_PID, fm_p_uuid, CXL_PBR_PID_NONE, zero_uuid);

    g_assert_cmphex(claim(&s, CLAIM_UPDATE_PID, 0, NULL, PID_B),
                    ==, CXL_MBOX_RC_SUCCESS);
    check_pbr(&s, PID_B, FM_P_PID, fm_p_uuid, CXL_PBR_PID_NONE, zero_uuid);

    /* Nor is a target assigned the switch's new PID */
    g_assert_cmphex(configure_pids(&s, PID_ASSIGN, dsp1_b,
                                   ARRAY_SIZE(dsp1_b)),
                    ==, CXL_MBOX_RC_INVALID_INPUT);
    check_target_pids(&s, 1, PID_A, CXL_PBR_PID_NONE, CXL_PBR_PID_NONE, 0);

    switch_shutdown(&s);
}

/* Machine reset leaves every target with no PID, as it does the switch */
static void test_pbr_configure_pids_reset(void)
{
    const PIDAssignment all[] = {
        { PID_A, TARGET_DSP0, 0 },
        { PID_B, TARGET_DSP1, 0 },
        { PID_C, TARGET_USP, 0 },
    };
    SwitchState s;

    switch_boot(&s, QEMU_PBR_SWITCH_FMAPI(""));
    claim_primary(&s);
    g_assert_cmphex(configure_pids(&s, PID_ASSIGN, all, ARRAY_SIZE(all)),
                    ==, CXL_MBOX_RC_SUCCESS);

    cxl_mbox_uninit(&s.mb);
    qtest_system_reset(s.qs->qts);
    cxl_mbox_init(&s.mb, s.qs->pcibus, SWCCI_VENDOR_ID, SWCCI_DEVICE_ID,
                  SWCCI_BAR);

    check_unclaimed(&s);
    claim_primary(&s);
    check_target_pids(&s, 1, CXL_PBR_PID_NONE, CXL_PBR_PID_NONE,
                      CXL_PBR_PID_NONE, 0);

    switch_shutdown(&s);
}

static void wait_migration(QTestState *qts, const char *status);

/*
 * The PIDs of the targets, like the registrations, are migrated: the
 * destination's primary FM finds them as it left them.
 */
static void test_pbr_configure_pids_migrate(void)
{
    const PIDAssignment some[] = {
        { PID_A, TARGET_DSP1, 0 },
        { PID_C, TARGET_USP, 1 },
    };
    g_autofree char *path = NULL;
    g_autofree char *uri = NULL;
    SwitchState src = {}, dst = {};
    int fd;

    fd = g_file_open_tmp("cxl-pbr-test-XXXXXX", &path, NULL);
    g_assert(fd >= 0);
    close(fd);
    uri = g_strdup_printf("file:%s", path);

    switch_boot(&src, QEMU_PBR_SWITCH_FMAPI(",host-pids=2"));
    claim_primary(&src);
    g_assert_cmphex(configure_pids(&src, PID_ASSIGN, some, ARRAY_SIZE(some)),
                    ==, CXL_MBOX_RC_SUCCESS);
    qtest_qmp_assert_success(src.qs->qts, "{ 'execute': 'migrate', "
                             "'arguments': { 'uri': %s } }", uri);
    wait_migration(src.qs->qts, "completed");
    switch_shutdown(&src);

    dst.qs = qtest_pc_boot(QEMU_PBR_SWITCH_FMAPI(",host-pids=2")
                           " -incoming defer");
    qtest_qmp_assert_success(dst.qs->qts, "{ 'execute': 'migrate-incoming', "
                             "'arguments': { 'uri': %s, "
                             "'exit-on-error': false } }", uri);
    wait_migration(dst.qs->qts, "completed");
    cxl_mbox_init(&dst.mb, dst.qs->pcibus, SWCCI_VENDOR_ID, SWCCI_DEVICE_ID,
                  SWCCI_BAR);

    check_pbr(&dst, SW_PID, FM_P_PID, fm_p_uuid, CXL_PBR_PID_NONE,
              zero_uuid);
    check_target_pids(&dst, 2, CXL_PBR_PID_NONE, PID_A, CXL_PBR_PID_NONE,
                      PID_C);
    switch_shutdown(&dst);

    unlink(path);
}

/* CXL r4.0 Section 7.7.13.8, Table 7-130: Table Type */
#define TABLE_DRT                       0x0
#define TABLE_RGT                       0x1

/* CXL r4.0 Section 7.7.13.8, Table 7-130 */
#define TABLE_DESC_LEN                  0x27

typedef struct TableDesc {
    uint8_t type;
    uint16_t index;
    uint8_t mask[0x20];
} TableDesc;

/*
 * CXL r4.0 Section 7.7.13.8: Get Table Descriptors (Opcode 5707h), Tables
 * 7-128 to 7-130. Returns the return code; on success, the descriptors
 * from @start, at most @num of them, in @d, and their number in *@n.
 */
static uint16_t get_table_descs(SwitchState *s, uint16_t start, uint16_t num,
                                TableDesc *d, uint16_t *n)
{
    uint8_t in[4];
    size_t outlen = s->mb.payload_max;
    g_autofree uint8_t *out = g_malloc0(outlen);
    uint16_t rc;
    int i;

    stw_le_p(in + 0x0, start);
    stw_le_p(in + 0x2, num);
    rc = switch_cmd(s, CXL_OP_GET_TABLE_DESCRIPTORS, in, sizeof(in),
                    out, &outlen);
    if (rc != CXL_MBOX_RC_SUCCESS) {
        return rc;
    }

    g_assert_cmpuint(outlen, >=, 4);
    g_assert_cmpuint(lduw_le_p(out + 0x0), ==, start);
    *n = lduw_le_p(out + 0x2);
    g_assert_cmpuint(*n, <=, num);
    g_assert_cmpuint(outlen, ==, 4 + TABLE_DESC_LEN * *n);
    for (i = 0; i < *n; i++) {
        const uint8_t *e = out + 4 + TABLE_DESC_LEN * i;

        /* Bits[7:2] of Table Type and bytes 23h to 26h are reserved */
        g_assert_cmphex(e[0x0] & ~0x3, ==, 0);
        d[i].type = e[0x0];
        d[i].index = lduw_le_p(e + 0x1);
        memcpy(d[i].mask, e + 0x3, sizeof(d[i].mask));
        g_assert_cmphex(ldl_le_p(e + 0x23), ==, 0);
    }

    return rc;
}

/*
 * Check descriptor @d: of table @index of @type, and actively used by the
 * physical ports of the @nports in @ports only.
 */
static void check_table_desc(const TableDesc *d, uint8_t type,
                             uint16_t index, const uint8_t *ports, int nports)
{
    uint8_t mask[0x20] = { 0 };
    int i;

    g_assert_cmpuint(d->type, ==, type);
    g_assert_cmpuint(d->index, ==, index);
    for (i = 0; i < nports; i++) {
        mask[ports[i] / 8] |= 1 << (ports[i] % 8);
    }
    g_assert_cmpmem(d->mask, sizeof(d->mask), mask, sizeof(mask));
}

/*
 * The switch has its ports, DSP 0 and 1 and USP 2, use its one DRT, and
 * no RGT.
 */
static void test_pbr_table_descs(void)
{
    const uint8_t all[] = { 0, 1, 2 };
    uint8_t in[5] = { 0 };
    TableDesc d[4];
    uint16_t n;
    SwitchState s;

    switch_boot(&s, QEMU_PBR_SWITCH_FMAPI(""));
    claim_primary(&s);

    g_assert_cmphex(get_table_descs(&s, 0, ARRAY_SIZE(d), d, &n),
                    ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmpuint(n, ==, 1);
    check_table_desc(&d[0], TABLE_DRT, 0, all, ARRAY_SIZE(all));

    g_assert_cmphex(get_table_descs(&s, 0, 0, d, &n),
                    ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmpuint(n, ==, 0);

    /* No descriptor from Start Index on */
    g_assert_cmphex(get_table_descs(&s, 1, 1, d, &n),
                    ==, CXL_MBOX_RC_INVALID_INPUT);
    g_assert_cmphex(get_table_descs(&s, 0xffff, 1, d, &n),
                    ==, CXL_MBOX_RC_INVALID_INPUT);

    g_assert_cmphex(cxl_mbox_cmd(&s.mb, CXL_OP_GET_TABLE_DESCRIPTORS,
                                 in, sizeof(in), NULL, NULL),
                    ==, CXL_MBOX_RC_INVALID_PAYLOAD_LEN);

    switch_shutdown(&s);
}

/*
 * With x-port-drt, DSP 0 uses DRT 2, DSP 1 DRT 0 and USP 2 DRT 1. An RGT
 * is used by the ports that use the DRT of its index, which DRT 2 does
 * not have. Port 5, which the switch does not have, uses no table.
 */
static void test_pbr_table_descs_port_drt(void)
{
    const uint8_t dsp0[] = { 0 }, dsp1[] = { 1 }, usp[] = { 2 };
    TableDesc d[8];
    uint16_t n;
    SwitchState s;

    switch_boot(&s, QEMU_PBR_SWITCH_FMAPI(",num-drts=3,num-rgts=2,"
                                          "rgt-size=16,"
                                          "x-port-drt=2:0:1:0:0:1"));
    claim_primary(&s);

    /* The DRTs, then the RGTs */
    g_assert_cmphex(get_table_descs(&s, 0, ARRAY_SIZE(d), d, &n),
                    ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmpuint(n, ==, 5);
    check_table_desc(&d[0], TABLE_DRT, 0, dsp1, ARRAY_SIZE(dsp1));
    check_table_desc(&d[1], TABLE_DRT, 1, usp, ARRAY_SIZE(usp));
    check_table_desc(&d[2], TABLE_DRT, 2, dsp0, ARRAY_SIZE(dsp0));
    check_table_desc(&d[3], TABLE_RGT, 0, dsp1, ARRAY_SIZE(dsp1));
    check_table_desc(&d[4], TABLE_RGT, 1, usp, ARRAY_SIZE(usp));

    /* From Start Index, at most Number of Descriptors */
    g_assert_cmphex(get_table_descs(&s, 2, 2, d, &n),
                    ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmpuint(n, ==, 2);
    check_table_desc(&d[0], TABLE_DRT, 2, dsp0, ARRAY_SIZE(dsp0));
    check_table_desc(&d[1], TABLE_RGT, 0, dsp1, ARRAY_SIZE(dsp1));
    g_assert_cmphex(get_table_descs(&s, 4, 0xffff, d, &n),
                    ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmpuint(n, ==, 1);
    check_table_desc(&d[0], TABLE_RGT, 1, usp, ARRAY_SIZE(usp));
    g_assert_cmphex(get_table_descs(&s, 5, 1, d, &n),
                    ==, CXL_MBOX_RC_INVALID_INPUT);

    switch_shutdown(&s);
}

/* CXL r4.0 Section 7.7.6.3: a DRT has an entry per DPID */
#define DRT_ENTRIES                     4096

/* CXL r4.0 Section 7.7.13.9, Table 7-133: Entry Type */
#define DRT_INVALID                     0x0
#define DRT_PORT                        0x1
#define DRT_RGT                         0x2

/*
 * Associated RGT Index of a DRT with no RGT: the spec does not say what
 * it is (CXL r4.0 Table 7-132), and QEMU reports FFh, which no RGT has.
 */
#define RGT_NONE                        0xff

/* A DRT entry, CXL r4.0 Table 7-133 */
typedef struct DRTEntry {
    uint8_t type;
    uint8_t target;
} DRTEntry;

/*
 * CXL r4.0 Section 7.7.13.9: Get DRT (Opcode 5708h), Tables 7-131 to
 * 7-133. Returns the return code; on success, the entries of DRT @drt
 * from @start, at most @num of them, in @e, their number in *@n, and
 * the Associated RGT Index in *@rgt.
 */
static uint16_t get_drt(SwitchState *s, uint8_t drt, uint16_t start,
                        uint16_t num, DRTEntry *e, uint16_t *n, uint8_t *rgt)
{
    uint8_t in[6] = { 0 };
    size_t outlen = s->mb.payload_max;
    g_autofree uint8_t *out = g_malloc0(outlen);
    uint16_t rc;
    int i;

    in[0x0] = drt;
    stw_le_p(in + 0x2, num);
    stw_le_p(in + 0x4, start);
    rc = switch_cmd(s, CXL_OP_GET_DRT, in, sizeof(in), out, &outlen);
    if (rc != CXL_MBOX_RC_SUCCESS) {
        return rc;
    }

    g_assert_cmpuint(outlen, >=, 8);
    g_assert_cmpuint(out[0x0], ==, drt);
    g_assert_cmphex(out[0x1], ==, 0);
    *n = lduw_le_p(out + 0x2);
    g_assert_cmpuint(*n, <=, num);
    g_assert_cmpuint(lduw_le_p(out + 0x4), ==, start);
    *rgt = out[0x6];
    g_assert_cmphex(out[0x7], ==, 0);
    g_assert_cmpuint(outlen, ==, 8 + 2 * *n);
    for (i = 0; i < *n; i++) {
        /* Bits[7:2] of Entry Type are reserved */
        g_assert_cmphex(out[8 + 2 * i] & ~0x3, ==, 0);
        e[i].type = out[8 + 2 * i];
        e[i].target = out[8 + 2 * i + 1];
    }

    return rc;
}

/*
 * CXL r4.0 Section 7.7.13.10: Set DRT (Opcode 5709h), Table 7-134, with
 * the @n entries @e from @start. Returns the return code.
 */
static uint16_t set_drt(SwitchState *s, uint8_t drt, uint16_t start,
                        const DRTEntry *e, uint16_t n)
{
    size_t inlen = 6 + 2 * n;
    g_autofree uint8_t *in = g_malloc0(inlen);
    size_t outlen = 0;
    uint16_t rc;
    int i;

    in[0x0] = drt;
    stw_le_p(in + 0x2, n);
    stw_le_p(in + 0x4, start);
    for (i = 0; i < n; i++) {
        in[6 + 2 * i] = e[i].type;
        in[6 + 2 * i + 1] = e[i].target;
    }

    rc = switch_cmd(s, CXL_OP_SET_DRT, in, inlen, NULL, &outlen);
    if (rc == CXL_MBOX_RC_SUCCESS) {
        /* No output payload */
        g_assert_cmpuint(outlen, ==, 0);
    }

    return rc;
}

/* Check that the @n entries of DRT @drt from @start are @e */
static void check_drt(SwitchState *s, uint8_t drt, uint16_t start,
                      const DRTEntry *e, uint16_t n)
{
    g_autofree DRTEntry *got = g_new0(DRTEntry, n);
    uint16_t num;
    uint8_t rgt;
    int i;

    g_assert_cmphex(get_drt(s, drt, start, n, got, &num, &rgt),
                    ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmpuint(num, ==, n);
    for (i = 0; i < n; i++) {
        g_assert_cmphex(got[i].type, ==, e[i].type);
        g_assert_cmphex(got[i].target, ==, e[i].target);
    }
}

static const DRTEntry drt_invalid[4];

/*
 * Set and get DRT entries, up to the last, 4095. A DRT entry may route to
 * a port the switch has, DSP 0 or 1 or USP 2, and Entry Type 11b is
 * reserved (CXL r4.0 Table 7-133). The switch has no RGT for an entry to
 * route to. The entries are set all or none (PBR design, section 17,
 * S10).
 */
static void test_pbr_drt(void)
{
    const DRTEntry ports[] = {
        { DRT_PORT, 0 }, { DRT_PORT, 1 }, { DRT_PORT, 2 },
    };
    /* Bits[7:2] of Entry Type are reserved, and Routing Target if Invalid */
    const DRTEntry reserved[] = { { 0xfc | DRT_PORT, 2 }, { 0xfc, 7 } };
    const DRTEntry reserved_got[] = { { DRT_PORT, 2 }, { DRT_INVALID, 0 } };
    const DRTEntry no_port[] = { { DRT_PORT, 1 }, { DRT_PORT, 3 } };
    const DRTEntry type_11b[] = { { DRT_PORT, 1 }, { 0x3, 1 } };
    const DRTEntry no_rgt[] = { { DRT_PORT, 1 }, { DRT_RGT, 0 } };
    uint8_t in[7] = { 0 };
    DRTEntry e[4];
    uint16_t n;
    uint8_t rgt;
    SwitchState s;

    switch_boot(&s, QEMU_PBR_SWITCH_FMAPI(""));
    claim_primary(&s);

    /* Every entry is Invalid, and DRT 0 has no RGT */
    g_assert_cmphex(get_drt(&s, 0, 0, ARRAY_SIZE(e), e, &n, &rgt),
                    ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmpuint(n, ==, ARRAY_SIZE(e));
    g_assert_cmphex(rgt, ==, RGT_NONE);
    check_drt(&s, 0, 0, drt_invalid, ARRAY_SIZE(drt_invalid));
    check_drt(&s, 0, DRT_ENTRIES - 4, drt_invalid, ARRAY_SIZE(drt_invalid));

    g_assert_cmphex(set_drt(&s, 0, DRT_ENTRIES - 3, ports,
                            ARRAY_SIZE(ports)),
                    ==, CXL_MBOX_RC_SUCCESS);
    check_drt(&s, 0, DRT_ENTRIES - 3, ports, ARRAY_SIZE(ports));
    check_drt(&s, 0, DRT_ENTRIES - 4, drt_invalid, 1);
    g_assert_cmphex(set_drt(&s, 0, 0, reserved, ARRAY_SIZE(reserved)),
                    ==, CXL_MBOX_RC_SUCCESS);
    check_drt(&s, 0, 0, reserved_got, ARRAY_SIZE(reserved_got));
    /* An empty list */
    g_assert_cmphex(set_drt(&s, 0, 0, NULL, 0), ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmphex(get_drt(&s, 0, DRT_ENTRIES - 1, 0, e, &n, &rgt),
                    ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmpuint(n, ==, 0);

    /* Invalid entries, alone or after valid ones, set none */
    g_assert_cmphex(set_drt(&s, 0, 0, no_port, ARRAY_SIZE(no_port)),
                    ==, CXL_MBOX_RC_INVALID_INPUT);
    g_assert_cmphex(set_drt(&s, 0, 0, type_11b, ARRAY_SIZE(type_11b)),
                    ==, CXL_MBOX_RC_INVALID_INPUT);
    g_assert_cmphex(set_drt(&s, 0, 0, no_rgt, ARRAY_SIZE(no_rgt)),
                    ==, CXL_MBOX_RC_INVALID_INPUT);
    g_assert_cmphex(set_drt(&s, 0, 0, &no_rgt[1], 1),
                    ==, CXL_MBOX_RC_INVALID_INPUT);
    check_drt(&s, 0, 0, reserved_got, ARRAY_SIZE(reserved_got));

    /* No such DRT, or entries past the end of the DRT */
    g_assert_cmphex(get_drt(&s, 1, 0, 1, e, &n, &rgt),
                    ==, CXL_MBOX_RC_INVALID_INPUT);
    g_assert_cmphex(set_drt(&s, 1, 0, ports, 1),
                    ==, CXL_MBOX_RC_INVALID_INPUT);
    g_assert_cmphex(get_drt(&s, 0, DRT_ENTRIES - 1, 2, e, &n, &rgt),
                    ==, CXL_MBOX_RC_INVALID_INPUT);
    g_assert_cmphex(get_drt(&s, 0, DRT_ENTRIES, 0, e, &n, &rgt),
                    ==, CXL_MBOX_RC_INVALID_INPUT);
    g_assert_cmphex(set_drt(&s, 0, DRT_ENTRIES - 2, ports, 3),
                    ==, CXL_MBOX_RC_INVALID_INPUT);
    g_assert_cmphex(set_drt(&s, 0, DRT_ENTRIES, NULL, 0),
                    ==, CXL_MBOX_RC_INVALID_INPUT);
    check_drt(&s, 0, DRT_ENTRIES - 3, ports, ARRAY_SIZE(ports));

    g_assert_cmphex(cxl_mbox_cmd(&s.mb, CXL_OP_GET_DRT, in, sizeof(in),
                                 NULL, NULL),
                    ==, CXL_MBOX_RC_INVALID_PAYLOAD_LEN);
    /* Shorter than Number of Entries says */
    stw_le_p(in + 0x2, 1);
    g_assert_cmphex(cxl_mbox_cmd(&s.mb, CXL_OP_SET_DRT, in, 6, NULL, NULL),
                    ==, CXL_MBOX_RC_INVALID_PAYLOAD_LEN);
    g_assert_cmphex(cxl_mbox_cmd(&s.mb, CXL_OP_SET_DRT, in, 5, NULL, NULL),
                    ==, CXL_MBOX_RC_INVALID_PAYLOAD_LEN);

    switch_shutdown(&s);
}

/*
 * Get DRT returns as many of the entries asked for as fit in a response:
 * not a whole DRT.
 */
static void test_pbr_drt_payload_max(void)
{
    g_autofree DRTEntry *e = g_new0(DRTEntry, DRT_ENTRIES);
    uint16_t n;
    uint8_t rgt;
    SwitchState s;

    switch_boot(&s, QEMU_PBR_SWITCH_FMAPI(""));
    claim_primary(&s);

    g_assert_cmpuint(8 + 2 * DRT_ENTRIES, >, s.mb.payload_max);
    g_assert_cmphex(get_drt(&s, 0, 0, DRT_ENTRIES, e, &n, &rgt),
                    ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmpuint(n, ==, (s.mb.payload_max - 8) / 2);

    switch_shutdown(&s);
}

/*
 * A DRT uses the RGT of its index, if there is one, and may route to its
 * entries only. With two DRTs and one RGT of 16 entries, DRT 1 has none,
 * which Get DRT reports as RGT FFh, not an index an RGT can have: the
 * spec does not say what is reported for a DRT with no RGT.
 */
static void test_pbr_drt_rgt(void)
{
    const DRTEntry rgt_last[] = { { DRT_RGT, 15 } };
    const DRTEntry rgt_past[] = { { DRT_RGT, 16 } };
    const DRTEntry rgt_first[] = { { DRT_RGT, 0 } };
    DRTEntry e[1];
    uint16_t n;
    uint8_t rgt;
    SwitchState s;

    switch_boot(&s, QEMU_PBR_SWITCH_FMAPI(",num-drts=2,num-rgts=1,"
                                          "rgt-size=16"));
    claim_primary(&s);

    g_assert_cmphex(get_drt(&s, 0, 0, 1, e, &n, &rgt),
                    ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmpuint(rgt, ==, 0);
    g_assert_cmphex(get_drt(&s, 1, 0, 1, e, &n, &rgt),
                    ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmphex(rgt, ==, RGT_NONE);

    g_assert_cmphex(set_drt(&s, 0, 0x20, rgt_last, 1),
                    ==, CXL_MBOX_RC_SUCCESS);
    check_drt(&s, 0, 0x20, rgt_last, 1);
    g_assert_cmphex(set_drt(&s, 0, 0x20, rgt_past, 1),
                    ==, CXL_MBOX_RC_INVALID_INPUT);
    g_assert_cmphex(set_drt(&s, 1, 0x20, rgt_first, 1),
                    ==, CXL_MBOX_RC_INVALID_INPUT);
    check_drt(&s, 0, 0x20, rgt_last, 1);
    check_drt(&s, 1, 0x20, drt_invalid, 1);

    switch_shutdown(&s);
}

/* Machine reset leaves every DRT entry Invalid */
static void test_pbr_drt_reset(void)
{
    const DRTEntry ports[] = { { DRT_PORT, 0 }, { DRT_PORT, 2 } };
    SwitchState s;

    switch_boot(&s, QEMU_PBR_SWITCH_FMAPI(""));
    claim_primary(&s);
    g_assert_cmphex(set_drt(&s, 0, 0x20, ports, ARRAY_SIZE(ports)),
                    ==, CXL_MBOX_RC_SUCCESS);

    cxl_mbox_uninit(&s.mb);
    qtest_system_reset(s.qs->qts);
    cxl_mbox_init(&s.mb, s.qs->pcibus, SWCCI_VENDOR_ID, SWCCI_DEVICE_ID,
                  SWCCI_BAR);

    claim_primary(&s);
    check_drt(&s, 0, 0x20, drt_invalid, ARRAY_SIZE(ports));

    switch_shutdown(&s);
}

/*
 * Migrate the switch booted with @cmdline from @src, which is shut down,
 * to @dst.
 */
static void switch_migrate(SwitchState *src, SwitchState *dst,
                           const char *cmdline)
{
    g_autofree char *path = NULL;
    g_autofree char *uri = NULL;
    g_autofree char *dst_cmdline = g_strdup_printf("%s -incoming defer",
                                                   cmdline);
    int fd, devfn;

    fd = g_file_open_tmp("cxl-pbr-test-XXXXXX", &path, NULL);
    g_assert(fd >= 0);
    close(fd);
    uri = g_strdup_printf("file:%s", path);
    devfn = src->mb.dev->devfn;

    qtest_qmp_assert_success(src->qs->qts, "{ 'execute': 'migrate', "
                             "'arguments': { 'uri': %s } }", uri);
    wait_migration(src->qs->qts, "completed");
    switch_shutdown(src);

    dst->qs = qtest_pc_boot("%s", dst_cmdline);
    qtest_qmp_assert_success(dst->qs->qts, "{ 'execute': 'migrate-incoming', "
                             "'arguments': { 'uri': %s, "
                             "'exit-on-error': false } }", uri);
    wait_migration(dst->qs->qts, "completed");
    /* The Switch Mailbox CCI of the switch, at the same address */
    cxl_mbox_init_at(&dst->mb, dst->qs->pcibus, devfn, SWCCI_BAR);

    unlink(path);
}

#define QEMU_PBR_SWITCH_TABLES \
    QEMU_PBR_SWITCH_FMAPI(",num-drts=2,num-rgts=1,rgt-size=16")

/* The DRTs are migrated, and the destination's FM finds them as it left */
static void test_pbr_drt_migrate(void)
{
    const DRTEntry drt0[] = { { DRT_RGT, 15 }, { DRT_PORT, 1 } };
    const DRTEntry drt1[] = { { DRT_PORT, 2 } };
    SwitchState src = {}, dst = {};

    switch_boot(&src, QEMU_PBR_SWITCH_TABLES);
    claim_primary(&src);
    g_assert_cmphex(set_drt(&src, 0, 0, drt0, ARRAY_SIZE(drt0)),
                    ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmphex(set_drt(&src, 1, DRT_ENTRIES - 1, drt1,
                            ARRAY_SIZE(drt1)),
                    ==, CXL_MBOX_RC_SUCCESS);

    switch_migrate(&src, &dst, QEMU_PBR_SWITCH_TABLES);

    check_pbr(&dst, SW_PID, FM_P_PID, fm_p_uuid, CXL_PBR_PID_NONE,
              zero_uuid);
    check_drt(&dst, 0, 0, drt0, ARRAY_SIZE(drt0));
    check_drt(&dst, 0, 2, drt_invalid, 1);
    check_drt(&dst, 1, DRT_ENTRIES - 2, drt_invalid, 1);
    check_drt(&dst, 1, DRT_ENTRIES - 1, drt1, ARRAY_SIZE(drt1));
    switch_shutdown(&dst);
}

/* CXL r4.0 Section 7.7.13.11, Table 7-137 */
#define RGT_ENTRY_LEN                   0x0c
#define RGT_PORTS                       8

/* Dynamic Routing Mode, CXL r4.0 Table 7-137 */
#define RGT_MODE_RANDOM                 0x0

/* An RGT entry, CXL r4.0 Table 7-137, but for its reserved bytes */
typedef struct RGTEntry {
    uint8_t egress[RGT_PORTS];
    uint8_t valid_primary;
    uint8_t mode_mix;
} RGTEntry;

/* Byte 8h of an RGT entry, CXL r4.0 Table 7-137 */
#define RGT_VALID_PRIMARY(valid, primary)   ((valid) | (primary) << 3)
/* Byte 9h of an RGT entry, CXL r4.0 Table 7-137 */
#define RGT_MODE_MIX(mode, mix)             ((mode) | (mix) << 3)

/*
 * CXL r4.0 Section 7.7.13.11: Get RGT (Opcode 570Ah), Tables 7-135 to
 * 7-137. Returns the return code; on success, the entries of RGT @rgt
 * from @start, at most @num of them, in @e, and their number in *@n.
 */
static uint16_t get_rgt(SwitchState *s, uint8_t rgt, uint16_t start,
                        uint16_t num, RGTEntry *e, uint16_t *n)
{
    uint8_t in[6] = { 0 };
    size_t outlen = s->mb.payload_max;
    g_autofree uint8_t *out = g_malloc0(outlen);
    uint16_t rc;
    int i;

    in[0x0] = rgt;
    stw_le_p(in + 0x2, num);
    stw_le_p(in + 0x4, start);
    rc = switch_cmd(s, CXL_OP_GET_RGT, in, sizeof(in), out, &outlen);
    if (rc != CXL_MBOX_RC_SUCCESS) {
        return rc;
    }

    g_assert_cmpuint(outlen, >=, 6);
    g_assert_cmpuint(out[0x0], ==, rgt);
    g_assert_cmphex(out[0x1], ==, 0);
    *n = lduw_le_p(out + 0x2);
    g_assert_cmpuint(*n, <=, num);
    g_assert_cmpuint(lduw_le_p(out + 0x4), ==, start);
    g_assert_cmpuint(outlen, ==, 6 + RGT_ENTRY_LEN * *n);
    for (i = 0; i < *n; i++) {
        const uint8_t *o = out + 6 + RGT_ENTRY_LEN * i;

        memcpy(e[i].egress, o, RGT_PORTS);
        /* Bits[7:6] of bytes 8h and 9h, and bytes Ah to Bh, are reserved */
        g_assert_cmphex(o[0x8] & 0xc0, ==, 0);
        e[i].valid_primary = o[0x8];
        g_assert_cmphex(o[0x9] & 0xc0, ==, 0);
        e[i].mode_mix = o[0x9];
        g_assert_cmphex(lduw_le_p(o + 0xa), ==, 0);
    }

    return rc;
}

/*
 * CXL r4.0 Section 7.7.13.12: Set RGT (Opcode 570Bh), Table 7-138, with
 * the @n entries @e from @start, and bytes Ah to Bh of each, reserved,
 * @rsvd. Returns the return code.
 */
static uint16_t set_rgt_rsvd(SwitchState *s, uint8_t rgt, uint16_t start,
                             const RGTEntry *e, uint16_t n, uint16_t rsvd)
{
    size_t inlen = 6 + RGT_ENTRY_LEN * n;
    g_autofree uint8_t *in = g_malloc0(inlen);
    size_t outlen = 0;
    uint16_t rc;
    int i;

    in[0x0] = rgt;
    stw_le_p(in + 0x2, n);
    stw_le_p(in + 0x4, start);
    for (i = 0; i < n; i++) {
        uint8_t *o = in + 6 + RGT_ENTRY_LEN * i;

        memcpy(o, e[i].egress, RGT_PORTS);
        o[0x8] = e[i].valid_primary;
        o[0x9] = e[i].mode_mix;
        stw_le_p(o + 0xa, rsvd);
    }

    rc = switch_cmd(s, CXL_OP_SET_RGT, in, inlen, NULL, &outlen);
    if (rc == CXL_MBOX_RC_SUCCESS) {
        /* No output payload */
        g_assert_cmpuint(outlen, ==, 0);
    }

    return rc;
}

static uint16_t set_rgt(SwitchState *s, uint8_t rgt, uint16_t start,
                        const RGTEntry *e, uint16_t n)
{
    return set_rgt_rsvd(s, rgt, start, e, n, 0);
}

/* Check that the @n entries of RGT @rgt from @start are @e */
static void check_rgt(SwitchState *s, uint8_t rgt, uint16_t start,
                      const RGTEntry *e, uint16_t n)
{
    g_autofree RGTEntry *got = g_new0(RGTEntry, n);
    uint16_t num;
    int i;

    g_assert_cmphex(get_rgt(s, rgt, start, n, got, &num),
                    ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmpuint(num, ==, n);
    for (i = 0; i < n; i++) {
        g_assert_cmpmem(got[i].egress, RGT_PORTS, e[i].egress, RGT_PORTS);
        g_assert_cmphex(got[i].valid_primary, ==, e[i].valid_primary);
        g_assert_cmphex(got[i].mode_mix, ==, e[i].mode_mix);
    }
}

static const RGTEntry rgt_zero[2];

/*
 * An RGT entry: DSP 1 and USP 2 primary, then DSP 0 secondary, with the
 * mix setting for preferred and overflow ports, mix 7 (CXL r4.0 Section
 * 7.7.6.3). The ports past Highest Valid Entry are not used.
 */
static const RGTEntry rgt_paths = {
    { 1, 2, 0, 0xaa, 0xbb, 0xcc, 0xdd, 0xee },
    RGT_VALID_PRIMARY(2, 1), RGT_MODE_MIX(RGT_MODE_RANDOM, 7),
};
/* Every egress port valid and primary */
static const RGTEntry rgt_all = {
    { 0, 1, 2, 2, 1, 0, 0, 1 },
    RGT_VALID_PRIMARY(7, 7), RGT_MODE_MIX(RGT_MODE_RANDOM, 0),
};

#define QEMU_PBR_SWITCH_RGTS \
    QEMU_PBR_SWITCH_FMAPI(",num-rgts=2,rgt-size=16")

/*
 * Set and get RGT entries, up to the last of RGTs of 16 entries. Only
 * the Random dynamic routing mode is supported, as Identify PBR Switch
 * reports, and a valid egress port must be a port the switch has. The
 * entries are set all or none (PBR design, section 17, S10).
 */
static void test_pbr_rgt(void)
{
    const RGTEntry two[] = { rgt_paths, rgt_all };
    /* Bits[7:6] of bytes 8h and 9h are reserved */
    RGTEntry reserved = rgt_paths;
    RGTEntry bad[2] = { rgt_paths, rgt_paths };
    uint8_t in[7] = { 0 };
    RGTEntry e[2];
    uint16_t n;
    int mode;
    SwitchState s;

    switch_boot(&s, QEMU_PBR_SWITCH_RGTS);
    claim_primary(&s);

    check_rgt(&s, 0, 0, rgt_zero, ARRAY_SIZE(rgt_zero));
    check_rgt(&s, 1, 14, rgt_zero, ARRAY_SIZE(rgt_zero));

    g_assert_cmphex(set_rgt(&s, 1, 14, two, ARRAY_SIZE(two)),
                    ==, CXL_MBOX_RC_SUCCESS);
    check_rgt(&s, 1, 14, two, ARRAY_SIZE(two));
    check_rgt(&s, 1, 12, rgt_zero, ARRAY_SIZE(rgt_zero));
    check_rgt(&s, 0, 14, rgt_zero, ARRAY_SIZE(rgt_zero));

    reserved.valid_primary |= 0xc0;
    reserved.mode_mix |= 0xc0;
    g_assert_cmphex(set_rgt_rsvd(&s, 0, 0, &reserved, 1, 0xffff),
                    ==, CXL_MBOX_RC_SUCCESS);
    check_rgt(&s, 0, 0, &rgt_paths, 1);
    /* An empty list */
    g_assert_cmphex(set_rgt(&s, 0, 0, NULL, 0), ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmphex(get_rgt(&s, 0, 15, 0, e, &n), ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmpuint(n, ==, 0);

    /*
     * Invalid entries, alone or after a valid one, set none: a valid
     * egress port the switch does not have, ...
     */
    bad[1].egress[2] = 3;
    g_assert_cmphex(set_rgt(&s, 0, 2, bad, 2), ==, CXL_MBOX_RC_INVALID_INPUT);
    g_assert_cmphex(set_rgt(&s, 0, 2, &bad[1], 1),
                    ==, CXL_MBOX_RC_INVALID_INPUT);
    /* ... a primary egress port that is not valid, ... */
    bad[1] = rgt_paths;
    bad[1].valid_primary = RGT_VALID_PRIMARY(1, 2);
    g_assert_cmphex(set_rgt(&s, 0, 2, bad, 2), ==, CXL_MBOX_RC_INVALID_INPUT);
    /*
     * ... and any dynamic routing mode but Random: those the switch does
     * not support, the reserved ones, 011b and 101b, 100b, which the spec
     * does not list (PBR design, section 17, S11), and the vendor-specific
     * ones.
     */
    for (mode = 1; mode < 8; mode++) {
        bad[1] = rgt_paths;
        bad[1].mode_mix = RGT_MODE_MIX(mode, 7);
        g_assert_cmphex(set_rgt(&s, 0, 2, bad, 2),
                        ==, CXL_MBOX_RC_INVALID_INPUT);
    }
    check_rgt(&s, 0, 2, rgt_zero, ARRAY_SIZE(rgt_zero));

    /* No such RGT, or entries past the end of the RGT */
    g_assert_cmphex(get_rgt(&s, 2, 0, 1, e, &n), ==, CXL_MBOX_RC_INVALID_INPUT);
    g_assert_cmphex(set_rgt(&s, 2, 0, two, 1), ==, CXL_MBOX_RC_INVALID_INPUT);
    g_assert_cmphex(get_rgt(&s, 0, 15, 2, e, &n),
                    ==, CXL_MBOX_RC_INVALID_INPUT);
    g_assert_cmphex(get_rgt(&s, 0, 16, 0, e, &n),
                    ==, CXL_MBOX_RC_INVALID_INPUT);
    g_assert_cmphex(set_rgt(&s, 1, 15, two, 2), ==, CXL_MBOX_RC_INVALID_INPUT);
    g_assert_cmphex(set_rgt(&s, 1, 16, NULL, 0), ==, CXL_MBOX_RC_INVALID_INPUT);
    check_rgt(&s, 1, 14, two, ARRAY_SIZE(two));

    g_assert_cmphex(cxl_mbox_cmd(&s.mb, CXL_OP_GET_RGT, in, sizeof(in),
                                 NULL, NULL),
                    ==, CXL_MBOX_RC_INVALID_PAYLOAD_LEN);
    /* Shorter than Number of Entries says */
    stw_le_p(in + 0x2, 1);
    g_assert_cmphex(cxl_mbox_cmd(&s.mb, CXL_OP_SET_RGT, in, 7, NULL, NULL),
                    ==, CXL_MBOX_RC_INVALID_PAYLOAD_LEN);
    g_assert_cmphex(cxl_mbox_cmd(&s.mb, CXL_OP_SET_RGT, in, 5, NULL, NULL),
                    ==, CXL_MBOX_RC_INVALID_PAYLOAD_LEN);

    switch_shutdown(&s);
}

/*
 * Get RGT returns as many of the entries asked for as fit in a response:
 * not a whole RGT of 256 entries.
 */
static void test_pbr_rgt_payload_max(void)
{
    g_autofree RGTEntry *e = g_new0(RGTEntry, 256);
    uint16_t n;
    SwitchState s;

    switch_boot(&s, QEMU_PBR_SWITCH_FMAPI(",num-rgts=1"));
    claim_primary(&s);

    g_assert_cmpuint(6 + RGT_ENTRY_LEN * 256, >, s.mb.payload_max);
    g_assert_cmphex(get_rgt(&s, 0, 0, 256, e, &n), ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmpuint(n, ==, (s.mb.payload_max - 6) / RGT_ENTRY_LEN);

    switch_shutdown(&s);
}

/* Machine reset leaves every RGT entry 0 */
static void test_pbr_rgt_reset(void)
{
    SwitchState s;

    switch_boot(&s, QEMU_PBR_SWITCH_RGTS);
    claim_primary(&s);
    g_assert_cmphex(set_rgt(&s, 1, 3, &rgt_all, 1), ==, CXL_MBOX_RC_SUCCESS);

    cxl_mbox_uninit(&s.mb);
    qtest_system_reset(s.qs->qts);
    cxl_mbox_init(&s.mb, s.qs->pcibus, SWCCI_VENDOR_ID, SWCCI_DEVICE_ID,
                  SWCCI_BAR);

    claim_primary(&s);
    check_rgt(&s, 1, 3, rgt_zero, 1);

    switch_shutdown(&s);
}

/* The RGTs are migrated with the DRTs */
static void test_pbr_rgt_migrate(void)
{
    const DRTEntry drt0[] = { { DRT_RGT, 15 } };
    SwitchState src = {}, dst = {};

    switch_boot(&src, QEMU_PBR_SWITCH_RGTS);
    claim_primary(&src);
    g_assert_cmphex(set_drt(&src, 0, 0x20, drt0, ARRAY_SIZE(drt0)),
                    ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmphex(set_rgt(&src, 0, 15, &rgt_paths, 1),
                    ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmphex(set_rgt(&src, 1, 0, &rgt_all, 1),
                    ==, CXL_MBOX_RC_SUCCESS);

    switch_migrate(&src, &dst, QEMU_PBR_SWITCH_RGTS);

    check_drt(&dst, 0, 0x20, drt0, ARRAY_SIZE(drt0));
    check_rgt(&dst, 0, 15, &rgt_paths, 1);
    check_rgt(&dst, 0, 14, rgt_zero, 1);
    check_rgt(&dst, 1, 0, &rgt_all, 1);
    switch_shutdown(&dst);
}

/*
 * The ports of a PBR switch are PBR capable, the downstream ports, which
 * are 256B Flit capable, always, and the upstream port if it is 256B Flit
 * capable: PBR Flit mode relies on PCIe Flit mode (CXL r4.0 Section
 * 7.7.11.1, Table 6-13). The upstream port has no GAE (Table 7-21). No
 * MLD port is modeled in a PBR switch: the Type 3 device below DSP port 0
 * is an SLD, and no DSP supports more than one LD.
 */
static void check_pbr_port_state(const char *cmdline, bool usp_flit)
{
    uint8_t info[0x10];
    SwitchState s;
    int port;

    switch_boot(&s, cmdline);
    claim_primary(&s);

    for (port = 0; port <= 1; port++) {
        get_port_state(&s, port, info);
        g_assert_cmphex(info[0x1] & 0xf, ==, PORT_STATE_DSP);
        g_assert_cmphex(info[0x4], ==,
                        port == 0 ? PORT_DEV_TYPE_3_SLD : PORT_DEV_NONE);
        g_assert_cmphex(info[0x5] & PORT_SUPPORTS_256B, ==,
                        PORT_SUPPORTS_256B);
        g_assert_cmphex(info[0x5] & PORT_SUPPORTS_PBR, ==, PORT_SUPPORTS_PBR);
        /* No LD more than the one every port supports */
        g_assert_cmpuint(info[0xf], ==, 0);
    }

    get_port_state(&s, 2, info);
    g_assert_cmphex(info[0x1] & 0xf, ==, PORT_STATE_USP);
    g_assert_cmphex(info[0x1] & PORT_GAE_SUPPORT, ==, 0);
    g_assert_cmphex(info[0x5] & PORT_SUPPORTS_256B, ==,
                    usp_flit ? PORT_SUPPORTS_256B : 0);
    g_assert_cmphex(info[0x5] & PORT_SUPPORTS_PBR, ==,
                    usp_flit ? PORT_SUPPORTS_PBR : 0);
    check_port_state_length(&s);

    switch_shutdown(&s);
}

static void test_pbr_port_state(void)
{
    check_pbr_port_state(QEMU_PBR_SWITCH, false);
    check_pbr_port_state(QEMU_PBR_SWITCH_DEV " "
                         QEMU_SWITCH(",pbr-switch=pbr0,x-256b-flit=on"),
                         true);
}

/*
 * CXL r4.0 Section 7.6.7.3.1: Tunnel Management Command (Opcode 5300h).
 * The valid targets of a switch are its MLD Ports. A PBR switch has none:
 * the Type 3 device below DSP port 0 is an SLD, so the command is Invalid
 * Input, as for an empty port, the upstream port or no port.
 */
static void test_pbr_tunnel(void)
{
    uint8_t info[0x10];
    SwitchState s;
    uint16_t rc;
    int port;

    switch_boot(&s, QEMU_PBR_SWITCH);
    claim_primary(&s);

    get_port_state(&s, 0, info);
    g_assert_cmphex(info[0x4], ==, PORT_DEV_TYPE_3_SLD);
    for (port = 0; port <= 9; port++) {
        g_assert_cmphex(cxl_mbox_tunnel(&s.mb, port, CXL_OP_IDENTIFY, NULL,
                                        0, NULL, NULL, &rc),
                        ==, CXL_MBOX_RC_INVALID_INPUT);
    }
    /* So is any other command carried there */
    g_assert_cmphex(cxl_mbox_tunnel(&s.mb, 0, CXL_OP_GET_TIMESTAMP, NULL, 0,
                                    NULL, NULL, &rc),
                    ==, CXL_MBOX_RC_INVALID_INPUT);
    g_assert_cmphex(cxl_mbox_tunnel(&s.mb, 0, CXL_OP_READ_CDAT, NULL, 0,
                                    NULL, NULL, &rc),
                    ==, CXL_MBOX_RC_INVALID_INPUT);

    switch_shutdown(&s);
}

/* Command lines QEMU must refuse to start with */
/* The targets of the PBR switch in the fabric, by Target ID */
#define TARGET_FPORT1                   3
#define TARGET_FPORT2                   4

/*
 * The Fabric Ports of a PBR switch, its ports linked to other PBR
 * switches, are targets as well, of Target Type Fabric Port, one per
 * port (CXL r4.0 Section 7.7.13.4), after the edge ports with lower port
 * numbers.
 */
static void test_pbr_link_pid_targets(void)
{
    PIDTarget t[8];
    uint16_t total, n;
    SwitchState s;

    switch_boot(&s, QEMU_PBR_FABRIC(""));
    claim_primary(&s);

    g_assert_cmphex(get_pid_targets(&s, 0, ARRAY_SIZE(t), &total, t, &n),
                    ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmpuint(total, ==, 5);
    g_assert_cmpuint(n, ==, 5);
    check_pid_target(&t[0], TARGET_DSP0, PID_TARGET_DS_EDGE_PORT, 0, 0,
                     CXL_PBR_PID_NONE);
    check_pid_target(&t[1], TARGET_DSP1, PID_TARGET_DS_EDGE_PORT, 0, 1,
                     CXL_PBR_PID_NONE);
    check_pid_target(&t[2], TARGET_USP, PID_TARGET_HOST_EDGE_PORT, 0, 2,
                     CXL_PBR_PID_NONE);
    check_pid_target(&t[3], TARGET_FPORT1, PID_TARGET_FABRIC_PORT, 0,
                     PBR0_FPORT1, CXL_PBR_PID_NONE);
    check_pid_target(&t[4], TARGET_FPORT2, PID_TARGET_FABRIC_PORT, 0,
                     PBR0_FPORT2, CXL_PBR_PID_NONE);

    switch_shutdown(&s);
}

/*
 * Get the PIDs of the targets of the PBR switch in the fabric into @pid,
 * by Target ID
 */
static void get_fabric_target_pids(SwitchState *s, uint16_t *pid)
{
    PIDTarget t[8];
    uint16_t total, n;
    int i;

    g_assert_cmphex(get_pid_targets(s, 0, ARRAY_SIZE(t), &total, t, &n),
                    ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmpuint(n, ==, 5);
    for (i = 0; i < n; i++) {
        pid[i] = t[i].pid;
    }
}

/*
 * "A fabric port may be assigned one PID that can be shared among
 * multiple fabric ports", but an edge port PID must be unique (CXL r4.0
 * Section 7.7.13.4): two Fabric Ports may have the same PID, but no other
 * target the PID of a Fabric Port, nor a Fabric Port that of another
 * target. Machine reset clears the PIDs of the Fabric Ports.
 */
static void test_pbr_link_shared_pid(void)
{
    const PIDAssignment fports[] = {
        { PID_A, TARGET_FPORT1, 0 },
        { PID_A, TARGET_FPORT2, 0 },
    };
    const PIDAssignment dsp0_a[] = { { PID_A, TARGET_DSP0, 0 } };
    const PIDAssignment dsp0_b[] = { { PID_B, TARGET_DSP0, 0 } };
    const PIDAssignment fport2_b[] = { { PID_B, TARGET_FPORT2, 0 } };
    const uint16_t shared[] = {
        CXL_PBR_PID_NONE, CXL_PBR_PID_NONE, CXL_PBR_PID_NONE, PID_A, PID_A,
    };
    const uint16_t none[] = {
        CXL_PBR_PID_NONE, CXL_PBR_PID_NONE, CXL_PBR_PID_NONE,
        CXL_PBR_PID_NONE, CXL_PBR_PID_NONE,
    };
    uint16_t pid[5];
    SwitchState s;

    switch_boot(&s, QEMU_PBR_FABRIC(""));
    claim_primary(&s);

    g_assert_cmphex(configure_pids(&s, PID_ASSIGN, fports,
                                   ARRAY_SIZE(fports)),
                    ==, CXL_MBOX_RC_SUCCESS);
    get_fabric_target_pids(&s, pid);
    g_assert_cmpmem(pid, sizeof(pid), shared, sizeof(shared));

    g_assert_cmphex(configure_pids(&s, PID_ASSIGN, dsp0_a,
                                   ARRAY_SIZE(dsp0_a)),
                    ==, CXL_MBOX_RC_INVALID_INPUT);
    g_assert_cmphex(configure_pids(&s, PID_ASSIGN, dsp0_b,
                                   ARRAY_SIZE(dsp0_b)),
                    ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmphex(configure_pids(&s, PID_ASSIGN, fport2_b,
                                   ARRAY_SIZE(fport2_b)),
                    ==, CXL_MBOX_RC_INVALID_INPUT);
    g_assert_cmphex(configure_pids(&s, PID_CLEAR, dsp0_b,
                                   ARRAY_SIZE(dsp0_b)),
                    ==, CXL_MBOX_RC_SUCCESS);
    get_fabric_target_pids(&s, pid);
    g_assert_cmpmem(pid, sizeof(pid), shared, sizeof(shared));

    cxl_mbox_uninit(&s.mb);
    qtest_system_reset(s.qs->qts);
    cxl_mbox_init(&s.mb, s.qs->pcibus, SWCCI_VENDOR_ID, SWCCI_DEVICE_ID,
                  SWCCI_BAR);
    claim_primary(&s);
    get_fabric_target_pids(&s, pid);
    g_assert_cmpmem(pid, sizeof(pid), none, sizeof(none));

    switch_shutdown(&s);
}

/* A DRT entry may route to a Fabric Port, a physical port of the switch */
static void test_pbr_link_drt(void)
{
    const DRTEntry fports[] = {
        { DRT_PORT, PBR0_FPORT1 }, { DRT_PORT, PBR0_FPORT2 },
    };
    const DRTEntry no_port[] = { { DRT_PORT, PBR0_FPORT2 + 1 } };
    SwitchState s;

    switch_boot(&s, QEMU_PBR_FABRIC(""));
    claim_primary(&s);

    g_assert_cmphex(set_drt(&s, 0, PID_A, fports, ARRAY_SIZE(fports)),
                    ==, CXL_MBOX_RC_SUCCESS);
    check_drt(&s, 0, PID_A, fports, ARRAY_SIZE(fports));
    g_assert_cmphex(set_drt(&s, 0, PID_C, no_port, ARRAY_SIZE(no_port)),
                    ==, CXL_MBOX_RC_INVALID_INPUT);

    switch_shutdown(&s);
}

/*
 * Identify Switch Device counts the Fabric Ports among the physical ports
 * of the switch, and as active, but not among its vPPBs, which only the
 * VCS has.
 */
static void test_pbr_link_identify_switch_device(void)
{
    uint8_t out[0x49];
    size_t outlen = sizeof(out);
    SwitchState s;

    switch_boot(&s, QEMU_PBR_FABRIC(""));
    claim_primary(&s);

    g_assert_cmphex(cxl_mbox_cmd(&s.mb, CXL_OP_IDENTIFY_SWITCH_DEVICE,
                                 NULL, 0, out, &outlen),
                    ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmpuint(outlen, ==, 0x49);
    /* Number of Physical Ports: the USP, two DSPs and two Fabric Ports */
    g_assert_cmpuint(out[0x2], ==, 5);
    g_assert_cmpuint(out[0x3], ==, PBR_MAX_VCS);
    /* Active Port Bitmask: ports 0 to 2, and 8 and 9 */
    g_assert_cmphex(out[0x4], ==, 0x07);
    g_assert_cmphex(out[0x5], ==, 0x03);
    g_assert_cmphex(out[0x24], ==, 0x1);
    /* Total Number of vPPBs and Number of Bound vPPBs */
    g_assert_cmpuint(lduw_le_p(out + 0x44), ==, 3);
    g_assert_cmpuint(lduw_le_p(out + 0x46), ==, 3);

    switch_shutdown(&s);
}

/*
 * Get Physical Port State reports a Fabric Port as such, connected to a
 * PBR component, with Connected Device Mode reserved, as for any port but
 * a DSP (CXL r4.0 Table 7-21), and the link up, in L0.
 */
static void test_pbr_link_port_state(void)
{
    uint8_t info[0x10];
    SwitchState s;
    int port;

    switch_boot(&s, QEMU_PBR_FABRIC(""));
    claim_primary(&s);

    for (port = PBR0_FPORT1; port <= PBR0_FPORT2; port++) {
        get_port_state(&s, port, info);
        g_assert_cmphex(info[0x1], ==, PORT_STATE_FABRIC_PORT);
        g_assert_cmphex(info[0x2], ==, 0);
        /* Connected Device Type: PBR component */
        g_assert_cmphex(info[0x4], ==, 0x06);
        g_assert_cmphex(info[0x5] & PORT_SUPPORTS_256B, ==,
                        PORT_SUPPORTS_256B);
        g_assert_cmphex(info[0x5] & PORT_SUPPORTS_PBR, ==,
                        PORT_SUPPORTS_PBR);
        /* x16 at 64 GT/s, of 2.5 to 64 GT/s */
        g_assert_cmphex(info[0x6], ==, 16);
        g_assert_cmphex(info[0x7], ==, 16);
        g_assert_cmphex(info[0x8], ==, 0x3f);
        g_assert_cmphex(info[0x9], ==, 6);
        g_assert_cmphex(info[0xa], ==, 6);
        /* LTSSM State: L0 */
        g_assert_cmphex(info[0xb], ==, 0x04);
    }

    /* The edge ports are reported as before */
    get_port_state(&s, 0, info);
    g_assert_cmphex(info[0x1] & 0xf, ==, PORT_STATE_DSP);
    get_port_state(&s, 2, info);
    g_assert_cmphex(info[0x1] & 0xf, ==, PORT_STATE_USP);

    switch_shutdown(&s);
}

/*
 * Physical Port Control controls the PPB of a physical port. QEMU models
 * no PPB for a Fabric Port, an ISL PPB (PBR design, section 3), so the
 * port is Invalid Input, as a port the switch does not have.
 */
static void test_pbr_link_port_control(void)
{
    uint8_t in[2] = { PBR0_FPORT1, 0x2 /* Reset PPB */ };
    SwitchState s;

    switch_boot(&s, QEMU_PBR_FABRIC(""));
    claim_primary(&s);

    g_assert_cmphex(cxl_mbox_cmd(&s.mb, CXL_OP_PHYSICAL_PORT_CONTROL,
                                 in, sizeof(in), NULL, NULL),
                    ==, CXL_MBOX_RC_INVALID_INPUT);

    switch_shutdown(&s);
}

/* CXL r4.0 Table 7-119 */
#define LPI_BLOCK_LEN                   0x36
/* Device Type, CXL r4.0 Section 7.7.11.5.1 */
#define LPI_DEVICE_TYPE_SWITCH          0x0

/* The PCIe IDs of pbr1, given to it, and the default IDs of pbr2 */
#define PBR1_VID                        0x1e98
#define PBR1_DID                        0xabcd
#define PBR1_SSVID                      0x1234
#define PBR1_SSID                       0x5678
#define PBR1_IDS ",vid=" stringify(PBR1_VID) ",did=" stringify(PBR1_DID) \
    ",ssvid=" stringify(PBR1_SSVID) ",ssid=" stringify(PBR1_SSID)

/* As QEMU_PBR_FABRIC(), with PCIe IDs given to pbr1 */
#define QEMU_PBR_FABRIC_IDS \
    QEMU_PBR_SWITCH_FMAPI("") " " \
    QEMU_PBR_SWITCH1_DEV PBR1_IDS " " QEMU_PBR_SWITCH2_DEV " " \
    QEMU_PBR_LINK("isl0", "pbr0", PBR0_FPORT1, "pbr1", PBR1_FPORT0) " " \
    QEMU_PBR_LINK("isl1", "pbr0", PBR0_FPORT2, "pbr2", PBR2_FPORT0) " " \
    QEMU_PBR_LINK("isl2", "pbr1", PBR1_FPORT2, "pbr2", PBR2_FPORT1)

/*
 * CXL r4.0 Section 7.7.13.3: Get PBR Link Partner Info (Opcode 5702h),
 * Tables 7-117 to 7-119, for the @n ports @ports. Returns the return
 * code; on success, the n Link Partner Info blocks in @info.
 */
static uint16_t get_link_partner(SwitchState *s, const uint8_t *ports,
                                 uint8_t n, uint8_t *info)
{
    g_autofree uint8_t *in = g_malloc0(1 + n);
    size_t outlen = s->mb.payload_max;
    g_autofree uint8_t *out = g_malloc0(outlen);
    uint16_t rc;

    in[0] = n;
    memcpy(in + 1, ports, n);
    rc = switch_cmd(s, CXL_OP_GET_PBR_LINK_PARTNER, in, 1 + n,
                    out, &outlen);
    if (rc != CXL_MBOX_RC_SUCCESS) {
        return rc;
    }

    g_assert_cmpuint(outlen, ==, 4 + n * LPI_BLOCK_LEN);
    g_assert_cmpuint(out[0], ==, n);
    memcpy(info, out + 4, n * LPI_BLOCK_LEN);

    return rc;
}

/*
 * Check the Link Partner Info block @b of port @port, linked to port
 * @far_port of a PBR switch whose identity Identify (Table 8-216) reports
 * as @vid, @did, @ssvid, @ssid and @sn, with PID @pid and FMs registered
 * with UUIDs @primary and @secondary.
 */
static void check_link_partner(const uint8_t *b, uint8_t port,
                               uint8_t far_port, uint16_t pid, uint16_t vid,
                               uint16_t did, uint16_t ssvid, uint16_t ssid,
                               uint64_t sn, const uint8_t *primary,
                               const uint8_t *secondary)
{
    g_assert_cmpuint(b[0x00], ==, port);
    g_assert_cmpuint(b[0x01], ==, far_port);
    g_assert_cmphex(lduw_le_p(b + 0x02),
                    ==, pid | LPI_DEVICE_TYPE_SWITCH << 12);
    /* Link Partner ID, the first 16 bytes of the Identify response */
    g_assert_cmphex(lduw_le_p(b + 0x04), ==, vid);
    g_assert_cmphex(lduw_le_p(b + 0x06), ==, did);
    g_assert_cmphex(lduw_le_p(b + 0x08), ==, ssvid);
    g_assert_cmphex(lduw_le_p(b + 0x0a), ==, ssid);
    g_assert_cmphex(ldq_le_p(b + 0x0c), ==, sn);
    /* Standard FC VC List: VC0; UIO FC VC List: none */
    g_assert_cmphex(b[0x14], ==, 0x01);
    g_assert_cmphex(b[0x15], ==, 0x00);
    g_assert_cmpmem(b + 0x16, 0x10, primary, 0x10);
    g_assert_cmpmem(b + 0x26, 0x10, secondary, 0x10);
}

/*
 * The Link Partner Info of the Fabric Ports of the switch, from the
 * switches at the other end of their links, which no FM has claimed:
 * their ports have no PID, and no FM UUID is set. Each block reports the
 * port it is asked for, in order.
 */
static void test_pbr_link_partner(void)
{
    const uint8_t ports[] = { PBR0_FPORT2, PBR0_FPORT1 };
    uint8_t info[2 * LPI_BLOCK_LEN];
    SwitchState s;

    switch_boot(&s, QEMU_PBR_FABRIC_IDS);
    claim_primary(&s);

    g_assert_cmphex(get_link_partner(&s, ports, 2, info),
                    ==, CXL_MBOX_RC_SUCCESS);
    check_link_partner(info, PBR0_FPORT2, PBR2_FPORT0, CXL_PBR_PID_NONE,
                       USP_VENDOR_ID, USP_DEVICE_ID, 0, 0, PBR2_SN,
                       zero_uuid, zero_uuid);
    check_link_partner(info + LPI_BLOCK_LEN, PBR0_FPORT1, PBR1_FPORT0,
                       CXL_PBR_PID_NONE, PBR1_VID, PBR1_DID, PBR1_SSVID,
                       PBR1_SSID, PBR1_SN, zero_uuid, zero_uuid);

    /* No port */
    g_assert_cmphex(get_link_partner(&s, ports, 0, info),
                    ==, CXL_MBOX_RC_SUCCESS);

    switch_shutdown(&s);
}

/*
 * Get PBR Link Partner Info is Invalid Input for a port that is not a
 * Fabric Port, an edge port or a port the switch does not have, even
 * after a Fabric Port, and for more ports than a response fits.
 */
static void test_pbr_link_partner_invalid(void)
{
    const uint8_t edge[] = { PBR0_FPORT1, 0 };
    const uint8_t usp[] = { 2 };
    const uint8_t no_port[] = { PBR0_FPORT2 + 1 };
    uint8_t info[2 * LPI_BLOCK_LEN];
    g_autofree uint8_t *many = NULL;
    uint8_t in[3] = { 2, PBR0_FPORT1, PBR0_FPORT2 };
    size_t n;
    SwitchState s;

    switch_boot(&s, QEMU_PBR_FABRIC(""));
    claim_primary(&s);

    g_assert_cmphex(get_link_partner(&s, edge, ARRAY_SIZE(edge), info),
                    ==, CXL_MBOX_RC_INVALID_INPUT);
    g_assert_cmphex(get_link_partner(&s, usp, ARRAY_SIZE(usp), info),
                    ==, CXL_MBOX_RC_INVALID_INPUT);
    g_assert_cmphex(get_link_partner(&s, no_port, ARRAY_SIZE(no_port), info),
                    ==, CXL_MBOX_RC_INVALID_INPUT);

    /* One more port than the blocks that fit in a response */
    n = (s.mb.payload_max - 4) / LPI_BLOCK_LEN + 1;
    g_assert_cmpuint(n, <=, 255);
    many = g_malloc(n);
    memset(many, PBR0_FPORT1, n);
    g_assert_cmphex(get_link_partner(&s, many, n, NULL),
                    ==, CXL_MBOX_RC_INVALID_INPUT);

    /* The Port ID List must have Number of Ports ports */
    g_assert_cmphex(cxl_mbox_cmd(&s.mb, CXL_OP_GET_PBR_LINK_PARTNER,
                                 in, 2, NULL, NULL),
                    ==, CXL_MBOX_RC_INVALID_PAYLOAD_LEN);
    g_assert_cmphex(cxl_mbox_cmd(&s.mb, CXL_OP_GET_PBR_LINK_PARTNER,
                                 in, 0, NULL, NULL),
                    ==, CXL_MBOX_RC_INVALID_PAYLOAD_LEN);

    switch_shutdown(&s);
}

/*
 * Two PBR switches that a host sees, each with its upstream port below a
 * root port and its Switch Mailbox CCI, linked by their Fabric Ports:
 * port 8 of pbr0, as in QEMU_PBR_SWITCH_FMAPI(), and port 1 of pbr1,
 * whose upstream port is port 0.
 */
#define PBR1_USP_PORT       0
#define PBR1_FPORT          1
#define SWCCI0_DEVFN        QPCI_DEVFN(0x5, 0)
#define SWCCI1_DEVFN        QPCI_DEVFN(0x6, 0)
#define QEMU_PBR_TWO_HOSTS \
    QEMU_PBR_SWITCH_FMAPI("") " " \
    QEMU_PBR_SWITCH1_DEV PBR1_IDS ",x-mailbox-fmapi=on " \
    "-device cxl-rp,id=rp1,bus=cxl.1,port=1,chassis=0,slot=3 " \
    "-device cxl-upstream,id=us1,bus=rp1,port=" stringify(PBR1_USP_PORT) \
    ",sn=0x1235,pbr-switch=pbr1 " \
    "-device cxl-switch-mailbox-cci,id=swcci1,bus=pcie.0,addr=0x6," \
    "target=us1 " \
    QEMU_PBR_LINK("isl0", "pbr0", PBR0_FPORT1, "pbr1", PBR1_FPORT)

/* The targets of pbr1, by Target ID */
#define PBR1_TARGET_USP                 0
#define PBR1_TARGET_FPORT               1

/*
 * The Link Partner Info of a port follows the switch at the other end of
 * its link as the FM manages that switch, here through its own Switch
 * Mailbox CCI: the PID the FM assigns its Fabric Port, the sending port's
 * PID (CXL r4.0 Section 7.7.11.5.1, PBR design, section 17, S18), and
 * the UUIDs of the FMs that register with it. The other end sees the
 * same of this switch.
 */
static void test_pbr_link_partner_live(void)
{
    const PIDAssignment fport[] = { { PID_A, PBR1_TARGET_FPORT, 0 } };
    const uint8_t port0[] = { PBR0_FPORT1 };
    const uint8_t port1[] = { PBR1_FPORT };
    uint8_t info[LPI_BLOCK_LEN];
    SwitchState s0 = {}, s1 = {};

    s0.qs = qtest_pc_boot("%s", QEMU_PBR_TWO_HOSTS);
    s1.qs = s0.qs;
    cxl_mbox_init_at(&s0.mb, s0.qs->pcibus, SWCCI0_DEVFN, SWCCI_BAR);
    cxl_mbox_init_at(&s1.mb, s1.qs->pcibus, SWCCI1_DEVFN, SWCCI_BAR);

    claim_primary(&s0);
    g_assert_cmphex(get_link_partner(&s0, port0, 1, info),
                    ==, CXL_MBOX_RC_SUCCESS);
    check_link_partner(info, PBR0_FPORT1, PBR1_FPORT, CXL_PBR_PID_NONE,
                       PBR1_VID, PBR1_DID, PBR1_SSVID, PBR1_SSID, PBR1_SN,
                       zero_uuid, zero_uuid);

    /* The FM claims pbr1 and assigns its Fabric Port a PID */
    g_assert_cmphex(claim(&s1, CLAIM_REGISTER_PRIMARY, FM_P_PID, fm_p_uuid,
                          SW_PID2), ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmphex(claim(&s1, CLAIM_REGISTER_SECONDARY, FM_S_PID, fm_s_uuid,
                          0), ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmphex(configure_pids(&s1, PID_ASSIGN, fport,
                                   ARRAY_SIZE(fport)),
                    ==, CXL_MBOX_RC_SUCCESS);

    g_assert_cmphex(get_link_partner(&s0, port0, 1, info),
                    ==, CXL_MBOX_RC_SUCCESS);
    check_link_partner(info, PBR0_FPORT1, PBR1_FPORT, PID_A,
                       PBR1_VID, PBR1_DID, PBR1_SSVID, PBR1_SSID, PBR1_SN,
                       fm_p_uuid, fm_s_uuid);

    /* pbr0's Fabric Port has no PID, and pbr0 only a primary FM */
    g_assert_cmphex(get_link_partner(&s1, port1, 1, info),
                    ==, CXL_MBOX_RC_SUCCESS);
    check_link_partner(info, PBR1_FPORT, PBR0_FPORT1, CXL_PBR_PID_NONE,
                       USP_VENDOR_ID, USP_DEVICE_ID, 0, 0, PBR_SN,
                       fm_p_uuid, zero_uuid);

    /* Clearing the PID is seen too, and machine reset clears all */
    g_assert_cmphex(configure_pids(&s1, PID_CLEAR, fport,
                                   ARRAY_SIZE(fport)),
                    ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmphex(get_link_partner(&s0, port0, 1, info),
                    ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmphex(lduw_le_p(info + 0x02), ==, CXL_PBR_PID_NONE);

    cxl_mbox_uninit(&s0.mb);
    cxl_mbox_uninit(&s1.mb);
    qtest_system_reset(s0.qs->qts);
    cxl_mbox_init_at(&s0.mb, s0.qs->pcibus, SWCCI0_DEVFN, SWCCI_BAR);
    cxl_mbox_init_at(&s1.mb, s1.qs->pcibus, SWCCI1_DEVFN, SWCCI_BAR);
    claim_primary(&s0);
    g_assert_cmphex(get_link_partner(&s0, port0, 1, info),
                    ==, CXL_MBOX_RC_SUCCESS);
    check_link_partner(info, PBR0_FPORT1, PBR1_FPORT, CXL_PBR_PID_NONE,
                       PBR1_VID, PBR1_DID, PBR1_SSVID, PBR1_SSID, PBR1_SN,
                       zero_uuid, zero_uuid);

    cxl_mbox_uninit(&s1.mb);
    switch_shutdown(&s0);
}

/*
 * The PIDs of the Fabric Ports are migrated with those of the other
 * targets, and the destination, built with the same links, has the same
 * targets.
 */
static void test_pbr_link_migrate(void)
{
    const PIDAssignment pids[] = {
        { PID_A, TARGET_FPORT1, 0 },
        { PID_A, TARGET_FPORT2, 0 },
        { PID_B, TARGET_DSP1, 0 },
    };
    const uint16_t want[] = {
        CXL_PBR_PID_NONE, PID_B, CXL_PBR_PID_NONE, PID_A, PID_A,
    };
    uint16_t pid[5];
    SwitchState src = {}, dst = {};

    switch_boot(&src, QEMU_PBR_FABRIC(""));
    claim_primary(&src);
    g_assert_cmphex(configure_pids(&src, PID_ASSIGN, pids, ARRAY_SIZE(pids)),
                    ==, CXL_MBOX_RC_SUCCESS);

    switch_migrate(&src, &dst, QEMU_PBR_FABRIC(""));

    check_pbr(&dst, SW_PID, FM_P_PID, fm_p_uuid, CXL_PBR_PID_NONE,
              zero_uuid);
    get_fabric_target_pids(&dst, pid);
    g_assert_cmpmem(pid, sizeof(pid), want, sizeof(want));
    switch_shutdown(&dst);
}

/* Fabric Crawl Out, CXL r4.0 Section 7.7.13.2, Table 7-115: Target Type */
#define CRAWL_PORT                      0x0
#define CRAWL_PID                       0x1
#define CRAWL(type, target) { CXL_OP_FABRIC_CRAWL_OUT, type, target }

#define CXL_OP_GET_RESPONSE_MSG_LIMIT   0x0003

/* The switch that @s reaches through the @n tunnelling commands @via */
static SwitchState switch_via(const SwitchState *s, const QCXLTunnel *via,
                              int n)
{
    SwitchState r = *s;

    r.via = via;
    r.nvia = n;
    return r;
}

#define SWITCH_VIA(s, via) switch_via(s, via, ARRAY_SIZE(via))

/*
 * Send @opcode, with no payload, through the @n tunnelling commands @via.
 * Returns the return code, and in *@level the depth, as
 * cxl_mbox_tunnel_via().
 */
static uint16_t tunnel_rc(SwitchState *s, const QCXLTunnel *via, int n,
                          uint16_t opcode, int *level)
{
    return cxl_mbox_tunnel_via(&s->mb, via, n, opcode, NULL, 0, NULL, NULL,
                               level);
}

/* Check that Identify on the switch @r reaches reports serial number @sn */
static void check_identify_sn(SwitchState *r, uint64_t sn)
{
    uint8_t out[0x12];
    size_t outlen = sizeof(out);

    g_assert_cmphex(switch_cmd(r, CXL_OP_IDENTIFY, NULL, 0, out, &outlen),
                    ==, CXL_MBOX_RC_SUCCESS);
    check_identify(out, outlen, USP_VENDOR_ID, sn, 0x0 /* Switch */);
}

/* Claim the switch @r reaches as FM P, assigning it @pid */
static void claim_remote(SwitchState *r, uint16_t pid)
{
    g_assert_cmphex(claim(r, CLAIM_REGISTER_PRIMARY, FM_P_PID, fm_p_uuid,
                          pid), ==, CXL_MBOX_RC_SUCCESS);
    check_pbr(r, pid, FM_P_PID, fm_p_uuid, CXL_PBR_PID_NONE, zero_uuid);
}

/*
 * Fabric Crawl Out by port (CXL r4.0 Section 7.7.13.2) carries a command
 * out a Fabric Port to the MCTP-based CCI of the switch at the other end
 * of its link, which has no PID yet: Identify there reports that switch,
 * not the upstream port of the switch that sends it, with the largest
 * response that fits in that of Fabric Crawl Out.
 */
static void test_pbr_crawl_port(void)
{
    const QCXLTunnel pbr1[] = { CRAWL(CRAWL_PORT, PBR0_FPORT1) };
    const QCXLTunnel pbr2[] = { CRAWL(CRAWL_PORT, PBR0_FPORT2) };
    /* Bits[7:4] of Target Type and Bits[15:8] of a port are reserved */
    const QCXLTunnel rsvd[] = { CRAWL(0xf0 | CRAWL_PORT,
                                      0xff00 | PBR0_FPORT1) };
    uint8_t out[0x12];
    size_t outlen = sizeof(out);
    SwitchState s, r;

    switch_boot(&s, QEMU_PBR_FABRIC(""));
    claim_primary(&s);

    r = SWITCH_VIA(&s, pbr1);
    g_assert_cmphex(switch_cmd(&r, CXL_OP_IDENTIFY, NULL, 0, out, &outlen),
                    ==, CXL_MBOX_RC_SUCCESS);
    check_identify(out, outlen, USP_VENDOR_ID, PBR1_SN, 0x0 /* Switch */);
    /* Maximum Supported Message Size: 2^10 bytes */
    g_assert_cmpuint(out[0x10], ==, 10);
    check_unclaimed(&r);

    r = SWITCH_VIA(&s, pbr2);
    check_identify_sn(&r, PBR2_SN);
    r = SWITCH_VIA(&s, rsvd);
    check_identify_sn(&r, PBR1_SN);

    /* The switch sending it is left as it was */
    check_pbr(&s, SW_PID, FM_P_PID, fm_p_uuid, CXL_PBR_PID_NONE, zero_uuid);

    switch_shutdown(&s);
}

/*
 * Fabric Crawl Out fails with Invalid Input for a port the switch does
 * not have (CXL r4.0 Section 7.7.13.2). Its valid targets are PBR switch
 * ports and PBR devices: an edge port, whose far end is no PBR component,
 * is Invalid Input as well (PBR design, section 17, S13), as is a
 * reserved Target Type. The request is checked as the Tunnel Management
 * Command checks its own.
 */
static void test_pbr_crawl_port_invalid(void)
{
    const uint16_t ports[] = { 0, 1, 2, PBR0_FPORT2 + 1, 0xff };
    uint8_t in[6 + CXL_CCI_MSG_HDR_LEN + 4] = { 0 };
    uint8_t *msg = in + 6;
    SwitchState s;
    int i, level;

    switch_boot(&s, QEMU_PBR_FABRIC(""));
    claim_primary(&s);

    for (i = 0; i < ARRAY_SIZE(ports); i++) {
        const QCXLTunnel via[] = { CRAWL(CRAWL_PORT, ports[i]) };

        g_assert_cmphex(tunnel_rc(&s, via, 1, CXL_OP_IDENTIFY, &level),
                        ==, CXL_MBOX_RC_INVALID_INPUT);
        g_assert_cmpint(level, ==, 0);
    }
    for (i = 2; i < 0x10; i++) {
        const QCXLTunnel via[] = { CRAWL(i, PBR0_FPORT1) };

        g_assert_cmphex(tunnel_rc(&s, via, 1, CXL_OP_IDENTIFY, &level),
                        ==, CXL_MBOX_RC_INVALID_INPUT);
        g_assert_cmpint(level, ==, 0);
    }

    /* Identify out port 8, with Command Size and lengths to vary */
    stw_le_p(in + 0, PBR0_FPORT1);
    in[2] = CRAWL_PORT;
    stw_le_p(in + 4, CXL_CCI_MSG_HDR_LEN);
    stw_le_p(msg + 3, CXL_OP_IDENTIFY);
    g_assert_cmphex(cxl_mbox_cmd(&s.mb, CXL_OP_FABRIC_CRAWL_OUT, in,
                                 6 + CXL_CCI_MSG_HDR_LEN, NULL, NULL),
                    ==, CXL_MBOX_RC_SUCCESS);
    /* No room for the message header */
    g_assert_cmphex(cxl_mbox_cmd(&s.mb, CXL_OP_FABRIC_CRAWL_OUT, in,
                                 6 + CXL_CCI_MSG_HDR_LEN - 1, NULL, NULL),
                    ==, CXL_MBOX_RC_INVALID_PAYLOAD_LEN);
    /* Command Size larger than the message */
    stw_le_p(in + 4, CXL_CCI_MSG_HDR_LEN + 4);
    g_assert_cmphex(cxl_mbox_cmd(&s.mb, CXL_OP_FABRIC_CRAWL_OUT, in,
                                 6 + CXL_CCI_MSG_HDR_LEN, NULL, NULL),
                    ==, CXL_MBOX_RC_INVALID_PAYLOAD_LEN);
    /* Message Payload Length larger than the message */
    stw_le_p(in + 4, CXL_CCI_MSG_HDR_LEN);
    st24_le_p(msg + 5, 4);
    g_assert_cmphex(cxl_mbox_cmd(&s.mb, CXL_OP_FABRIC_CRAWL_OUT, in,
                                 6 + CXL_CCI_MSG_HDR_LEN, NULL, NULL),
                    ==, CXL_MBOX_RC_INVALID_PAYLOAD_LEN);
    /* A response rather than a request */
    st24_le_p(msg + 5, 0);
    msg[0] = 1;
    g_assert_cmphex(cxl_mbox_cmd(&s.mb, CXL_OP_FABRIC_CRAWL_OUT, in,
                                 6 + CXL_CCI_MSG_HDR_LEN, NULL, NULL),
                    ==, CXL_MBOX_RC_INVALID_INPUT);

    switch_shutdown(&s);
}

/*
 * A crawled-out request comes from the FM that sent the Fabric Crawl Out,
 * as if from its PID (PBR design, section 17, S20): the switch it reaches
 * gates it for that FM (CXL r4.0 Section 7.7.12.2), and Claim Ownership
 * there takes that FM as the requester. pbr1 is registered to FM S by FM
 * P, so it then refuses FM P what pbr2, registered to FM P, accepts.
 */
static void test_pbr_crawl_claim(void)
{
    const QCXLTunnel pbr1[] = { CRAWL(CRAWL_PORT, PBR0_FPORT1) };
    const QCXLTunnel pbr2[] = { CRAWL(CRAWL_PORT, PBR0_FPORT2) };
    uint8_t out[0x0c];
    size_t outlen = sizeof(out);
    SwitchState s, r1, r2;

    switch_boot(&s, QEMU_PBR_FABRIC(""));
    claim_primary(&s);
    r1 = SWITCH_VIA(&s, pbr1);
    r2 = SWITCH_VIA(&s, pbr2);

    /* Unclaimed, pbr1 accepts only the five commands */
    g_assert_cmphex(switch_cmd(&r1, CXL_OP_IDENTIFY_PBR_SWITCH, NULL, 0,
                               out, &outlen), ==, CXL_MBOX_RC_UNSUPPORTED);

    g_assert_cmphex(claim(&r1, CLAIM_REGISTER_PRIMARY, FM_S_PID, fm_s_uuid,
                          SW_PID2), ==, CXL_MBOX_RC_SUCCESS);
    check_pbr(&r1, SW_PID2, FM_S_PID, fm_s_uuid, CXL_PBR_PID_NONE,
              zero_uuid);
    g_assert_cmphex(switch_cmd(&r1, CXL_OP_IDENTIFY_PBR_SWITCH, NULL, 0,
                               out, &outlen), ==, CXL_MBOX_RC_UNSUPPORTED);
    g_assert_cmphex(claim(&r1, CLAIM_UPDATE_PID, 0, NULL, PID_A),
                    ==, CXL_MBOX_RC_INVALID_INPUT);
    g_assert_cmphex(claim(&r1, CLAIM_PROMOTE_SECONDARY, 0, NULL, 0),
                    ==, CXL_MBOX_RC_INVALID_INPUT);

    claim_remote(&r2, SW_PID2);
    g_assert_cmphex(switch_cmd(&r2, CXL_OP_IDENTIFY_PBR_SWITCH, NULL, 0,
                               out, &outlen), ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmphex(claim(&r2, CLAIM_UPDATE_PID, 0, NULL, PID_A),
                    ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmphex(claim(&r2, CLAIM_REGISTER_SECONDARY, FM_S_PID,
                          fm_s_uuid, 0), ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmphex(claim(&r2, CLAIM_PROMOTE_SECONDARY, 0, NULL, 0),
                    ==, CXL_MBOX_RC_INVALID_INPUT);
    check_pbr(&r2, PID_A, FM_P_PID, fm_p_uuid, FM_S_PID, fm_s_uuid);

    check_pbr(&s, SW_PID, FM_P_PID, fm_p_uuid, CXL_PBR_PID_NONE, zero_uuid);

    switch_shutdown(&s);
}

/*
 * Configure PID Assignment, crawled out to pbr1, assigns the PID of its
 * Fabric Port linked to the switch, which Get PBR Link Partner Info on
 * the switch then reports (CXL r4.0 Section 7.7.11.5.1, PBR design,
 * section 17, S18).
 */
static void test_pbr_crawl_link_partner(void)
{
    const QCXLTunnel pbr1[] = { CRAWL(CRAWL_PORT, PBR0_FPORT1) };
    const PIDAssignment fport[] = { { PID_A, 0 /* port 0 */, 0 } };
    const uint8_t port[] = { PBR0_FPORT1 };
    uint8_t info[LPI_BLOCK_LEN];
    SwitchState s, r;

    switch_boot(&s, QEMU_PBR_FABRIC(""));
    claim_primary(&s);
    r = SWITCH_VIA(&s, pbr1);

    claim_remote(&r, SW_PID2);
    g_assert_cmphex(configure_pids(&r, PID_ASSIGN, fport, ARRAY_SIZE(fport)),
                    ==, CXL_MBOX_RC_SUCCESS);

    g_assert_cmphex(get_link_partner(&s, port, 1, info),
                    ==, CXL_MBOX_RC_SUCCESS);
    check_link_partner(info, PBR0_FPORT1, PBR1_FPORT0, PID_A, USP_VENDOR_ID,
                       USP_DEVICE_ID, 0, 0, PBR1_SN, fm_p_uuid, zero_uuid);

    switch_shutdown(&s);
}

/*
 * Fabric Crawl Out may carry another (CXL r4.0 Section 7.7.13.2, Figure
 * 7-56), but a request with more than two layers of tunnelling is
 * terminated with Unsupported, whatever its target. The second layer is
 * itself a Fabric Crawl Out, accepted only from the primary FM of the
 * switch it reaches.
 */
static void test_pbr_crawl_layers(void)
{
    const QCXLTunnel pbr1[] = { CRAWL(CRAWL_PORT, PBR0_FPORT1) };
    const QCXLTunnel pbr2[] = { CRAWL(CRAWL_PORT, PBR0_FPORT2) };
    const QCXLTunnel two[] = {
        CRAWL(CRAWL_PORT, PBR0_FPORT1), CRAWL(CRAWL_PORT, PBR1_FPORT2),
    };
    const QCXLTunnel three[] = {
        CRAWL(CRAWL_PORT, PBR0_FPORT1), CRAWL(CRAWL_PORT, PBR1_FPORT2),
        CRAWL(CRAWL_PORT, PBR2_FPORT0),
    };
    const QCXLTunnel three_bad[] = {
        CRAWL(CRAWL_PORT, PBR0_FPORT1), CRAWL(CRAWL_PORT, PBR1_FPORT2),
        CRAWL(CRAWL_PORT, 0x99),
    };
    SwitchState s, r;
    PBRIdentify id;
    int level;

    switch_boot(&s, QEMU_PBR_FABRIC(""));
    claim_primary(&s);

    /* pbr1 accepts Fabric Crawl Out only once claimed */
    g_assert_cmphex(tunnel_rc(&s, two, ARRAY_SIZE(two), CXL_OP_IDENTIFY,
                              &level), ==, CXL_MBOX_RC_UNSUPPORTED);
    g_assert_cmpint(level, ==, 1);

    r = SWITCH_VIA(&s, pbr1);
    claim_remote(&r, PID_A);
    r = SWITCH_VIA(&s, pbr2);
    claim_remote(&r, PID_B);

    r = SWITCH_VIA(&s, two);
    identify_pbr(&r, &id);
    g_assert_cmphex(id.pid, ==, PID_B);
    check_identify_sn(&r, PBR2_SN);

    g_assert_cmphex(tunnel_rc(&s, three, ARRAY_SIZE(three), CXL_OP_IDENTIFY,
                              &level), ==, CXL_MBOX_RC_UNSUPPORTED);
    g_assert_cmpint(level, ==, 2);
    g_assert_cmphex(tunnel_rc(&s, three_bad, ARRAY_SIZE(three_bad),
                              CXL_OP_IDENTIFY, &level),
                    ==, CXL_MBOX_RC_UNSUPPORTED);
    g_assert_cmpint(level, ==, 2);

    switch_shutdown(&s);
}

/*
 * A crawled-out response must fit in that of Fabric Crawl Out: the CCI it
 * reaches returns no more than a response that fits, of a power of 2
 * bytes, with its CCI message header (CXL r4.0 Table 7-116), and no more
 * than its own maximum. Get DRT returns as many entries as fit (8 bytes,
 * then 2 per entry). Set Response Message Limit, crawled out, sets that
 * maximum for good.
 */
static void test_pbr_crawl_response_size(void)
{
    const QCXLTunnel pbr2[] = { CRAWL(CRAWL_PORT, PBR0_FPORT2) };
    const QCXLTunnel two[] = {
        CRAWL(CRAWL_PORT, PBR0_FPORT1), CRAWL(CRAWL_PORT, PBR1_FPORT2),
    };
    const QCXLTunnel pbr1[] = { CRAWL(CRAWL_PORT, PBR0_FPORT1) };
    g_autofree DRTEntry *e = g_new0(DRTEntry, DRT_ENTRIES);
    uint8_t limit = 8;
    size_t outlen = 1;
    SwitchState s, r;
    uint16_t n;
    uint8_t rgt;

    switch_boot(&s, QEMU_PBR_FABRIC(""));
    claim_primary(&s);
    r = SWITCH_VIA(&s, pbr1);
    claim_remote(&r, PID_A);
    r = SWITCH_VIA(&s, pbr2);
    claim_remote(&r, PID_B);

    /* The mailbox has 2^11 bytes, pbr2 at most 2^10 */
    g_assert_cmphex(get_drt(&r, 0, 0, DRT_ENTRIES, e, &n, &rgt),
                    ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmpuint(n, ==, (1024 - 8) / 2);

    /* pbr1 has 2^10 bytes, which leaves 2^9 for pbr2 */
    r = SWITCH_VIA(&s, two);
    g_assert_cmphex(get_drt(&r, 0, 0, DRT_ENTRIES, e, &n, &rgt),
                    ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmpuint(n, ==, (512 - 8) / 2);

    /* That was for the one request */
    r = SWITCH_VIA(&s, pbr2);
    g_assert_cmphex(get_drt(&r, 0, 0, DRT_ENTRIES, e, &n, &rgt),
                    ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmpuint(n, ==, (1024 - 8) / 2);

    g_assert_cmphex(switch_cmd(&r, CXL_OP_SET_RESPONSE_MSG_LIMIT, &limit, 1,
                               NULL, NULL), ==, CXL_MBOX_RC_SUCCESS);
    limit = 0;
    g_assert_cmphex(switch_cmd(&r, CXL_OP_GET_RESPONSE_MSG_LIMIT, NULL, 0,
                               &limit, &outlen), ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmpuint(limit, ==, 8);
    g_assert_cmphex(get_drt(&r, 0, 0, DRT_ENTRIES, e, &n, &rgt),
                    ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmpuint(n, ==, (256 - 8) / 2);

    switch_shutdown(&s);
}

/*
 * The MCTP-based CCI of a PBR switch reports a Maximum Supported Message
 * Size of 2^10 bytes, and returns Invalid Payload Length for a request
 * with a longer payload (CXL r4.0 Table 8-216): a crawled-out Set DRT of
 * 6 + 2 * 509 bytes is processed, one of 6 + 2 * 510 is not. Two layers
 * down, pbr2 has 2^9 bytes, as its Identify reports there.
 */
static void test_pbr_crawl_request_size(void)
{
    const QCXLTunnel pbr1[] = { CRAWL(CRAWL_PORT, PBR0_FPORT1) };
    const QCXLTunnel pbr2[] = { CRAWL(CRAWL_PORT, PBR0_FPORT2) };
    const QCXLTunnel two[] = {
        CRAWL(CRAWL_PORT, PBR0_FPORT1), CRAWL(CRAWL_PORT, PBR1_FPORT2),
    };
    g_autofree DRTEntry *e = g_new0(DRTEntry, 510);
    uint8_t out[0x12];
    size_t outlen = sizeof(out);
    SwitchState s, r;

    switch_boot(&s, QEMU_PBR_FABRIC(""));
    claim_primary(&s);
    r = SWITCH_VIA(&s, pbr1);
    claim_remote(&r, PID_A);
    r = SWITCH_VIA(&s, pbr2);
    claim_remote(&r, PID_B);

    r = SWITCH_VIA(&s, pbr1);
    g_assert_cmphex(set_drt(&r, 0, 0, e, 509), ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmphex(set_drt(&r, 0, 0, e, 510),
                    ==, CXL_MBOX_RC_INVALID_PAYLOAD_LEN);

    r = SWITCH_VIA(&s, two);
    g_assert_cmphex(switch_cmd(&r, CXL_OP_IDENTIFY, NULL, 0, out, &outlen),
                    ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmpuint(out[0x10], ==, 9);
    g_assert_cmphex(set_drt(&r, 0, 0, e, 253), ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmphex(set_drt(&r, 0, 0, e, 254),
                    ==, CXL_MBOX_RC_INVALID_PAYLOAD_LEN);

    switch_shutdown(&s);
}

/*
 * Identify Switch Device on a switch that no host sees, which has no
 * upstream port: Number of VCSs is the number it supports (CXL r4.0 Table
 * 7-18), none of which is active.
 */
static void test_pbr_crawl_identify_switch_device(void)
{
    const QCXLTunnel pbr1[] = { CRAWL(CRAWL_PORT, PBR0_FPORT1) };
    uint8_t out[0x49];
    size_t outlen = sizeof(out);
    SwitchState s, r;

    switch_boot(&s, QEMU_PBR_FABRIC(""));
    claim_primary(&s);
    r = SWITCH_VIA(&s, pbr1);
    claim_remote(&r, PID_A);

    g_assert_cmphex(switch_cmd(&r, CXL_OP_IDENTIFY_SWITCH_DEVICE, NULL, 0,
                               out, &outlen), ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmpuint(outlen, ==, sizeof(out));
    /* Two Fabric Ports */
    g_assert_cmpuint(out[0x2], ==, 2);
    g_assert_cmpuint(out[0x3], ==, PBR_MAX_VCS);
    g_assert_cmphex(out[0x24], ==, 0);
    g_assert_cmpuint(lduw_le_p(out + 0x44), ==, 0);

    switch_shutdown(&s);
}

/*
 * As QEMU_PBR_TWO_HOSTS, with the Switch Mailbox CCI of pbr1 taken to be
 * used by FM S
 */
#define QEMU_PBR_TWO_HOSTS_FM_S \
    QEMU_PBR_TWO_HOSTS " -set device.swcci1.x-ingress-fm-pid=" \
    stringify(FM_S_PID)

/*
 * FM P claims pbr1 by Fabric Crawl Out from pbr0, and registers FM S, the
 * FM of the Switch Mailbox CCI of pbr1, as its secondary FM. FM S
 * promotes itself to primary FM through that CCI, after which pbr1
 * refuses FM P what it accepts from FM S. Claiming pbr1 by Fabric Crawl
 * Out did not make FM P the FM of that CCI.
 */
static void test_pbr_crawl_promote(void)
{
    const QCXLTunnel pbr1[] = { CRAWL(CRAWL_PORT, PBR0_FPORT1) };
    uint8_t out[0x0c];
    size_t outlen = sizeof(out);
    SwitchState s0 = {}, s1 = {}, r;

    s0.qs = qtest_pc_boot("%s", QEMU_PBR_TWO_HOSTS_FM_S);
    s1.qs = s0.qs;
    cxl_mbox_init_at(&s0.mb, s0.qs->pcibus, SWCCI0_DEVFN, SWCCI_BAR);
    cxl_mbox_init_at(&s1.mb, s1.qs->pcibus, SWCCI1_DEVFN, SWCCI_BAR);
    claim_primary(&s0);
    r = SWITCH_VIA(&s0, pbr1);

    claim_remote(&r, SW_PID2);
    g_assert_cmphex(switch_cmd(&s1, CXL_OP_IDENTIFY_PBR_SWITCH, NULL, 0,
                               out, &outlen), ==, CXL_MBOX_RC_UNSUPPORTED);
    g_assert_cmphex(claim(&r, CLAIM_REGISTER_SECONDARY, FM_S_PID, fm_s_uuid,
                          0), ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmphex(claim(&r, CLAIM_PROMOTE_SECONDARY, 0, NULL, 0),
                    ==, CXL_MBOX_RC_INVALID_INPUT);

    g_assert_cmphex(claim(&s1, CLAIM_PROMOTE_SECONDARY, 0, NULL, 0),
                    ==, CXL_MBOX_RC_SUCCESS);
    check_pbr(&s1, SW_PID2, FM_S_PID, fm_s_uuid, CXL_PBR_PID_NONE,
              zero_uuid);
    g_assert_cmphex(switch_cmd(&s1, CXL_OP_IDENTIFY_PBR_SWITCH, NULL, 0,
                               out, &outlen), ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmphex(switch_cmd(&r, CXL_OP_IDENTIFY_PBR_SWITCH, NULL, 0,
                               out, &outlen), ==, CXL_MBOX_RC_UNSUPPORTED);

    cxl_mbox_uninit(&s1.mb);
    switch_shutdown(&s0);
}

/* Set entry @pid of DRT @drt of the switch @r reaches to route to @port */
static void route(SwitchState *r, uint8_t drt, uint16_t pid, uint8_t port)
{
    const DRTEntry e[] = { { DRT_PORT, port } };

    g_assert_cmphex(set_drt(r, drt, pid, e, 1), ==, CXL_MBOX_RC_SUCCESS);
}

/*
 * Fabric Crawl Out by PID (CXL r4.0 Section 7.7.13.2): the switch finds
 * the egress port in its DRT, and fails with Invalid Input for a PID with
 * no valid entry there. The PID of the switch itself is that of its own
 * MCTP-based CCI. An entry routing out an edge port is Invalid Input, as
 * for a crawl out of the port (PBR design, section 17, S13), and so is
 * PID FFFh, which is reserved (CXL r4.0 Section 7.7.6.5). The DRT is
 * what routes: once PID_A moves from pbr1 to pbr2, and its entry with
 * it, PID_A reaches pbr2.
 */
static void test_pbr_crawl_pid(void)
{
    const QCXLTunnel self[] = { CRAWL(CRAWL_PID, SW_PID) };
    const QCXLTunnel pid_a[] = { CRAWL(CRAWL_PID, PID_A) };
    const QCXLTunnel none[] = { CRAWL(CRAWL_PID, CXL_PBR_PID_NONE) };
    /* Bits[15:12] of a PID are reserved */
    const QCXLTunnel rsvd[] = { CRAWL(CRAWL_PID, 0xf000 | PID_A) };
    const QCXLTunnel pbr1[] = { CRAWL(CRAWL_PORT, PBR0_FPORT1) };
    const QCXLTunnel pbr2[] = { CRAWL(CRAWL_PORT, PBR0_FPORT2) };
    SwitchState s, r;
    int level;

    switch_boot(&s, QEMU_PBR_FABRIC(""));
    claim_primary(&s);

    /* The CCI of the switch that is no function of its upstream port */
    r = SWITCH_VIA(&s, self);
    check_identify_sn(&r, PBR_SN);
    g_assert_cmphex(tunnel_rc(&s, none, 1, CXL_OP_IDENTIFY, &level),
                    ==, CXL_MBOX_RC_INVALID_INPUT);
    g_assert_cmpint(level, ==, 0);

    r = SWITCH_VIA(&s, pbr1);
    claim_remote(&r, PID_A);
    g_assert_cmphex(tunnel_rc(&s, pid_a, 1, CXL_OP_IDENTIFY, &level),
                    ==, CXL_MBOX_RC_INVALID_INPUT);
    g_assert_cmpint(level, ==, 0);

    route(&s, 0, PID_A, PBR0_FPORT1);
    r = SWITCH_VIA(&s, pid_a);
    check_identify_sn(&r, PBR1_SN);
    check_pbr(&r, PID_A, FM_P_PID, fm_p_uuid, CXL_PBR_PID_NONE, zero_uuid);
    r = SWITCH_VIA(&s, rsvd);
    check_identify_sn(&r, PBR1_SN);

    /* Out an edge port, or the upstream port */
    route(&s, 0, PID_A, 0);
    g_assert_cmphex(tunnel_rc(&s, pid_a, 1, CXL_OP_IDENTIFY, &level),
                    ==, CXL_MBOX_RC_INVALID_INPUT);
    g_assert_cmpint(level, ==, 0);
    route(&s, 0, PID_A, 2);
    g_assert_cmphex(tunnel_rc(&s, pid_a, 1, CXL_OP_IDENTIFY, &level),
                    ==, CXL_MBOX_RC_INVALID_INPUT);
    g_assert_cmpint(level, ==, 0);

    /* PID_A moves to pbr2 */
    r = SWITCH_VIA(&s, pbr1);
    g_assert_cmphex(claim(&r, CLAIM_UPDATE_PID, 0, NULL, PID_B),
                    ==, CXL_MBOX_RC_SUCCESS);
    r = SWITCH_VIA(&s, pbr2);
    claim_remote(&r, PID_A);
    route(&s, 0, PID_A, PBR0_FPORT2);
    r = SWITCH_VIA(&s, pid_a);
    check_identify_sn(&r, PBR2_SN);

    switch_shutdown(&s);
}

/*
 * A switch that a crawled-out request reaches, but not as its target,
 * routes it on with the DRT of the port it arrived on. Where it cannot,
 * the request is dropped (CXL r4.0 Section 7.7.12.6.3), and Fabric Crawl
 * Out fails with Internal Error: for no valid DRT entry, an entry routing
 * out an edge port, or a loop, which ends when the request has crossed
 * as many links as QEMU allows.
 */
static void test_pbr_crawl_pid_hops(void)
{
    const QCXLTunnel pbr1[] = { CRAWL(CRAWL_PORT, PBR0_FPORT1) };
    const QCXLTunnel pbr2[] = { CRAWL(CRAWL_PORT, PBR0_FPORT2) };
    const QCXLTunnel pid_b[] = { CRAWL(CRAWL_PID, PID_B) };
    const QCXLTunnel pid_c[] = { CRAWL(CRAWL_PID, PID_C) };
    /* Figure 7-56: by PID to pbr1, then out its port to pbr2 */
    const QCXLTunnel two[] = {
        CRAWL(CRAWL_PID, PID_A), CRAWL(CRAWL_PORT, PBR1_FPORT2),
    };
    SwitchState s, r1, r2, r;
    PBRIdentify id;
    int level;

    switch_boot(&s, QEMU_PBR_FABRIC(""));
    claim_primary(&s);
    r1 = SWITCH_VIA(&s, pbr1);
    claim_remote(&r1, PID_A);
    r2 = SWITCH_VIA(&s, pbr2);
    claim_remote(&r2, PID_B);

    /* To pbr2 through pbr1 */
    route(&s, 0, PID_B, PBR0_FPORT1);
    route(&r1, 0, PID_B, PBR1_FPORT2);
    r = SWITCH_VIA(&s, pid_b);
    check_identify_sn(&r, PBR2_SN);

    route(&s, 0, PID_A, PBR0_FPORT1);
    r = SWITCH_VIA(&s, two);
    identify_pbr(&r, &id);
    g_assert_cmphex(id.pid, ==, PID_B);

    /* No DRT entry on pbr1 */
    route(&s, 0, PID_C, PBR0_FPORT1);
    g_assert_cmphex(tunnel_rc(&s, pid_c, 1, CXL_OP_IDENTIFY, &level),
                    ==, CXL_MBOX_RC_INTERNAL_ERROR);
    g_assert_cmpint(level, ==, 0);

    /* pbr1 and pbr2 send PID_C to each other */
    route(&r1, 0, PID_C, PBR1_FPORT2);
    route(&r2, 0, PID_C, PBR2_FPORT1);
    g_assert_cmphex(tunnel_rc(&s, pid_c, 1, CXL_OP_IDENTIFY, &level),
                    ==, CXL_MBOX_RC_INTERNAL_ERROR);
    g_assert_cmpint(level, ==, 0);

    /* pbr2 sends PID_C back to the switch, which has another PID */
    route(&r2, 0, PID_C, PBR2_FPORT0);
    g_assert_cmphex(tunnel_rc(&s, pid_c, 1, CXL_OP_IDENTIFY, &level),
                    ==, CXL_MBOX_RC_INTERNAL_ERROR);
    g_assert_cmpint(level, ==, 0);

    switch_shutdown(&s);
}

/*
 * pbr1, with an upstream port, drops a request it would route out of it:
 * that is no PBR component (PBR design, section 17, S13)
 */
static void test_pbr_crawl_pid_edge(void)
{
    const QCXLTunnel pbr1[] = { CRAWL(CRAWL_PORT, PBR0_FPORT1) };
    const QCXLTunnel pid_c[] = { CRAWL(CRAWL_PID, PID_C) };
    SwitchState s = {}, r;
    int level;

    s.qs = qtest_pc_boot("%s", QEMU_PBR_TWO_HOSTS);
    cxl_mbox_init_at(&s.mb, s.qs->pcibus, SWCCI0_DEVFN, SWCCI_BAR);
    claim_primary(&s);
    r = SWITCH_VIA(&s, pbr1);
    claim_remote(&r, PID_A);

    route(&s, 0, PID_C, PBR0_FPORT1);
    route(&r, 0, PID_C, PBR1_USP_PORT);
    g_assert_cmphex(tunnel_rc(&s, pid_c, 1, CXL_OP_IDENTIFY, &level),
                    ==, CXL_MBOX_RC_INTERNAL_ERROR);
    g_assert_cmpint(level, ==, 0);

    switch_shutdown(&s);
}

/*
 * A DRT entry may give an RGT entry, whose first egress port routes the
 * request: a management request is routed statically, and "cases that
 * require static routing must always use the first list entry" (CXL r4.0
 * Section 7.7.6.3).
 */
static void test_pbr_crawl_pid_rgt(void)
{
    const QCXLTunnel pbr2[] = { CRAWL(CRAWL_PORT, PBR0_FPORT2) };
    const QCXLTunnel pid_a[] = { CRAWL(CRAWL_PID, PID_A) };
    const RGTEntry rgt[] = {
        { { PBR0_FPORT2, PBR0_FPORT1 }, RGT_VALID_PRIMARY(1, 1),
          RGT_MODE_MIX(RGT_MODE_RANDOM, 0) },
    };
    const DRTEntry e[] = { { DRT_RGT, 3 } };
    SwitchState s, r;

    switch_boot(&s, QEMU_PBR_FABRIC(",num-rgts=1,rgt-size=16"));
    claim_primary(&s);
    r = SWITCH_VIA(&s, pbr2);
    claim_remote(&r, PID_A);

    g_assert_cmphex(set_rgt(&s, 0, 3, rgt, ARRAY_SIZE(rgt)),
                    ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmphex(set_drt(&s, 0, PID_A, e, ARRAY_SIZE(e)),
                    ==, CXL_MBOX_RC_SUCCESS);
    r = SWITCH_VIA(&s, pid_a);
    check_identify_sn(&r, PBR2_SN);

    switch_shutdown(&s);
}

/*
 * The DRT a request is routed with is that of the port it arrived on:
 * here DRT 1, that x-port-drt gives the upstream port, port 2, for a
 * request on the Switch Mailbox CCI. A request from the switch itself,
 * crawled out of its MCTP-based CCI, which no port leads to, is routed
 * with DRT 0 (PBR design, section 17, S14). pbr1 and pbr2 both have
 * PID_A, which DRT 1 routes to pbr1 and DRT 0 to pbr2.
 */
static void test_pbr_crawl_pid_port_drt(void)
{
    const QCXLTunnel pbr1[] = { CRAWL(CRAWL_PORT, PBR0_FPORT1) };
    const QCXLTunnel pbr2[] = { CRAWL(CRAWL_PORT, PBR0_FPORT2) };
    const QCXLTunnel pid_a[] = { CRAWL(CRAWL_PID, PID_A) };
    const QCXLTunnel self_pid_a[] = {
        CRAWL(CRAWL_PID, SW_PID), CRAWL(CRAWL_PID, PID_A),
    };
    SwitchState s, r;

    switch_boot(&s, QEMU_PBR_FABRIC(",num-drts=2,x-port-drt=0:0:1"));
    claim_primary(&s);
    r = SWITCH_VIA(&s, pbr1);
    claim_remote(&r, PID_A);
    r = SWITCH_VIA(&s, pbr2);
    claim_remote(&r, PID_A);

    route(&s, 1, PID_A, PBR0_FPORT1);
    route(&s, 0, PID_A, PBR0_FPORT2);
    r = SWITCH_VIA(&s, pid_a);
    check_identify_sn(&r, PBR1_SN);
    r = SWITCH_VIA(&s, self_pid_a);
    check_identify_sn(&r, PBR2_SN);

    switch_shutdown(&s);
}

/*
 * As QEMU_PBR_FABRIC(""), with pbr1 having two DRTs: its Fabric Port to
 * pbr0, port 0, uses DRT 1, its Fabric Port to pbr2 DRT 0
 */
#define QEMU_PBR_FABRIC_PBR1_DRTS \
    QEMU_PBR_SWITCH_FMAPI("") " " \
    QEMU_PBR_SWITCH1_DEV ",num-drts=2,x-port-drt=1 " \
    QEMU_PBR_SWITCH2_DEV " " \
    QEMU_PBR_LINK("isl0", "pbr0", PBR0_FPORT1, "pbr1", PBR1_FPORT0) " " \
    QEMU_PBR_LINK("isl1", "pbr0", PBR0_FPORT2, "pbr2", PBR2_FPORT0) " " \
    QEMU_PBR_LINK("isl2", "pbr1", PBR1_FPORT2, "pbr2", PBR2_FPORT1)

/*
 * A switch that a crawled-out request reaches over a Fabric Port routes it
 * on with the DRT of that port (PBR design, section 8.5): here DRT 1 of
 * pbr1, which routes PID_B on to pbr2, where DRT 0 of pbr1 would send it
 * back to pbr0.
 */
static void test_pbr_crawl_pid_peer_drt(void)
{
    const QCXLTunnel pbr1[] = { CRAWL(CRAWL_PORT, PBR0_FPORT1) };
    const QCXLTunnel pbr2[] = { CRAWL(CRAWL_PORT, PBR0_FPORT2) };
    const QCXLTunnel pid_b[] = { CRAWL(CRAWL_PID, PID_B) };
    SwitchState s, r1, r2, r;

    switch_boot(&s, QEMU_PBR_FABRIC_PBR1_DRTS);
    claim_primary(&s);
    r1 = SWITCH_VIA(&s, pbr1);
    claim_remote(&r1, PID_A);
    r2 = SWITCH_VIA(&s, pbr2);
    claim_remote(&r2, PID_B);

    route(&s, 0, PID_B, PBR0_FPORT1);
    route(&r1, 0, PID_B, PBR1_FPORT0);
    route(&r1, 1, PID_B, PBR1_FPORT2);
    r = SWITCH_VIA(&s, pid_b);
    check_identify_sn(&r, PBR2_SN);

    switch_shutdown(&s);
}

/*
 * A second VCS of the PBR switch of QEMU_PBR_SWITCH_FMAPI(), with upstream
 * port us1, physical port 3, below a second root port, and a DSP, port 4,
 * with a Type 3 device below it. us1 comes after us0, and so has VCS ID 1.
 */
#define T3B_SN              0x4
#define QEMU_PBR_VCS1(usp_opts) \
    "-object memory-backend-ram,id=vmem1,size=256M " \
    "-device cxl-rp,id=rp1,bus=cxl.1,port=1,chassis=0,slot=3 " \
    "-device cxl-upstream,id=us1,bus=rp1,port=3,sn=0x1235," \
    "pbr-switch=pbr0" usp_opts " " \
    "-device cxl-downstream,id=dsp3,bus=us1,port=4,chassis=0,slot=6 " \
    "-device cxl-type3,id=t3b,bus=dsp3,volatile-memdev=vmem1," \
    "sn=" stringify(T3B_SN)
#define QEMU_PBR_TWO_VCS \
    QEMU_PBR_SWITCH_FMAPI("") " " QEMU_PBR_VCS1("")

/* The Switch Mailbox CCI of us1, at 00:06.0, used by the FM of PID @pid */
#define QEMU_PBR_VCS1_MBOX(pid) \
    "-device cxl-switch-mailbox-cci,id=swcci1,bus=pcie.0,addr=0x6," \
    "target=us1,x-ingress-fm-pid=" stringify(pid)

/* The targets of the PBR switch with two VCSs, by Target ID */
#define TARGET_VCS0_USP                 2
#define TARGET_VCS1_USP                 3
#define TARGET_VCS1_DSP                 4

/*
 * The fabric of QEMU_PBR_FABRIC(), in which pbr2 is a Downstream ES for
 * the host of pbr0 (CXL r4.0 Section 7.7.6.1): vus0, the upstream port of
 * a VCS of pbr2, is below dsp1 of pbr0, which makes vus0 a vUSP and dsp1 a
 * vDSP (Section 7.7.6.4). The VCS has a DSP, port 4, with a Type 3 device
 * below it. vus0 is no physical port of pbr2, so its port number may be
 * that of a Fabric Port of pbr2, 0.
 */
#define VUSP_SN             0x1236
#define T3C_SN              0x5
#define PBR2_DSP_PORT       4
#define QEMU_PBR_DS_ES_NO_MBOX \
    QEMU_PBR_FABRIC("") " " \
    "-object memory-backend-ram,id=vmem2,size=256M " \
    "-device cxl-upstream,id=vus0,bus=dsp1,port=0,sn=" stringify(VUSP_SN) \
    ",pbr-switch=pbr2 " \
    "-device cxl-downstream,id=dsp2,bus=vus0,port=" \
    stringify(PBR2_DSP_PORT) ",chassis=0,slot=7 " \
    "-device cxl-type3,id=t3c,bus=dsp2,volatile-memdev=vmem2," \
    "sn=" stringify(T3C_SN)

/*
 * With the Switch Mailbox CCI of vus0, which CXL r4.0 Section 7.7.6.1
 * requires, at 00:07.0, used by FM P
 */
#define SWCCI2_DEVFN        QPCI_DEVFN(0x7, 0)
#define QEMU_PBR_DS_ES \
    QEMU_PBR_DS_ES_NO_MBOX " " \
    "-device cxl-switch-mailbox-cci,id=swcci2,bus=pcie.0,addr=0x7," \
    "target=vus0,x-ingress-fm-pid=" stringify(FM_P_PID)

/* The targets of pbr0 and pbr2 in QEMU_PBR_DS_ES, by Target ID */
#define DS_ES_PBR0_TARGET_DSP0          0
#define DS_ES_PBR0_TARGET_USP           1
#define DS_ES_PBR2_TARGET_FPORT0        0
#define DS_ES_PBR2_TARGET_FPORT1        1
#define DS_ES_PBR2_TARGET_DSP           2

/* A PBR link is part of the topology, which is fixed at startup */
static void test_pbr_link_no_hotplug(void)
{
    QTestState *qts;
    QDict *rsp;

    qts = qtest_init("-machine q35 " QEMU_PBR_SWITCH1_DEV " "
                     QEMU_PBR_SWITCH2_DEV);

    rsp = qtest_qmp(qts, "{ 'execute': 'device_add', 'arguments': "
                    "{ 'driver': 'cxl-pbr-link', 'id': 'isl0', "
                    "'a': 'pbr1', 'a-port': 0, 'b': 'pbr2', 'b-port': 0 } }");
    g_assert(qdict_haskey(rsp, "error"));
    g_assert(strstr(qdict_get_str(qdict_get_qdict(rsp, "error"), "desc"),
                    "does not support hotplugging"));
    qobject_unref(rsp);

    rsp = qtest_qmp(qts, "{ 'execute': 'qom-list', 'arguments': "
                    "{ 'path': '/machine/peripheral/isl0' } }");
    g_assert(qdict_haskey(rsp, "error"));
    qobject_unref(rsp);

    qtest_quit(qts);
}

typedef struct BadConfig {
    const char *name;
    const char *cmdline;
    const char *err;
} BadConfig;

static const BadConfig bad_configs[] = {
    {
        /* Links are resolved when set: the switch must already exist */
        "pbr-switch-after-usp",
        QEMU_SWITCH(",pbr-switch=pbr0") " " QEMU_PBR_SWITCH_DEV,
        "*Device 'pbr0' not found*",
    }, {
        "pbr-switch-not-a-switch",
        QEMU_SWITCH(",pbr-switch=rp0"),
        "*Invalid parameter type for 'pbr-switch', expected: "
        "cxl-pbr-switch*",
    }, {
        /* CXL r4.0 Section 7.7.5: a PBR USP only below a host root port */
        "usp-below-switch",
        QEMU_HBR_SWITCH " " QEMU_PBR_SWITCH_DEV " "
        "-device cxl-upstream,id=us1,bus=dsp1,pbr-switch=pbr0",
        "*'us1', an upstream port of PBR switch 'pbr0', must be connected "
        "to a cxl-rp*",
    }, {
        /* The physical ports of all VCSs have one number each */
        "port-number-two-vcs",
        QEMU_PBR_SWITCH " "
        "-device cxl-rp,id=rp1,bus=cxl.1,port=1,chassis=0,slot=3 "
        "-device cxl-upstream,id=us1,bus=rp1,port=0,pbr-switch=pbr0",
        "*'us1' has physical port number 0 of PBR switch 'pbr0', already "
        "used by 'dsp0'*",
    }, {
        "vcs-id-twice",
        QEMU_PBR_SWITCH_DEV " " QEMU_SWITCH(",pbr-switch=pbr0,vcs-id=1") " "
        QEMU_PBR_VCS1(",vcs-id=1"),
        "*VCS 1 of PBR switch 'pbr0' already has upstream port 'us0'*",
    }, {
        "vcs-id-too-big",
        QEMU_PBR_SWITCH_DEV " " QEMU_SWITCH(",pbr-switch=pbr0,vcs-id=16"),
        "*vcs-id must be below 16*",
    }, {
        "vcs-id-hbr",
        QEMU_SWITCH(",vcs-id=1"),
        "*vcs-id needs pbr-switch*",
    }, {
        /* The functions targeting a USP share its CCI, one ingress */
        "second-mailbox",
        QEMU_PBR_SWITCH " "
        "-device cxl-switch-mailbox-cci,bus=pcie.0,addr=0x6,target=us0",
        "*'us0', an upstream port of PBR switch 'pbr0', already has a "
        "Switch Mailbox CCI*",
    }, {
        "ingress-fm-pid-not-12-bit",
        QEMU_PBR_SWITCH_DEV " "
        QEMU_SWITCH(",pbr-switch=pbr0") " "
        "-global cxl-switch-mailbox-cci.x-ingress-fm-pid=0x1000",
        "*FM PID 0x1000 is not a 12-bit PID*",
    }, {
        "ingress-fm-pid-hbr",
        QEMU_HBR_SWITCH " "
        "-global cxl-switch-mailbox-cci.x-ingress-fm-pid=0x10",
        "*x-ingress-fm-pid needs a target that is an upstream port of a "
        "PBR switch*",
    }, {
        /* CXL r4.0 Table 7-114: Number of DRTs shall be greater than 0 */
        "num-drts-0",
        "-device cxl-pbr-switch,id=pbr0,num-drts=0",
        "*num-drts must be between 1 and 16*",
    }, {
        "num-drts-17",
        "-device cxl-pbr-switch,id=pbr0,num-drts=17",
        "*num-drts must be between 1 and 16*",
    }, {
        "num-rgts-17",
        "-device cxl-pbr-switch,id=pbr0,num-rgts=17",
        "*num-rgts must be at most 16*",
    }, {
        /* CXL r4.0 Section 7.7.6.3: an RGT is a power of 2, up to 256 */
        "rgt-size-0",
        "-device cxl-pbr-switch,id=pbr0,num-rgts=1,rgt-size=0",
        "*rgt-size must be a power of 2 up to 256*",
    }, {
        "rgt-size-3",
        "-device cxl-pbr-switch,id=pbr0,num-rgts=1,rgt-size=3",
        "*rgt-size must be a power of 2 up to 256*",
    }, {
        "rgt-size-512",
        "-device cxl-pbr-switch,id=pbr0,num-rgts=1,rgt-size=512",
        "*rgt-size must be a power of 2 up to 256*",
    }, {
        "host-pids-0",
        "-device cxl-pbr-switch,id=pbr0,host-pids=0",
        "*host-pids must be between 1 and 8*",
    }, {
        "host-pids-9",
        "-device cxl-pbr-switch,id=pbr0,host-pids=9",
        "*host-pids must be between 1 and 8*",
    }, {
        /* x-port-drt names DRTs the switch has */
        "x-port-drt-no-drt",
        "-device cxl-pbr-switch,id=pbr0,num-drts=2,x-port-drt=0:2",
        "*x-port-drt: port 1 uses DRT 2, but the switch has 2*",
    }, {
        "x-port-drt-not-a-drt",
        "-device cxl-pbr-switch,id=pbr0,num-drts=2,x-port-drt=0::1",
        "*x-port-drt: '' is not a DRT index*",
    }, {
        /* The physical ports of a switch have one number each */
        "port-number-usp-dsp",
        QEMU_PBR_SWITCH " "
        "-device cxl-downstream,id=dsp2,bus=us0,port=2,chassis=0,slot=6",
        "*'dsp2' has physical port number 2 of PBR switch 'pbr0', already "
        "used by 'us0'*",
    }, {
        "port-number-dsp-dsp",
        QEMU_PBR_SWITCH " "
        "-device cxl-downstream,id=dsp2,bus=us0,port=1,chassis=0,slot=6",
        "*'dsp2' has physical port number 1 of PBR switch 'pbr0', already "
        "used by 'dsp1'*",
    }, {
        /*
         * CXL r4.0 Section 7.7.5: "PBR FPort may be connected only to a
         * PBR FPort of a different PBR switch"
         */
        "link-same-switch",
        QEMU_PBR_SWITCH1_DEV " "
        QEMU_PBR_LINK("isl0", "pbr1", 0, "pbr1", 1),
        "*PBR link 'isl0' must link two different PBR switches*",
    }, {
        /* Links are resolved when set: the switches must already exist */
        "link-before-switch",
        QEMU_PBR_SWITCH1_DEV " "
        QEMU_PBR_LINK("isl0", "pbr1", 0, "pbr2", 0) " "
        QEMU_PBR_SWITCH2_DEV,
        "*Device 'pbr2' not found*",
    }, {
        "link-not-a-switch",
        QEMU_PBR_SWITCH " "
        QEMU_PBR_LINK("isl0", "pbr0", 8, "us0", 0),
        "*Invalid parameter type for 'b', expected: cxl-pbr-switch*",
    }, {
        "link-one-end",
        QEMU_PBR_SWITCH1_DEV " "
        "-device cxl-pbr-link,id=isl0,a=pbr1,a-port=0,b-port=0",
        "*PBR link 'isl0' must have both ends set*",
    }, {
        /* The physical ports of a switch have one number each */
        "link-port-twice",
        QEMU_PBR_SWITCH1_DEV " " QEMU_PBR_SWITCH2_DEV " "
        "-device cxl-pbr-switch,id=pbr3 "
        QEMU_PBR_LINK("isl0", "pbr1", 0, "pbr2", 0) " "
        QEMU_PBR_LINK("isl1", "pbr1", 0, "pbr3", 0),
        "*'isl1' has physical port number 0 of PBR switch 'pbr1', already "
        "used by 'isl0'*",
    }, {
        "link-port-dsp",
        QEMU_PBR_SWITCH " " QEMU_PBR_SWITCH1_DEV " "
        QEMU_PBR_LINK("isl0", "pbr0", 1, "pbr1", 0),
        "*'isl0' has physical port number 1 of PBR switch 'pbr0', already "
        "used by 'dsp1'*",
    }, {
        "link-port-usp",
        QEMU_PBR_SWITCH " " QEMU_PBR_SWITCH1_DEV " "
        QEMU_PBR_LINK("isl0", "pbr1", 0, "pbr0", 2),
        "*'isl0' has physical port number 2 of PBR switch 'pbr0', already "
        "used by 'us0'*",
    }, {
        /* CXL r4.0 Section 7.7.6.4: a vUSP is of another switch's VCS */
        "vusp-same-switch",
        QEMU_PBR_SWITCH " "
        "-device cxl-upstream,id=us1,bus=dsp1,pbr-switch=pbr0",
        "*'us1', an upstream port of PBR switch 'pbr0', is below a "
        "downstream port of that switch*",
    }, {
        /* CXL r4.0 Section 7.7.6.1: at most two layers of ESs */
        "es-three-layers",
        QEMU_PBR_DS_ES " "
        "-device cxl-pbr-switch,id=pbr3 "
        "-device cxl-downstream,id=dsp4,bus=vus0,port=5,chassis=0,slot=8 "
        "-device cxl-upstream,id=vus1,bus=dsp4,pbr-switch=pbr3",
        "*'vus1', an upstream port of PBR switch 'pbr3', is below a "
        "Downstream ES, and a host sees at most two layers of Edge "
        "Switches*",
    },
};

/*
 * An HBR switch is not checked for physical port numbers used twice, as
 * before.
 */
static void test_hbr_port_number_twice(void)
{
    qtest_quit(qtest_init(QEMU_HBR_SWITCH " "
                          "-device cxl-downstream,id=dsp2,bus=us0,port=1,"
                          "chassis=0,slot=6"));
}

/* x-port-drt lists a DRT for each physical port, of which there are 256 */
static BadConfig *bad_config_port_drt_too_long(void)
{
    BadConfig *c = g_new0(BadConfig, 1);
    GString *cmdline = g_string_new("-device cxl-pbr-switch,id=pbr0,"
                                    "x-port-drt=0");
    int i;

    for (i = 1; i < 257; i++) {
        g_string_append(cmdline, ":0");
    }

    c->name = "x-port-drt-too-long";
    c->cmdline = g_string_free(cmdline, false);
    c->err = "*x-port-drt has more than 256 ports*";
    return c;
}

static void test_bad_config(const void *data)
{
    const BadConfig *c = data;

    if (g_test_subprocess()) {
        qtest_quit(qtest_init(c->cmdline));
        return;
    }

    g_test_trap_subprocess(NULL, 0, 0);
    g_test_trap_assert_failed();
    g_test_trap_assert_stderr(c->err);
}

/*
 * A preset FM identity on a PBR switch CCI is accepted. With a single CCI
 * it cannot be seen: before operation 0 no FM is registered for it to be
 * taken for, and operation 0 replaces it with the primary FM.
 */
static void test_pbr_ingress_fm_pid(void)
{
    SwitchState s;

    switch_boot(&s, QEMU_PBR_SWITCH_DEV " " QEMU_SWITCH(",pbr-switch=pbr0")
                " -global cxl-switch-mailbox-cci.x-ingress-fm-pid=0x10");
    check_unclaimed(&s);
    switch_shutdown(&s);
}

/*
 * A Switch Mailbox CCI cannot be hotplugged on a PBR switch, which has
 * none until then.
 */
static void test_pbr_mailbox_no_hotplug(void)
{
    QTestState *qts;
    QDict *rsp;

    qts = qtest_init(QEMU_PBR_SWITCH_DEV " "
                     QEMU_SWITCH_NO_MBOX(",pbr-switch=pbr0") " "
                     "-device pcie-root-port,id=hp0,bus=pcie.0,addr=0x7,"
                     "chassis=1,slot=1");

    rsp = qtest_qmp(qts, "{ 'execute': 'device_add', 'arguments': "
                    "{ 'driver': 'cxl-switch-mailbox-cci', 'id': 'swcci1', "
                    "'bus': 'hp0', 'target': 'us0' } }");
    g_assert(qdict_haskey(rsp, "error"));
    g_assert(g_str_has_suffix(qdict_get_str(qdict_get_qdict(rsp, "error"),
                                            "desc"),
                              "cannot be hotplugged"));
    qobject_unref(rsp);

    rsp = qtest_qmp(qts, "{ 'execute': 'qom-list', 'arguments': "
                    "{ 'path': '/machine/peripheral/swcci1' } }");
    g_assert(qdict_haskey(rsp, "error"));
    qobject_unref(rsp);

    qtest_quit(qts);
}

/*
 * The upstream port of a PBR switch and its Switch Mailbox CCI, as
 * functions 0 and 1 of the slot of rp0, here without DSPs below the port.
 */
#define QEMU_PBR_SLOT_BASE \
    "-machine q35,cxl=on " \
    "-object memory-backend-ram,id=vmem0,size=256M " \
    QEMU_PBR_SWITCH_DEV " " \
    "-device pxb-cxl,id=cxl.1,bus=pcie.0,bus_nr=12 " \
    "-device cxl-rp,id=rp0,bus=cxl.1,port=0,chassis=0,slot=2 " \
    "-M cxl-fmw.0.targets.0=cxl.1,cxl-fmw.0.size=4G"
#define QEMU_PBR_SLOT \
    QEMU_PBR_SLOT_BASE " " \
    "-device cxl-upstream,id=us0,bus=rp0,port=2,addr=0.0," \
    "multifunction=on,pbr-switch=pbr0 " \
    "-device cxl-switch-mailbox-cci,id=swcci0,bus=rp0,addr=0.1,target=us0"

/* rp0, on the pxb-cxl root bus */
#define RP0_BUS             12
#define RP0_DEVFN           0

static uint32_t cfg_addr(int bus, int devfn, int off)
{
    return 0x80000000 | (bus << 16) | (devfn << 8) | (off & 0xfc);
}

static uint8_t cfg_readb(QTestState *qts, int bus, int devfn, int off)
{
    qtest_outl(qts, 0xcf8, cfg_addr(bus, devfn, off));
    return qtest_inb(qts, 0xcfc + (off & 3));
}

static uint16_t cfg_readw(QTestState *qts, int bus, int devfn, int off)
{
    qtest_outl(qts, 0xcf8, cfg_addr(bus, devfn, off));
    return qtest_inw(qts, 0xcfc + (off & 2));
}

static void cfg_writew(QTestState *qts, int bus, int devfn, int off,
                       uint16_t val)
{
    qtest_outl(qts, 0xcf8, cfg_addr(bus, devfn, off));
    qtest_outw(qts, 0xcfc + (off & 2), val);
}

static void wait_migration(QTestState *qts, const char *status)
{
    for (;;) {
        QDict *rsp = qtest_qmp_assert_success_ref(qts,
                                                  "{ 'execute': "
                                                  "'query-migrate' }");
        const char *st = qdict_get_try_str(rsp, "status");
        bool done = st && (!strcmp(st, "completed") ||
                           !strcmp(st, "failed") ||
                           !strcmp(st, "cancelled"));

        if (done) {
            g_assert_cmpstr(st, ==, status);
        }
        qobject_unref(rsp);
        if (done) {
            return;
        }
        g_usleep(10000);
    }
}

/*
 * The guest powering off the slot of a PBR switch's upstream port
 * unplugs the port and its Switch Mailbox CCI, and the switch no longer
 * has that CCI: the machine then migrates to one created without them.
 */
static void test_pbr_mailbox_unplug(void)
{
    g_autofree char *path = NULL;
    g_autofree char *uri = NULL;
    QTestState *src, *dst;
    uint16_t sltctl;
    int fd, cap;

    fd = g_file_open_tmp("cxl-pbr-test-XXXXXX", &path, NULL);
    g_assert(fd >= 0);
    close(fd);
    uri = g_strdup_printf("file:%s", path);

    src = qtest_init(QEMU_PBR_SLOT);

    /* Power off the slot of rp0 through its Slot Control register */
    cap = cfg_readb(src, RP0_BUS, RP0_DEVFN, PCI_CAPABILITY_LIST);
    while (cap &&
           cfg_readb(src, RP0_BUS, RP0_DEVFN, cap) != PCI_CAP_ID_EXP) {
        cap = cfg_readb(src, RP0_BUS, RP0_DEVFN, cap + PCI_CAP_LIST_NEXT);
    }
    g_assert(cap);
    sltctl = cfg_readw(src, RP0_BUS, RP0_DEVFN, cap + PCI_EXP_SLTCTL);
    sltctl &= ~(PCI_EXP_SLTCTL_PIC | PCI_EXP_SLTCTL_PCC);
    cfg_writew(src, RP0_BUS, RP0_DEVFN, cap + PCI_EXP_SLTCTL,
               sltctl | PCI_EXP_SLTCTL_PWR_IND_OFF | PCI_EXP_SLTCTL_PWR_OFF);
    qtest_qmp_eventwait(src, "DEVICE_DELETED");
    qtest_qmp_eventwait(src, "DEVICE_DELETED");

    qtest_qmp_assert_success(src, "{ 'execute': 'migrate', "
                             "'arguments': { 'uri': %s } }", uri);
    wait_migration(src, "completed");
    qtest_quit(src);

    dst = qtest_init(QEMU_PBR_SLOT_BASE " -incoming defer");
    qtest_qmp_assert_success(dst, "{ 'execute': 'migrate-incoming', "
                             "'arguments': { 'uri': %s, "
                             "'exit-on-error': false } }", uri);
    wait_migration(dst, "completed");
    qtest_quit(dst);

    unlink(path);
}

/*
 * CXL r4.0 Section 7.6.7.1.1: Identify Switch Device (Opcode 5100h),
 * Table 7-18, in @out
 */
static void identify_switch_device(SwitchState *s, uint8_t *out)
{
    size_t outlen = 0x49;

    g_assert_cmphex(switch_cmd(s, CXL_OP_IDENTIFY_SWITCH_DEVICE, NULL, 0,
                               out, &outlen), ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmpuint(outlen, ==, 0x49);
}

/*
 * A PBR switch may have several VCSs, each with its upstream port below a
 * root port (CXL r4.0 Section 7.7.6.1): Identify Switch Device counts and
 * lists them, with the ports and vPPBs of all of them.
 */
static void test_pbr_vcs_identify_switch_device(void)
{
    uint8_t out[0x49];
    SwitchState s;

    switch_boot(&s, QEMU_PBR_TWO_VCS);
    claim_primary(&s);

    identify_switch_device(&s, out);
    /*
     * Number of Physical Ports, and Number of VCSs, the most the switch
     * supports (CXL r4.0 Table 7-18)
     */
    g_assert_cmpuint(out[0x2], ==, 5);
    g_assert_cmpuint(out[0x3], ==, PBR_MAX_VCS);
    /* Active Port Bitmask: ports 0 to 4, and Active VCS Bitmask */
    g_assert_cmphex(out[0x4], ==, 0x1f);
    g_assert_cmphex(out[0x24], ==, 0x3);
    /* Total Number of vPPBs and Number of Bound vPPBs: 3 + 2 */
    g_assert_cmpuint(lduw_le_p(out + 0x44), ==, 5);
    g_assert_cmpuint(lduw_le_p(out + 0x46), ==, 5);

    switch_shutdown(&s);
}

/*
 * Get PID Target List lists the Host Edge Port of each VCS with its VCS
 * ID, and the Downstream Edge Ports of all VCSs, in physical port order.
 */
static void test_pbr_vcs_pid_targets(void)
{
    PIDTarget t[8];
    uint16_t total, n;
    SwitchState s;

    switch_boot(&s, QEMU_PBR_TWO_VCS);
    claim_primary(&s);

    g_assert_cmphex(get_pid_targets(&s, 0, ARRAY_SIZE(t), &total, t, &n),
                    ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmpuint(total, ==, 5);
    g_assert_cmpuint(n, ==, 5);
    check_pid_target(&t[0], 0, PID_TARGET_DS_EDGE_PORT, 0, 0,
                     CXL_PBR_PID_NONE);
    check_pid_target(&t[1], 1, PID_TARGET_DS_EDGE_PORT, 0, 1,
                     CXL_PBR_PID_NONE);
    check_pid_target(&t[2], TARGET_VCS0_USP, PID_TARGET_HOST_EDGE_PORT, 0,
                     2, CXL_PBR_PID_NONE);
    g_assert_cmpuint(t[3].id, ==, TARGET_VCS1_USP);
    g_assert_cmpuint(t[3].type, ==, PID_TARGET_HOST_EDGE_PORT);
    g_assert_cmpuint(t[3].vcs, ==, 1);
    g_assert_cmpuint(t[3].port, ==, 3);
    check_pid_target(&t[4], TARGET_VCS1_DSP, PID_TARGET_DS_EDGE_PORT, 0, 4,
                     CXL_PBR_PID_NONE);

    switch_shutdown(&s);
}

/*
 * The physical ports of a switch are those of all its VCSs: the Switch
 * Mailbox CCI of one VCS reports the state of the ports of another, and
 * the device below them, an SLD that the Tunnel Management Command does
 * not reach.
 */
static void test_pbr_vcs_ports(void)
{
    uint8_t info[0x10];
    SwitchState s;
    uint16_t rc;

    switch_boot(&s, QEMU_PBR_TWO_VCS);
    claim_primary(&s);

    get_port_state(&s, 3, info);
    g_assert_cmphex(info[0x1] & 0xf, ==, PORT_STATE_USP);
    get_port_state(&s, 4, info);
    g_assert_cmphex(info[0x1] & 0xf, ==, PORT_STATE_DSP);
    g_assert_cmphex(info[0x4], ==, PORT_DEV_TYPE_3_SLD);
    g_assert_cmphex(info[0x5] & PORT_SUPPORTS_PBR, ==, PORT_SUPPORTS_PBR);

    g_assert_cmphex(cxl_mbox_tunnel(&s.mb, 4, CXL_OP_IDENTIFY, NULL, 0,
                                    NULL, NULL, &rc),
                    ==, CXL_MBOX_RC_INVALID_INPUT);
    g_assert_cmphex(cxl_mbox_tunnel(&s.mb, 3, CXL_OP_IDENTIFY, NULL, 0,
                                    NULL, NULL, &rc),
                    ==, CXL_MBOX_RC_INVALID_INPUT);

    switch_shutdown(&s);
}

/*
 * vcs-id gives the VCS of an upstream port its ID, which is otherwise the
 * lowest free one when the port is realized.
 */
static void test_pbr_vcs_id(void)
{
    uint8_t out[0x49];
    PIDTarget t[8];
    uint16_t total, n;
    SwitchState s;

    switch_boot(&s, QEMU_PBR_SWITCH_DEV ",x-mailbox-fmapi=on "
                QEMU_SWITCH(",pbr-switch=pbr0,vcs-id=5") " "
                QEMU_PBR_VCS1(""));
    claim_primary(&s);

    identify_switch_device(&s, out);
    g_assert_cmpuint(out[0x3], ==, PBR_MAX_VCS);
    g_assert_cmphex(out[0x24], ==, 0x21);

    g_assert_cmphex(get_pid_targets(&s, 0, ARRAY_SIZE(t), &total, t, &n),
                    ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmpuint(n, ==, 5);
    g_assert_cmpuint(t[TARGET_VCS0_USP].vcs, ==, 5);
    g_assert_cmpuint(t[TARGET_VCS1_USP].vcs, ==, 0);

    switch_shutdown(&s);

    /*
     * A switch whose one VCS has ID 5 supports as many VCSs as another,
     * the VCS IDs an FM may find in the Active VCS Bitmask
     */
    switch_boot(&s, QEMU_PBR_SWITCH_DEV ",x-mailbox-fmapi=on "
                QEMU_SWITCH(",pbr-switch=pbr0,vcs-id=5"));
    claim_primary(&s);

    identify_switch_device(&s, out);
    g_assert_cmpuint(out[0x3], ==, PBR_MAX_VCS);
    g_assert_cmphex(out[0x24], ==, 0x20);

    switch_shutdown(&s);
}

/*
 * Each VCS has its own Switch Mailbox CCI, an ingress of the switch of its
 * own: the secondary FM, which uses that of us1, is promoted there with
 * Claim Ownership operation 3 (PBR design, section 7.3), and then manages
 * the switch, while the FM using that of us0 no longer may.
 */
static void test_pbr_vcs_promote(void)
{
    uint8_t out[0x49];
    SwitchState s0 = {}, s1 = {};

    s0.qs = qtest_pc_boot("%s", QEMU_PBR_TWO_VCS " "
                          QEMU_PBR_VCS1_MBOX(FM_S_PID));
    s1.qs = s0.qs;
    cxl_mbox_init_at(&s0.mb, s0.qs->pcibus, SWCCI0_DEVFN, SWCCI_BAR);
    cxl_mbox_init_at(&s1.mb, s1.qs->pcibus, SWCCI1_DEVFN, SWCCI_BAR);

    claim_primary(&s0);
    g_assert_cmphex(claim(&s0, CLAIM_REGISTER_SECONDARY, FM_S_PID,
                          fm_s_uuid, 0), ==, CXL_MBOX_RC_SUCCESS);
    /* Until promoted, the secondary FM may not manage the switch */
    g_assert_cmphex(switch_cmd(&s1, CXL_OP_IDENTIFY_SWITCH_DEVICE, NULL, 0,
                               NULL, NULL), ==, CXL_MBOX_RC_UNSUPPORTED);

    g_assert_cmphex(claim(&s1, CLAIM_PROMOTE_SECONDARY, 0, NULL, 0),
                    ==, CXL_MBOX_RC_SUCCESS);
    check_pbr(&s1, SW_PID, FM_S_PID, fm_s_uuid, CXL_PBR_PID_NONE, zero_uuid);
    identify_switch_device(&s1, out);
    g_assert_cmphex(out[0x24], ==, 0x3);
    g_assert_cmphex(switch_cmd(&s0, CXL_OP_IDENTIFY_SWITCH_DEVICE, NULL, 0,
                               NULL, NULL), ==, CXL_MBOX_RC_UNSUPPORTED);

    cxl_mbox_uninit(&s1.mb);
    switch_shutdown(&s0);
}

/* rp1, the root port of us1, on the pxb-cxl root bus */
#define RP1_DEVFN           QPCI_DEVFN(1, 0)

/* Power off the slot of the PCIe port at @devfn on bus @bus */
static void slot_power_off(QTestState *qts, int bus, int devfn)
{
    uint16_t sltctl;
    int cap;

    cap = cfg_readb(qts, bus, devfn, PCI_CAPABILITY_LIST);
    while (cap && cfg_readb(qts, bus, devfn, cap) != PCI_CAP_ID_EXP) {
        cap = cfg_readb(qts, bus, devfn, cap + PCI_CAP_LIST_NEXT);
    }
    g_assert(cap);
    sltctl = cfg_readw(qts, bus, devfn, cap + PCI_EXP_SLTCTL);
    sltctl &= ~(PCI_EXP_SLTCTL_PIC | PCI_EXP_SLTCTL_PCC);
    cfg_writew(qts, bus, devfn, cap + PCI_EXP_SLTCTL,
               sltctl | PCI_EXP_SLTCTL_PWR_IND_OFF | PCI_EXP_SLTCTL_PWR_OFF);
}

/*
 * The guest unplugging the upstream port of a VCS removes that VCS and
 * its ports, and no other: the other VCS keeps its ID and the PIDs of
 * its targets.
 */
static void test_pbr_vcs_unplug(void)
{
    const PIDAssignment pids[] = {
        { PID_A, TARGET_VCS0_USP, 0 },
        { PID_B, TARGET_VCS1_DSP, 0 },
    };
    uint8_t out[0x49];
    PIDTarget t[8];
    uint16_t total, n;
    SwitchState s;

    switch_boot(&s, QEMU_PBR_TWO_VCS);
    claim_primary(&s);
    g_assert_cmphex(configure_pids(&s, PID_ASSIGN, pids, ARRAY_SIZE(pids)),
                    ==, CXL_MBOX_RC_SUCCESS);

    slot_power_off(s.qs->qts, RP0_BUS, RP1_DEVFN);
    /* t3b, dsp3 and us1 */
    qtest_qmp_eventwait(s.qs->qts, "DEVICE_DELETED");
    qtest_qmp_eventwait(s.qs->qts, "DEVICE_DELETED");
    qtest_qmp_eventwait(s.qs->qts, "DEVICE_DELETED");

    identify_switch_device(&s, out);
    g_assert_cmpuint(out[0x2], ==, 3);
    g_assert_cmpuint(out[0x3], ==, PBR_MAX_VCS);
    g_assert_cmphex(out[0x4], ==, 0x07);
    g_assert_cmphex(out[0x24], ==, 0x1);
    g_assert_cmpuint(lduw_le_p(out + 0x44), ==, 3);

    g_assert_cmphex(get_pid_targets(&s, 0, ARRAY_SIZE(t), &total, t, &n),
                    ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmpuint(total, ==, 3);
    check_pid_target(&t[TARGET_VCS0_USP], TARGET_VCS0_USP,
                     PID_TARGET_HOST_EDGE_PORT, 0, 2, PID_A);

    switch_shutdown(&s);
}

/*
 * The upstream ports of a PBR switch are part of the topology, which is
 * fixed at startup: one cannot be hotplugged, even in a switch that has
 * none.
 */
static void test_pbr_vcs_no_hotplug(void)
{
    QTestState *qts;
    QDict *rsp;

    qts = qtest_init(QEMU_PBR_SWITCH " " QEMU_PBR_SWITCH1_DEV " "
                     "-device cxl-rp,id=rp1,bus=cxl.1,port=1,chassis=0,"
                     "slot=3");

    rsp = qtest_qmp(qts, "{ 'execute': 'device_add', 'arguments': "
                    "{ 'driver': 'cxl-upstream', 'id': 'us1', "
                    "'bus': 'rp1', 'pbr-switch': 'pbr1' } }");
    g_assert(qdict_haskey(rsp, "error"));
    g_assert(g_str_has_suffix(qdict_get_str(qdict_get_qdict(rsp, "error"),
                                            "desc"),
                              "cannot be hotplugged"));
    qobject_unref(rsp);

    qtest_quit(qts);
}

/*
 * A downstream port of a PBR switch with the upstream port of a VCS of
 * another PBR switch below it is a vDSP (CXL r4.0 Section 7.7.6.4): a vPPB
 * of the VCS, with no PID ("vDSPs and vUSPs are never assigned PIDs"), and
 * no physical port of the switch, whose link is virtual. It is not bound
 * until the FM binds it with Configure PID Binding.
 */
static void test_pbr_ds_es_host(void)
{
    uint8_t in[2] = { 1, 1 };
    uint8_t out[0x49];
    PIDTarget t[8];
    uint16_t total, n, rc;
    SwitchState s;

    switch_boot_at(&s, QEMU_PBR_DS_ES, QPCI_DEVFN(0x5, 0));
    claim_primary(&s);

    identify_switch_device(&s, out);
    /* Physical ports: DSP port 0, USP port 2, Fabric Ports 8 and 9 */
    g_assert_cmpuint(out[0x2], ==, 4);
    g_assert_cmpuint(out[0x3], ==, PBR_MAX_VCS);
    g_assert_cmphex(out[0x4], ==, 0x05);
    g_assert_cmphex(out[0x5], ==, 0x03);
    g_assert_cmphex(out[0x24], ==, 0x1);
    /* vPPBs: the USP, dsp0 and the vDSP, which is not bound */
    g_assert_cmpuint(lduw_le_p(out + 0x44), ==, 3);
    g_assert_cmpuint(lduw_le_p(out + 0x46), ==, 2);

    g_assert_cmphex(get_pid_targets(&s, 0, ARRAY_SIZE(t), &total, t, &n),
                    ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmpuint(total, ==, 4);
    check_pid_target(&t[0], DS_ES_PBR0_TARGET_DSP0, PID_TARGET_DS_EDGE_PORT,
                     0, 0, CXL_PBR_PID_NONE);
    check_pid_target(&t[1], DS_ES_PBR0_TARGET_USP, PID_TARGET_HOST_EDGE_PORT,
                     0, 2, CXL_PBR_PID_NONE);
    check_pid_target(&t[2], 2, PID_TARGET_FABRIC_PORT, 0, PBR0_FPORT1,
                     CXL_PBR_PID_NONE);
    check_pid_target(&t[3], 3, PID_TARGET_FABRIC_PORT, 0, PBR0_FPORT2,
                     CXL_PBR_PID_NONE);

    /* Port 1, that of the vDSP, is no physical port */
    g_assert_cmphex(cxl_mbox_cmd(&s.mb, CXL_OP_GET_PHYSICAL_PORT_STATE,
                                 in, sizeof(in), NULL, NULL),
                    ==, CXL_MBOX_RC_INVALID_INPUT);
    g_assert_cmphex(cxl_mbox_tunnel(&s.mb, 1, CXL_OP_IDENTIFY, NULL, 0,
                                    NULL, NULL, &rc),
                    ==, CXL_MBOX_RC_INVALID_INPUT);

    switch_shutdown(&s);
}

/*
 * The VCS of a PBR switch whose upstream port is below a vDSP is a
 * Downstream ES VCS (CXL r4.0 Section 7.7.6.1). Its upstream port, a
 * vUSP, is a vPPB of the VCS, with no PID, and no physical port of the
 * switch, which reaches the host over its Fabric Ports. Its DSPs are
 * Downstream Edge Ports. The FM manages the switch over its links, or
 * through the Switch Mailbox CCI of the vUSP.
 */
static void test_pbr_ds_es_remote(void)
{
    const QCXLTunnel pbr2[] = { CRAWL(CRAWL_PORT, PBR0_FPORT2) };
    uint8_t out[0x49];
    uint8_t id[0x12];
    size_t outlen = sizeof(id);
    uint8_t info[0x10];
    PIDTarget t[8];
    uint16_t total, n, rc;
    SwitchState s, r, v;

    switch_boot_at(&s, QEMU_PBR_DS_ES, QPCI_DEVFN(0x5, 0));
    claim_primary(&s);
    r = SWITCH_VIA(&s, pbr2);
    claim_remote(&r, SW_PID2);

    identify_switch_device(&r, out);
    /* Physical ports: Fabric Ports 0 and 1, and DSP port 4 */
    g_assert_cmpuint(out[0x2], ==, 3);
    g_assert_cmpuint(out[0x3], ==, PBR_MAX_VCS);
    g_assert_cmphex(out[0x4], ==, 0x13);
    g_assert_cmphex(out[0x24], ==, 0x1);
    /* vPPBs: the vUSP, which is not bound, and the DSP */
    g_assert_cmpuint(lduw_le_p(out + 0x44), ==, 2);
    g_assert_cmpuint(lduw_le_p(out + 0x46), ==, 1);

    g_assert_cmphex(get_pid_targets(&r, 0, ARRAY_SIZE(t), &total, t, &n),
                    ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmpuint(total, ==, 3);
    check_pid_target(&t[0], DS_ES_PBR2_TARGET_FPORT0, PID_TARGET_FABRIC_PORT,
                     0, PBR2_FPORT0, CXL_PBR_PID_NONE);
    check_pid_target(&t[1], DS_ES_PBR2_TARGET_FPORT1, PID_TARGET_FABRIC_PORT,
                     0, PBR2_FPORT1, CXL_PBR_PID_NONE);
    check_pid_target(&t[2], DS_ES_PBR2_TARGET_DSP, PID_TARGET_DS_EDGE_PORT,
                     0, PBR2_DSP_PORT, CXL_PBR_PID_NONE);
    get_port_state(&r, PBR2_DSP_PORT, info);
    g_assert_cmphex(info[0x1] & 0xf, ==, PORT_STATE_DSP);
    g_assert_cmphex(info[0x4], ==, PORT_DEV_TYPE_3_SLD);

    /* The Switch Mailbox CCI of the vUSP, used by the primary FM of pbr2 */
    v.qs = s.qs;
    v.via = NULL;
    v.nvia = 0;
    cxl_mbox_init_at(&v.mb, v.qs->pcibus, SWCCI2_DEVFN, SWCCI_BAR);
    g_assert_cmphex(cxl_mbox_cmd(&v.mb, CXL_OP_IDENTIFY, NULL, 0,
                                 id, &outlen), ==, CXL_MBOX_RC_SUCCESS);
    check_identify(id, outlen, USP_VENDOR_ID, VUSP_SN, 0x0 /* Switch */);
    check_pbr(&v, SW_PID2, FM_P_PID, fm_p_uuid, CXL_PBR_PID_NONE, zero_uuid);
    /* The Type 3 device below the DSP is an SLD, no tunnelling target */
    g_assert_cmphex(cxl_mbox_tunnel(&v.mb, PBR2_DSP_PORT, CXL_OP_IDENTIFY,
                                    NULL, 0, NULL, NULL, &rc),
                    ==, CXL_MBOX_RC_INVALID_INPUT);
    identify_switch_device(&v, out);
    g_assert_cmpuint(out[0x2], ==, 3);
    cxl_mbox_uninit(&v.mb);

    switch_shutdown(&s);
}

/* The bus numbers given to the bridges down to dsp1, its secondary bus */
#define US0_BUS             13
#define DSP1_BUS            14
#define DSP1_DEVFN          QPCI_DEVFN(1, 0)

/*
 * Number the buses of rp0, us0 and dsp1, as no firmware does, so that the
 * configuration space of dsp1 can be reached.
 */
static void number_dsp1_bus(QTestState *qts)
{
    qtest_outl(qts, 0xcf8, cfg_addr(RP0_BUS, RP0_DEVFN, PCI_PRIMARY_BUS));
    qtest_outl(qts, 0xcfc, RP0_BUS | US0_BUS << 8 | (DSP1_BUS + 1) << 16);
    qtest_outl(qts, 0xcf8, cfg_addr(US0_BUS, 0, PCI_PRIMARY_BUS));
    qtest_outl(qts, 0xcfc, US0_BUS | DSP1_BUS << 8 | (DSP1_BUS + 1) << 16);
    qtest_outl(qts, 0xcf8, cfg_addr(DSP1_BUS, DSP1_DEVFN, PCI_PRIMARY_BUS));
    qtest_outl(qts, 0xcfc, DSP1_BUS | (DSP1_BUS + 1) << 8 |
               (DSP1_BUS + 1) << 16);
    g_assert_cmphex(cfg_readw(qts, DSP1_BUS, DSP1_DEVFN, PCI_VENDOR_ID),
                    ==, USP_VENDOR_ID);
}

/*
 * The guest powering off the slot of the vDSP unplugs the vUSP and the
 * devices below it. The VCS of the Downstream ES goes, and the vDSP is a
 * downstream port like any other, a Downstream Edge Port.
 */
static void test_pbr_ds_es_unplug(void)
{
    const QCXLTunnel pbr2[] = { CRAWL(CRAWL_PORT, PBR0_FPORT2) };
    uint8_t out[0x49];
    PIDTarget t[8];
    uint16_t total, n;
    SwitchState s, r;

    switch_boot(&s, QEMU_PBR_DS_ES_NO_MBOX);
    claim_primary(&s);
    r = SWITCH_VIA(&s, pbr2);
    claim_remote(&r, SW_PID2);

    number_dsp1_bus(s.qs->qts);
    slot_power_off(s.qs->qts, DSP1_BUS, DSP1_DEVFN);
    /* t3c, dsp2 and vus0 */
    qtest_qmp_eventwait(s.qs->qts, "DEVICE_DELETED");
    qtest_qmp_eventwait(s.qs->qts, "DEVICE_DELETED");
    qtest_qmp_eventwait(s.qs->qts, "DEVICE_DELETED");

    identify_switch_device(&s, out);
    g_assert_cmpuint(out[0x2], ==, 5);
    g_assert_cmphex(out[0x4], ==, 0x07);
    g_assert_cmpuint(lduw_le_p(out + 0x44), ==, 3);
    g_assert_cmpuint(lduw_le_p(out + 0x46), ==, 3);
    g_assert_cmphex(get_pid_targets(&s, 0, ARRAY_SIZE(t), &total, t, &n),
                    ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmpuint(total, ==, 5);
    check_pid_target(&t[1], 1, PID_TARGET_DS_EDGE_PORT, 0, 1,
                     CXL_PBR_PID_NONE);

    identify_switch_device(&r, out);
    g_assert_cmpuint(out[0x2], ==, 2);
    g_assert_cmpuint(out[0x3], ==, PBR_MAX_VCS);
    g_assert_cmphex(out[0x24], ==, 0);
    g_assert_cmpuint(lduw_le_p(out + 0x44), ==, 0);

    switch_shutdown(&s);
}

/* CXL r4.0 Section 7.7.13.7, Table 7-127: Operation */
#define PID_BIND                        0x0
#define PID_UNBIND                      0x1

/* The vDSP, dsp1, is vPPB 2 of VCS 0 of pbr0, after the USP and dsp0 */
#define PBR0_VDSP_VPPB                  2

/* PIDs for the Downstream Edge Ports of pbr0 and pbr2 */
#define PID_D                           0x023
#define PID_E                           0x024

typedef struct PIDBinding {
    uint16_t pid;
    uint64_t lat_base;
    uint16_t lat;
    uint64_t bw_base;
    uint16_t bw;
} PIDBinding;

static const PIDBinding unbound = { CXL_PBR_PID_NONE };

/*
 * CXL r4.0 Section 7.7.13.7: Configure PID Binding (Opcode 5706h), Table
 * 7-127, of vPPB @vppb of VCS @vcs, to @b. Returns the return code.
 */
static uint16_t bind_pid(SwitchState *s, uint8_t op, uint8_t vcs,
                         uint8_t vppb, const PIDBinding *b)
{
    uint8_t in[0x1c] = { 0 };
    size_t outlen = 0;
    uint16_t rc;

    in[0x0] = op;
    in[0x1] = vcs;
    in[0x2] = vppb;
    stw_le_p(in + 0x4, b->pid);
    stq_le_p(in + 0x8, b->lat_base);
    stw_le_p(in + 0x10, b->lat);
    stq_le_p(in + 0x12, b->bw_base);
    stw_le_p(in + 0x1a, b->bw);
    rc = switch_cmd(s, CXL_OP_CONFIGURE_PID_BINDING, in, sizeof(in),
                    NULL, &outlen);
    if (rc == CXL_MBOX_RC_SUCCESS) {
        /* No output payload */
        g_assert_cmpuint(outlen, ==, 0);
    }

    return rc;
}

/*
 * CXL r4.0 Section 7.7.13.6: Get PID Binding (Opcode 5705h), Tables 7-125
 * and 7-126, of vPPB @vppb of VCS @vcs, in @b. Returns the return code.
 */
static uint16_t get_pid_binding(SwitchState *s, uint8_t vcs, uint8_t vppb,
                                PIDBinding *b)
{
    uint8_t in[2] = { vcs, vppb };
    uint8_t out[0x18];
    size_t outlen = sizeof(out);
    uint16_t rc;

    rc = switch_cmd(s, CXL_OP_GET_PID_BINDING, in, sizeof(in), out, &outlen);
    if (rc != CXL_MBOX_RC_SUCCESS) {
        return rc;
    }

    g_assert_cmpuint(outlen, ==, sizeof(out));
    /* Bits[15:12] of PID and bytes 02h-03h are reserved */
    g_assert_cmphex(lduw_le_p(out + 0x0) & ~0xfff, ==, 0);
    g_assert_cmphex(lduw_le_p(out + 0x2), ==, 0);
    b->pid = lduw_le_p(out + 0x0);
    b->lat_base = ldq_le_p(out + 0x4);
    b->lat = lduw_le_p(out + 0xc);
    b->bw_base = ldq_le_p(out + 0xe);
    b->bw = lduw_le_p(out + 0x16);

    return rc;
}

static void check_pid_binding(SwitchState *s, uint8_t vcs, uint8_t vppb,
                              const PIDBinding *want)
{
    PIDBinding b;

    g_assert_cmphex(get_pid_binding(s, vcs, vppb, &b),
                    ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmphex(b.pid, ==, want->pid);
    g_assert_cmpuint(b.lat_base, ==, want->lat_base);
    g_assert_cmpuint(b.lat, ==, want->lat);
    g_assert_cmpuint(b.bw_base, ==, want->bw_base);
    g_assert_cmpuint(b.bw, ==, want->bw);
}

/* Check the Number of Bound vPPBs that Identify Switch Device reports */
static void check_bound_vppbs(SwitchState *s, uint16_t bound)
{
    uint8_t out[0x49];

    identify_switch_device(s, out);
    g_assert_cmpuint(lduw_le_p(out + 0x46), ==, bound);
}

static const QCXLTunnel to_pbr2[] = { CRAWL(CRAWL_PORT, PBR0_FPORT2) };

/*
 * Boot QEMU_PBR_DS_ES, claim pbr0 and, by Fabric Crawl Out, pbr2, which
 * *@r then reaches, and assign the PIDs: PID_A to the Host Edge Port of
 * pbr0 and PID_D to its DSP, PID_B and PID_C to the Fabric Ports of pbr2
 * and PID_E to its DSP.
 */
static void ds_es_setup(SwitchState *s, SwitchState *r)
{
    const PIDAssignment pbr0[] = {
        { PID_A, DS_ES_PBR0_TARGET_USP, 0 },
        { PID_D, DS_ES_PBR0_TARGET_DSP0, 0 },
    };
    const PIDAssignment pbr2[] = {
        { PID_B, DS_ES_PBR2_TARGET_FPORT0, 0 },
        { PID_C, DS_ES_PBR2_TARGET_FPORT1, 0 },
        { PID_E, DS_ES_PBR2_TARGET_DSP, 0 },
    };

    switch_boot_at(s, QEMU_PBR_DS_ES, QPCI_DEVFN(0x5, 0));
    claim_primary(s);
    *r = SWITCH_VIA(s, to_pbr2);
    claim_remote(r, SW_PID2);
    g_assert_cmphex(configure_pids(s, PID_ASSIGN, pbr0, ARRAY_SIZE(pbr0)),
                    ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmphex(configure_pids(r, PID_ASSIGN, pbr2, ARRAY_SIZE(pbr2)),
                    ==, CXL_MBOX_RC_SUCCESS);
}

/*
 * Configure PID Binding binds the vDSP of the Host ES VCS to a PID of a
 * Fabric Port of the Downstream ES, and the Downstream ES VCS to a PID of
 * the Host Edge Port of the Host ES, with the latency and bandwidth of
 * the path between them (CXL r4.0 Section 7.7.12.3). Get PID Binding
 * reads them back. The FM reaches the Downstream ES by Fabric Crawl Out.
 *
 * Target vPPB is reserved for a Downstream ES VCS (Table 7-127), for Get
 * PID Binding too, though Table 7-125 says the opposite (PBR design,
 * section 17, S16), and the latency and bandwidth for a Host ES VCS.
 */
static void test_pbr_bind(void)
{
    const PIDBinding host = { PID_B };
    const PIDBinding host_rsvd = { PID_B, 1000, 50, 1024, 8 };
    const PIDBinding host2 = { PID_C };
    const PIDBinding ds = { PID_A, 1000, 50, 1024, 8 };
    const PIDBinding ds2 = { PID_A, 1, 2, 3, 4 };
    SwitchState s, r;

    ds_es_setup(&s, &r);

    check_pid_binding(&s, 0, PBR0_VDSP_VPPB, &unbound);
    check_pid_binding(&r, 0, 0, &unbound);
    check_bound_vppbs(&s, 2);
    check_bound_vppbs(&r, 1);

    g_assert_cmphex(bind_pid(&s, PID_BIND, 0, PBR0_VDSP_VPPB, &host_rsvd),
                    ==, CXL_MBOX_RC_SUCCESS);
    check_pid_binding(&s, 0, PBR0_VDSP_VPPB, &host);
    check_bound_vppbs(&s, 3);
    check_bound_vppbs(&r, 1);

    g_assert_cmphex(bind_pid(&r, PID_BIND, 0, 0x55, &ds),
                    ==, CXL_MBOX_RC_SUCCESS);
    check_pid_binding(&r, 0, 0xaa, &ds);
    check_bound_vppbs(&r, 2);

    /*
     * Binding a bound target again replaces its binding. Bits[7:3] of
     * Operation are reserved.
     */
    g_assert_cmphex(bind_pid(&s, 0xf8 | PID_BIND, 0, PBR0_VDSP_VPPB, &host2),
                    ==, CXL_MBOX_RC_SUCCESS);
    check_pid_binding(&s, 0, PBR0_VDSP_VPPB, &host2);
    g_assert_cmphex(bind_pid(&r, PID_BIND, 0, 0, &ds2),
                    ==, CXL_MBOX_RC_SUCCESS);
    check_pid_binding(&r, 0, 0, &ds2);

    switch_shutdown(&s);
}

/*
 * A binding must agree with the topology, which the FM cannot change
 * (PBR design, section 8.7): a vDSP of the Host ES VCS is bound to a PID
 * of a Fabric Port of the switch of the vUSP below it, and the Downstream
 * ES VCS to a PID of the Host Edge Port of the VCS of the vDSP above it.
 * Anything else is Invalid Input, as is Unbind, which would hot-remove
 * what the host sees (CXL r4.0 Section 7.7.12.6.2), and changes nothing.
 */
static void test_pbr_bind_invalid(void)
{
    const PIDBinding host = { PID_B };
    const PIDBinding pid_none = { CXL_PBR_PID_NONE };
    const PIDBinding pid_unassigned = { 0x030 };
    const PIDBinding pid_host_usp = { PID_A };
    const PIDBinding pid_host_dsp = { PID_D };
    const PIDBinding pid_ds_dsp = { PID_E };
    const PIDBinding ds = { PID_A, 1000, 50, 1024, 8 };
    uint8_t in[0x1c] = { 0 };
    SwitchState s, r;
    int op;

    ds_es_setup(&s, &r);

    /* Host ES: dsp0, a Downstream Edge Port, the USP, and no vPPB */
    g_assert_cmphex(bind_pid(&s, PID_BIND, 0, 1, &host),
                    ==, CXL_MBOX_RC_INVALID_INPUT);
    g_assert_cmphex(bind_pid(&s, PID_BIND, 0, 0, &host),
                    ==, CXL_MBOX_RC_INVALID_INPUT);
    g_assert_cmphex(bind_pid(&s, PID_BIND, 0, 3, &host),
                    ==, CXL_MBOX_RC_INVALID_INPUT);
    g_assert_cmphex(bind_pid(&s, PID_BIND, 1, PBR0_VDSP_VPPB, &host),
                    ==, CXL_MBOX_RC_INVALID_INPUT);
    g_assert_cmphex(bind_pid(&s, PID_BIND, 0xff, PBR0_VDSP_VPPB, &host),
                    ==, CXL_MBOX_RC_INVALID_INPUT);
    /* PIDs that are not those of a Fabric Port of pbr2 */
    g_assert_cmphex(bind_pid(&s, PID_BIND, 0, PBR0_VDSP_VPPB, &pid_none),
                    ==, CXL_MBOX_RC_INVALID_INPUT);
    g_assert_cmphex(bind_pid(&s, PID_BIND, 0, PBR0_VDSP_VPPB,
                             &pid_unassigned),
                    ==, CXL_MBOX_RC_INVALID_INPUT);
    g_assert_cmphex(bind_pid(&s, PID_BIND, 0, PBR0_VDSP_VPPB, &pid_host_usp),
                    ==, CXL_MBOX_RC_INVALID_INPUT);
    g_assert_cmphex(bind_pid(&s, PID_BIND, 0, PBR0_VDSP_VPPB, &pid_ds_dsp),
                    ==, CXL_MBOX_RC_INVALID_INPUT);
    for (op = PID_UNBIND; op <= 7; op++) {
        g_assert_cmphex(bind_pid(&s, op, 0, PBR0_VDSP_VPPB, &host),
                        ==, CXL_MBOX_RC_INVALID_INPUT);
    }

    /* Downstream ES: PIDs that are not those of the Host Edge Port */
    g_assert_cmphex(bind_pid(&r, PID_BIND, 0, 0, &host),
                    ==, CXL_MBOX_RC_INVALID_INPUT);
    g_assert_cmphex(bind_pid(&r, PID_BIND, 0, 0, &pid_host_dsp),
                    ==, CXL_MBOX_RC_INVALID_INPUT);
    g_assert_cmphex(bind_pid(&r, PID_BIND, 0, 0, &pid_none),
                    ==, CXL_MBOX_RC_INVALID_INPUT);
    g_assert_cmphex(bind_pid(&r, PID_BIND, 1, 0, &ds),
                    ==, CXL_MBOX_RC_INVALID_INPUT);
    g_assert_cmphex(bind_pid(&r, PID_UNBIND, 0, 0, &ds),
                    ==, CXL_MBOX_RC_INVALID_INPUT);

    /* Get PID Binding of no binding target */
    g_assert_cmphex(get_pid_binding(&s, 0, 1, NULL),
                    ==, CXL_MBOX_RC_INVALID_INPUT);
    g_assert_cmphex(get_pid_binding(&s, 0, 0, NULL),
                    ==, CXL_MBOX_RC_INVALID_INPUT);
    g_assert_cmphex(get_pid_binding(&s, 1, PBR0_VDSP_VPPB, NULL),
                    ==, CXL_MBOX_RC_INVALID_INPUT);
    g_assert_cmphex(get_pid_binding(&r, 1, 0, NULL),
                    ==, CXL_MBOX_RC_INVALID_INPUT);

    /* Payloads of the wrong length */
    g_assert_cmphex(switch_cmd(&s, CXL_OP_GET_PID_BINDING, in, 1,
                               NULL, NULL),
                    ==, CXL_MBOX_RC_INVALID_PAYLOAD_LEN);
    g_assert_cmphex(switch_cmd(&s, CXL_OP_CONFIGURE_PID_BINDING, in, 0x1b,
                               NULL, NULL),
                    ==, CXL_MBOX_RC_INVALID_PAYLOAD_LEN);

    check_pid_binding(&s, 0, PBR0_VDSP_VPPB, &unbound);
    check_pid_binding(&r, 0, 0, &unbound);

    switch_shutdown(&s);
}

/* Machine reset unbinds all, with the rest of the PBR state */
static void test_pbr_bind_reset(void)
{
    const PIDBinding host = { PID_B };
    const PIDBinding ds = { PID_A, 1000, 50, 1024, 8 };
    SwitchState s, r;

    ds_es_setup(&s, &r);
    g_assert_cmphex(bind_pid(&s, PID_BIND, 0, PBR0_VDSP_VPPB, &host),
                    ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmphex(bind_pid(&r, PID_BIND, 0, 0, &ds),
                    ==, CXL_MBOX_RC_SUCCESS);

    cxl_mbox_uninit(&s.mb);
    qtest_system_reset(s.qs->qts);
    cxl_mbox_init_at(&s.mb, s.qs->pcibus, SWCCI0_DEVFN, SWCCI_BAR);
    claim_primary(&s);
    r = SWITCH_VIA(&s, to_pbr2);
    claim_remote(&r, SW_PID2);

    check_pid_binding(&s, 0, PBR0_VDSP_VPPB, &unbound);
    check_pid_binding(&r, 0, 0, &unbound);
    check_bound_vppbs(&s, 2);
    check_bound_vppbs(&r, 1);

    switch_shutdown(&s);
}

/* ACPI HMAT Data Types of an SSLBIS */
#define HMAT_ACCESS_LATENCY             0
#define HMAT_ACCESS_BANDWIDTH           3

/* The SSLBIS that QEMU builds for an upstream port: 150 ns, 16 GB/s */
#define USP_LATENCY_BASE                10000
#define USP_LATENCY                     15
#define USP_BW_BASE                     1024
#define USP_BW                          16

/*
 * Find the SSLBIS of @data_type in the CDAT @cdat of @total bytes, and
 * return its Entry Base Unit in *@base and the value of its entries,
 * which are all the same for an upstream port QEMU builds, in *@entry.
 * Returns the CDAT Sequence.
 */
static uint32_t cdat_sslbis(const uint8_t *cdat, uint64_t total,
                            uint8_t data_type, uint64_t *base,
                            uint16_t *entry)
{
    /* CDAT header: Sequence at 0Ch; structures after its 16 bytes */
    uint64_t pos = 0x10;
    bool found = false;

    while (pos < total) {
        const uint8_t *h = cdat + pos;
        uint16_t len = lduw_le_p(h + 0x2);
        uint16_t i;

        g_assert_cmpuint(len, >=, 4);
        /* SSLBIS: Type 5, a 16-byte header, 8-byte SSLBEs */
        if (h[0] == 5 && h[0x4] == data_type) {
            g_assert_false(found);
            found = true;
            g_assert_cmpuint(len, >, 0x10);
            g_assert_cmpuint((len - 0x10) % 8, ==, 0);
            *base = ldq_le_p(h + 0x8);
            *entry = lduw_le_p(h + 0x10 + 0x4);
            for (i = 0x10; i < len; i += 8) {
                g_assert_cmpuint(lduw_le_p(h + i + 0x4), ==, *entry);
            }
        }
        pos += len;
    }
    g_assert_true(found);

    return ldl_le_p(cdat + 0xc);
}

/*
 * Check the latency and bandwidth of the CDAT of the vUSP that @s reads
 * as Read CDAT for the switch itself returns it: @lat_ps picoseconds,
 * rounded up to the Entry Base Unit, and @bw_base and @bw. Returns the
 * CDAT Sequence.
 */
static uint32_t check_vusp_cdat(SwitchState *s, uint64_t lat_ps,
                                uint64_t bw_base, uint16_t bw)
{
    g_autofree uint8_t *cdat = NULL;
    uint64_t total, base;
    uint16_t entry;
    uint32_t seq;

    cdat = read_check_cdat(s, CDAT_DIRECT, CXL_PBR_PID_NONE, &total);
    seq = cdat_sslbis(cdat, total, HMAT_ACCESS_LATENCY, &base, &entry);
    g_assert_cmpuint(entry, >, 0);
    g_assert_cmpuint(entry, <=, 0xfffe);
    g_assert_cmpuint(base * entry, >=, lat_ps);
    g_assert_cmpuint(base * entry - lat_ps, <, base);
    g_assert_cmpuint(cdat_sslbis(cdat, total, HMAT_ACCESS_BANDWIDTH, &base,
                                 &entry), ==, seq);
    g_assert_cmpuint(base * entry, ==, bw_base * bw);

    return seq;
}

/*
 * The Downstream ES reports, in the CDAT of its vUSP, its own latency
 * plus that of the path that Configure PID Binding gives, and the lesser
 * of its bandwidth and that of the path (CXL r4.0 Section 7.7.12.4.1).
 * The CDAT Sequence is incremented when they change. The host reads it
 * from the DOE of the vUSP, and the FM with Read CDAT, on the CCI of the
 * vUSP or on that of the switch.
 */
static void test_pbr_bind_cdat(void)
{
    const uint64_t usp_lat = USP_LATENCY * USP_LATENCY_BASE;
    const PIDBinding path = { PID_A, 1000, 50, 1024, 8 };
    const PIDBinding fine = { PID_A, 1, 2, 3, 4 };
    const PIDBinding wide = { PID_A, 1, 1, 1024, 32 };
    const PIDBinding huge = { PID_A, UINT64_MAX, 0xffff, 1, 1 };
    const PIDBinding none = { PID_A, 0, 0, 0, 0 };
    SwitchState s, r, v;
    uint32_t seq;

    ds_es_setup(&s, &r);
    v.qs = s.qs;
    v.via = NULL;
    v.nvia = 0;
    cxl_mbox_init_at(&v.mb, v.qs->pcibus, SWCCI2_DEVFN, SWCCI_BAR);

    seq = check_vusp_cdat(&v, usp_lat, USP_BW_BASE, USP_BW);
    g_assert_cmpuint(check_vusp_cdat(&r, usp_lat, USP_BW_BASE, USP_BW),
                     ==, seq);

    /* 150 ns + 50 ns; 8 GB/s, less than 16 GB/s */
    g_assert_cmphex(bind_pid(&r, PID_BIND, 0, 0, &path),
                    ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmpuint(check_vusp_cdat(&v, usp_lat + 50000, 1024, 8),
                     ==, seq + 1);
    g_assert_cmpuint(check_vusp_cdat(&r, usp_lat + 50000, 1024, 8),
                     ==, seq + 1);

    /* 150 ns + 2 ps, rounded up; 12 MB/s */
    g_assert_cmphex(bind_pid(&r, PID_BIND, 0, 0, &fine),
                    ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmpuint(check_vusp_cdat(&v, usp_lat + 2, 3, 4), ==, seq + 2);

    /* A path wider than the switch leaves its bandwidth */
    g_assert_cmphex(bind_pid(&r, PID_BIND, 0, 0, &wide),
                    ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmpuint(check_vusp_cdat(&v, usp_lat + 1, USP_BW_BASE, USP_BW),
                     ==, seq + 3);

    /*
     * A latency too long for an entry is the longest an entry gives. 0 is
     * taken as no value given (PBR design, section 8.8).
     */
    g_assert_cmphex(bind_pid(&r, PID_BIND, 0, 0, &huge),
                    ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmpuint(check_vusp_cdat(&v, UINT64_MAX - UINT64_MAX % 0xfffe,
                                     1, 1), ==, seq + 4);
    g_assert_cmphex(bind_pid(&r, PID_BIND, 0, 0, &none),
                    ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmpuint(check_vusp_cdat(&v, usp_lat, USP_BW_BASE, USP_BW),
                     ==, seq + 5);

    /* Machine reset unbinds the VCS */
    g_assert_cmphex(bind_pid(&r, PID_BIND, 0, 0, &path),
                    ==, CXL_MBOX_RC_SUCCESS);
    cxl_mbox_uninit(&v.mb);
    cxl_mbox_uninit(&s.mb);
    qtest_system_reset(s.qs->qts);
    cxl_mbox_init_at(&s.mb, s.qs->pcibus, SWCCI0_DEVFN, SWCCI_BAR);
    cxl_mbox_init_at(&v.mb, v.qs->pcibus, SWCCI2_DEVFN, SWCCI_BAR);
    claim_primary(&s);
    r = SWITCH_VIA(&s, to_pbr2);
    claim_remote(&r, SW_PID2);
    check_vusp_cdat(&v, usp_lat, USP_BW_BASE, USP_BW);
    cxl_mbox_uninit(&v.mb);

    switch_shutdown(&s);
}

/* The bindings are migrated */
static void test_pbr_bind_migrate(void)
{
    const PIDBinding host = { PID_B };
    const PIDBinding ds = { PID_A, 1000, 50, 1024, 8 };
    SwitchState s, r, dst = {};

    ds_es_setup(&s, &r);
    g_assert_cmphex(bind_pid(&s, PID_BIND, 0, PBR0_VDSP_VPPB, &host),
                    ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmphex(bind_pid(&r, PID_BIND, 0, 0, &ds),
                    ==, CXL_MBOX_RC_SUCCESS);

    switch_migrate(&s, &dst, QEMU_PBR_DS_ES);
    r = SWITCH_VIA(&dst, to_pbr2);
    check_pid_binding(&dst, 0, PBR0_VDSP_VPPB, &host);
    check_pid_binding(&r, 0, 0, &ds);
    check_bound_vppbs(&dst, 3);
    check_bound_vppbs(&r, 2);
    /* The CDAT of the vUSP has the latency and bandwidth of the path */
    check_vusp_cdat(&r, USP_LATENCY * USP_LATENCY_BASE + 50000, 1024, 8);

    switch_shutdown(&dst);
}

/* CXL r4.0 Table 7-34: VCS State */
#define VCS_DISABLED                    0x00
#define VCS_ENABLED                     0x01
#define VCS_INVALID                     0xff

/* CXL r4.0 Table 7-34: vPPB Binding Status */
#define VPPB_UNBOUND                    0x00
#define VPPB_BOUND_PORT                 0x02
#define VPPB_BOUND_PID                  0x04

/* A PID with bits in both bytes of the Bound PID field */
#define PID_HI                          0x321

/* The MCTP-based CCI of pbr0, which a Fabric Crawl Out to its PID reaches */
static const QCXLTunnel to_pbr0[] = { CRAWL(CRAWL_PID, SW_PID) };

/*
 * CXL r4.0 Section 7.6.7.2.1: Get Virtual CXL Switch Info (Opcode 5200h),
 * Table 7-32, of the @n VCSs @ids, in @out, of *@outlen bytes. Returns
 * the return code.
 */
static uint16_t get_vcs_info(SwitchState *s, uint8_t start, uint8_t limit,
                             const uint8_t *ids, uint8_t n, uint8_t *out,
                             size_t *outlen)
{
    uint8_t in[3 + 255];

    in[0x0] = start;
    in[0x1] = limit;
    in[0x2] = n;
    memcpy(in + 0x3, ids, n);

    return switch_cmd(s, CXL_OP_GET_VCS_INFO, in, 3 + n, out, outlen);
}

/*
 * Check the VCS Information Block (CXL r4.0 Table 7-34) at @b: its VCS
 * ID, VCS State, USP ID and Number of vPPBs. Returns its vPPB entries.
 */
static const uint8_t *check_vcs_block(const uint8_t *b, uint8_t id,
                                      uint8_t state, uint8_t usp,
                                      uint8_t num_vppbs)
{
    g_assert_cmphex(b[0x0], ==, id);
    g_assert_cmphex(b[0x1], ==, state);
    g_assert_cmphex(b[0x2], ==, usp);
    g_assert_cmpuint(b[0x3], ==, num_vppbs);

    return b + 4;
}

/*
 * Check the vPPB entry @e (CXL r4.0 Table 7-34): Binding Status @status,
 * and for 02h, Bound Port ID @port and Bound LD ID FFh, for 04h, Bound
 * PID @port, and otherwise FFFFh, no port and no LD
 */
static void check_vppb(const uint8_t *e, uint8_t status, uint16_t port)
{
    g_assert_cmphex(e[0x0], ==, status);
    switch (status) {
    case VPPB_BOUND_PORT:
        g_assert_cmphex(e[0x1], ==, port);
        g_assert_cmphex(e[0x2], ==, 0xff);
        break;
    case VPPB_BOUND_PID:
        /* Bits[11:0] of the 2-byte field, Bits[15:12] reserved */
        g_assert_cmphex(lduw_le_p(e + 0x1), ==, port);
        break;
    default:
        g_assert_cmphex(lduw_le_p(e + 0x1), ==, 0xffff);
        break;
    }
    g_assert_cmphex(e[0x3], ==, 0);
}

/*
 * The vPPB entries that are not Unbound, over the @n blocks of @out, which
 * have @limit entries at most
 */
static uint16_t count_bound_vppbs(const uint8_t *out, uint8_t limit)
{
    const uint8_t *b = out + 4;
    uint16_t bound = 0;
    int i, j;

    for (i = 0; i < out[0]; i++) {
        int entries = MIN(b[0x3], limit);

        for (j = 0; j < entries; j++) {
            bound += b[4 + 4 * j] != VPPB_UNBOUND;
        }
        b += 4 + 4 * entries;
    }

    return bound;
}

/*
 * Get Virtual CXL Switch Info, on the MCTP-based CCI of a PBR switch,
 * reports the vPPBs of a Host ES VCS: its upstream port, vPPB 0, bound to
 * its physical port, and its downstream ports in device and function
 * order, a Downstream Edge Port bound to its physical port and a vDSP
 * unbound until Configure PID Binding binds it to a PID (CXL r4.0 Table
 * 7-34). The vPPBs it reports bound are those Identify Switch Device
 * counts.
 */
static void test_pbr_vcs_info_host_es(void)
{
    const PIDAssignment fport1[] = {
        { PID_HI, DS_ES_PBR2_TARGET_FPORT1, 0 },
    };
    const PIDBinding host = { PID_HI };
    const uint8_t vcs0[] = { 0 };
    uint8_t out[4 + 4 + 3 * 4];
    uint8_t id[0x49];
    size_t outlen = sizeof(out);
    const uint8_t *e;
    SwitchState s, r, f;

    ds_es_setup(&s, &r);
    f = SWITCH_VIA(&s, to_pbr0);

    g_assert_cmphex(get_vcs_info(&f, 0, 255, vcs0, 1, out, &outlen),
                    ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmpuint(outlen, ==, sizeof(out));
    g_assert_cmpuint(out[0x0], ==, 1);
    g_assert_cmphex(out[0x1] | out[0x2] | out[0x3], ==, 0);
    e = check_vcs_block(out + 4, 0, VCS_ENABLED, 2, 3);
    check_vppb(e + 0x0, VPPB_BOUND_PORT, 2);
    check_vppb(e + 0x4, VPPB_BOUND_PORT, 0);
    check_vppb(e + 0x8, VPPB_UNBOUND, 0);
    identify_switch_device(&s, id);
    g_assert_cmpuint(count_bound_vppbs(out, 255), ==,
                     lduw_le_p(id + 0x46));

    g_assert_cmphex(configure_pids(&r, PID_CLEAR, fport1,
                                   ARRAY_SIZE(fport1)),
                    ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmphex(configure_pids(&r, PID_ASSIGN, fport1,
                                   ARRAY_SIZE(fport1)),
                    ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmphex(bind_pid(&s, PID_BIND, 0, PBR0_VDSP_VPPB, &host),
                    ==, CXL_MBOX_RC_SUCCESS);

    outlen = sizeof(out);
    g_assert_cmphex(get_vcs_info(&f, 0, 255, vcs0, 1, out, &outlen),
                    ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmpuint(outlen, ==, sizeof(out));
    e = check_vcs_block(out + 4, 0, VCS_ENABLED, 2, 3);
    check_vppb(e + 0x0, VPPB_BOUND_PORT, 2);
    check_vppb(e + 0x4, VPPB_BOUND_PORT, 0);
    check_vppb(e + 0x8, VPPB_BOUND_PID, PID_HI);
    identify_switch_device(&s, id);
    g_assert_cmpuint(count_bound_vppbs(out, 255), ==,
                     lduw_le_p(id + 0x46));

    switch_shutdown(&s);
}

/*
 * A Downstream ES VCS has its vUSP, vPPB 0, unbound until Configure PID
 * Binding binds it to the PID of the Host Edge Port, and its downstream
 * ports. Its USP ID is the Fabric Port of the switch that the PID the vDSP
 * above is bound to is assigned to, and the lowest Fabric Port while the
 * vDSP is not bound (CXL r4.0 Section 7.7.12.3).
 */
static void test_pbr_vcs_info_ds_es(void)
{
    const PIDAssignment fport1[] = {
        { PID_HI, DS_ES_PBR2_TARGET_FPORT1, 0 },
    };
    const PIDBinding host_b = { PID_B };
    const PIDBinding host_hi = { PID_HI };
    const PIDBinding ds = { PID_A, 1000, 50, 1024, 8 };
    const uint8_t vcs0[] = { 0 };
    uint8_t out[4 + 4 + 2 * 4];
    uint8_t id[0x49];
    size_t outlen = sizeof(out);
    const uint8_t *e;
    SwitchState s, r;

    ds_es_setup(&s, &r);

    g_assert_cmphex(get_vcs_info(&r, 0, 2, vcs0, 1, out, &outlen),
                    ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmpuint(outlen, ==, sizeof(out));
    g_assert_cmpuint(out[0x0], ==, 1);
    e = check_vcs_block(out + 4, 0, VCS_ENABLED, PBR2_FPORT0, 2);
    check_vppb(e + 0x0, VPPB_UNBOUND, 0);
    check_vppb(e + 0x4, VPPB_BOUND_PORT, PBR2_DSP_PORT);
    identify_switch_device(&r, id);
    g_assert_cmpuint(count_bound_vppbs(out, 2), ==, lduw_le_p(id + 0x46));

    /* The vDSP bound to the PID of Fabric Port 0, then of Fabric Port 1 */
    g_assert_cmphex(bind_pid(&s, PID_BIND, 0, PBR0_VDSP_VPPB, &host_b),
                    ==, CXL_MBOX_RC_SUCCESS);
    outlen = sizeof(out);
    g_assert_cmphex(get_vcs_info(&r, 0, 2, vcs0, 1, out, &outlen),
                    ==, CXL_MBOX_RC_SUCCESS);
    check_vcs_block(out + 4, 0, VCS_ENABLED, PBR2_FPORT0, 2);
    g_assert_cmphex(configure_pids(&r, PID_CLEAR, fport1,
                                   ARRAY_SIZE(fport1)),
                    ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmphex(configure_pids(&r, PID_ASSIGN, fport1,
                                   ARRAY_SIZE(fport1)),
                    ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmphex(bind_pid(&s, PID_BIND, 0, PBR0_VDSP_VPPB, &host_hi),
                    ==, CXL_MBOX_RC_SUCCESS);
    outlen = sizeof(out);
    g_assert_cmphex(get_vcs_info(&r, 0, 2, vcs0, 1, out, &outlen),
                    ==, CXL_MBOX_RC_SUCCESS);
    e = check_vcs_block(out + 4, 0, VCS_ENABLED, PBR2_FPORT1, 2);
    check_vppb(e + 0x0, VPPB_UNBOUND, 0);

    /* The vUSP bound to the PID of the Host Edge Port */
    g_assert_cmphex(bind_pid(&r, PID_BIND, 0, 0, &ds),
                    ==, CXL_MBOX_RC_SUCCESS);
    outlen = sizeof(out);
    g_assert_cmphex(get_vcs_info(&r, 0, 2, vcs0, 1, out, &outlen),
                    ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmpuint(outlen, ==, sizeof(out));
    e = check_vcs_block(out + 4, 0, VCS_ENABLED, PBR2_FPORT1, 2);
    check_vppb(e + 0x0, VPPB_BOUND_PID, PID_A);
    check_vppb(e + 0x4, VPPB_BOUND_PORT, PBR2_DSP_PORT);
    identify_switch_device(&r, id);
    g_assert_cmpuint(count_bound_vppbs(out, 2), ==, lduw_le_p(id + 0x46));

    switch_shutdown(&s);
}

/*
 * The response has a block per VCS ID asked, in the order asked, each
 * with min(vPPB List Limit, Number of vPPBs) vPPB entries from Start vPPB
 * on (CXL r4.0 Table 7-34), so the blocks differ in size. A VCS ID below
 * the Number of VCSs that Identify Switch Device reports, with no VCS, is
 * of a Disabled VCS, with no vPPB, and any other is Invalid, FFh. Entries
 * past the last vPPB of a VCS are Unbound.
 */
static void test_pbr_vcs_info_several(void)
{
    const uint8_t ids[] = { 1, 0, 2, PBR_MAX_VCS, 0xff };
    uint8_t out[4 + (4 + 2 * 4) * 2 + 4 * 3];
    size_t outlen = sizeof(out);
    const uint8_t *b, *e;
    SwitchState s, f;

    switch_boot(&s, QEMU_PBR_TWO_VCS);
    claim_primary(&s);
    f = SWITCH_VIA(&s, to_pbr0);

    g_assert_cmphex(get_vcs_info(&f, 0, 2, ids, ARRAY_SIZE(ids), out,
                                 &outlen), ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmpuint(outlen, ==, sizeof(out));
    g_assert_cmpuint(out[0x0], ==, ARRAY_SIZE(ids));
    /* VCS 1: us1, port 3, and dsp3, port 4 */
    e = check_vcs_block(out + 4, 1, VCS_ENABLED, 3, 2);
    check_vppb(e + 0x0, VPPB_BOUND_PORT, 3);
    check_vppb(e + 0x4, VPPB_BOUND_PORT, 4);
    /* VCS 0: us0, port 2, dsp0, port 0, and dsp1, port 1, past the limit */
    b = e + 2 * 4;
    e = check_vcs_block(b, 0, VCS_ENABLED, 2, 3);
    check_vppb(e + 0x0, VPPB_BOUND_PORT, 2);
    check_vppb(e + 0x4, VPPB_BOUND_PORT, 0);
    b = e + 2 * 4;
    check_vcs_block(b, 2, VCS_DISABLED, 0, 0);
    check_vcs_block(b + 4, PBR_MAX_VCS, VCS_INVALID, 0, 0);
    check_vcs_block(b + 8, 0xff, VCS_INVALID, 0, 0);

    /* From vPPB 1: VCS 1 has no vPPB 2 */
    outlen = sizeof(out);
    g_assert_cmphex(get_vcs_info(&f, 1, 2, ids, 2, out, &outlen),
                    ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmpuint(outlen, ==, 4 + (4 + 2 * 4) * 2);
    g_assert_cmpuint(out[0x0], ==, 2);
    e = check_vcs_block(out + 4, 1, VCS_ENABLED, 3, 2);
    check_vppb(e + 0x0, VPPB_BOUND_PORT, 4);
    check_vppb(e + 0x4, VPPB_UNBOUND, 0);
    e = check_vcs_block(e + 2 * 4, 0, VCS_ENABLED, 2, 3);
    check_vppb(e + 0x0, VPPB_BOUND_PORT, 0);
    check_vppb(e + 0x4, VPPB_BOUND_PORT, 1);

    /* Past the last vPPB of both, with a limit of 1 */
    outlen = sizeof(out);
    g_assert_cmphex(get_vcs_info(&f, 200, 1, ids, 2, out, &outlen),
                    ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmpuint(outlen, ==, 4 + (4 + 4) * 2);
    e = check_vcs_block(out + 4, 1, VCS_ENABLED, 3, 2);
    check_vppb(e, VPPB_UNBOUND, 0);
    e = check_vcs_block(e + 4, 0, VCS_ENABLED, 2, 3);
    check_vppb(e, VPPB_UNBOUND, 0);

    switch_shutdown(&s);
}

/*
 * vPPB List Limit and Number of VCSs "shall have a minimum value of 1"
 * (CXL r4.0 Table 7-32): 0 is Invalid Input, and so is a request whose
 * response does not fit in the maximum the CCI returns, which Set
 * Response Message Limit sets. A payload that is not 3 bytes and the VCS
 * IDs is Invalid Payload Length.
 */
static void test_pbr_vcs_info_invalid(void)
{
    uint8_t ids[16] = { 0 };
    uint8_t in[4] = { 0, 3, 1, 0 };
    uint8_t out[4 + 16 * (4 + 3 * 4)];
    uint8_t limit = 8;
    size_t outlen;
    SwitchState s, r;

    ds_es_setup(&s, &r);

    outlen = sizeof(out);
    g_assert_cmphex(get_vcs_info(&r, 0, 0, ids, 1, out, &outlen),
                    ==, CXL_MBOX_RC_INVALID_INPUT);
    outlen = sizeof(out);
    g_assert_cmphex(get_vcs_info(&r, 0, 1, ids, 0, out, &outlen),
                    ==, CXL_MBOX_RC_INVALID_INPUT);

    g_assert_cmphex(switch_cmd(&r, CXL_OP_GET_VCS_INFO, in, 2, NULL, NULL),
                    ==, CXL_MBOX_RC_INVALID_PAYLOAD_LEN);
    g_assert_cmphex(switch_cmd(&r, CXL_OP_GET_VCS_INFO, in, 3, NULL, NULL),
                    ==, CXL_MBOX_RC_INVALID_PAYLOAD_LEN);
    in[0x2] = 0;
    g_assert_cmphex(switch_cmd(&r, CXL_OP_GET_VCS_INFO, in, 4, NULL, NULL),
                    ==, CXL_MBOX_RC_INVALID_PAYLOAD_LEN);
    in[0x2] = 2;
    g_assert_cmphex(switch_cmd(&r, CXL_OP_GET_VCS_INFO, in, 4, NULL, NULL),
                    ==, CXL_MBOX_RC_INVALID_PAYLOAD_LEN);

    /*
     * 16 blocks of 4 + 2 * 4 bytes, for VCS 0 of pbr2, fit in 2^8 bytes,
     * 16 blocks of 4 + 3 * 4 bytes, for VCS 0 of pbr0, do not: pbr0
     * returns the first 15, those that fit whole
     */
    g_assert_cmphex(switch_cmd(&r, CXL_OP_SET_RESPONSE_MSG_LIMIT, &limit, 1,
                               NULL, NULL), ==, CXL_MBOX_RC_SUCCESS);
    outlen = sizeof(out);
    g_assert_cmphex(get_vcs_info(&r, 0, 3, ids, 16, out, &outlen),
                    ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmpuint(outlen, ==, 4 + 16 * (4 + 2 * 4));
    r = SWITCH_VIA(&s, to_pbr0);
    g_assert_cmphex(switch_cmd(&r, CXL_OP_SET_RESPONSE_MSG_LIMIT, &limit, 1,
                               NULL, NULL), ==, CXL_MBOX_RC_SUCCESS);
    outlen = sizeof(out);
    g_assert_cmphex(get_vcs_info(&r, 0, 3, ids, 15, out, &outlen),
                    ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmpuint(outlen, ==, 4 + 15 * (4 + 3 * 4));
    outlen = sizeof(out);
    g_assert_cmphex(get_vcs_info(&r, 0, 3, ids, 16, out, &outlen),
                    ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmpuint(out[0x0], ==, 15);
    g_assert_cmpuint(outlen, ==, 4 + 15 * (4 + 3 * 4));

    switch_shutdown(&s);
}

/*
 * A PBR switch whose VCS has its upstream port, physical port 63, and 63
 * downstream ports, physical ports 0 to 62: 64 vPPBs, so that a block of
 * all of them, 4 + 64 * 4 bytes, does not fit in a response of 2^8 bytes.
 * Its Switch Mailbox CCI has the PBR Switch Command Set, to reach its
 * MCTP-based CCI by Fabric Crawl Out.
 */
#define BIG_VCS_DSPS    63

static char *big_vcs_cmdline(void)
{
    GString *c = g_string_new(QEMU_PBR_SWITCH_DEV ",x-mailbox-fmapi=on "
                              "-machine q35,cxl=on "
                              "-device pxb-cxl,id=cxl.1,bus=pcie.0,bus_nr=12 "
                              "-device cxl-rp,id=rp0,bus=cxl.1,port=0,"
                              "chassis=0,slot=2 "
                              "-device cxl-upstream,id=us0,bus=rp0,"
                              "port=" stringify(BIG_VCS_DSPS) ","
                              "sn=" stringify(USP_SN) ",pbr-switch=pbr0 "
                              "-device cxl-switch-mailbox-cci,id=swcci0,"
                              "bus=pcie.0,addr=0x5,target=us0 "
                              "-M cxl-fmw.0.targets.0=cxl.1,"
                              "cxl-fmw.0.size=4G");
    int i;

    for (i = 0; i < BIG_VCS_DSPS; i++) {
        g_string_append_printf(c, " -device cxl-downstream,id=dsp%d,bus=us0,"
                               "port=%d,chassis=0,slot=%d,addr=%d.%d%s",
                               i, i, 4 + i, i / 8, i % 8,
                               i % 8 ? "" : ",multifunction=on");
    }

    return g_string_free(c, false);
}

/*
 * A response holds the VCS Information Blocks that fit whole in it, in
 * the order of the request (CXL r4.0 Section 8.2.10.1.3, Table 7-33), and
 * is Invalid Input when not even the first one does: the spec does not
 * say what then.
 */
static void test_pbr_vcs_info_clamp(void)
{
    g_autofree char *cmdline = big_vcs_cmdline();
    const uint8_t ids[2] = { 0, 0 };
    uint8_t out[4 + 2 * (4 + 64 * 4)];
    uint8_t limit = 8;
    size_t outlen;
    SwitchState s, r;

    switch_boot(&s, cmdline);
    claim_primary(&s);
    r = SWITCH_VIA(&s, to_pbr0);

    outlen = sizeof(out);
    g_assert_cmphex(get_vcs_info(&r, 0, 255, ids, 2, out, &outlen),
                    ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmpuint(out[0x0], ==, 2);
    g_assert_cmpuint(outlen, ==, sizeof(out));
    check_vcs_block(out + 4, 0, VCS_ENABLED, BIG_VCS_DSPS, 1 + BIG_VCS_DSPS);

    g_assert_cmphex(switch_cmd(&r, CXL_OP_SET_RESPONSE_MSG_LIMIT, &limit, 1,
                               NULL, NULL), ==, CXL_MBOX_RC_SUCCESS);
    /* 4 + 4 + 62 * 4 bytes fit in 2^8, with 63 entries they do not */
    outlen = sizeof(out);
    g_assert_cmphex(get_vcs_info(&r, 0, 62, ids, 2, out, &outlen),
                    ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmpuint(out[0x0], ==, 1);
    g_assert_cmpuint(outlen, ==, 4 + 4 + 62 * 4);
    outlen = sizeof(out);
    g_assert_cmphex(get_vcs_info(&r, 0, 63, ids, 2, out, &outlen),
                    ==, CXL_MBOX_RC_INVALID_INPUT);
    outlen = sizeof(out);
    g_assert_cmphex(get_vcs_info(&r, 0, 255, ids, 1, out, &outlen),
                    ==, CXL_MBOX_RC_INVALID_INPUT);

    switch_shutdown(&s);
}

/*
 * Get Virtual CXL Switch Info is not one of the commands an FM that is
 * not the primary FM may send (CXL r4.0 Section 7.7.12.2), nor in the CEL
 * such an FM reads. The primary FM sees it there, with no Command Effect.
 */
static void test_pbr_vcs_info_gate(void)
{
    const uint8_t vcs0[] = { 0 };
    g_autofree uint8_t *cel = NULL;
    g_autofree uint8_t *full = NULL;
    uint32_t size, full_size;
    uint8_t out[4 + 4 + 2 * 4];
    size_t outlen = sizeof(out);
    SwitchState s, r;

    switch_boot_at(&s, QEMU_PBR_DS_ES, QPCI_DEVFN(0x5, 0));
    claim_primary(&s);
    r = SWITCH_VIA(&s, to_pbr2);

    g_assert_cmphex(get_vcs_info(&r, 0, 2, vcs0, 1, out, &outlen),
                    ==, CXL_MBOX_RC_UNSUPPORTED);
    cel = read_cel(&r, &size);
    g_assert_cmpint(cel_effect(cel, size, CXL_OP_GET_VCS_INFO), ==, -1);

    claim_remote(&r, SW_PID2);
    outlen = sizeof(out);
    g_assert_cmphex(get_vcs_info(&r, 0, 2, vcs0, 1, out, &outlen),
                    ==, CXL_MBOX_RC_SUCCESS);
    full = read_cel(&r, &full_size);
    g_assert_cmpint(cel_effect(full, full_size, CXL_OP_GET_VCS_INFO), ==, 0);

    switch_shutdown(&s);
}

/*
 * Get Virtual CXL Switch Info is prohibited on a Switch Host Mailbox (CXL
 * r4.0 Table 8-397): that of a PBR switch with x-mailbox-fmapi, which
 * adds only the PBR Switch Command Set, that of a vUSP, and that of a PBR
 * switch without x-mailbox-fmapi.
 */
static void test_pbr_vcs_info_mailbox(void)
{
    g_autofree uint8_t *cel = NULL;
    uint8_t in[4] = { 0, 1, 1, 0 };
    uint32_t size;
    SwitchState s, r, v;

    ds_es_setup(&s, &r);

    g_assert_cmphex(cxl_mbox_cmd(&s.mb, CXL_OP_GET_VCS_INFO, in, sizeof(in),
                                 NULL, NULL), ==, CXL_MBOX_RC_UNSUPPORTED);
    cel = read_cel(&s, &size);
    g_assert_cmpint(cel_effect(cel, size, CXL_OP_GET_VCS_INFO), ==, -1);

    v.qs = s.qs;
    v.via = NULL;
    v.nvia = 0;
    cxl_mbox_init_at(&v.mb, v.qs->pcibus, SWCCI2_DEVFN, SWCCI_BAR);
    g_assert_cmphex(cxl_mbox_cmd(&v.mb, CXL_OP_GET_VCS_INFO, in, sizeof(in),
                                 NULL, NULL), ==, CXL_MBOX_RC_UNSUPPORTED);
    cxl_mbox_uninit(&v.mb);
    switch_shutdown(&s);

    switch_boot(&s, QEMU_PBR_SWITCH);
    claim_primary(&s);
    g_assert_cmphex(cxl_mbox_cmd(&s.mb, CXL_OP_GET_VCS_INFO, in, sizeof(in),
                                 NULL, NULL), ==, CXL_MBOX_RC_UNSUPPORTED);
    switch_shutdown(&s);
}

typedef struct WarnConfig {
    const char *name;
    const char *cmdline;
    /* The warning QEMU must give, NULL for none */
    const char *warn;
} WarnConfig;

/* Command lines QEMU starts with, warning or not */
static const WarnConfig warn_configs[] = {
    {
        "ds-es",
        QEMU_PBR_DS_ES,
        NULL,
    }, {
        /* CXL r4.0 Section 7.7.6.1 */
        "ds-es-no-mailbox",
        QEMU_PBR_DS_ES_NO_MBOX,
        "*warning: 'vus0', the upstream port of a Downstream ES VCS of PBR "
        "switch 'pbr2', has no Switch Mailbox CCI*",
    }, {
        /* No PBR link joins the two switches */
        "vdsp-unreachable",
        QEMU_PBR_SWITCH " " QEMU_PBR_SWITCH1_DEV " "
        "-device cxl-upstream,id=vus0,bus=dsp1,pbr-switch=pbr1 "
        "-device cxl-switch-mailbox-cci,bus=pcie.0,addr=0x7,target=vus0",
        "*warning: 'dsp1', a vDSP of PBR switch 'pbr0', leads to PBR switch "
        "'pbr1', which its PBR links do not reach*",
    },
};

static void test_warn_config(const void *data)
{
    const WarnConfig *c = data;

    if (g_test_subprocess()) {
        qtest_quit(qtest_init(c->cmdline));
        return;
    }

    g_test_trap_subprocess(NULL, 0, 0);
    g_test_trap_assert_passed();
    if (c->warn) {
        g_test_trap_assert_stderr(c->warn);
    } else {
        g_test_trap_assert_stderr_unmatched("*warning*");
    }
}

static const struct {
    const char *name;
    void (*fn)(const void *data);
} hbr_tests[] = {
    { "identify", test_hbr_identify },
    { "identify-switch-device", test_hbr_identify_switch_device },
    { "payload-length", test_hbr_payload_length },
    { "timestamp", test_hbr_timestamp },
    { "no-pbr-commands", test_hbr_no_pbr_commands },
    { "no-pbr-switch-commands", test_hbr_no_pbr_switch_commands },
    { "tunnel", test_hbr_tunnel },
    { "tunnel-t3-timestamp", test_hbr_tunnel_t3_timestamp },
    { "tunnel-message-length", test_hbr_tunnel_message_length },
    { "tunnel-layers", test_hbr_tunnel_layers },
    { "tunnel-request-size", test_hbr_tunnel_request_size },
    { "tunnel-t3-identify-pbr", test_hbr_tunnel_t3_identify_pbr },
    { "tunnel-t3-read-cdat", test_hbr_tunnel_t3_read_cdat },
    { "cel", test_hbr_cel },
    { "cel-get-log", test_hbr_cel_get_log },
    { "port-state", test_hbr_port_state },
    { "no-vcs-info", test_hbr_no_vcs_info },
};

static const SwitchConfig hbr_switch = { QEMU_HBR_SWITCH, false, 1 };
static const SwitchConfig hbr_switch_unlinked_pbr = {
    QEMU_HBR_SWITCH_UNLINKED_PBR, false, 1
};
static const SwitchConfig pbr_switch_claimed = {
    QEMU_PBR_SWITCH, true, PBR_MAX_VCS
};

int main(int argc, char **argv)
{
    int i;

    g_test_init(&argc, &argv, NULL);

    for (i = 0; i < ARRAY_SIZE(hbr_tests); i++) {
        g_autofree char *hbr = g_strdup_printf("/cxl/pbr/hbr/%s",
                                               hbr_tests[i].name);
        g_autofree char *unlinked =
            g_strdup_printf("/cxl/pbr/hbr-unlinked-pbr-switch/%s",
                            hbr_tests[i].name);

        qtest_add_data_func(hbr, &hbr_switch, hbr_tests[i].fn);
        qtest_add_data_func(unlinked, &hbr_switch_unlinked_pbr,
                            hbr_tests[i].fn);
    }
    for (i = 0; i < ARRAY_SIZE(hbr_pbr_tests); i++) {
        g_autofree char *path = g_strdup_printf("/cxl/pbr/pbr/hbr-%s",
                                                hbr_pbr_tests[i].name);

        qtest_add_data_func(path, &pbr_switch_claimed,
                            hbr_pbr_tests[i].fn);
    }
    for (i = 0; i < ARRAY_SIZE(bad_configs); i++) {
        g_autofree char *path = g_strdup_printf("/cxl/pbr/bad-config/%s",
                                                bad_configs[i].name);

        qtest_add_data_func(path, &bad_configs[i], test_bad_config);
    }
    for (i = 0; i < ARRAY_SIZE(warn_configs); i++) {
        g_autofree char *path = g_strdup_printf("/cxl/pbr/warn-config/%s",
                                                warn_configs[i].name);

        qtest_add_data_func(path, &warn_configs[i], test_warn_config);
    }
    qtest_add_data_func("/cxl/pbr/bad-config/x-port-drt-too-long",
                        bad_config_port_drt_too_long(), test_bad_config);

    qtest_add_func("/cxl/pbr/hbr/tunnel-t3-read-cdat-limit",
                   test_hbr_tunnel_t3_read_cdat_limit);
    qtest_add_func("/cxl/pbr/hbr/port-number-twice",
                   test_hbr_port_number_twice);
    qtest_add_func("/cxl/pbr/switch/create", test_pbr_switch_create);
    qtest_add_func("/cxl/pbr/switch/bad-sn", test_pbr_switch_bad_sn);
    qtest_add_func("/cxl/pbr/switch/no-hotplug", test_pbr_switch_no_hotplug);
    qtest_add_func("/cxl/pbr/pbr/identify", test_pbr_identify);
    qtest_add_func("/cxl/pbr/pbr/cel", test_pbr_cel);
    qtest_add_func("/cxl/pbr/pbr/read-cdat", test_pbr_read_cdat);
    qtest_add_func("/cxl/pbr/pbr/ingress-fm-pid", test_pbr_ingress_fm_pid);
    qtest_add_func("/cxl/pbr/pbr/claim/primary", test_pbr_claim_primary);
    qtest_add_func("/cxl/pbr/pbr/claim/primary-twice",
                   test_pbr_claim_primary_twice);
    qtest_add_func("/cxl/pbr/pbr/claim/pid-none", test_pbr_claim_pid_none);
    qtest_add_func("/cxl/pbr/pbr/claim/reserved-op",
                   test_pbr_claim_reserved_op);
    qtest_add_func("/cxl/pbr/pbr/claim/unclaimed", test_pbr_claim_unclaimed);
    qtest_add_func("/cxl/pbr/pbr/claim/update-pid",
                   test_pbr_claim_update_pid);
    qtest_add_func("/cxl/pbr/pbr/claim/secondary", test_pbr_claim_secondary);
    qtest_add_func("/cxl/pbr/pbr/claim/promote", test_pbr_claim_promote);
    qtest_add_func("/cxl/pbr/pbr/claim/reset", test_pbr_claim_reset);
    qtest_add_func("/cxl/pbr/pbr/claim/read-cdat", test_pbr_claim_read_cdat);
    qtest_add_func("/cxl/pbr/pbr/gate/unclaimed", test_pbr_gate_unclaimed);
    qtest_add_func("/cxl/pbr/pbr/gate/registrations",
                   test_pbr_gate_registrations);
    qtest_add_func("/cxl/pbr/pbr/gate/reset", test_pbr_gate_reset);
    qtest_add_func("/cxl/pbr/pbr/gate/ingress-fm-pid",
                   test_pbr_gate_ingress_fm_pid);
    qtest_add_func("/cxl/pbr/pbr/gate/logs", test_pbr_gate_logs);
    qtest_add_func("/cxl/pbr/pbr/fmapi/off", test_pbr_fmapi_off);
    qtest_add_func("/cxl/pbr/pbr/fmapi/gate", test_pbr_fmapi_gate);
    qtest_add_func("/cxl/pbr/pbr/fmapi/no-rgt", test_pbr_fmapi_no_rgt);
    qtest_add_func("/cxl/pbr/pbr/fmapi/rgt-gate", test_pbr_fmapi_rgt_gate);
    qtest_add_func("/cxl/pbr/pbr/fmapi/identify-switch",
                   test_pbr_identify_switch);
    qtest_add_func("/cxl/pbr/pbr/fmapi/identify-switch-tables",
                   test_pbr_identify_switch_tables);
    qtest_add_func("/cxl/pbr/pbr/fmapi/pid-targets", test_pbr_pid_targets);
    qtest_add_func("/cxl/pbr/pbr/fmapi/pid-targets-host-pids",
                   test_pbr_pid_targets_host_pids);
    qtest_add_func("/cxl/pbr/pbr/fmapi/configure-pids",
                   test_pbr_configure_pids);
    qtest_add_func("/cxl/pbr/pbr/fmapi/configure-pids-invalid",
                   test_pbr_configure_pids_invalid);
    qtest_add_func("/cxl/pbr/pbr/fmapi/configure-pids-host-pids",
                   test_pbr_configure_pids_host_pids);
    qtest_add_func("/cxl/pbr/pbr/fmapi/configure-pids-claim",
                   test_pbr_configure_pids_claim);
    qtest_add_func("/cxl/pbr/pbr/fmapi/configure-pids-reset",
                   test_pbr_configure_pids_reset);
    qtest_add_func("/cxl/pbr/pbr/fmapi/configure-pids-migrate",
                   test_pbr_configure_pids_migrate);
    qtest_add_func("/cxl/pbr/pbr/fmapi/table-descs", test_pbr_table_descs);
    qtest_add_func("/cxl/pbr/pbr/fmapi/table-descs-port-drt",
                   test_pbr_table_descs_port_drt);
    qtest_add_func("/cxl/pbr/pbr/fmapi/drt", test_pbr_drt);
    qtest_add_func("/cxl/pbr/pbr/fmapi/drt-payload-max",
                   test_pbr_drt_payload_max);
    qtest_add_func("/cxl/pbr/pbr/fmapi/drt-rgt", test_pbr_drt_rgt);
    qtest_add_func("/cxl/pbr/pbr/fmapi/drt-reset", test_pbr_drt_reset);
    qtest_add_func("/cxl/pbr/pbr/fmapi/drt-migrate", test_pbr_drt_migrate);
    qtest_add_func("/cxl/pbr/pbr/fmapi/rgt", test_pbr_rgt);
    qtest_add_func("/cxl/pbr/pbr/fmapi/rgt-payload-max",
                   test_pbr_rgt_payload_max);
    qtest_add_func("/cxl/pbr/pbr/fmapi/rgt-reset", test_pbr_rgt_reset);
    qtest_add_func("/cxl/pbr/pbr/fmapi/rgt-migrate", test_pbr_rgt_migrate);
    qtest_add_func("/cxl/pbr/pbr/port-state", test_pbr_port_state);
    qtest_add_func("/cxl/pbr/pbr/tunnel", test_pbr_tunnel);
    qtest_add_func("/cxl/pbr/link/pid-targets", test_pbr_link_pid_targets);
    qtest_add_func("/cxl/pbr/link/shared-pid", test_pbr_link_shared_pid);
    qtest_add_func("/cxl/pbr/link/drt", test_pbr_link_drt);
    qtest_add_func("/cxl/pbr/link/no-hotplug", test_pbr_link_no_hotplug);
    qtest_add_func("/cxl/pbr/link/identify-switch-device",
                   test_pbr_link_identify_switch_device);
    qtest_add_func("/cxl/pbr/link/port-state", test_pbr_link_port_state);
    qtest_add_func("/cxl/pbr/link/port-control", test_pbr_link_port_control);
    qtest_add_func("/cxl/pbr/link/partner", test_pbr_link_partner);
    qtest_add_func("/cxl/pbr/link/partner-invalid",
                   test_pbr_link_partner_invalid);
    qtest_add_func("/cxl/pbr/link/partner-live", test_pbr_link_partner_live);
    qtest_add_func("/cxl/pbr/link/migrate", test_pbr_link_migrate);
    qtest_add_func("/cxl/pbr/crawl/port", test_pbr_crawl_port);
    qtest_add_func("/cxl/pbr/crawl/port-invalid",
                   test_pbr_crawl_port_invalid);
    qtest_add_func("/cxl/pbr/crawl/claim", test_pbr_crawl_claim);
    qtest_add_func("/cxl/pbr/crawl/link-partner",
                   test_pbr_crawl_link_partner);
    qtest_add_func("/cxl/pbr/crawl/layers", test_pbr_crawl_layers);
    qtest_add_func("/cxl/pbr/crawl/response-size",
                   test_pbr_crawl_response_size);
    qtest_add_func("/cxl/pbr/crawl/request-size",
                   test_pbr_crawl_request_size);
    qtest_add_func("/cxl/pbr/crawl/identify-switch-device",
                   test_pbr_crawl_identify_switch_device);
    qtest_add_func("/cxl/pbr/crawl/promote", test_pbr_crawl_promote);
    qtest_add_func("/cxl/pbr/crawl/pid", test_pbr_crawl_pid);
    qtest_add_func("/cxl/pbr/crawl/pid-hops", test_pbr_crawl_pid_hops);
    qtest_add_func("/cxl/pbr/crawl/pid-edge", test_pbr_crawl_pid_edge);
    qtest_add_func("/cxl/pbr/crawl/pid-rgt", test_pbr_crawl_pid_rgt);
    qtest_add_func("/cxl/pbr/crawl/pid-port-drt",
                   test_pbr_crawl_pid_port_drt);
    qtest_add_func("/cxl/pbr/crawl/pid-peer-drt",
                   test_pbr_crawl_pid_peer_drt);
    qtest_add_func("/cxl/pbr/pbr/mailbox-no-hotplug",
                   test_pbr_mailbox_no_hotplug);
    qtest_add_func("/cxl/pbr/pbr/mailbox-unplug", test_pbr_mailbox_unplug);
    qtest_add_func("/cxl/pbr/vcs/identify-switch-device",
                   test_pbr_vcs_identify_switch_device);
    qtest_add_func("/cxl/pbr/vcs/pid-targets", test_pbr_vcs_pid_targets);
    qtest_add_func("/cxl/pbr/vcs/ports", test_pbr_vcs_ports);
    qtest_add_func("/cxl/pbr/vcs/vcs-id", test_pbr_vcs_id);
    qtest_add_func("/cxl/pbr/vcs/promote", test_pbr_vcs_promote);
    qtest_add_func("/cxl/pbr/vcs/unplug", test_pbr_vcs_unplug);
    qtest_add_func("/cxl/pbr/vcs/no-hotplug", test_pbr_vcs_no_hotplug);
    qtest_add_func("/cxl/pbr/ds-es/host", test_pbr_ds_es_host);
    qtest_add_func("/cxl/pbr/ds-es/remote", test_pbr_ds_es_remote);
    qtest_add_func("/cxl/pbr/ds-es/unplug", test_pbr_ds_es_unplug);
    qtest_add_func("/cxl/pbr/vcs-info/host-es", test_pbr_vcs_info_host_es);
    qtest_add_func("/cxl/pbr/vcs-info/ds-es", test_pbr_vcs_info_ds_es);
    qtest_add_func("/cxl/pbr/vcs-info/several", test_pbr_vcs_info_several);
    qtest_add_func("/cxl/pbr/vcs-info/invalid", test_pbr_vcs_info_invalid);
    qtest_add_func("/cxl/pbr/vcs-info/clamp", test_pbr_vcs_info_clamp);
    qtest_add_func("/cxl/pbr/vcs-info/gate", test_pbr_vcs_info_gate);
    qtest_add_func("/cxl/pbr/vcs-info/mailbox", test_pbr_vcs_info_mailbox);
    qtest_add_func("/cxl/pbr/bind/bind", test_pbr_bind);
    qtest_add_func("/cxl/pbr/bind/invalid", test_pbr_bind_invalid);
    qtest_add_func("/cxl/pbr/bind/reset", test_pbr_bind_reset);
    qtest_add_func("/cxl/pbr/bind/migrate", test_pbr_bind_migrate);
    qtest_add_func("/cxl/pbr/bind/cdat", test_pbr_bind_cdat);

    return g_test_run();
}
