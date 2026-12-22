/*
 * QTest testcase for CXL G-FAM devices (GFDs) in a PBR fabric
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/bitops.h"
#include "qemu/bswap.h"
#include "libqtest.h"
#include "qobject/qdict.h"
#include "libqos/libqos-pc.h"
#include "libqos/cxl-mbox.h"

/* cxl-switch-mailbox-cci, hw/cxl/switch-mailbox-cci.c */
#define SWCCI_VENDOR_ID     0x19e5
#define SWCCI_DEVICE_ID     0xa123
#define SWCCI_BAR           0

/* The serial numbers of the devices, and the default IDs of a GFD */
#define PBR0_SN             0x5000
#define PBR1_SN             0x5001
#define GFD0_SN             0x6000
#define GFD1_SN             0x6001
#define GFD2_SN             0x6002
#define GFD_VENDOR_ID       0x19e5
#define GFD_DEVICE_ID       0xa129

/* The physical ports of the switches */
#define PBR0_USP            2
#define PBR0_DSP            0
#define PBR0_GFD0           8
#define PBR0_GFD1           9
#define PBR0_FPORT          16
#define PBR1_FPORT          0
#define PBR1_GFD2           4

/*
 * A PBR switch, pbr0, with the PBR Switch Command Set on its Switch
 * Mailbox CCI, for testing, a Type 3 device below its DSP port 0, and two
 * GFDs, gfd0 and gfd1, below its DSPs 8 and 9. The cxl-pbr-switch must
 * come before the devices that refer to it.
 *
 * qtest runs no firmware and libqos neither reaches the pxb-cxl root bus
 * nor programs bridge windows, so the Switch Mailbox CCI function is put
 * on pcie.0, where libqos can map its BAR.
 */
#define QEMU_PBR0 \
    "-device cxl-pbr-switch,id=pbr0,sn=" stringify(PBR0_SN) \
    ",x-mailbox-fmapi=on "

#define QEMU_HOST_PORTS \
    "-machine q35,cxl=on " \
    "-object memory-backend-ram,id=vmem0,size=256M " \
    "-device pxb-cxl,id=cxl.1,bus=pcie.0,bus_nr=12 " \
    "-device cxl-rp,id=rp0,bus=cxl.1,port=0,chassis=0,slot=2 " \
    "-device cxl-upstream,id=us0,bus=rp0,port=" stringify(PBR0_USP) \
    ",sn=0x1234,pbr-switch=pbr0 " \
    "-device cxl-downstream,id=dsp0,bus=us0,port=" stringify(PBR0_DSP) \
    ",chassis=0,slot=4 " \
    "-device cxl-type3,id=t3a,bus=dsp0,volatile-memdev=vmem0,sn=0x3 " \
    "-M cxl-fmw.0.targets.0=cxl.1,cxl-fmw.0.size=4G "

/* The Switch Mailbox CCI of us0, with @props added to its options */
#define QEMU_SWCCI0(props) \
    "-device cxl-switch-mailbox-cci,id=swcci0,bus=pcie.0,addr=0x5," \
    "target=us0" props " "

#define QEMU_HOST QEMU_HOST_PORTS QEMU_SWCCI0("")

#define QEMU_GFD(id, sw, port, sn) \
    "-device cxl-gfd,id=" id ",pbr-switch=" sw ",pbr-port=" \
    stringify(port) ",sn=" stringify(sn) " "

#define GFAM_BASE \
    QEMU_PBR0 QEMU_HOST \
    QEMU_GFD("gfd0", "pbr0", PBR0_GFD0, GFD0_SN) \
    QEMU_GFD("gfd1", "pbr0", PBR0_GFD1, GFD1_SN)

/*
 * Plus a PBR switch that no host sees, pbr1, linked to pbr0 by an ISL,
 * with a GFD, gfd2, below its DSP 4
 */
#define GFAM_MULTI_HOP \
    GFAM_BASE \
    "-device cxl-pbr-switch,id=pbr1,sn=" stringify(PBR1_SN) " " \
    "-device cxl-pbr-link,id=isl0,a=pbr0,a-port=" stringify(PBR0_FPORT) \
    ",b=pbr1,b-port=" stringify(PBR1_FPORT) " " \
    QEMU_GFD("gfd2", "pbr1", PBR1_GFD2, GFD2_SN)

/*
 * As GFAM_BASE, but pbr0 supports GAEs, and the Switch Mailbox CCI of us0
 * is the GAE of VCS 0, with 2 proxy threads and a GAM Buffer of 4 entries
 */
#define SWCCI0_DEVFN        QPCI_DEVFN(0x5, 0)
#define SWCCI1_DEVFN        QPCI_DEVFN(0x6, 0)
#define GAE_THREADS         2
#define GAE_GAM_ENTRIES     4
#define GAE_PROPS \
    ",gae=on,gae-threads=" stringify(GAE_THREADS) \
    ",x-gae-gam-entries=" stringify(GAE_GAM_ENTRIES)
#define QEMU_PBR0_GAES \
    "-device cxl-pbr-switch,id=pbr0,sn=" stringify(PBR0_SN) \
    ",x-mailbox-fmapi=on,gaes=on "
#define GAE_BASE_PROPS(props) \
    QEMU_PBR0_GAES QEMU_HOST_PORTS QEMU_SWCCI0(props) \
    QEMU_GFD("gfd0", "pbr0", PBR0_GFD0, GFD0_SN) \
    QEMU_GFD("gfd1", "pbr0", PBR0_GFD1, GFD1_SN)
#define GAE_BASE GAE_BASE_PROPS(GAE_PROPS)

/*
 * Plus a second VCS of pbr0, VCS 1, whose upstream port us1, physical
 * port 3, is below another root port, with a Switch Mailbox CCI that is
 * no GAE
 */
#define PBR0_USP1           3
#define GAE_TWO_VCS \
    GAE_BASE \
    "-device cxl-rp,id=rp1,bus=cxl.1,port=1,chassis=0,slot=3 " \
    "-device cxl-upstream,id=us1,bus=rp1,port=" stringify(PBR0_USP1) \
    ",sn=0x1235,pbr-switch=pbr0,vcs-id=1 " \
    "-device cxl-switch-mailbox-cci,id=swcci1,bus=pcie.0,addr=0x6," \
    "target=us1 "

/* CXL r4.0 Table 8-215 and Table 8-397 */
#define CXL_OP_IDENTIFY                 0x0001
#define CXL_OP_BG_OP_STATUS             0x0002
#define CXL_OP_GET_RSP_MSG_LIMIT        0x0003
#define CXL_OP_SET_RSP_MSG_LIMIT        0x0004
#define CXL_OP_GET_TIMESTAMP            0x0300
#define CXL_OP_GET_SUPPORTED_LOGS       0x0400
#define CXL_OP_GET_LOG                  0x0401
#define CXL_OP_IDENTIFY_PBR_COMPONENT   0x0700
#define CXL_OP_CLAIM_OWNERSHIP          0x0701
#define CXL_OP_READ_CDAT                0x0702
#define CXL_OP_GET_EVENT_RECORDS        0x0100
#define CXL_OP_CLEAR_EVENT_RECORDS      0x0101
#define CXL_OP_GET_MCTP_EVENT_INT_POL   0x0104
#define CXL_OP_SET_MCTP_EVENT_INT_POL   0x0105
#define CXL_OP_IDENTIFY_MEMORY_DEVICE   0x4000
#define CXL_OP_GET_HEALTH_INFO          0x4200
#define CXL_OP_GET_ALERT_CONFIG         0x4201
#define CXL_OP_SET_ALERT_CONFIG         0x4202
#define CXL_OP_IDENTIFY_GFD             0x4900
#define CXL_OP_GET_GFD_STATUS           0x4901
#define CXL_OP_GET_GFD_REGION_CONFIG    0x4902
#define CXL_OP_SET_GFD_REGION_CONFIG    0x4903
#define CXL_OP_GET_GFD_EXTENT_LISTS     0x4904
#define CXL_OP_GET_GFD_DMP_CONFIG       0x4905
#define CXL_OP_SET_GFD_DMP_CONFIG       0x4906
#define CXL_OP_GFD_DC_ADD               0x4907
#define CXL_OP_GFD_DC_RELEASE           0x4908
#define CXL_OP_GFD_DC_ADD_REFERENCE     0x4909
#define CXL_OP_GFD_DC_REMOVE_REFERENCE  0x490a
#define CXL_OP_GFD_DC_LIST_TAGS         0x490b
#define CXL_OP_GET_GFD_SAT_ENTRY        0x490c
#define CXL_OP_SET_GFD_SAT_ENTRY        0x490d
#define CXL_OP_GET_GFD_QOS_CONTROL      0x490e
#define CXL_OP_SET_GFD_QOS_CONTROL      0x490f
#define CXL_OP_GET_GFD_QOS_STATUS       0x4910
#define CXL_OP_GET_GFD_QOS_BW_LIMIT     0x4911
#define CXL_OP_SET_GFD_QOS_BW_LIMIT     0x4912
#define CXL_OP_GET_GDT_CONFIG           0x4913
#define CXL_OP_SET_GDT_CONFIG           0x4914
#define CXL_OP_IDENTIFY_SWITCH_DEVICE   0x5100
#define CXL_OP_GET_PHYSICAL_PORT_STATE  0x5101
#define CXL_OP_PHYSICAL_PORT_CONTROL    0x5102
#define CXL_OP_FABRIC_CRAWL_OUT         0x5701
#define CXL_OP_GET_PBR_LINK_PARTNER     0x5702
#define CXL_OP_GET_PID_TARGET_LIST      0x5703
#define CXL_OP_SET_DRT                  0x5709
#define CXL_OP_IDENTIFY_PBR_SWITCH      0x5700
#define CXL_OP_CONFIGURE_PID_ASSIGNMENT 0x5704
#define CXL_OP_GET_GAM_BUFFER           0x0109
#define CXL_OP_SET_GAM_BUFFER           0x010a
#define CXL_OP_IDENTIFY_GAE             0x5800
#define CXL_OP_GET_PID_INT_VECTOR       0x5801
#define CXL_OP_GET_PID_ACCESS_VECTORS   0x5802
#define CXL_OP_GET_FAST_IDT_CAPS        0x5803
#define CXL_OP_SET_FAST_IDT_CONFIG      0x5804
#define CXL_OP_GET_FAST_ENTRIES         0x5805
#define CXL_OP_SET_FAST_ENTRIES         0x5806
#define CXL_OP_GET_IDT_ENTRIES          0x5807
#define CXL_OP_SET_IDT_ENTRIES          0x5808
#define CXL_OP_PROXY_GFD_MGMT           0x5809
#define CXL_OP_GET_PROXY_THREAD_STATUS  0x580a
#define CXL_OP_CANCEL_PROXY_THREAD      0x580b
#define CXL_OP_IDENTIFY_VCS_GAE         0x5900
#define CXL_OP_GET_VCS_ACCESS_VECTORS   0x5901
#define CXL_OP_CONFIGURE_VCS_PID_ACCESS 0x5902
#define CXL_OP_GET_VENDPREFIXL0_STATE   0x5903
#define CXL_OP_SET_VENDPREFIXL0_STATE   0x5904

/* CXL r4.0 Table 8-208: Command Return Codes not in libqos/cxl-mbox.h */
#define CXL_MBOX_RC_INVALID_HANDLE      0x000e
#define CXL_MBOX_RC_RESOURCES_EXHAUSTED 0x001d
#define CXL_MBOX_RC_INVALID_EXTENT_LIST 0x001e

/* CXL r4.0 Table 8-303: PID field value for none assigned or no FM */
#define CXL_PBR_PID_NONE                0xfff

/* The FM, and the PIDs it assigns */
#define FM_PID                          0x001
#define PBR0_PID                        0x100
#define PBR1_PID                        0x101
#define GFD0_PID                        0x200
#define GFD2_PID                        0x202

static const uint8_t fm_uuid[0x10] = {
    0x47, 0x46, 0x41, 0x4d, 0x20, 0x46, 0x4d, 0x20,
    0x55, 0x55, 0x49, 0x44, 0x00, 0x00, 0x00, 0x01,
};
static const uint8_t zero_uuid[0x10];

/* Fabric Crawl Out, CXL r4.0 Table 7-115: Target Type */
#define CRAWL_PORT                      0x0
#define CRAWL_PID                       0x1
#define CRAWL(type, target) { CXL_OP_FABRIC_CRAWL_OUT, type, target }

typedef struct GFamState {
    QOSState *qs;
    QCXLMbox mb;
} GFamState;

static void gfam_boot(GFamState *s, const char *cmdline)
{
    s->qs = qtest_pc_boot("%s", cmdline);
    cxl_mbox_init(&s->mb, s->qs->pcibus, SWCCI_VENDOR_ID, SWCCI_DEVICE_ID,
                  SWCCI_BAR);
}

static void gfam_shutdown(GFamState *s)
{
    cxl_mbox_uninit(&s->mb);
    qtest_shutdown(s->qs);
}

/*
 * Send @opcode through the @n tunnelling commands @via, which must all
 * succeed, or to pbr0 itself if @n is 0. Returns the return code of
 * @opcode, whose output payload goes to @out as cxl_mbox_cmd() puts it.
 */
static uint16_t via_cmd(GFamState *s, const QCXLTunnel *via, int n,
                        uint16_t opcode, const void *in, size_t inlen,
                        void *out, size_t *outlen)
{
    uint16_t rc;
    int level;

    if (!n) {
        return cxl_mbox_cmd(&s->mb, opcode, in, inlen, out, outlen);
    }
    rc = cxl_mbox_tunnel_via(&s->mb, via, n, opcode, in, inlen, out, outlen,
                             &level);
    g_assert_cmpint(level, ==, n);

    return rc;
}

/*
 * As via_cmd(), but returns the return code of the outermost tunnelling
 * command that did not succeed, if one did not
 */
static uint16_t via_cmd_any(GFamState *s, const QCXLTunnel *via, int n,
                            uint16_t opcode, const void *in, size_t inlen,
                            int *level)
{
    return cxl_mbox_tunnel_via(&s->mb, via, n, opcode, in, inlen, NULL, NULL,
                               level);
}

/* The routes to the GFDs used by the tests */
static const QCXLTunnel to_gfd0_port[] = { CRAWL(CRAWL_PORT, PBR0_GFD0) };
static const QCXLTunnel to_gfd1_port[] = { CRAWL(CRAWL_PORT, PBR0_GFD1) };
static const QCXLTunnel to_gfd0_pid[] = { CRAWL(CRAWL_PID, GFD0_PID) };
static const QCXLTunnel to_pbr1_port[] = { CRAWL(CRAWL_PORT, PBR0_FPORT) };
static const QCXLTunnel to_pbr1_pid[] = { CRAWL(CRAWL_PID, PBR1_PID) };
static const QCXLTunnel to_gfd2_layers[] = {
    CRAWL(CRAWL_PID, PBR1_PID), CRAWL(CRAWL_PORT, PBR1_GFD2),
};
static const QCXLTunnel to_gfd2_pid[] = { CRAWL(CRAWL_PID, GFD2_PID) };

/* CXL r4.0 Section 8.2.10.8.2: Claim Ownership operations, Table 8-304 */
#define CLAIM_REGISTER_PRIMARY          0x0

/*
 * Claim Ownership operation 0 through @via, registering FM_PID as the
 * primary FM and assigning @pid. Returns its return code.
 */
static uint16_t claim(GFamState *s, const QCXLTunnel *via, int n,
                      uint16_t pid)
{
    uint8_t in[0x15] = { 0 }, out[0x24];
    size_t outlen = sizeof(out);
    uint16_t rc;

    in[0x0] = CLAIM_REGISTER_PRIMARY;
    stw_le_p(in + 0x1, FM_PID);
    memcpy(in + 0x3, fm_uuid, sizeof(fm_uuid));
    stw_le_p(in + 0x13, pid);

    rc = via_cmd(s, via, n, CXL_OP_CLAIM_OWNERSHIP, in, sizeof(in),
                 out, &outlen);
    if (rc == CXL_MBOX_RC_SUCCESS) {
        /* Table 8-305 */
        g_assert_cmpuint(outlen, ==, sizeof(out));
        g_assert_cmphex(lduw_le_p(out + 0x0), ==, FM_PID);
        g_assert_cmpmem(out + 0x2, 0x10, fm_uuid, sizeof(fm_uuid));
        g_assert_cmphex(lduw_le_p(out + 0x12), ==, CXL_PBR_PID_NONE);
    }

    return rc;
}

/*
 * Claim pbr0 through its Switch Mailbox CCI, which then accepts every
 * command from FM_PID, the FM using it, and forwards that PID with the
 * commands it crawls out (CXL r4.0 Section 7.7.12.2)
 */
static void claim_pbr0(GFamState *s)
{
    g_assert_cmphex(claim(s, NULL, 0, PBR0_PID), ==, CXL_MBOX_RC_SUCCESS);
}

/*
 * CXL r4.0 Section 8.2.10.8.1: Identify PBR Component (Opcode 0700h),
 * through @via: check the PID and the primary FM it reports
 */
static void check_pbr_component(GFamState *s, const QCXLTunnel *via, int n,
                                uint16_t pid, uint16_t primary_pid,
                                const uint8_t *primary_uuid)
{
    uint8_t out[0x26];
    size_t outlen = sizeof(out);

    g_assert_cmphex(via_cmd(s, via, n, CXL_OP_IDENTIFY_PBR_COMPONENT, NULL, 0,
                            out, &outlen), ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmpuint(outlen, ==, sizeof(out));
    g_assert_cmphex(lduw_le_p(out + 0x0), ==, pid);
    g_assert_cmphex(lduw_le_p(out + 0x2), ==, primary_pid);
    g_assert_cmpmem(out + 0x4, 0x10, primary_uuid, 0x10);
    g_assert_cmphex(lduw_le_p(out + 0x14), ==, CXL_PBR_PID_NONE);
    g_assert_cmpmem(out + 0x16, 0x10, zero_uuid, 0x10);
}

/*
 * CXL r4.0 Section 8.2.10.1.1: Identify (Opcode 0001h), Table 8-216,
 * through @via: a GFD, Component Type 04h, with serial number @sn
 */
static void check_identify_gfd(GFamState *s, const QCXLTunnel *via, int n,
                               uint64_t sn)
{
    uint8_t out[0x12];
    size_t outlen = sizeof(out);

    g_assert_cmphex(via_cmd(s, via, n, CXL_OP_IDENTIFY, NULL, 0, out,
                            &outlen), ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmpuint(outlen, ==, sizeof(out));
    g_assert_cmphex(lduw_le_p(out + 0x0), ==, GFD_VENDOR_ID);
    g_assert_cmphex(lduw_le_p(out + 0x2), ==, GFD_DEVICE_ID);
    g_assert_cmphex(lduw_le_p(out + 0x4), ==, 0);
    g_assert_cmphex(lduw_le_p(out + 0x6), ==, 0);
    g_assert_cmphex(ldq_le_p(out + 0x8), ==, sn);
    /* 2^10 bytes, all that a GFD has through one layer of tunnelling */
    g_assert_cmpuint(out[0x10], ==, n == 1 ? 10 : 9);
    g_assert_cmphex(out[0x11], ==, 0x04);
}

/*
 * CXL r4.0 Section 7.7.13.10: Set DRT (Opcode 5709h), Table 7-134, through
 * @via: DRT 0 entry @dpid routes to physical port @port
 */
static void set_drt_port(GFamState *s, const QCXLTunnel *via, int n,
                         uint16_t dpid, uint8_t port)
{
    uint8_t in[6 + 2] = { 0 };

    in[0x0] = 0;        /* DRT Index */
    stw_le_p(in + 0x2, 1);
    stw_le_p(in + 0x4, dpid);
    in[0x6] = 0x1;      /* Entry Type: physical port, Table 7-133 */
    in[0x7] = port;
    g_assert_cmphex(via_cmd(s, via, n, CXL_OP_SET_DRT, in, sizeof(in),
                            NULL, NULL), ==, CXL_MBOX_RC_SUCCESS);
}

/* A configuration that QEMU refuses, and what it says */
typedef struct BadConfig {
    const char *name;
    const char *cmdline;
    const char *err;
} BadConfig;

static const BadConfig bad_configs[] = {
    {
        /* CXL r4.0 Section 7.7.5: "GFD may be connected only to a PBR DSP" */
        "no-switch",
        "-machine q35 -device cxl-gfd,id=gfd0,sn=1",
        "*GFD 'gfd0' must be connected to a PBR switch with pbr-switch*",
    }, {
        "no-sn",
        QEMU_PBR0 "-device cxl-gfd,id=gfd0,pbr-switch=pbr0",
        "*GFD 'gfd0' must have a serial number with sn*",
    }, {
        /* The physical ports of a switch have one number each */
        "port-dsp",
        GFAM_BASE QEMU_GFD("gfd2", "pbr0", PBR0_DSP, GFD2_SN),
        "*'gfd2' has physical port number 0 of PBR switch 'pbr0', already "
        "used by 'dsp0'*",
    }, {
        "port-usp",
        GFAM_BASE QEMU_GFD("gfd2", "pbr0", PBR0_USP, GFD2_SN),
        "*'gfd2' has physical port number 2 of PBR switch 'pbr0', already "
        "used by 'us0'*",
    }, {
        "port-gfd",
        GFAM_BASE QEMU_GFD("gfd2", "pbr0", PBR0_GFD0, GFD2_SN),
        "*'gfd2' has physical port number 8 of PBR switch 'pbr0', already "
        "used by 'gfd0'*",
    }, {
        "port-link",
        GFAM_MULTI_HOP QEMU_GFD("gfd3", "pbr1", PBR1_FPORT, 0x6003),
        "*'gfd3' has physical port number 0 of PBR switch 'pbr1', already "
        "used by 'isl0'*",
    }, {
        /* CXL r4.0 Table 8-353: 1 to 4 DMPs, 1 to 8 regions */
        "num-dmps",
        QEMU_PBR0 "-device cxl-gfd,id=gfd0,pbr-switch=pbr0,sn=1,num-dmps=5",
        "*GFD 'gfd0': num-dmps must be 1 to 4*",
    }, {
        "num-regions",
        QEMU_PBR0 "-device cxl-gfd,id=gfd0,pbr-switch=pbr0,sn=1,"
        "num-regions=0",
        "*GFD 'gfd0': num-regions must be 1 to 8*",
    }, {
        /* Tables 8-376 and 8-378: a SAT entry addresses 31 groups */
        "num-grpids",
        QEMU_PBR0 "-device cxl-gfd,id=gfd0,pbr-switch=pbr0,sn=1,"
        "num-grpids=32",
        "*GFD 'gfd0': num-grpids must be 1 to 31*",
    }, {
        /* Section 7.7.2.3: DMPs are multiples of 256 MB */
        "dmp-size",
        QEMU_PBR0 "-device cxl-gfd,id=gfd0,pbr-switch=pbr0,sn=1,"
        "dmp-size=768M",
        "*GFD 'gfd0': dmp-size must be a multiple of 512 MiB, up to 1 PiB*",
    }, {
        /* Table 8-353: bits 5:0 of a Supported Block Size Mask are 0 */
        "dmp-block-size-mask",
        QEMU_PBR0 "-device cxl-gfd,id=gfd0,pbr-switch=pbr0,sn=1,"
        "dmp-block-size-mask=0x10000020",
        "*GFD 'gfd0': dmp-block-size-mask must have bits 5:0 and 63:52 "
        "clear, and bit 28 set: 256 MiB blocks*",
    }, {
        "dmp-block-size-mask-256m",
        QEMU_PBR0 "-device cxl-gfd,id=gfd0,pbr-switch=pbr0,sn=1,"
        "dmp-block-size-mask=0x20000000",
        "*GFD 'gfd0': dmp-block-size-mask must have bits 5:0 and 63:52 "
        "clear, and bit 28 set: 256 MiB blocks*",
    }, {
        /* CXL r4.0 Section 7.7.2.6: a GAE is in the USP of a PBR switch */
        "gae-hbr",
        "-machine q35,cxl=on "
        "-device pxb-cxl,id=cxl.1,bus=pcie.0,bus_nr=12 "
        "-device cxl-rp,id=rp0,bus=cxl.1,port=0,chassis=0,slot=2 "
        "-device cxl-upstream,id=us0,bus=rp0,port=2,sn=0x1234 "
        QEMU_SWCCI0(",gae=on"),
        "*gae=on needs a target that is an upstream port of a PBR switch*",
    }, {
        /* The GAE Management Command Set of pbr0 needs gaes=on */
        "gae-no-gaes",
        QEMU_PBR0 QEMU_HOST_PORTS QEMU_SWCCI0(",gae=on"),
        "*gae=on needs PBR switch 'pbr0' with gaes=on*",
    }, {
        /* The GAE of a vUSP would configure peer FASTs and the LDST */
        "gae-vusp",
        GAE_BASE
        "-device cxl-pbr-switch,id=pbr2,sn=0x5002,gaes=on "
        "-device cxl-downstream,id=dsp1,bus=us0,port=1,chassis=0,slot=5 "
        "-device cxl-upstream,id=vus0,bus=dsp1,port=0,pbr-switch=pbr2 "
        "-device cxl-switch-mailbox-cci,id=swcci2,bus=pcie.0,addr=0x7,"
        "target=vus0,gae=on",
        "*gae=on: 'vus0' is the vUSP of a Downstream ES VCS, whose GAE is "
        "not modeled*",
    }, {
        /* Table 7-168: "0 or a power of 2" */
        "gae-fast-segments",
        GAE_BASE_PROPS(",gae=on,gae-fast-segments=12"),
        "*gae-fast-segments must be a power of 2 up to 16384*",
    }, {
        /* Table 7-159: 12 bits, and PID FFFh is reserved */
        "gae-max-pids",
        GAE_BASE_PROPS(",gae=on,gae-max-pids=4096"),
        "*gae-max-pids must be 1 to 4095*",
    }, {
        /* Tables 8-242 and 8-243: 8-bit Head and Tail Index */
        "x-gae-gam-entries",
        GAE_BASE_PROPS(",gae=on,x-gae-gam-entries=257"),
        "*x-gae-gam-entries must be 2 to 256*",
    }, {
        "max-extents",
        QEMU_PBR0 "-device cxl-gfd,id=gfd0,pbr-switch=pbr0,sn=1,"
        "max-extents=0",
        "*GFD 'gfd0': max-extents and max-tags must be 1 to 1024*",
    },
};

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

/*
 * A GFD connected to a PBR switch is created, with its properties, and
 * cannot be hotplugged
 */
static void test_gfd_create(void)
{
    QTestState *qts = qtest_init(GFAM_BASE);
    QDict *rsp;

    g_assert_cmphex(qom_get_uint(qts, "/machine/peripheral/gfd0", "sn"),
                    ==, GFD0_SN);
    g_assert_cmpuint(qom_get_uint(qts, "/machine/peripheral/gfd1",
                                        "pbr-port"), ==, PBR0_GFD1);
    g_assert_cmphex(qom_get_uint(qts, "/machine/peripheral/gfd0",
                                       "vid"), ==, GFD_VENDOR_ID);
    g_assert_cmphex(qom_get_uint(qts, "/machine/peripheral/gfd0",
                                       "did"), ==, GFD_DEVICE_ID);

    rsp = qtest_qmp(qts, "{ 'execute': 'device_add', 'arguments': "
                    "{ 'driver': 'cxl-gfd', 'id': 'gfd9', "
                    "'pbr-switch': 'pbr0', 'pbr-port': 10, 'sn': 9 } }");
    g_assert(qdict_haskey(rsp, "error"));
    qobject_unref(rsp);

    qtest_quit(qts);
}

/*
 * CXL r4.0 Section 7.6.7.1.1: Identify Switch Device (Opcode 5100h): the
 * DSPs above the GFDs are physical ports of the switch, but no vPPBs
 */
static void test_gfd_identify_switch_device(void)
{
    uint8_t out[0x49];
    size_t outlen = sizeof(out);
    GFamState s;

    gfam_boot(&s, GFAM_BASE);
    claim_pbr0(&s);

    g_assert_cmphex(cxl_mbox_cmd(&s.mb, CXL_OP_IDENTIFY_SWITCH_DEVICE, NULL,
                                 0, out, &outlen), ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmpuint(outlen, ==, sizeof(out));
    /* Number of Physical Ports: the USP, DSP 0 and the DSPs 8 and 9 */
    g_assert_cmpuint(out[0x2], ==, 4);
    /* Active Port Bitmask */
    g_assert_cmphex(out[0x4], ==, BIT(PBR0_DSP) | BIT(PBR0_USP));
    g_assert_cmphex(out[0x5], ==, BIT(PBR0_GFD0 - 8) | BIT(PBR0_GFD1 - 8));
    /* Total and bound vPPBs: the USP and DSP 0 */
    g_assert_cmpuint(lduw_le_p(out + 0x44), ==, 2);
    g_assert_cmpuint(lduw_le_p(out + 0x46), ==, 2);

    gfam_shutdown(&s);
}

/* Table 7-21 */
#define PORT_STATE_DSP                  0x3
#define PORT_DEV_MODE_PBR               0x5
#define PORT_DEV_PBR_COMPONENT          0x06
#define PORT_SUPPORTS_68B_VH            0x02
#define PORT_SUPPORTS_256B              0x04
#define PORT_SUPPORTS_PBR               0x10
#define PORT_LTSSM_L0                   0x04

/*
 * CXL r4.0 Section 7.6.7.1.2: Get Physical Port State (Opcode 5101h): the
 * DSP above a GFD is a DSP connected to a PBR component in PBR mode
 * (Tables 7-21 and 7-113). Physical Port Control does not control it.
 */
static void test_gfd_port_state(void)
{
    uint8_t in[3] = { 2, PBR0_GFD0, PBR0_GFD1 };
    uint8_t out[4 + 2 * 0x10];
    uint8_t ctl[2] = { PBR0_GFD0, 0 };
    size_t outlen = sizeof(out);
    GFamState s;
    int i;

    gfam_boot(&s, GFAM_BASE);
    claim_pbr0(&s);

    g_assert_cmphex(cxl_mbox_cmd(&s.mb, CXL_OP_GET_PHYSICAL_PORT_STATE,
                                 in, sizeof(in), out, &outlen),
                    ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmpuint(outlen, ==, sizeof(out));
    g_assert_cmpuint(out[0], ==, 2);
    for (i = 0; i < 2; i++) {
        const uint8_t *info = out + 4 + i * 0x10;

        g_assert_cmpuint(info[0x0], ==, in[1 + i]);
        g_assert_cmphex(info[0x1], ==, PORT_STATE_DSP);
        g_assert_cmphex(info[0x2], ==, PORT_DEV_MODE_PBR);
        g_assert_cmphex(info[0x4], ==, PORT_DEV_PBR_COMPONENT);
        g_assert_cmphex(info[0x5], ==, PORT_SUPPORTS_68B_VH |
                        PORT_SUPPORTS_256B | PORT_SUPPORTS_PBR);
        /* x16, at 64 GT/s, in L0 */
        g_assert_cmpuint(info[0x6], ==, 16);
        g_assert_cmpuint(info[0x7], ==, 16);
        g_assert_cmpuint(info[0xa], ==, 6);
        g_assert_cmphex(info[0xb], ==, PORT_LTSSM_L0);
        g_assert_cmpuint(info[0xf], ==, 0);
    }

    g_assert_cmphex(cxl_mbox_cmd(&s.mb, CXL_OP_PHYSICAL_PORT_CONTROL,
                                 ctl, sizeof(ctl), NULL, NULL),
                    ==, CXL_MBOX_RC_INVALID_INPUT);

    gfam_shutdown(&s);
}

/* Target Type, CXL r4.0 Table 7-122 */
#define TARGET_HOST_EDGE_PORT           0x1
#define TARGET_DS_EDGE_PORT             0x2

/*
 * CXL r4.0 Section 7.7.13.4: Get PID Target List (Opcode 5703h): the DSPs
 * above the GFDs are no targets, as a GFD gets its PID by Claim Ownership
 * (Section 7.7.12.3)
 */
static void test_gfd_no_pid_target(void)
{
    uint8_t in[4], out[4 + 8 * 8];
    size_t outlen = sizeof(out);
    GFamState s;

    gfam_boot(&s, GFAM_BASE);
    claim_pbr0(&s);

    stw_le_p(in + 0, 0);
    stw_le_p(in + 2, 8);
    g_assert_cmphex(cxl_mbox_cmd(&s.mb, CXL_OP_GET_PID_TARGET_LIST,
                                 in, sizeof(in), out, &outlen),
                    ==, CXL_MBOX_RC_SUCCESS);
    /* Total and returned: DSP 0 and the USP */
    g_assert_cmpuint(lduw_le_p(out + 0), ==, 2);
    g_assert_cmpuint(lduw_le_p(out + 2), ==, 2);
    g_assert_cmpuint(outlen, ==, 4 + 2 * 8);
    g_assert_cmpuint(out[4 + 0x2], ==, TARGET_DS_EDGE_PORT);
    g_assert_cmpuint(out[4 + 0x5], ==, PBR0_DSP);
    g_assert_cmpuint(out[4 + 8 + 0x2], ==, TARGET_HOST_EDGE_PORT);
    g_assert_cmpuint(out[4 + 8 + 0x5], ==, PBR0_USP);

    gfam_shutdown(&s);
}

/* CXL r4.0 Section 7.7.13.3, Table 7-119 */
#define LPI_BLOCK_LEN                   0x36
#define LPI_DEVICE_TYPE_GFD             0x1

/*
 * CXL r4.0 Section 7.7.13.3: Get PBR Link Partner Info (Opcode 5702h),
 * Tables 7-117 to 7-119, for port @port: the block in @info
 */
static uint16_t get_link_partner(GFamState *s, uint8_t port, uint8_t *info)
{
    uint8_t in[2] = { 1, port };
    uint8_t out[4 + LPI_BLOCK_LEN];
    size_t outlen = sizeof(out);
    uint16_t rc;

    rc = cxl_mbox_cmd(&s->mb, CXL_OP_GET_PBR_LINK_PARTNER, in, sizeof(in),
                      out, &outlen);
    if (rc == CXL_MBOX_RC_SUCCESS) {
        g_assert_cmpuint(outlen, ==, sizeof(out));
        g_assert_cmpuint(out[0], ==, 1);
        memcpy(info, out + 4, LPI_BLOCK_LEN);
    }

    return rc;
}

/*
 * The Link Partner Info block @b of switch port @port, below which is the
 * GFD of serial number @sn, with PID @pid and primary FM @primary
 */
static void check_gfd_link_partner(const uint8_t *b, uint8_t port,
                                   uint64_t sn, uint16_t pid,
                                   const uint8_t *primary)
{
    g_assert_cmpuint(b[0x00], ==, port);
    /* The one port of a GFD, which QEMU numbers 0 */
    g_assert_cmpuint(b[0x01], ==, 0);
    g_assert_cmphex(lduw_le_p(b + 0x02), ==, pid | LPI_DEVICE_TYPE_GFD << 12);
    /* Link Partner ID, the first 16 bytes of the Identify response */
    g_assert_cmphex(lduw_le_p(b + 0x04), ==, GFD_VENDOR_ID);
    g_assert_cmphex(lduw_le_p(b + 0x06), ==, GFD_DEVICE_ID);
    g_assert_cmphex(lduw_le_p(b + 0x08), ==, 0);
    g_assert_cmphex(lduw_le_p(b + 0x0a), ==, 0);
    g_assert_cmphex(ldq_le_p(b + 0x0c), ==, sn);
    /* Standard FC VC List: VC0; UIO FC VC List: none */
    g_assert_cmphex(b[0x14], ==, 0x01);
    g_assert_cmphex(b[0x15], ==, 0x00);
    g_assert_cmpmem(b + 0x16, 0x10, primary, 0x10);
    g_assert_cmpmem(b + 0x26, 0x10, zero_uuid, 0x10);
}

/*
 * The DSP above a GFD, the end of a GFD link, receives Link Partner Info
 * from the GFD, with Device Type 1 (CXL r4.0 Section 7.7.11.5.1): its PID
 * and FMs as they are. An edge port receives none.
 */
static void test_gfd_link_partner(void)
{
    uint8_t info[LPI_BLOCK_LEN];
    GFamState s;

    gfam_boot(&s, GFAM_BASE);
    claim_pbr0(&s);

    g_assert_cmphex(get_link_partner(&s, PBR0_GFD0, info),
                    ==, CXL_MBOX_RC_SUCCESS);
    check_gfd_link_partner(info, PBR0_GFD0, GFD0_SN, CXL_PBR_PID_NONE,
                           zero_uuid);
    g_assert_cmphex(get_link_partner(&s, PBR0_GFD1, info),
                    ==, CXL_MBOX_RC_SUCCESS);
    check_gfd_link_partner(info, PBR0_GFD1, GFD1_SN, CXL_PBR_PID_NONE,
                           zero_uuid);

    g_assert_cmphex(claim(&s, to_gfd0_port, 1, GFD0_PID),
                    ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmphex(get_link_partner(&s, PBR0_GFD0, info),
                    ==, CXL_MBOX_RC_SUCCESS);
    check_gfd_link_partner(info, PBR0_GFD0, GFD0_SN, GFD0_PID, fm_uuid);

    g_assert_cmphex(get_link_partner(&s, PBR0_DSP, info),
                    ==, CXL_MBOX_RC_INVALID_INPUT);

    gfam_shutdown(&s);
}

/*
 * CXL r4.0 Section 8.2.10.5: the CEL of the FM Interface of a GFD (Table
 * 8-215), read through @via. Returns the opcodes it lists.
 */
static GArray *get_cel(GFamState *s, const QCXLTunnel *via, int n)
{
    static const uint8_t cel_uuid[0x10] = {
        0x0d, 0xa9, 0xc0, 0xb5, 0xbf, 0x41, 0x4b, 0x78,
        0x8f, 0x79, 0x96, 0xb1, 0x62, 0x3b, 0x3f, 0x17,
    };
    GArray *ops = g_array_new(false, false, sizeof(uint16_t));
    g_autofree uint8_t *cel = NULL;
    uint8_t logs[0x1c], in[0x18];
    size_t outlen = sizeof(logs);
    uint32_t size, i;

    g_assert_cmphex(via_cmd(s, via, n, CXL_OP_GET_SUPPORTED_LOGS, NULL, 0,
                            logs, &outlen), ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmpuint(outlen, ==, sizeof(logs));
    g_assert_cmpuint(lduw_le_p(logs), ==, 1);
    g_assert_cmpmem(logs + 0x8, 0x10, cel_uuid, sizeof(cel_uuid));
    size = ldl_le_p(logs + 0x18);
    g_assert_cmpuint(size % 4, ==, 0);

    memcpy(in, cel_uuid, sizeof(cel_uuid));
    stl_le_p(in + 0x10, 0);
    stl_le_p(in + 0x14, size);
    cel = g_malloc0(size);
    outlen = size;
    g_assert_cmphex(via_cmd(s, via, n, CXL_OP_GET_LOG, in, sizeof(in),
                            cel, &outlen), ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmpuint(outlen, ==, size);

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

/*
 * Fabric Crawl Out by port (CXL r4.0 Section 7.7.13.2) reaches the FM
 * Interface of the GFD below the port, Identify included, from any FM.
 * Until an FM claims the GFD, it accepts only the five commands of
 * Section 7.7.12.2, and its CEL lists only those.
 */
static void test_gfd_crawl_port_unclaimed(void)
{
    g_autoptr(GArray) ops = NULL;
    uint8_t cdat_in[0x14] = { 0 };
    uint8_t limit = 8;
    GFamState s;
    int i;

    gfam_boot(&s, GFAM_BASE);
    claim_pbr0(&s);

    check_identify_gfd(&s, to_gfd0_port, 1, GFD0_SN);
    check_identify_gfd(&s, to_gfd1_port, 1, GFD1_SN);
    check_pbr_component(&s, to_gfd0_port, 1, CXL_PBR_PID_NONE,
                        CXL_PBR_PID_NONE, zero_uuid);

    stw_le_p(cdat_in, CXL_PBR_PID_NONE);
    g_assert_cmphex(via_cmd(&s, to_gfd0_port, 1, CXL_OP_READ_CDAT, cdat_in,
                            sizeof(cdat_in), NULL, NULL),
                    ==, CXL_MBOX_RC_UNSUPPORTED);
    g_assert_cmphex(via_cmd(&s, to_gfd0_port, 1, CXL_OP_BG_OP_STATUS, NULL,
                            0, NULL, NULL), ==, CXL_MBOX_RC_UNSUPPORTED);
    g_assert_cmphex(via_cmd(&s, to_gfd0_port, 1, CXL_OP_SET_RSP_MSG_LIMIT,
                            &limit, 1, NULL, NULL),
                    ==, CXL_MBOX_RC_UNSUPPORTED);

    ops = get_cel(&s, to_gfd0_port, 1);
    g_assert_cmpuint(ops->len, ==, 5);
    for (i = 0; i < 5; i++) {
        static const uint16_t allowed[] = {
            CXL_OP_IDENTIFY, CXL_OP_GET_SUPPORTED_LOGS, CXL_OP_GET_LOG,
            CXL_OP_IDENTIFY_PBR_COMPONENT, CXL_OP_CLAIM_OWNERSHIP,
        };

        g_assert_true(cel_has(ops, allowed[i]));
    }

    gfam_shutdown(&s);
}

/*
 * Claim Ownership crawled out to a GFD by port registers the FM that sent
 * the Fabric Crawl Out as its primary FM, and assigns the GFD its PID
 * (CXL r4.0 Section 7.7.12.3). The GFD then accepts every command from
 * that FM, and its CEL lists them all. Get GDT Configuration is for hosts
 * only, prohibited on the FM Interface (Table 8-308).
 */
static void test_gfd_claim(void)
{
    g_autoptr(GArray) ops = NULL;
    uint8_t out[1], limit = 8;
    size_t outlen = sizeof(out);
    GFamState s;

    gfam_boot(&s, GFAM_BASE);
    claim_pbr0(&s);

    g_assert_cmphex(claim(&s, to_gfd0_port, 1, GFD0_PID),
                    ==, CXL_MBOX_RC_SUCCESS);
    check_pbr_component(&s, to_gfd0_port, 1, GFD0_PID, FM_PID, fm_uuid);
    /* A second primary FM is refused */
    g_assert_cmphex(claim(&s, to_gfd0_port, 1, GFD0_PID),
                    ==, CXL_MBOX_RC_INVALID_INPUT);
    /* gfd1 is not claimed */
    check_pbr_component(&s, to_gfd1_port, 1, CXL_PBR_PID_NONE,
                        CXL_PBR_PID_NONE, zero_uuid);

    ops = get_cel(&s, to_gfd0_port, 1);
    g_assert_true(cel_has(ops, CXL_OP_IDENTIFY));
    g_assert_true(cel_has(ops, CXL_OP_BG_OP_STATUS));
    g_assert_true(cel_has(ops, CXL_OP_GET_RSP_MSG_LIMIT));
    g_assert_true(cel_has(ops, CXL_OP_SET_RSP_MSG_LIMIT));
    g_assert_true(cel_has(ops, CXL_OP_READ_CDAT));
    g_assert_false(cel_has(ops, CXL_OP_GET_TIMESTAMP));
    g_assert_false(cel_has(ops, CXL_OP_IDENTIFY_SWITCH_DEVICE));

    g_assert_cmphex(via_cmd(&s, to_gfd0_port, 1, CXL_OP_BG_OP_STATUS, NULL,
                            0, NULL, NULL), ==, CXL_MBOX_RC_SUCCESS);
    g_assert_true(cel_has(ops, CXL_OP_IDENTIFY_GFD));
    g_assert_false(cel_has(ops, CXL_OP_GET_GDT_CONFIG));
    g_assert_cmphex(via_cmd(&s, to_gfd0_port, 1, CXL_OP_GET_GDT_CONFIG, NULL,
                            0, NULL, NULL), ==, CXL_MBOX_RC_UNSUPPORTED);
    g_assert_cmphex(via_cmd(&s, to_gfd0_port, 1,
                            CXL_OP_IDENTIFY_SWITCH_DEVICE, NULL, 0, NULL,
                            NULL), ==, CXL_MBOX_RC_UNSUPPORTED);

    /* Set Response Message Limit lasts, Get reports it */
    g_assert_cmphex(via_cmd(&s, to_gfd0_port, 1, CXL_OP_SET_RSP_MSG_LIMIT,
                            &limit, 1, out, &outlen),
                    ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmpuint(out[0], ==, 8);
    outlen = sizeof(out);
    g_assert_cmphex(via_cmd(&s, to_gfd0_port, 1, CXL_OP_GET_RSP_MSG_LIMIT,
                            NULL, 0, out, &outlen), ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmpuint(out[0], ==, 8);

    gfam_shutdown(&s);
}

/*
 * CXL r4.0 Section 8.2.10.8.3: Read CDAT (Opcode 0702h), Tables 8-306 and
 * 8-307, through @via. Returns the return code of the Read CDAT.
 */
static uint16_t read_cdat(GFamState *s, const QCXLTunnel *via, int n,
                          uint16_t target_pid, uint64_t start, uint64_t num,
                          uint64_t *total, uint8_t *buf, uint64_t *got)
{
    uint8_t in[0x14] = { 0 };
    size_t outlen = s->mb.payload_max;
    g_autofree uint8_t *out = g_malloc0(outlen);
    uint16_t rc;

    stw_le_p(in + 0x0, target_pid);
    stq_le_p(in + 0x4, start);
    stq_le_p(in + 0xc, num);
    rc = via_cmd(s, via, n, CXL_OP_READ_CDAT, in, sizeof(in), out, &outlen);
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
 * Read the whole CDAT through @via in chunks, and check that it is well
 * formed: its header's Length is the Total CDAT Size and its bytes sum to
 * 0. Returns it, *@total bytes.
 */
static uint8_t *read_check_cdat(GFamState *s, const QCXLTunnel *via, int n,
                                uint16_t target_pid, uint64_t *total)
{
    const uint64_t chunk = 0x20;
    uint64_t got, pos;
    uint8_t *cdat;
    uint8_t sum = 0;
    int i;

    g_assert_cmphex(read_cdat(s, via, n, target_pid, 0, 0, total, NULL,
                              &got), ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmpuint(got, ==, 0);
    g_assert_cmpuint(*total, >, chunk);

    cdat = g_malloc0(*total);
    for (pos = 0; pos < *total; pos += got) {
        uint64_t t;

        g_assert_cmphex(read_cdat(s, via, n, target_pid, pos, chunk, &t,
                                  cdat + pos, &got),
                        ==, CXL_MBOX_RC_SUCCESS);
        g_assert_cmpuint(t, ==, *total);
        g_assert_cmpuint(got, ==, MIN(chunk, *total - pos));
    }

    g_assert_cmpuint(ldl_le_p(cdat), ==, *total);
    for (i = 0; i < *total; i++) {
        sum += cdat[i];
    }
    g_assert_cmpuint(sum, ==, 0);

    g_assert_cmphex(read_cdat(s, via, n, target_pid, *total + 1, chunk, &pos,
                              NULL, &got), ==, CXL_MBOX_RC_INVALID_INPUT);

    return cdat;
}

/* CDAT Structure Types, and DSMAS flags (CDAT Specification) */
#define CDAT_HEADER_LEN                 0x10
#define CDAT_TYPE_DSMAS                 0
#define CDAT_TYPE_DSLBIS                1
#define CDAT_DSMAS_LEN                  24
#define CDAT_DSLBIS_LEN                 24
#define CDAT_DSMAS_FLAG_NV              BIT(2)
#define CDAT_DSMAS_FLAG_SHAREABLE       BIT(3)
#define CDAT_DSMAS_FLAG_DYNAMIC_CAP     BIT(5)

/* The DMPs of a GFD by default: two of 4 GiB, DRAM then PM */
#define GFD_DMP_SIZE                    (4ULL << 30)

/*
 * A GFD reports its own characteristics in its CDAT (CXL r4.0 Section
 * 7.7.12.4.2), read with Read CDAT on its FM Interface: a DSMAS for each
 * of its DMPs, all Dynamic Capacity, with four DSLBIS each. Target PID is
 * valid only for PBR switches (Table 8-306), so a GFD ignores it.
 */
static void test_gfd_read_cdat(void)
{
    g_autofree uint8_t *cdat = NULL;
    g_autofree uint8_t *again = NULL;
    uint64_t total, total2, off;
    int dsmas = 0, dslbis = 0;
    GFamState s;

    gfam_boot(&s, GFAM_BASE);
    claim_pbr0(&s);
    g_assert_cmphex(claim(&s, to_gfd0_port, 1, GFD0_PID),
                    ==, CXL_MBOX_RC_SUCCESS);

    cdat = read_check_cdat(&s, to_gfd0_port, 1, CXL_PBR_PID_NONE, &total);
    for (off = CDAT_HEADER_LEN; off < total;) {
        uint8_t type = cdat[off];
        uint16_t len = lduw_le_p(cdat + off + 2);

        g_assert_cmpuint(len, >=, 4);
        g_assert_cmpuint(off + len, <=, total);
        if (type == CDAT_TYPE_DSMAS) {
            g_assert_cmpuint(len, ==, CDAT_DSMAS_LEN);
            /* DSMAD Handle, then the flags */
            g_assert_cmpuint(cdat[off + 4], ==, dsmas);
            /* DMP 0 Sharable DRAM, DMP 1 persistent memory */
            g_assert_cmphex(cdat[off + 5], ==, CDAT_DSMAS_FLAG_DYNAMIC_CAP |
                            (dsmas ? CDAT_DSMAS_FLAG_NV :
                             CDAT_DSMAS_FLAG_SHAREABLE));
            g_assert_cmphex(ldq_le_p(cdat + off + 8), ==,
                            dsmas * GFD_DMP_SIZE);
            g_assert_cmphex(ldq_le_p(cdat + off + 16), ==, GFD_DMP_SIZE);
            dsmas++;
        } else {
            g_assert_cmpuint(type, ==, CDAT_TYPE_DSLBIS);
            g_assert_cmpuint(len, ==, CDAT_DSLBIS_LEN);
            g_assert_cmpuint(cdat[off + 4], ==, dsmas - 1);
            dslbis++;
        }
        off += len;
    }
    g_assert_cmpuint(off, ==, total);
    g_assert_cmpint(dsmas, ==, 2);
    g_assert_cmpint(dslbis, ==, 2 * 4);

    /* Whatever the Target PID */
    again = read_check_cdat(&s, to_gfd0_port, 1, 0x123, &total2);
    g_assert_cmpmem(again, total2, cdat, total);

    gfam_shutdown(&s);
}

/*
 * Fabric Crawl Out by PID (CXL r4.0 Section 7.7.13.2) reaches a GFD once
 * the FM has claimed it and set the DRT of the switch to route its PID
 * (Section 7.7.12.2). A DRT routing it to another GFD gets the command
 * there, which drops it, as that GFD does not have the PID: the switch
 * forwarded it, so this is no Invalid Input.
 */
static void test_gfd_crawl_pid(void)
{
    GFamState s;

    gfam_boot(&s, GFAM_BASE);
    claim_pbr0(&s);
    g_assert_cmphex(claim(&s, to_gfd0_port, 1, GFD0_PID),
                    ==, CXL_MBOX_RC_SUCCESS);

    /* No DRT entry */
    g_assert_cmphex(via_cmd_any(&s, to_gfd0_pid, 1, CXL_OP_IDENTIFY, NULL,
                                0, &(int){ 0 }),
                    ==, CXL_MBOX_RC_INVALID_INPUT);

    set_drt_port(&s, NULL, 0, GFD0_PID, PBR0_GFD0);
    check_identify_gfd(&s, to_gfd0_pid, 1, GFD0_SN);
    check_pbr_component(&s, to_gfd0_pid, 1, GFD0_PID, FM_PID, fm_uuid);
    /* Crawl Out by port still reaches the GFD that has a PID */
    check_identify_gfd(&s, to_gfd0_port, 1, GFD0_SN);

    /* gfd1, which has no PID, drops it */
    set_drt_port(&s, NULL, 0, GFD0_PID, PBR0_GFD1);
    g_assert_cmphex(via_cmd_any(&s, to_gfd0_pid, 1, CXL_OP_IDENTIFY, NULL,
                                0, &(int){ 0 }),
                    ==, CXL_MBOX_RC_INTERNAL_ERROR);

    /* Nor do edge ports lead to a GFD */
    set_drt_port(&s, NULL, 0, GFD0_PID, PBR0_DSP);
    g_assert_cmphex(via_cmd_any(&s, to_gfd0_pid, 1, CXL_OP_IDENTIFY, NULL,
                                0, &(int){ 0 }),
                    ==, CXL_MBOX_RC_INVALID_INPUT);

    gfam_shutdown(&s);
}

/*
 * A GFD below a switch that no host sees, reached through an ISL: the FM
 * claims that switch by port, routes its PID, claims the GFD with two
 * layers of Fabric Crawl Out, the outer by PID and the inner by port, as
 * in CXL r4.0 Figure 7-56, and routes the PID of the GFD on both
 * switches. The GFD is then reached by PID, through the two switches.
 */
static void test_gfd_crawl_multi_hop(void)
{
    GFamState s;

    gfam_boot(&s, GFAM_MULTI_HOP);
    claim_pbr0(&s);

    /* 1. Claim pbr1 by Crawl Out by port */
    g_assert_cmphex(claim(&s, to_pbr1_port, 1, PBR1_PID),
                    ==, CXL_MBOX_RC_SUCCESS);
    /* 2. Route PID of pbr1 from pbr0 */
    set_drt_port(&s, NULL, 0, PBR1_PID, PBR0_FPORT);
    check_pbr_component(&s, to_pbr1_pid, 1, PBR1_PID, FM_PID, fm_uuid);
    /* 3. Claim gfd2 through two layers */
    check_identify_gfd(&s, to_gfd2_layers, 2, GFD2_SN);
    g_assert_cmphex(claim(&s, to_gfd2_layers, 2, GFD2_PID),
                    ==, CXL_MBOX_RC_SUCCESS);
    check_pbr_component(&s, to_gfd2_layers, 2, GFD2_PID, FM_PID, fm_uuid);
    /* 4. Route PID of gfd2 on pbr0, and on pbr1 by Crawl Out */
    g_assert_cmphex(via_cmd_any(&s, to_gfd2_pid, 1, CXL_OP_IDENTIFY, NULL,
                                0, &(int){ 0 }),
                    ==, CXL_MBOX_RC_INVALID_INPUT);
    set_drt_port(&s, NULL, 0, GFD2_PID, PBR0_FPORT);
    /* pbr1 has no route yet, and drops it */
    g_assert_cmphex(via_cmd_any(&s, to_gfd2_pid, 1, CXL_OP_IDENTIFY, NULL,
                                0, &(int){ 0 }),
                    ==, CXL_MBOX_RC_INTERNAL_ERROR);
    set_drt_port(&s, to_pbr1_pid, 1, GFD2_PID, PBR1_GFD2);
    /* 5. Reached by PID */
    check_identify_gfd(&s, to_gfd2_pid, 1, GFD2_SN);
    check_pbr_component(&s, to_gfd2_pid, 1, GFD2_PID, FM_PID, fm_uuid);

    gfam_shutdown(&s);
}

/*
 * A third layer of tunnelling is terminated with Unsupported (CXL r4.0
 * Section 7.7.13.2), at the GFD reached through two
 */
static void test_gfd_crawl_layers(void)
{
    const QCXLTunnel three[] = {
        CRAWL(CRAWL_PID, PBR1_PID), CRAWL(CRAWL_PORT, PBR1_GFD2),
        CRAWL(CRAWL_PORT, 0),
    };
    GFamState s;
    int level;

    gfam_boot(&s, GFAM_MULTI_HOP);
    claim_pbr0(&s);
    g_assert_cmphex(claim(&s, to_pbr1_port, 1, PBR1_PID),
                    ==, CXL_MBOX_RC_SUCCESS);
    set_drt_port(&s, NULL, 0, PBR1_PID, PBR0_FPORT);
    g_assert_cmphex(claim(&s, to_gfd2_layers, 2, GFD2_PID),
                    ==, CXL_MBOX_RC_SUCCESS);

    g_assert_cmphex(via_cmd_any(&s, three, ARRAY_SIZE(three),
                                CXL_OP_IDENTIFY, NULL, 0, &level),
                    ==, CXL_MBOX_RC_UNSUPPORTED);
    g_assert_cmpint(level, ==, 2);

    gfam_shutdown(&s);
}

/*
 * The PID and the FM registrations of a GFD are cleared by machine reset,
 * as are those of the switch, which the FM must claim again first.
 */
static void test_gfd_reset(void)
{
    GFamState s;

    gfam_boot(&s, GFAM_BASE);
    claim_pbr0(&s);
    g_assert_cmphex(claim(&s, to_gfd0_port, 1, GFD0_PID),
                    ==, CXL_MBOX_RC_SUCCESS);
    check_pbr_component(&s, to_gfd0_port, 1, GFD0_PID, FM_PID, fm_uuid);

    /* Resetting the PCI functions resets their BARs: map them again */
    cxl_mbox_uninit(&s.mb);
    qtest_system_reset(s.qs->qts);
    cxl_mbox_init(&s.mb, s.qs->pcibus, SWCCI_VENDOR_ID, SWCCI_DEVICE_ID,
                  SWCCI_BAR);

    claim_pbr0(&s);
    check_pbr_component(&s, to_gfd0_port, 1, CXL_PBR_PID_NONE,
                        CXL_PBR_PID_NONE, zero_uuid);
    g_assert_cmphex(claim(&s, to_gfd0_port, 1, GFD0_PID),
                    ==, CXL_MBOX_RC_SUCCESS);

    gfam_shutdown(&s);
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
 * The PID and the FM registrations of a GFD, and the response limit of
 * its FM Interface, are migrated: the destination's FM finds them as it
 * left them.
 */
static void test_gfd_migrate(void)
{
    g_autofree char *path = NULL;
    g_autofree char *uri = NULL;
    GFamState src, dst;
    uint8_t out[1], limit = 9;
    size_t outlen = sizeof(out);
    int fd;

    fd = g_file_open_tmp("cxl-gfam-test-XXXXXX", &path, NULL);
    g_assert(fd >= 0);
    close(fd);
    uri = g_strdup_printf("file:%s", path);

    gfam_boot(&src, GFAM_BASE);
    claim_pbr0(&src);
    g_assert_cmphex(claim(&src, to_gfd0_port, 1, GFD0_PID),
                    ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmphex(via_cmd(&src, to_gfd0_port, 1, CXL_OP_SET_RSP_MSG_LIMIT,
                            &limit, 1, NULL, NULL), ==, CXL_MBOX_RC_SUCCESS);
    qtest_qmp_assert_success(src.qs->qts, "{ 'execute': 'migrate', "
                             "'arguments': { 'uri': %s } }", uri);
    wait_migration(src.qs->qts, "completed");
    gfam_shutdown(&src);

    dst.qs = qtest_pc_boot(GFAM_BASE " -incoming defer");
    qtest_qmp_assert_success(dst.qs->qts, "{ 'execute': 'migrate-incoming', "
                             "'arguments': { 'uri': %s, "
                             "'exit-on-error': false } }", uri);
    wait_migration(dst.qs->qts, "completed");
    cxl_mbox_init(&dst.mb, dst.qs->pcibus, SWCCI_VENDOR_ID, SWCCI_DEVICE_ID,
                  SWCCI_BAR);

    check_pbr_component(&dst, to_gfd0_port, 1, GFD0_PID, FM_PID, fm_uuid);
    check_pbr_component(&dst, to_gfd1_port, 1, CXL_PBR_PID_NONE,
                        CXL_PBR_PID_NONE, zero_uuid);
    g_assert_cmphex(via_cmd(&dst, to_gfd0_port, 1, CXL_OP_GET_RSP_MSG_LIMIT,
                            NULL, 0, out, &outlen), ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmpuint(out[0], ==, 9);
    gfam_shutdown(&dst);

    unlink(path);
}

/*
 * GFD component management, through Fabric Crawl Out by PID to gfd0, as an
 * FM manages a GFD once it has claimed it and routed its PID
 */

/* The FM Interface of a GFD has 2^10 bytes through one layer */
#define GFD_PAYLOAD_MAX                 1024

/* The default layout of a GFD: CXL r4.0 Table 8-353 and Section 7.7.2.3 */
#define MiB                             (1ULL << 20)
#define GiB                             (1ULL << 30)
#define GFD_UNIT                        (256 * MiB)
#define GFD_BLOCK                       (256 * MiB)
#define GFD_BLK_MASK                    0x7c000000ULL
#define GFD_NUM_DMPS                    2
#define GFD_NUM_REGIONS                 3
#define GFD_NUM_GRPIDS                  31
#define GFD_MAX_EXTENTS                 64
#define GFD_MAX_TAGS                    16

/* DSMAS Flags, CXL r4.0 Table 8-357 and the CDAT specification */
#define DC_FLAG_NONVOLATILE             BIT(2)
#define DC_FLAG_SHARABLE                BIT(3)

/* GFD Dynamic Capacity Add and Release policies, Tables 8-365 and 8-367 */
#define ADD_FREE                        0x0
#define ADD_CONTIGUOUS                  0x1
#define ADD_PRESCRIPTIVE                0x2
#define ADD_SHARED_ACCESS               0x3
#define RELEASE_TAG                     0x0
#define RELEASE_PRESCRIPTIVE            0x1

/* The extent lists of Tables 8-360, 8-366 and 8-368, and Table 8-230 */
#define EXT_LIST_HDR                    0x18
#define EXT_LEN                         0x28
#define EXT_LIST_MAX \
    ((GFD_PAYLOAD_MAX - EXT_LIST_HDR) / EXT_LEN)

/* A Dynamic Capacity Extent, CXL r4.0 Table 8-230 */
typedef struct Ext {
    uint64_t dpa;
    uint64_t len;
    char tag;           /* The tag of 16 bytes of that character, or none */
    uint16_t seq;
} Ext;

static void make_tag(uint8_t *b, char tag)
{
    memset(b, 0, 0x10);
    if (tag) {
        memset(b, tag, 0x10);
    }
}

static void gfd_boot(GFamState *s, const char *props)
{
    g_autofree char *cmdline = g_strdup_printf("%s %s", GFAM_BASE,
                                               props ? props : "");

    gfam_boot(s, cmdline);
    claim_pbr0(s);
    g_assert_cmphex(claim(s, to_gfd0_port, 1, GFD0_PID),
                    ==, CXL_MBOX_RC_SUCCESS);
    set_drt_port(s, NULL, 0, GFD0_PID, PBR0_GFD0);
}

/* Send @opcode to gfd0, crawling out to its PID */
static uint16_t gfd_cmd(GFamState *s, uint16_t opcode, const void *in,
                        size_t inlen, void *out, size_t *outlen)
{
    return via_cmd(s, to_gfd0_pid, 1, opcode, in, inlen, out, outlen);
}

/* As gfd_cmd(), but for a command with no output payload */
static uint16_t gfd_set(GFamState *s, uint16_t opcode, const void *in,
                        size_t inlen)
{
    uint8_t out[GFD_PAYLOAD_MAX];
    size_t outlen = sizeof(out);
    uint16_t rc;

    rc = gfd_cmd(s, opcode, in, inlen, out, &outlen);
    if (rc == CXL_MBOX_RC_SUCCESS) {
        g_assert_cmpuint(outlen, ==, 0);
    }

    return rc;
}

/*
 * Check the extent list response @b of @len bytes: Memory Group @grpid,
 * @total extents, generation @gen, and the extents @ext, @n of them
 */
static void check_ext_list(const uint8_t *b, size_t len, uint16_t grpid,
                           uint32_t total, uint32_t gen, const Ext *ext,
                           uint32_t n)
{
    uint8_t tag[0x10];
    uint32_t i;

    g_assert_cmpuint(len, ==, EXT_LIST_HDR + n * EXT_LEN);
    g_assert_cmphex(lduw_le_p(b + 0x0), ==, grpid);
    g_assert_cmpuint(ldl_le_p(b + 0x8), ==, n);
    g_assert_cmpuint(ldl_le_p(b + 0xc), ==, total);
    g_assert_cmpuint(ldl_le_p(b + 0x10), ==, gen);
    for (i = 0; i < n; i++) {
        const uint8_t *x = b + EXT_LIST_HDR + i * EXT_LEN;

        make_tag(tag, ext[i].tag);
        g_assert_cmphex(ldq_le_p(x + 0x0), ==, ext[i].dpa);
        g_assert_cmphex(ldq_le_p(x + 0x8), ==, ext[i].len);
        g_assert_cmpmem(x + 0x10, 0x10, tag, sizeof(tag));
        g_assert_cmpuint(lduw_le_p(x + 0x20), ==, ext[i].seq);
    }
}

/*
 * CXL r4.0 Section 8.2.10.9.10.5: Get GFD DC Region Extent Lists (Opcode
 * 4904h), Table 8-359: the extents of Memory Group @grpid, into @out
 */
static uint16_t get_extents(GFamState *s, uint16_t grpid, uint32_t start,
                            uint32_t count, uint8_t *out, size_t *outlen)
{
    uint8_t in[0xc] = { 0 };

    *outlen = GFD_PAYLOAD_MAX;
    stw_le_p(in + 0x0, grpid);
    stl_le_p(in + 0x4, count);
    stl_le_p(in + 0x8, start);
    return gfd_cmd(s, CXL_OP_GET_GFD_EXTENT_LISTS, in, sizeof(in), out,
                   outlen);
}

/* Check the extents of Memory Group @grpid, as check_ext_list() does */
static void check_extents(GFamState *s, uint16_t grpid, uint32_t gen,
                          const Ext *ext, uint32_t n)
{
    uint8_t out[GFD_PAYLOAD_MAX];
    size_t outlen;

    g_assert_cmphex(get_extents(s, grpid, 0, EXT_LIST_MAX, out, &outlen),
                    ==, CXL_MBOX_RC_SUCCESS);
    check_ext_list(out, outlen, grpid, n, gen, ext, n);
}

/*
 * CXL r4.0 Sections 8.2.10.9.10.8 and 8.2.10.9.10.9: GFD Dynamic Capacity
 * Add and Release (Opcodes 4907h and 4908h), Tables 8-365 and 8-367, with
 * the @n extents @ext. The response goes to @out, if not NULL.
 */
static uint16_t dc_change(GFamState *s, uint16_t opcode, uint16_t grpid,
                          uint8_t policy, uint8_t region, uint64_t len,
                          char tag, const Ext *ext, uint32_t n,
                          uint32_t max_rsp, uint8_t *out, size_t *outlen)
{
    size_t inlen = 0x24 + n * EXT_LEN;
    g_autofree uint8_t *in = g_malloc0(inlen);
    uint8_t buf[GFD_PAYLOAD_MAX];
    size_t buflen = sizeof(buf);
    uint32_t i;

    stw_le_p(in + 0x0, grpid);
    in[0x2] = policy;
    in[0x3] = region;
    stq_le_p(in + 0x4, len);
    make_tag(in + 0xc, tag);
    stl_le_p(in + 0x1c, n);
    stl_le_p(in + 0x20, max_rsp);
    for (i = 0; i < n; i++) {
        uint8_t *x = in + 0x24 + i * EXT_LEN;

        stq_le_p(x + 0x0, ext[i].dpa);
        stq_le_p(x + 0x8, ext[i].len);
        make_tag(x + 0x10, ext[i].tag);
    }

    if (!out) {
        out = buf;
        outlen = &buflen;
    }
    *outlen = GFD_PAYLOAD_MAX;
    return gfd_cmd(s, opcode, in, inlen, out, outlen);
}

/* GFD Dynamic Capacity Add of @len bytes, not prescribed */
static uint16_t dc_add(GFamState *s, uint16_t grpid, uint8_t policy,
                       uint8_t region, uint64_t len, char tag)
{
    return dc_change(s, CXL_OP_GFD_DC_ADD, grpid, policy, region, len, tag,
                     NULL, 0, EXT_LIST_MAX, NULL, NULL);
}

/* GFD Dynamic Capacity Release of @len bytes with tag @tag */
static uint16_t dc_release_tag(GFamState *s, uint16_t grpid, uint64_t len,
                               char tag)
{
    return dc_change(s, CXL_OP_GFD_DC_RELEASE, grpid, RELEASE_TAG, 0, len,
                     tag, NULL, 0, EXT_LIST_MAX, NULL, NULL);
}

/* GFD Dynamic Capacity Add Reference or Remove Reference of tag @tag */
static uint16_t dc_reference(GFamState *s, uint16_t opcode, char tag)
{
    uint8_t in[0x10];

    make_tag(in, tag);
    return gfd_set(s, opcode, in, sizeof(in));
}

/*
 * CXL r4.0 Section 8.2.10.9.10.12: GFD Dynamic Capacity List Tags (Opcode
 * 490Bh), Tables 8-371 to 8-373: check that the tags are @tags, a string
 * of tag characters, and those that the FM holds a reference on @held
 */
static void check_tags(GFamState *s, const char *tags, const char *held)
{
    uint8_t in[8] = { 0 }, out[GFD_PAYLOAD_MAX], tag[0x10];
    size_t outlen = sizeof(out);
    uint32_t i, n = strlen(tags);

    stl_le_p(in + 0x4, 64);
    g_assert_cmphex(gfd_cmd(s, CXL_OP_GFD_DC_LIST_TAGS, in, sizeof(in), out,
                            &outlen), ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmpuint(outlen, ==, 0xc + n * 0x14);
    g_assert_cmpuint(ldl_le_p(out + 0x4), ==, n);
    for (i = 0; i < n; i++) {
        const uint8_t *e = out + 0xc + i * 0x14;

        make_tag(tag, tags[i]);
        g_assert_cmpmem(e, 0x10, tag, sizeof(tag));
        g_assert_cmphex(e[0x10], ==, strchr(held, tags[i]) ? 0x1 : 0x0);
    }
}

/*
 * CXL r4.0 Section 8.2.10.9.10.3: Get GFD DC Region Configuration (Opcode
 * 4902h), Tables 8-355 to 8-357, of @count regions from @start
 */
static uint16_t get_regions(GFamState *s, uint8_t start, uint8_t count,
                            uint8_t *out, size_t *outlen)
{
    uint8_t in[4] = { 0, 0, count, start };

    *outlen = GFD_PAYLOAD_MAX;
    return gfd_cmd(s, CXL_OP_GET_GFD_REGION_CONFIG, in, sizeof(in), out,
                   outlen);
}

/*
 * CXL r4.0 Section 8.2.10.9.10.6: Get GFD DMP Configuration (Opcode 4905h),
 * Tables 8-361 to 8-363
 */
static uint16_t get_dmps(GFamState *s, uint8_t start, uint8_t count,
                         uint8_t *out, size_t *outlen)
{
    uint8_t in[4] = { 0, 0, count, start };

    *outlen = GFD_PAYLOAD_MAX;
    return gfd_cmd(s, CXL_OP_GET_GFD_DMP_CONFIG, in, sizeof(in), out,
                   outlen);
}

/*
 * CXL r4.0 Section 8.2.10.9.10.7: Set GFD DMP Configuration (Opcode 4906h),
 * Table 8-364, of DMP @index
 */
static uint16_t set_dmp(GFamState *s, uint8_t index, uint64_t base,
                        uint64_t decode_units, uint64_t len,
                        uint64_t blk_size)
{
    uint8_t in[4 + 0x28] = { 0, 0, 1, index };

    stq_le_p(in + 0x4, base);
    stq_le_p(in + 0xc, decode_units);
    stq_le_p(in + 0x14, len);
    stq_le_p(in + 0x1c, blk_size);
    in[0x25] = index;
    return gfd_set(s, CXL_OP_SET_GFD_DMP_CONFIG, in, sizeof(in));
}

/*
 * CXL r4.0 Section 8.2.10.9.10.4: Set GFD DC Region Configuration (Opcode
 * 4903h), Table 8-358
 */
static uint16_t set_region(GFamState *s, uint8_t region, uint64_t base,
                           uint64_t decode_units, uint64_t len,
                           uint64_t blk_size, bool sanitize)
{
    uint8_t in[0x28] = { 0 };

    in[0x0] = region;
    stq_le_p(in + 0x4, blk_size);
    in[0xc] = sanitize;
    stq_le_p(in + 0x10, base);
    stq_le_p(in + 0x18, decode_units);
    stq_le_p(in + 0x20, len);
    return gfd_set(s, CXL_OP_SET_GFD_REGION_CONFIG, in, sizeof(in));
}

/*
 * Identify GFD, Get GFD Status and the DMP and region configurations of a
 * GFD whose DMPs are @dmp_size bytes, in the default layout: the Decode
 * Lengths are in units of 256 MB, the other lengths in bytes (Table 8-347),
 * which a DMP size other than the default tells apart
 */
static void test_gfd_dc_identify(const void *data)
{
    uint64_t dmp_size = *(const uint64_t *)data;
    g_autofree char *props = g_strdup_printf("-global cxl-gfd.dmp-size=%"
                                             PRIu64, dmp_size);
    uint8_t out[GFD_PAYLOAD_MAX], zero[0x10] = { 0 };
    size_t outlen = sizeof(out);
    uint64_t total = 0;
    GFamState s;
    int i;

    gfd_boot(&s, props);

    /* Identify GFD, Table 8-353 */
    g_assert_cmphex(gfd_cmd(&s, CXL_OP_IDENTIFY_GFD, NULL, 0, out, &outlen),
                    ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmpuint(outlen, ==, 0x94);
    g_assert_cmpuint(out[0x0], ==, GFD_NUM_DMPS);
    g_assert_cmpuint(out[0x1], ==, GFD_NUM_REGIONS);
    g_assert_cmpuint(lduw_le_p(out + 0x2), ==, GFD_NUM_GRPIDS);
    g_assert_cmphex(lduw_le_p(out + 0x4), ==, 0x07);
    g_assert_cmphex(out[0x6], ==, 0x03);
    g_assert_cmphex(lduw_le_p(out + 0x8), ==, 0x03);
    g_assert_cmphex(out[0xa], ==, 0x07);
    g_assert_cmpuint(ldq_le_p(out + 0xc) * GFD_UNIT, ==,
                     GFD_NUM_DMPS * dmp_size);
    for (i = 0; i < 8; i++) {
        g_assert_cmphex(ldq_le_p(out + 0x14 + i * 8), ==,
                        i < GFD_NUM_REGIONS ? GFD_BLK_MASK : 0);
    }
    for (i = 0; i < 4; i++) {
        g_assert_cmphex(ldq_le_p(out + 0x54 + i * 8), ==,
                        i < GFD_NUM_DMPS ? GFD_BLK_MASK : 0);
    }
    /* DMP 0 is volatile, DMP 1 persistent */
    g_assert_cmpuint(ldq_le_p(out + 0x74) * GFD_UNIT, ==, dmp_size);
    g_assert_cmpmem(out + 0x7c, 0x10, zero, sizeof(zero));
    g_assert_cmpuint(ldq_le_p(out + 0x8c) * GFD_UNIT, ==, dmp_size);

    /* Get GFD Status, Table 8-354 */
    outlen = sizeof(out);
    g_assert_cmphex(gfd_cmd(&s, CXL_OP_GET_GFD_STATUS, NULL, 0, out,
                            &outlen), ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmpuint(outlen, ==, 0xb);
    g_assert_cmphex(out[0x0], ==, 0x04);    /* Media ready */
    g_assert_cmphex(out[0x1], ==, 0x05);    /* PBR */
    g_assert_cmpuint(out[0x2], ==, 16);
    g_assert_cmpuint(out[0x3], ==, 16);
    g_assert_cmphex(out[0x4], ==, 0x3f);
    g_assert_cmpuint(out[0x5], ==, 6);      /* 64 GT/s */
    g_assert_cmpuint(out[0x6], ==, 6);
    g_assert_cmphex(out[0x7], ==, 0x04);    /* L0 */

    /* The DMPs, Table 8-363 */
    g_assert_cmphex(get_dmps(&s, 0, 4, out, &outlen),
                    ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmpuint(outlen, ==, 4 + GFD_NUM_DMPS * 0x28);
    g_assert_cmpuint(out[0x2], ==, GFD_NUM_DMPS);
    g_assert_cmpuint(out[0x3], ==, GFD_NUM_DMPS);
    for (i = 0; i < GFD_NUM_DMPS; i++) {
        const uint8_t *d = out + 4 + i * 0x28;

        g_assert_cmphex(ldq_le_p(d + 0x0), ==, i * dmp_size);
        g_assert_cmpuint(ldq_le_p(d + 0x8) * GFD_UNIT, ==, dmp_size);
        g_assert_cmpuint(ldq_le_p(d + 0x10), ==, dmp_size);
        g_assert_cmpuint(ldq_le_p(d + 0x18), ==, GFD_BLOCK);
        /* DMP 0 Sharable DRAM, DMP 1 persistent memory */
        g_assert_cmphex(d[0x20], ==,
                        i ? DC_FLAG_NONVOLATILE : DC_FLAG_SHARABLE);
        g_assert_cmpuint(d[0x21], ==, i);
        total += ldq_le_p(d + 0x10);
    }
    g_assert_cmpuint(total, ==, GFD_NUM_DMPS * dmp_size);
    /* No DMP 2; the list is cut at the last DMP */
    g_assert_cmphex(get_dmps(&s, 2, 1, out, &outlen),
                    ==, CXL_MBOX_RC_INVALID_INPUT);
    g_assert_cmphex(get_dmps(&s, 0, 0, out, &outlen),
                    ==, CXL_MBOX_RC_INVALID_INPUT);
    g_assert_cmphex(get_dmps(&s, 1, 2, out, &outlen),
                    ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmpuint(out[0x3], ==, 1);
    g_assert_cmpuint(out[4 + 0x21], ==, 1);

    /*
     * The regions, Tables 8-356 and 8-357: the halves of DMP 0, and DMP 1,
     * with the attributes of their DMP (Section 8.2.10.9.10.6)
     */
    g_assert_cmphex(get_regions(&s, 0, 8, out, &outlen),
                    ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmpuint(outlen, ==, 4 + GFD_NUM_REGIONS * 0x28 + 0x10);
    g_assert_cmpuint(out[0x2], ==, GFD_NUM_REGIONS);
    g_assert_cmpuint(out[0x3], ==, GFD_NUM_REGIONS);
    for (i = 0; i < GFD_NUM_REGIONS; i++) {
        static const uint8_t flags[] = {
            DC_FLAG_SHARABLE, DC_FLAG_SHARABLE, DC_FLAG_NONVOLATILE,
        };
        const uint8_t *r = out + 4 + i * 0x28;
        uint64_t base = i < 2 ? i * dmp_size / 2 : dmp_size;
        uint64_t len = i < 2 ? dmp_size / 2 : dmp_size;

        g_assert_cmphex(ldq_le_p(r + 0x0), ==, base);
        g_assert_cmpuint(ldq_le_p(r + 0x8) * GFD_UNIT, >=, len);
        g_assert_cmpuint(ldq_le_p(r + 0x8) * GFD_UNIT, ==, len);
        g_assert_cmpuint(ldq_le_p(r + 0x10), ==, len);
        g_assert_cmpuint(ldq_le_p(r + 0x18), ==, GFD_BLOCK);
        g_assert_cmphex(r[0x20], ==, flags[i]);
        g_assert_cmphex(r[0x24], ==, 0);
    }
    /* The extents and tags supported and available, Table 8-356 */
    g_assert_cmpuint(ldl_le_p(out + 4 + 3 * 0x28 + 0x0), ==,
                     GFD_MAX_EXTENTS);
    g_assert_cmpuint(ldl_le_p(out + 4 + 3 * 0x28 + 0x4), ==,
                     GFD_MAX_EXTENTS);
    g_assert_cmpuint(ldl_le_p(out + 4 + 3 * 0x28 + 0x8), ==, GFD_MAX_TAGS);
    g_assert_cmpuint(ldl_le_p(out + 4 + 3 * 0x28 + 0xc), ==, GFD_MAX_TAGS);
    g_assert_cmphex(get_regions(&s, 3, 1, out, &outlen),
                    ==, CXL_MBOX_RC_INVALID_INPUT);

    gfam_shutdown(&s);
}

/*
 * Set GFD DMP Configuration changes the DMPs, as Get reads them, unless
 * capacity is assigned in the range of a DMP that it changes
 */
static void test_gfd_dmp_config(void)
{
    uint8_t out[GFD_PAYLOAD_MAX];
    size_t outlen;
    GFamState s;

    gfd_boot(&s, NULL);

    /* DMP 1 with 512 MiB blocks: region 2, of 256 MiB blocks, is gone */
    g_assert_cmphex(set_dmp(&s, 1, 4 * GiB, 16, 4 * GiB, 512 * MiB),
                    ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmphex(get_dmps(&s, 1, 1, out, &outlen),
                    ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmphex(ldq_le_p(out + 4 + 0x0), ==, 4 * GiB);
    g_assert_cmpuint(ldq_le_p(out + 4 + 0x8), ==, 16);
    g_assert_cmpuint(ldq_le_p(out + 4 + 0x10), ==, 4 * GiB);
    g_assert_cmpuint(ldq_le_p(out + 4 + 0x18), ==, 512 * MiB);
    g_assert_cmphex(get_regions(&s, 2, 1, out, &outlen),
                    ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmpuint(ldq_le_p(out + 4 + 0x10), ==, 0);

    /* Not at a multiple of 256 MB, or of its block size */
    g_assert_cmphex(set_dmp(&s, 1, 4 * GiB + 128 * MiB, 16, 4 * GiB,
                            256 * MiB), ==, CXL_MBOX_RC_INVALID_INPUT);
    g_assert_cmphex(set_dmp(&s, 1, 4 * GiB + 256 * MiB, 8, 2 * GiB,
                            512 * MiB), ==, CXL_MBOX_RC_INVALID_INPUT);
    /* Decode Length in bytes, not units */
    g_assert_cmphex(set_dmp(&s, 1, 4 * GiB, 4 * GiB, 4 * GiB, 256 * MiB),
                    ==, CXL_MBOX_RC_INVALID_INPUT);
    /* Overlapping DMP 0 */
    g_assert_cmphex(set_dmp(&s, 1, 2 * GiB, 16, 4 * GiB, 256 * MiB),
                    ==, CXL_MBOX_RC_INVALID_INPUT);
    /* A block size the DMP does not support */
    g_assert_cmphex(set_dmp(&s, 1, 4 * GiB, 16, 4 * GiB, 2 * GiB),
                    ==, CXL_MBOX_RC_INVALID_INPUT);

    /* Capacity assigned in DMP 0: it may be set as it is, not changed */
    g_assert_cmphex(dc_add(&s, 1, ADD_FREE, 0, GFD_BLOCK, '1'),
                    ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmphex(set_dmp(&s, 0, 0, 16, 4 * GiB, 512 * MiB),
                    ==, CXL_MBOX_RC_INVALID_INPUT);
    g_assert_cmphex(set_dmp(&s, 0, 0, 16, 4 * GiB, 256 * MiB),
                    ==, CXL_MBOX_RC_SUCCESS);
    /* DMP 1 is not in use */
    g_assert_cmphex(set_dmp(&s, 1, 4 * GiB, 16, 4 * GiB, 256 * MiB),
                    ==, CXL_MBOX_RC_SUCCESS);

    gfam_shutdown(&s);
}

/*
 * Set GFD DC Region Configuration: a region lies in one DMP, with its
 * block size, and is not changed while capacity is assigned in it
 */
static void test_gfd_region_config(void)
{
    uint8_t out[GFD_PAYLOAD_MAX];
    size_t outlen;
    GFamState s;

    gfd_boot(&s, NULL);

    /* Not the block size of DMP 1 */
    g_assert_cmphex(set_region(&s, 2, 4 * GiB, 16, 4 * GiB, 512 * MiB,
                               false), ==, CXL_MBOX_RC_INVALID_INPUT);
    /* Overlapping region 1 */
    g_assert_cmphex(set_region(&s, 2, 3 * GiB, 4, GiB, GFD_BLOCK, false),
                    ==, CXL_MBOX_RC_INVALID_INPUT);
    /* Straddling DMPs 0 and 1, once region 1 is out of the way */
    g_assert_cmphex(set_region(&s, 1, 0, 0, 0, 0, false),
                    ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmphex(set_region(&s, 2, 2 * GiB, 16, 4 * GiB, GFD_BLOCK,
                               false), ==, CXL_MBOX_RC_INVALID_INPUT);
    /* No region 3 */
    g_assert_cmphex(set_region(&s, 3, 6 * GiB, 4, GiB, GFD_BLOCK, false),
                    ==, CXL_MBOX_RC_INVALID_INPUT);

    /*
     * A region has the attributes of the DMP it lies in (Section
     * 8.2.10.9.10.6): region 1 in DMP 1, in place of region 2
     */
    g_assert_cmphex(set_region(&s, 2, 0, 0, 0, 0, false),
                    ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmphex(set_region(&s, 1, 4 * GiB, 16, 4 * GiB, GFD_BLOCK,
                               false), ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmphex(get_regions(&s, 1, 2, out, &outlen),
                    ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmphex(out[4 + 0x20], ==, DC_FLAG_NONVOLATILE);
    g_assert_cmpuint(ldq_le_p(out + 4 + 0x28 + 0x8), ==, 0);
    g_assert_cmphex(out[4 + 0x28 + 0x20], ==, 0);
    g_assert_cmphex(set_region(&s, 1, 0, 0, 0, 0, false),
                    ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmphex(set_region(&s, 2, 4 * GiB, 16, 4 * GiB, GFD_BLOCK,
                               false), ==, CXL_MBOX_RC_SUCCESS);

    /* Region 1 back, smaller than it decodes, with Sanitize on Release */
    g_assert_cmphex(set_region(&s, 1, 2 * GiB, 8, GiB, GFD_BLOCK, true),
                    ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmphex(get_regions(&s, 1, 1, out, &outlen),
                    ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmphex(ldq_le_p(out + 4 + 0x0), ==, 2 * GiB);
    g_assert_cmpuint(ldq_le_p(out + 4 + 0x8), ==, 8);
    g_assert_cmpuint(ldq_le_p(out + 4 + 0x10), ==, GiB);
    g_assert_cmphex(out[4 + 0x20], ==, DC_FLAG_SHARABLE);
    g_assert_cmphex(out[4 + 0x24], ==, 1);

    /* Capacity assigned in region 0 */
    g_assert_cmphex(dc_add(&s, 1, ADD_FREE, 0, GFD_BLOCK, '1'),
                    ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmphex(set_region(&s, 0, 0, 8, 2 * GiB, GFD_BLOCK, true),
                    ==, CXL_MBOX_RC_INVALID_INPUT);

    gfam_shutdown(&s);
}

/*
 * GFD Dynamic Capacity Add, by each policy, and Get GFD DC Region Extent
 * Lists
 */
static void test_gfd_dc_add(void)
{
    static const Ext t1[] = { { 0, GiB, '1', 0 } };
    uint8_t out[GFD_PAYLOAD_MAX], out2[GFD_PAYLOAD_MAX];
    size_t outlen, outlen2;
    GFamState s;

    gfd_boot(&s, NULL);

    /* Free: 1 GiB of region 0 to group 3, with tag T1 */
    g_assert_cmphex(dc_change(&s, CXL_OP_GFD_DC_ADD, 3, ADD_FREE, 0, GiB,
                              '1', NULL, 0, EXT_LIST_MAX, out, &outlen),
                    ==, CXL_MBOX_RC_SUCCESS);
    check_ext_list(out, outlen, 3, 1, 1, t1, 1);
    g_assert_cmphex(get_extents(&s, 3, 0, EXT_LIST_MAX, out2, &outlen2),
                    ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmpmem(out, outlen, out2, outlen2);
    /* T1 is in use */
    g_assert_cmphex(dc_add(&s, 4, ADD_FREE, 0, GFD_BLOCK, '1'),
                    ==, CXL_MBOX_RC_INVALID_INPUT);
    /*
     * Capacity in a Sharable region must have a tag, "Within sharable
     * regions ... this field is required" (Table 8-230)
     */
    g_assert_cmphex(dc_add(&s, 4, ADD_FREE, 0, GFD_BLOCK, 0),
                    ==, CXL_MBOX_RC_INVALID_INPUT);
    g_assert_cmphex(dc_add(&s, 4, ADD_CONTIGUOUS, 1, GFD_BLOCK, 0),
                    ==, CXL_MBOX_RC_INVALID_INPUT);
    g_assert_cmphex(dc_change(&s, CXL_OP_GFD_DC_ADD, 5, ADD_PRESCRIPTIVE, 0,
                              0, 0, (Ext[]) { { 3 * GiB / 2, GFD_BLOCK } },
                              1, EXT_LIST_MAX, NULL, NULL),
                    ==, CXL_MBOX_RC_INVALID_EXTENT_LIST);
    /* No shorter than the request before its list */
    outlen = sizeof(out);
    g_assert_cmphex(gfd_cmd(&s, CXL_OP_GFD_DC_ADD, NULL, 0, out, &outlen),
                    ==, CXL_MBOX_RC_INVALID_PAYLOAD_LEN);

    /* Prescriptive, with tag T2, 1.5 GiB in region 0 for group 5 */
    g_assert_cmphex(dc_change(&s, CXL_OP_GFD_DC_ADD, 5, ADD_PRESCRIPTIVE, 0,
                              0, 0, (Ext[]) { { 3 * GiB / 2, GFD_BLOCK, '2' } },
                              1, EXT_LIST_MAX, NULL, NULL),
                    ==, CXL_MBOX_RC_SUCCESS);

    /*
     * Contiguous: 768 MiB are free in region 0, but in two ranges, of
     * 512 MiB and 256 MiB. Nothing changes.
     */
    g_assert_cmphex(get_extents(&s, 5, 0, EXT_LIST_MAX, out, &outlen),
                    ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmphex(dc_add(&s, 4, ADD_CONTIGUOUS, 0, 768 * MiB, 'A'),
                    ==, CXL_MBOX_RC_RESOURCES_EXHAUSTED);
    g_assert_cmphex(get_extents(&s, 5, 0, EXT_LIST_MAX, out2, &outlen2),
                    ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmpmem(out, outlen, out2, outlen2);
    check_extents(&s, 3, 1, t1, 1);
    check_extents(&s, 4, 0, NULL, 0);
    /* More than the region has free */
    g_assert_cmphex(dc_add(&s, 4, ADD_FREE, 0, GiB, 'A'),
                    ==, CXL_MBOX_RC_RESOURCES_EXHAUSTED);

    /* Prescriptive: overlapping group 3 */
    g_assert_cmphex(dc_change(&s, CXL_OP_GFD_DC_ADD, 6, ADD_PRESCRIPTIVE, 0,
                              0, 0, (Ext[]) { { 512 * MiB, GFD_BLOCK } },
                              1, EXT_LIST_MAX, NULL, NULL),
                    ==, CXL_MBOX_RC_INVALID_EXTENT_LIST);
    /* Not at a block */
    g_assert_cmphex(dc_change(&s, CXL_OP_GFD_DC_ADD, 6, ADD_PRESCRIPTIVE, 0,
                              0, 0, (Ext[]) { { 4 * GiB + MiB, GFD_BLOCK } },
                              1, EXT_LIST_MAX, NULL, NULL),
                    ==, CXL_MBOX_RC_INVALID_EXTENT_LIST);
    /* Two tags */
    g_assert_cmphex(dc_change(&s, CXL_OP_GFD_DC_ADD, 6, ADD_PRESCRIPTIVE, 0,
                              0, 0, (Ext[]) {
                                  { 4 * GiB, GFD_BLOCK, '3' },
                                  { 4 * GiB + GFD_BLOCK, GFD_BLOCK, '4' },
                              }, 2, EXT_LIST_MAX, NULL, NULL),
                    ==, CXL_MBOX_RC_INVALID_EXTENT_LIST);
    /* In two regions */
    g_assert_cmphex(dc_change(&s, CXL_OP_GFD_DC_ADD, 6, ADD_PRESCRIPTIVE, 0,
                              0, 0, (Ext[]) {
                                  { 4 * GiB, GFD_BLOCK, '3' },
                                  { 3 * GiB, GFD_BLOCK, '3' },
                              }, 2, EXT_LIST_MAX, NULL, NULL),
                    ==, CXL_MBOX_RC_INVALID_EXTENT_LIST);
    /* No extent */
    g_assert_cmphex(dc_change(&s, CXL_OP_GFD_DC_ADD, 6, ADD_PRESCRIPTIVE, 0,
                              0, 0, NULL, 0, EXT_LIST_MAX, NULL, NULL),
                    ==, CXL_MBOX_RC_INVALID_EXTENT_LIST);
    /*
     * Region Number, Length and Tag are reserved: the capacity has the
     * tag of its extents, in region 2, which is not Sharable
     */
    g_assert_cmphex(dc_change(&s, CXL_OP_GFD_DC_ADD, 6, ADD_PRESCRIPTIVE, 7,
                              1, '9', (Ext[]) {
                                  { 4 * GiB + GiB, GFD_BLOCK, '3' },
                                  { 4 * GiB, GFD_BLOCK, '3' },
                              }, 2, EXT_LIST_MAX, out, &outlen),
                    ==, CXL_MBOX_RC_SUCCESS);
    check_ext_list(out, outlen, 6, 2, 1, (Ext[]) {
                       { 4 * GiB, GFD_BLOCK, '3', 0 },
                       { 4 * GiB + GiB, GFD_BLOCK, '3', 0 },
                   }, 2);
    check_tags(&s, "123", "");

    /* Enable Shared Access, Length reserved: group 7 shares T1 */
    g_assert_cmphex(dc_change(&s, CXL_OP_GFD_DC_ADD, 7, ADD_SHARED_ACCESS, 0,
                              1, '1', NULL, 0, EXT_LIST_MAX, out, &outlen),
                    ==, CXL_MBOX_RC_SUCCESS);
    check_ext_list(out, outlen, 7, 1, 1, t1, 1);

    /* No group 31; Length not a multiple of the block size; no policy 4 */
    g_assert_cmphex(dc_add(&s, GFD_NUM_GRPIDS, ADD_FREE, 2, GFD_BLOCK, 0),
                    ==, CXL_MBOX_RC_INVALID_INPUT);
    g_assert_cmphex(dc_add(&s, 8, ADD_FREE, 2, 384 * MiB, 0),
                    ==, CXL_MBOX_RC_INVALID_INPUT);
    g_assert_cmphex(dc_add(&s, 8, ADD_FREE, 2, 0, 0),
                    ==, CXL_MBOX_RC_INVALID_INPUT);
    g_assert_cmphex(dc_add(&s, 8, 0x4, 2, GFD_BLOCK, 0),
                    ==, CXL_MBOX_RC_INVALID_INPUT);
    g_assert_cmphex(dc_add(&s, 8, ADD_FREE, 3, GFD_BLOCK, 0),
                    ==, CXL_MBOX_RC_INVALID_INPUT);

    /*
     * Free: the 768 MiB left in region 0, as two extents, in a Sharable
     * region: their Shared Extent Sequence is their place in the
     * capacity. Max Response Extent List Size 1 returns one.
     */
    g_assert_cmphex(dc_change(&s, CXL_OP_GFD_DC_ADD, 8, ADD_FREE, 0,
                              768 * MiB, '5', NULL, 0, 1, out, &outlen),
                    ==, CXL_MBOX_RC_SUCCESS);
    check_ext_list(out, outlen, 8, 2, 1, (Ext[]) {
                       { GiB, 512 * MiB, '5', 0 },
                   }, 1);
    g_assert_cmphex(get_extents(&s, 8, 1, 1, out, &outlen),
                    ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmpuint(ldl_le_p(out + 0x4), ==, 1);
    g_assert_cmpuint(ldl_le_p(out + 0x8), ==, 1);
    g_assert_cmphex(ldq_le_p(out + EXT_LIST_HDR + 0x0), ==,
                    7 * GiB / 4);
    g_assert_cmpuint(lduw_le_p(out + EXT_LIST_HDR + 0x20), ==, 1);
    /* Counts only; past the end */
    g_assert_cmphex(get_extents(&s, 8, 0, 0, out, &outlen),
                    ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmpuint(outlen, ==, EXT_LIST_HDR);
    g_assert_cmpuint(ldl_le_p(out + 0xc), ==, 2);
    g_assert_cmphex(get_extents(&s, 8, 3, 1, out, &outlen),
                    ==, CXL_MBOX_RC_INVALID_INPUT);
    g_assert_cmphex(get_extents(&s, GFD_NUM_GRPIDS, 0, 1, out, &outlen),
                    ==, CXL_MBOX_RC_INVALID_INPUT);

    /* Region 0 is full */
    g_assert_cmphex(dc_add(&s, 9, ADD_FREE, 0, GFD_BLOCK, 'A'),
                    ==, CXL_MBOX_RC_RESOURCES_EXHAUSTED);

    gfam_shutdown(&s);
}

/*
 * Sharing, as in the example of CXL r4.0 Section 8.2.10.9.10.8: capacity
 * written by one host, kept by the FM while no host has it, then shared
 * with others through another Sharable region. That region is not
 * read-only, as in the example: a region has the attributes of its DMP
 * (Section 8.2.10.9.10.6), and no DMP is read-only.
 */
static void test_gfd_dc_sharing(void)
{
    static const Ext t2[] = { { 0, 512 * MiB, '2', 0 } };
    uint8_t out[GFD_PAYLOAD_MAX], in[8] = { 0 };
    size_t outlen;
    GFamState s;

    gfd_boot(&s, NULL);

    /* 1. Capacity with tag T2 for group 1, in Sharable region 0 */
    g_assert_cmphex(dc_add(&s, 1, ADD_FREE, 0, 512 * MiB, '2'),
                    ==, CXL_MBOX_RC_SUCCESS);
    check_extents(&s, 1, 1, t2, 1);
    /* 2. The FM keeps it */
    g_assert_cmphex(dc_reference(&s, CXL_OP_GFD_DC_ADD_REFERENCE, '2'),
                    ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmphex(dc_reference(&s, CXL_OP_GFD_DC_ADD_REFERENCE, '2'),
                    ==, CXL_MBOX_RC_SUCCESS);
    /* 3. Group 1 releases it, and has nothing left: it is reclaimed */
    g_assert_cmphex(dc_change(&s, CXL_OP_GFD_DC_RELEASE, 1, RELEASE_TAG, 0,
                              512 * MiB, '2', NULL, 0, EXT_LIST_MAX, out,
                              &outlen), ==, CXL_MBOX_RC_SUCCESS);
    check_ext_list(out, outlen, 1, 0, 2, NULL, 0);
    check_extents(&s, 1, 0, NULL, 0);
    /* 4. It is still there */
    check_tags(&s, "2", "2");
    /* 5. Group 2 accesses it, through region 1 */
    g_assert_cmphex(dc_change(&s, CXL_OP_GFD_DC_ADD, 2, ADD_SHARED_ACCESS, 1,
                              0, '2', NULL, 0, EXT_LIST_MAX, out, &outlen),
                    ==, CXL_MBOX_RC_SUCCESS);
    check_ext_list(out, outlen, 2, 1, 1, t2, 1);
    /* 6. Once */
    g_assert_cmphex(dc_add(&s, 2, ADD_SHARED_ACCESS, 1, 0, '2'),
                    ==, CXL_MBOX_RC_INVALID_INPUT);
    /* 7. Region 2 is not Sharable */
    g_assert_cmphex(dc_add(&s, 3, ADD_SHARED_ACCESS, 2, 0, '2'),
                    ==, CXL_MBOX_RC_INVALID_INPUT);
    /* 8. The FM lets it go */
    g_assert_cmphex(dc_reference(&s, CXL_OP_GFD_DC_REMOVE_REFERENCE, '2'),
                    ==, CXL_MBOX_RC_SUCCESS);
    check_tags(&s, "2", "");
    /* 9. Group 2 releases it: it is freed, and T2 is gone */
    g_assert_cmphex(dc_release_tag(&s, 2, 512 * MiB, '2'),
                    ==, CXL_MBOX_RC_SUCCESS);
    check_tags(&s, "", "");
    g_assert_cmphex(get_regions(&s, 0, 0, out, &outlen),
                    ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmpuint(ldl_le_p(out + 4 + 0x4), ==, GFD_MAX_EXTENTS);
    g_assert_cmpuint(ldl_le_p(out + 4 + 0xc), ==, GFD_MAX_TAGS);
    g_assert_cmphex(dc_add(&s, 3, ADD_SHARED_ACCESS, 0, 0, '2'),
                    ==, CXL_MBOX_RC_INVALID_INPUT);

    /* Unknown tags, tags of capacity that is not Sharable */
    g_assert_cmphex(dc_reference(&s, CXL_OP_GFD_DC_ADD_REFERENCE, '7'),
                    ==, CXL_MBOX_RC_INVALID_INPUT);
    g_assert_cmphex(dc_reference(&s, CXL_OP_GFD_DC_REMOVE_REFERENCE, '7'),
                    ==, CXL_MBOX_RC_INVALID_INPUT);
    g_assert_cmphex(dc_add(&s, 4, ADD_FREE, 2, GFD_BLOCK, '6'),
                    ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmphex(dc_reference(&s, CXL_OP_GFD_DC_ADD_REFERENCE, '6'),
                    ==, CXL_MBOX_RC_INVALID_INPUT);
    g_assert_cmphex(dc_add(&s, 5, ADD_SHARED_ACCESS, 0, 0, '6'),
                    ==, CXL_MBOX_RC_INVALID_INPUT);

    /* List Tags with Max Tags 0: the header only */
    outlen = sizeof(out);
    g_assert_cmphex(gfd_cmd(&s, CXL_OP_GFD_DC_LIST_TAGS, in, sizeof(in), out,
                            &outlen), ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmpuint(outlen, ==, 0xc);
    g_assert_cmpuint(ldl_le_p(out + 0x4), ==, 1);
    stl_le_p(in, 2);
    g_assert_cmphex(gfd_cmd(&s, CXL_OP_GFD_DC_LIST_TAGS, in, sizeof(in), out,
                            &outlen), ==, CXL_MBOX_RC_INVALID_INPUT);

    gfam_shutdown(&s);
}

/* GFD Dynamic Capacity Release, of part of the capacity of a group */
static void test_gfd_dc_release(void)
{
    uint8_t out[GFD_PAYLOAD_MAX];
    size_t outlen;
    GFamState s;

    gfd_boot(&s, NULL);

    g_assert_cmphex(dc_add(&s, 1, ADD_FREE, 2, GiB, '6'),
                    ==, CXL_MBOX_RC_SUCCESS);
    /* Not group 1's; more than it has; not blocks; no policy 2 */
    g_assert_cmphex(dc_release_tag(&s, 2, GiB, '6'),
                    ==, CXL_MBOX_RC_INVALID_INPUT);
    g_assert_cmphex(dc_release_tag(&s, 1, 2 * GiB, '6'),
                    ==, CXL_MBOX_RC_RESOURCES_EXHAUSTED);
    g_assert_cmphex(dc_release_tag(&s, 1, MiB, '6'),
                    ==, CXL_MBOX_RC_INVALID_INPUT);
    g_assert_cmphex(dc_change(&s, CXL_OP_GFD_DC_RELEASE, 1, 0x2, 0, GiB,
                              '6', NULL, 0, EXT_LIST_MAX, NULL, NULL),
                    ==, CXL_MBOX_RC_INVALID_INPUT);
    /* No shorter than the request before its list */
    outlen = sizeof(out);
    g_assert_cmphex(gfd_cmd(&s, CXL_OP_GFD_DC_RELEASE, NULL, 0, out,
                            &outlen), ==, CXL_MBOX_RC_INVALID_PAYLOAD_LEN);

    /* Its last block, by tag */
    g_assert_cmphex(dc_release_tag(&s, 1, GFD_BLOCK, '6'),
                    ==, CXL_MBOX_RC_SUCCESS);
    check_extents(&s, 1, 2, (Ext[]) {
                      { 4 * GiB, 768 * MiB, '6', 0 },
                  }, 1);

    /* Its second block, prescribed: the extent is split */
    g_assert_cmphex(dc_change(&s, CXL_OP_GFD_DC_RELEASE, 1,
                              RELEASE_PRESCRIPTIVE, 0, 0, 0, (Ext[]) {
                                  { 4 * GiB + GFD_BLOCK, GFD_BLOCK },
                              }, 1, EXT_LIST_MAX, out, &outlen),
                    ==, CXL_MBOX_RC_SUCCESS);
    check_ext_list(out, outlen, 1, 2, 3, (Ext[]) {
                       { 4 * GiB, GFD_BLOCK, '6', 0 },
                       { 4 * GiB + 512 * MiB, GFD_BLOCK, '6', 0 },
                   }, 2);
    /* Not the group's any more */
    g_assert_cmphex(dc_change(&s, CXL_OP_GFD_DC_RELEASE, 1,
                              RELEASE_PRESCRIPTIVE, 0, 0, 0, (Ext[]) {
                                  { 4 * GiB, 512 * MiB },
                              }, 1, EXT_LIST_MAX, NULL, NULL),
                    ==, CXL_MBOX_RC_INVALID_EXTENT_LIST);
    /* Sharable, tagged capacity is released by tag */
    g_assert_cmphex(dc_add(&s, 1, ADD_FREE, 0, GFD_BLOCK, '7'),
                    ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmphex(dc_change(&s, CXL_OP_GFD_DC_RELEASE, 1,
                              RELEASE_PRESCRIPTIVE, 0, 0, 0, (Ext[]) {
                                  { 0, GFD_BLOCK },
                              }, 1, EXT_LIST_MAX, NULL, NULL),
                    ==, CXL_MBOX_RC_INVALID_EXTENT_LIST);
    g_assert_cmphex(dc_release_tag(&s, 1, GFD_BLOCK, '7'),
                    ==, CXL_MBOX_RC_SUCCESS);
    /* Both blocks left: the group has none, the tag is gone */
    g_assert_cmphex(dc_change(&s, CXL_OP_GFD_DC_RELEASE, 1,
                              RELEASE_PRESCRIPTIVE, 0, 0, 0, (Ext[]) {
                                  { 4 * GiB + 512 * MiB, GFD_BLOCK },
                                  { 4 * GiB, GFD_BLOCK },
                              }, 2, EXT_LIST_MAX, NULL, NULL),
                    ==, CXL_MBOX_RC_SUCCESS);
    check_extents(&s, 1, 0, NULL, 0);
    check_tags(&s, "", "");

    gfam_shutdown(&s);
}

/*
 * CXL r4.0 Sections 8.2.10.9.10.13 and 8.2.10.9.10.14: Get and Set GFD SAT
 * Entry (Opcodes 490Ch and 490Dh), Tables 8-374 to 8-378, on a GFD of 8
 * Memory Groups
 */
static void test_gfd_sat(void)
{
    uint8_t in[2 + 2 * 6] = { 0 }, out[GFD_PAYLOAD_MAX];
    uint8_t get[6] = { 0 };
    size_t outlen = sizeof(out);
    GFamState s;

    gfd_boot(&s, "-global cxl-gfd.num-grpids=8");

    /* RPID 010h has access to group 3 */
    stw_le_p(in + 0x0, 1);
    stw_le_p(in + 0x2, 0x010);
    stl_le_p(in + 0x4, BIT(3));
    g_assert_cmphex(gfd_set(&s, CXL_OP_SET_GFD_SAT_ENTRY, in, 2 + 6),
                    ==, CXL_MBOX_RC_SUCCESS);
    stw_le_p(get + 0x2, 2);
    stw_le_p(get + 0x4, 0x00f);
    g_assert_cmphex(gfd_cmd(&s, CXL_OP_GET_GFD_SAT_ENTRY, get, sizeof(get),
                            out, &outlen), ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmpuint(outlen, ==, 6 + 2 * 4);
    g_assert_cmpuint(lduw_le_p(out + 0x2), ==, 2);
    g_assert_cmphex(lduw_le_p(out + 0x4), ==, 0x00f);
    /* The list is at 06h */
    g_assert_cmphex(ldl_le_p(out + 0x6), ==, 0);
    g_assert_cmphex(ldl_le_p(out + 0xa), ==, BIT(3));

    /* Group 8 does not exist: neither entry is set */
    stw_le_p(in + 0x0, 2);
    stw_le_p(in + 0x2, 0x00f);
    stl_le_p(in + 0x4, BIT(2));
    stw_le_p(in + 0x8, 0x010);
    stl_le_p(in + 0xa, BIT(8));
    g_assert_cmphex(gfd_set(&s, CXL_OP_SET_GFD_SAT_ENTRY, in, sizeof(in)),
                    ==, CXL_MBOX_RC_INVALID_INPUT);
    outlen = sizeof(out);
    g_assert_cmphex(gfd_cmd(&s, CXL_OP_GET_GFD_SAT_ENTRY, get, sizeof(get),
                            out, &outlen), ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmphex(ldl_le_p(out + 0x6), ==, 0);
    g_assert_cmphex(ldl_le_p(out + 0xa), ==, BIT(3));
    /* Notify RPID is accepted */
    stl_le_p(in + 0xa, BIT(31) | BIT(7));
    g_assert_cmphex(gfd_set(&s, CXL_OP_SET_GFD_SAT_ENTRY, in, sizeof(in)),
                    ==, CXL_MBOX_RC_SUCCESS);
    outlen = sizeof(out);
    g_assert_cmphex(gfd_cmd(&s, CXL_OP_GET_GFD_SAT_ENTRY, get, sizeof(get),
                            out, &outlen), ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmphex(ldl_le_p(out + 0x6), ==, BIT(2));
    g_assert_cmphex(ldl_le_p(out + 0xa), ==, BIT(7));
    /* The length must be that of the entries */
    g_assert_cmphex(gfd_set(&s, CXL_OP_SET_GFD_SAT_ENTRY, in, 2 + 6),
                    ==, CXL_MBOX_RC_INVALID_PAYLOAD_LEN);

    /* No entry; past RPID FFFh; as many as fit */
    stw_le_p(get + 0x2, 0);
    g_assert_cmphex(gfd_cmd(&s, CXL_OP_GET_GFD_SAT_ENTRY, get, sizeof(get),
                            out, &outlen), ==, CXL_MBOX_RC_INVALID_INPUT);
    stw_le_p(get + 0x2, 2);
    stw_le_p(get + 0x4, 0xfff);
    g_assert_cmphex(gfd_cmd(&s, CXL_OP_GET_GFD_SAT_ENTRY, get, sizeof(get),
                            out, &outlen), ==, CXL_MBOX_RC_INVALID_INPUT);
    stw_le_p(get + 0x2, 4096);
    stw_le_p(get + 0x4, 0);
    outlen = sizeof(out);
    g_assert_cmphex(gfd_cmd(&s, CXL_OP_GET_GFD_SAT_ENTRY, get, sizeof(get),
                            out, &outlen), ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmpuint(lduw_le_p(out + 0x2), ==, (GFD_PAYLOAD_MAX - 6) / 4);
    g_assert_cmpuint(outlen, ==, 6 + (GFD_PAYLOAD_MAX - 6) / 4 * 4);

    /*
     * A group that an RPID has access to is not reclaimed when its
     * capacity goes, but when the RPID loses its access
     */
    stw_le_p(in + 0x0, 1);
    stw_le_p(in + 0x2, 0x010);
    stl_le_p(in + 0x4, BIT(3));
    g_assert_cmphex(gfd_set(&s, CXL_OP_SET_GFD_SAT_ENTRY, in, 2 + 6),
                    ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmphex(dc_add(&s, 3, ADD_FREE, 2, GFD_BLOCK, 0),
                    ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmphex(dc_change(&s, CXL_OP_GFD_DC_RELEASE, 3,
                              RELEASE_PRESCRIPTIVE, 0, 0, 0, (Ext[]) {
                                  { 4 * GiB, GFD_BLOCK },
                              }, 1, EXT_LIST_MAX, NULL, NULL),
                    ==, CXL_MBOX_RC_SUCCESS);
    check_extents(&s, 3, 2, NULL, 0);
    stl_le_p(in + 0x4, 0);
    g_assert_cmphex(gfd_set(&s, CXL_OP_SET_GFD_SAT_ENTRY, in, 2 + 6),
                    ==, CXL_MBOX_RC_SUCCESS);
    check_extents(&s, 3, 0, NULL, 0);

    gfam_shutdown(&s);
}

/*
 * CXL r4.0 Sections 8.2.10.9.10.15 to 8.2.10.9.10.19: the QoS commands
 * (Opcodes 490Eh to 4912h), Tables 8-379 to 8-383
 */
static void test_gfd_qos(void)
{
    static const uint8_t defaults[7] = { 0x00, 10, 25, 8, 0, 0, 64 };
    static const uint8_t set[7] = { 0x07, 20, 50, 4, 0x34, 0x12, 32 };
    static const uint8_t result[7] = { 0x03, 20, 50, 4, 0x34, 0x12, 32 };
    uint8_t in[4 + 2], out[GFD_PAYLOAD_MAX], bad[7];
    size_t outlen = sizeof(out);
    GFamState s;

    gfd_boot(&s, NULL);

    g_assert_cmphex(gfd_cmd(&s, CXL_OP_GET_GFD_QOS_CONTROL, NULL, 0, out,
                            &outlen), ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmpmem(out, outlen, defaults, sizeof(defaults));

    /* Out of range: Moderate 0, Severe 101, Sample Interval 16 */
    memcpy(bad, set, sizeof(bad));
    bad[1] = 0;
    g_assert_cmphex(gfd_cmd(&s, CXL_OP_SET_GFD_QOS_CONTROL, bad, sizeof(bad),
                            out, &outlen), ==, CXL_MBOX_RC_INVALID_INPUT);
    memcpy(bad, set, sizeof(bad));
    bad[2] = 101;
    g_assert_cmphex(gfd_cmd(&s, CXL_OP_SET_GFD_QOS_CONTROL, bad, sizeof(bad),
                            out, &outlen), ==, CXL_MBOX_RC_INVALID_INPUT);
    memcpy(bad, set, sizeof(bad));
    bad[3] = 16;
    g_assert_cmphex(gfd_cmd(&s, CXL_OP_SET_GFD_QOS_CONTROL, bad, sizeof(bad),
                            out, &outlen), ==, CXL_MBOX_RC_INVALID_INPUT);

    /* Bits 7:2 of QoS Telemetry Control are reserved */
    outlen = sizeof(out);
    g_assert_cmphex(gfd_cmd(&s, CXL_OP_SET_GFD_QOS_CONTROL, set, sizeof(set),
                            out, &outlen), ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmpmem(out, outlen, result, sizeof(result));
    outlen = sizeof(out);
    g_assert_cmphex(gfd_cmd(&s, CXL_OP_GET_GFD_QOS_CONTROL, NULL, 0, out,
                            &outlen), ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmpmem(out, outlen, result, sizeof(result));

    outlen = sizeof(out);
    g_assert_cmphex(gfd_cmd(&s, CXL_OP_GET_GFD_QOS_STATUS, NULL, 0, out,
                            &outlen), ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmpuint(outlen, ==, 1);
    g_assert_cmpuint(out[0], ==, 0);

    /* The QoS Limit Fractions of RPIDs FFEh and FFFh */
    stw_le_p(in + 0x0, 2);
    stw_le_p(in + 0x2, 0xffe);
    in[0x4] = 0x11;
    in[0x5] = 0x22;
    outlen = sizeof(out);
    g_assert_cmphex(gfd_cmd(&s, CXL_OP_SET_GFD_QOS_BW_LIMIT, in, sizeof(in),
                            out, &outlen), ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmpmem(out, outlen, in, sizeof(in));
    outlen = sizeof(out);
    g_assert_cmphex(gfd_cmd(&s, CXL_OP_GET_GFD_QOS_BW_LIMIT, in, 4, out,
                            &outlen), ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmpmem(out, outlen, in, sizeof(in));
    /* Past RPID FFFh; no RPID; the length of the limits */
    stw_le_p(in + 0x2, 0xfff);
    g_assert_cmphex(gfd_cmd(&s, CXL_OP_GET_GFD_QOS_BW_LIMIT, in, 4, out,
                            &outlen), ==, CXL_MBOX_RC_INVALID_INPUT);
    g_assert_cmphex(gfd_cmd(&s, CXL_OP_SET_GFD_QOS_BW_LIMIT, in, sizeof(in),
                            out, &outlen), ==, CXL_MBOX_RC_INVALID_INPUT);
    stw_le_p(in + 0x0, 0);
    g_assert_cmphex(gfd_cmd(&s, CXL_OP_GET_GFD_QOS_BW_LIMIT, in, 4, out,
                            &outlen), ==, CXL_MBOX_RC_INVALID_INPUT);
    stw_le_p(in + 0x0, 1);
    g_assert_cmphex(gfd_cmd(&s, CXL_OP_SET_GFD_QOS_BW_LIMIT, in, sizeof(in),
                            out, &outlen), ==,
                    CXL_MBOX_RC_INVALID_PAYLOAD_LEN);
    /* As many as fit */
    stw_le_p(in + 0x0, 4096);
    stw_le_p(in + 0x2, 0);
    outlen = sizeof(out);
    g_assert_cmphex(gfd_cmd(&s, CXL_OP_GET_GFD_QOS_BW_LIMIT, in, 4, out,
                            &outlen), ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmpuint(lduw_le_p(out), ==, GFD_PAYLOAD_MAX - 4);
    g_assert_cmpuint(outlen, ==, GFD_PAYLOAD_MAX);

    gfam_shutdown(&s);
}

/*
 * The memory device and event commands of the FM Interface of a GFD (CXL
 * r4.0 Table 8-215), and the GFD Component Management commands that are not
 * provided yet
 */
static void test_gfd_memdev_events(void)
{
    g_autoptr(GArray) ops = NULL;
    uint8_t out[GFD_PAYLOAD_MAX], in[0xc] = { 0 };
    size_t outlen = sizeof(out);
    GFamState s;
    int i;

    gfd_boot(&s, NULL);

    ops = get_cel(&s, to_gfd0_pid, 1);
    for (i = CXL_OP_IDENTIFY_GFD; i <= CXL_OP_SET_GFD_QOS_BW_LIMIT; i++) {
        g_assert_true(cel_has(ops, i));
    }
    g_assert_true(cel_has(ops, CXL_OP_IDENTIFY_MEMORY_DEVICE));
    g_assert_true(cel_has(ops, CXL_OP_GET_HEALTH_INFO));
    g_assert_true(cel_has(ops, CXL_OP_GET_ALERT_CONFIG));
    g_assert_true(cel_has(ops, CXL_OP_SET_ALERT_CONFIG));
    g_assert_true(cel_has(ops, CXL_OP_GET_EVENT_RECORDS));
    g_assert_true(cel_has(ops, CXL_OP_CLEAR_EVENT_RECORDS));
    g_assert_true(cel_has(ops, CXL_OP_GET_MCTP_EVENT_INT_POL));
    g_assert_true(cel_has(ops, CXL_OP_SET_MCTP_EVENT_INT_POL));
    g_assert_false(cel_has(ops, CXL_OP_GET_GDT_CONFIG));
    g_assert_false(cel_has(ops, CXL_OP_SET_GDT_CONFIG));
    g_assert_cmphex(gfd_cmd(&s, CXL_OP_GET_GDT_CONFIG, NULL, 0, NULL, NULL),
                    ==, CXL_MBOX_RC_UNSUPPORTED);
    g_assert_cmphex(gfd_cmd(&s, CXL_OP_SET_GDT_CONFIG, NULL, 0, NULL, NULL),
                    ==, CXL_MBOX_RC_UNSUPPORTED);

    /* Identify Memory Device, Table 8-309: no static capacity */
    g_assert_cmphex(gfd_cmd(&s, CXL_OP_IDENTIFY_MEMORY_DEVICE, NULL, 0, out,
                            &outlen), ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmpuint(outlen, ==, 0x45);
    for (i = 0x10; i < 0x30; i += 8) {
        g_assert_cmpuint(ldq_le_p(out + i), ==, 0);
    }
    for (i = 0x30; i < 0x38; i += 2) {
        g_assert_cmpuint(lduw_le_p(out + i), ==, 1);
    }
    g_assert_cmpuint(ldl_le_p(out + 0x38), ==, 0);
    g_assert_cmpuint(lduw_le_p(out + 0x43), ==, 1);

    /* Get Health Info, Table 8-322 */
    outlen = sizeof(out);
    g_assert_cmphex(gfd_cmd(&s, CXL_OP_GET_HEALTH_INFO, NULL, 0, out,
                            &outlen), ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmpuint(outlen, ==, 0x12);
    g_assert_cmphex(out[0x0], ==, 0);
    g_assert_cmphex(out[0x1], ==, 0);
    g_assert_cmpuint(out[0x3], ==, 3);
    g_assert_cmpuint(lduw_le_p(out + 0x4), ==, 25);

    /* Set and Get Alert Configuration, Tables 8-324 and 8-325 */
    in[0x0] = BIT(0);
    in[0x2] = 50;
    g_assert_cmphex(gfd_set(&s, CXL_OP_SET_ALERT_CONFIG, in, 0xc),
                    ==, CXL_MBOX_RC_SUCCESS);
    outlen = sizeof(out);
    g_assert_cmphex(gfd_cmd(&s, CXL_OP_GET_ALERT_CONFIG, NULL, 0, out,
                            &outlen), ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmpuint(outlen, ==, 0x10);
    g_assert_cmphex(out[0x1] & BIT(0), ==, BIT(0));
    g_assert_cmpuint(out[0x2], ==, 75);
    g_assert_cmpuint(out[0x3], ==, 50);
    /* Not below the critical threshold */
    in[0x2] = 75;
    g_assert_cmphex(gfd_set(&s, CXL_OP_SET_ALERT_CONFIG, in, 0xc),
                    ==, CXL_MBOX_RC_INVALID_INPUT);

    /* Get Event Records, Table 8-232: the five logs are empty */
    for (i = 0; i < 5; i++) {
        uint8_t log = i;

        outlen = sizeof(out);
        g_assert_cmphex(gfd_cmd(&s, CXL_OP_GET_EVENT_RECORDS, &log, 1, out,
                                &outlen), ==, CXL_MBOX_RC_SUCCESS);
        g_assert_cmpuint(outlen, ==, 0x20);
        g_assert_cmphex(out[0x0], ==, 0);
        g_assert_cmpuint(lduw_le_p(out + 0x14), ==, 0);
    }
    in[0] = 5;
    g_assert_cmphex(gfd_cmd(&s, CXL_OP_GET_EVENT_RECORDS, in, 1, out,
                            &outlen), ==, CXL_MBOX_RC_INVALID_INPUT);

    /* Clear Event Records, Table 8-233: there is nothing to clear */
    memset(in, 0, sizeof(in));
    g_assert_cmphex(gfd_set(&s, CXL_OP_CLEAR_EVENT_RECORDS, in, 6),
                    ==, CXL_MBOX_RC_SUCCESS);
    in[0x2] = 1;
    stw_le_p(in + 0x6, 1);
    g_assert_cmphex(gfd_set(&s, CXL_OP_CLEAR_EVENT_RECORDS, in, 8),
                    ==, CXL_MBOX_RC_INVALID_HANDLE);
    g_assert_cmphex(gfd_set(&s, CXL_OP_CLEAR_EVENT_RECORDS, in, 6),
                    ==, CXL_MBOX_RC_INVALID_PAYLOAD_LEN);
    in[0x1] = BIT(0);
    in[0x2] = 0;
    g_assert_cmphex(gfd_set(&s, CXL_OP_CLEAR_EVENT_RECORDS, in, 6),
                    ==, CXL_MBOX_RC_INVALID_INPUT);

    /* Get and Set MCTP Event Interrupt Policy, Table 8-236 */
    outlen = sizeof(out);
    g_assert_cmphex(gfd_cmd(&s, CXL_OP_GET_MCTP_EVENT_INT_POL, NULL, 0, out,
                            &outlen), ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmpuint(outlen, ==, 2);
    g_assert_cmphex(lduw_le_p(out), ==, 0);
    stw_le_p(in, 0x801f);
    outlen = sizeof(out);
    g_assert_cmphex(gfd_cmd(&s, CXL_OP_SET_MCTP_EVENT_INT_POL, in, 2, out,
                            &outlen), ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmpuint(outlen, ==, 2);
    g_assert_cmphex(lduw_le_p(out), ==, 0x801f);
    outlen = sizeof(out);
    g_assert_cmphex(gfd_cmd(&s, CXL_OP_GET_MCTP_EVENT_INT_POL, NULL, 0, out,
                            &outlen), ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmphex(lduw_le_p(out), ==, 0x801f);
    /* Reserved bits 14:5 are ignored */
    stw_le_p(in, 0x7fe1);
    outlen = sizeof(out);
    g_assert_cmphex(gfd_cmd(&s, CXL_OP_SET_MCTP_EVENT_INT_POL, in, 2, out,
                            &outlen), ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmphex(lduw_le_p(out), ==, 0x0001);

    gfam_shutdown(&s);
}

/*
 * The state of the component management of gfd0, as the FM reads it: the
 * responses of the commands that read it, one after the other
 */
static GByteArray *gfd_dc_state(GFamState *s)
{
    static const struct {
        uint16_t opcode;
        uint8_t in[0xc];
        size_t inlen;
    } reads[] = {
        { CXL_OP_GET_GFD_DMP_CONFIG, { 0, 0, 4, 0 }, 4 },
        { CXL_OP_GET_GFD_REGION_CONFIG, { 0, 0, 8, 0 }, 4 },
        { CXL_OP_GET_GFD_EXTENT_LISTS, { 1, 0, 0, 0, 16 }, 0xc },
        { CXL_OP_GET_GFD_EXTENT_LISTS, { 2, 0, 0, 0, 16 }, 0xc },
        { CXL_OP_GFD_DC_LIST_TAGS, { 0, 0, 0, 0, 16 }, 8 },
        { CXL_OP_GET_GFD_SAT_ENTRY, { 0, 0, 0x10, 0, 0x00 }, 6 },
        { CXL_OP_GET_GFD_QOS_CONTROL, { 0 }, 0 },
        { CXL_OP_GET_GFD_QOS_BW_LIMIT, { 0x10, 0, 0x00, 0 }, 4 },
        { CXL_OP_GET_MCTP_EVENT_INT_POL, { 0 }, 0 },
        { CXL_OP_GET_ALERT_CONFIG, { 0 }, 0 },
    };
    GByteArray *state = g_byte_array_new();
    uint8_t out[GFD_PAYLOAD_MAX];
    int i;

    for (i = 0; i < ARRAY_SIZE(reads); i++) {
        size_t outlen = sizeof(out);

        g_assert_cmphex(gfd_cmd(s, reads[i].opcode, reads[i].in,
                                reads[i].inlen, out, &outlen),
                        ==, CXL_MBOX_RC_SUCCESS);
        g_byte_array_append(state, out, outlen);
    }

    return state;
}

/*
 * Change all the state of the component management of gfd0, from its
 * defaults
 */
static void gfd_dc_change_all(GFamState *s)
{
    uint8_t sat[2 + 6] = { 1, 0, 0x05, 0, BIT(1) };
    uint8_t qos[7] = { 0x01, 30, 60, 3, 0, 1, 16 };
    uint8_t limit[4 + 1] = { 1, 0, 0x05, 0, 0x40 };
    uint8_t alert[0xc] = { BIT(0), 0, 60 };
    uint8_t policy[2] = { 0x01, 0x80 };
    uint8_t out[GFD_PAYLOAD_MAX];
    size_t outlen = sizeof(out);

    g_assert_cmphex(set_dmp(s, 1, 4 * GiB, 16, 4 * GiB, 512 * MiB),
                    ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmphex(set_region(s, 2, 4 * GiB, 16, 2 * GiB, 512 * MiB, true),
                    ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmphex(dc_add(s, 1, ADD_FREE, 0, 512 * MiB, '1'),
                    ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmphex(dc_reference(s, CXL_OP_GFD_DC_ADD_REFERENCE, '1'),
                    ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmphex(dc_add(s, 2, ADD_SHARED_ACCESS, 1, 0, '1'),
                    ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmphex(dc_add(s, 2, ADD_CONTIGUOUS, 2, GiB, 0),
                    ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmphex(gfd_set(s, CXL_OP_SET_GFD_SAT_ENTRY, sat, sizeof(sat)),
                    ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmphex(gfd_cmd(s, CXL_OP_SET_GFD_QOS_CONTROL, qos, sizeof(qos),
                            out, &outlen), ==, CXL_MBOX_RC_SUCCESS);
    outlen = sizeof(out);
    g_assert_cmphex(gfd_cmd(s, CXL_OP_SET_GFD_QOS_BW_LIMIT, limit,
                            sizeof(limit), out, &outlen),
                    ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmphex(gfd_set(s, CXL_OP_SET_ALERT_CONFIG, alert, sizeof(alert)),
                    ==, CXL_MBOX_RC_SUCCESS);
    outlen = sizeof(out);
    g_assert_cmphex(gfd_cmd(s, CXL_OP_SET_MCTP_EVENT_INT_POL, policy,
                            sizeof(policy), out, &outlen),
                    ==, CXL_MBOX_RC_SUCCESS);
}

/* A reset puts the component management of a GFD back to its defaults */
static void test_gfd_dc_reset(void)
{
    g_autoptr(GByteArray) defaults = NULL;
    g_autoptr(GByteArray) changed = NULL;
    g_autoptr(GByteArray) after = NULL;
    GFamState s;

    gfd_boot(&s, NULL);
    defaults = gfd_dc_state(&s);
    gfd_dc_change_all(&s);
    changed = gfd_dc_state(&s);
    g_assert_cmpuint(changed->len, !=, defaults->len);

    cxl_mbox_uninit(&s.mb);
    qtest_system_reset(s.qs->qts);
    cxl_mbox_init(&s.mb, s.qs->pcibus, SWCCI_VENDOR_ID, SWCCI_DEVICE_ID,
                  SWCCI_BAR);
    claim_pbr0(&s);
    g_assert_cmphex(claim(&s, to_gfd0_port, 1, GFD0_PID),
                    ==, CXL_MBOX_RC_SUCCESS);
    set_drt_port(&s, NULL, 0, GFD0_PID, PBR0_GFD0);

    after = gfd_dc_state(&s);
    g_assert_cmpmem(after->data, after->len, defaults->data, defaults->len);

    gfam_shutdown(&s);
}

/*
 * The component management of a GFD is migrated: the destination's FM
 * finds its DMPs, regions, capacity, tags, SAT, QoS and policies as it
 * left them, and the CDAT that describes the DMPs
 */
static void test_gfd_dc_migrate(void)
{
    g_autoptr(GByteArray) src_state = NULL;
    g_autoptr(GByteArray) dst_state = NULL;
    g_autofree uint8_t *src_cdat = NULL;
    g_autofree uint8_t *dst_cdat = NULL;
    g_autofree char *path = NULL;
    g_autofree char *uri = NULL;
    uint64_t src_len, dst_len;
    GFamState src, dst;
    int fd;

    fd = g_file_open_tmp("cxl-gfam-test-XXXXXX", &path, NULL);
    g_assert(fd >= 0);
    close(fd);
    uri = g_strdup_printf("file:%s", path);

    gfd_boot(&src, NULL);
    gfd_dc_change_all(&src);
    src_state = gfd_dc_state(&src);
    src_cdat = read_check_cdat(&src, to_gfd0_pid, 1, CXL_PBR_PID_NONE,
                               &src_len);
    qtest_qmp_assert_success(src.qs->qts, "{ 'execute': 'migrate', "
                             "'arguments': { 'uri': %s } }", uri);
    wait_migration(src.qs->qts, "completed");
    gfam_shutdown(&src);

    dst.qs = qtest_pc_boot(GFAM_BASE " -incoming defer");
    qtest_qmp_assert_success(dst.qs->qts, "{ 'execute': 'migrate-incoming', "
                             "'arguments': { 'uri': %s, "
                             "'exit-on-error': false } }", uri);
    wait_migration(dst.qs->qts, "completed");
    cxl_mbox_init(&dst.mb, dst.qs->pcibus, SWCCI_VENDOR_ID, SWCCI_DEVICE_ID,
                  SWCCI_BAR);

    dst_state = gfd_dc_state(&dst);
    g_assert_cmpmem(dst_state->data, dst_state->len, src_state->data,
                    src_state->len);
    /* The same structures, whatever the sequence number of the header */
    dst_cdat = read_check_cdat(&dst, to_gfd0_pid, 1, CXL_PBR_PID_NONE,
                               &dst_len);
    g_assert_cmpmem(dst_cdat + CDAT_HEADER_LEN, dst_len - CDAT_HEADER_LEN,
                    src_cdat + CDAT_HEADER_LEN, src_len - CDAT_HEADER_LEN);
    gfam_shutdown(&dst);

    unlink(path);
}

/*
 * The GAE of VCS 0 of pbr0, the Switch Mailbox CCI of us0, which the host
 * uses (CXL r4.0 Section 7.7.14), and which the FM uses for the GAE
 * Management Command Set as well (Section 7.7.15), with x-mailbox-fmapi
 */

/* The PIDs used as those of GFDs, which need not exist */
#define GAE_PID_A                       0x200
#define GAE_PID_B                       0x201
#define HOST_PID                        0x010
#define DSP0_PID                        0x020

/* The targets of pbr0, by Target ID (Get PID Target List) */
#define PBR0_TARGET_DSP0                0
#define PBR0_TARGET_USP                 1

/* The GAE defaults, CXL r4.0 Tables 7-159 and 7-168 */
#define GAE_MAX_PIDS                    64
#define GAE_FAST_SEGS                   16
#define GAE_IDT_ENTRIES                 64
/* vPPBs of VCS 0: us0 and dsp0 */
#define GAE_VCS0_VPPBS                  2

/* Configure VCS PID Access operations, CXL r4.0 Table 7-186 */
#define GMV_ENABLE                      0x0
#define GMV_DISABLE                     0x1
#define VTV_ENABLE                      0x2
#define VTV_DISABLE                     0x3
#define UPDATE_LAT_BW                   0x4

/* The Fabric Segment Size of FSegSz 0, CXL r4.0 Table 7-83 */
#define SEG_64G                         (64 * GiB)

static void gae_boot(GFamState *s, const char *cmdline)
{
    s->qs = qtest_pc_boot("%s", cmdline);
    cxl_mbox_init_at(&s->mb, s->qs->pcibus, SWCCI0_DEVFN, SWCCI_BAR);
    claim_pbr0(s);
}

/*
 * CXL r4.0 Section 7.7.15.3: Configure VCS PID Access (Opcode 5902h),
 * Table 7-186, on VCS @vcs. Returns the return code.
 */
static uint16_t pid_access(GFamState *s, uint8_t vcs, uint16_t pid,
                           uint8_t op, uint16_t lat, uint16_t bw)
{
    uint8_t in[0x18] = { 0 };

    in[0x0] = vcs;
    stw_le_p(in + 0x2, pid | op << 12);
    stq_le_p(in + 0x4, 1000);
    stw_le_p(in + 0xc, lat);
    stq_le_p(in + 0xe, 1024);
    stw_le_p(in + 0x16, bw);

    return cxl_mbox_cmd(&s->mb, CXL_OP_CONFIGURE_VCS_PID_ACCESS, in,
                        sizeof(in), NULL, NULL);
}

/*
 * The byte of the PID Access Vector (CXL r4.0 Table 7-166) that holds the
 * bit of @pid in the GMV, or in the VTV if @vtv, as Get VCS PID Access
 * Vectors (Opcode 5901h) on VCS 0, and Get PID Access Vectors (Opcode
 * 5802h) from the host, return it. Both must agree.
 */
static uint8_t access_byte(GFamState *s, bool vtv, uint16_t pid)
{
    uint32_t start = (vtv ? 0x200 : 0) + pid / 8;
    uint8_t vcs_in[0xc] = { 0 }, in[8], out[4 + 1], out2[4 + 1];
    size_t outlen = sizeof(out), outlen2 = sizeof(out2);

    stl_le_p(vcs_in + 0x4, start);
    stl_le_p(vcs_in + 0x8, 1);
    g_assert_cmphex(cxl_mbox_cmd(&s->mb, CXL_OP_GET_VCS_ACCESS_VECTORS,
                                 vcs_in, sizeof(vcs_in), out, &outlen),
                    ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmpuint(outlen, ==, sizeof(out));
    g_assert_cmpuint(ldl_le_p(out), ==, 1);

    /* Number of Bytes at 4h, not at 1h as Table 7-164 prints it */
    stl_le_p(in + 0x0, start);
    stl_le_p(in + 0x4, 1);
    g_assert_cmphex(cxl_mbox_cmd(&s->mb, CXL_OP_GET_PID_ACCESS_VECTORS,
                                 in, sizeof(in), out2, &outlen2),
                    ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmpuint(outlen2, ==, sizeof(out2));
    g_assert_cmpmem(out2, outlen2, out, outlen);

    return out[4];
}

/*
 * CXL r4.0 Section 7.7.13.5: Configure PID Assignment (Opcode 5704h),
 * Table 7-123: assign @pid to instance 0 of target @target of pbr0
 */
static void assign_pid(GFamState *s, uint16_t target, uint16_t pid)
{
    uint8_t in[4 + 5] = { 0 };

    stw_le_p(in + 0x2, 1);
    stw_le_p(in + 0x4, pid);
    stw_le_p(in + 0x6, target);
    g_assert_cmphex(cxl_mbox_cmd(&s->mb, CXL_OP_CONFIGURE_PID_ASSIGNMENT,
                                 in, sizeof(in), NULL, NULL),
                    ==, CXL_MBOX_RC_SUCCESS);
}

/*
 * Check the Identify GAE response (CXL r4.0 Table 7-159) @out of @outlen
 * bytes: the defaults, with @threads threads, VendPrefixL0 support
 * @vp_l0, and the FAST segments of the @num vPPBs from @start, 16 for the
 * upstream port, vPPB 0, and none for the others
 */
static void check_identify_gae(const uint8_t *out, size_t outlen,
                               uint16_t threads, uint8_t vp_l0,
                               uint8_t start, uint8_t num)
{
    int i;

    g_assert_cmpuint(outlen, ==, 8 + 4 * num);
    g_assert_cmphex(lduw_le_p(out + 0x0), ==,
                    GAE_MAX_PIDS | vp_l0 << 12 | BIT(14));
    g_assert_cmpuint(lduw_le_p(out + 0x2), ==, threads);
    g_assert_cmpuint(lduw_le_p(out + 0x4), ==, threads);
    g_assert_cmpuint(out[0x6], ==, start);
    g_assert_cmpuint(out[0x7], ==, num);
    for (i = 0; i < num; i++) {
        g_assert_cmpuint(lduw_le_p(out + 8 + 4 * i), ==,
                         start + i ? 0 : GAE_FAST_SEGS);
        g_assert_cmpuint(lduw_le_p(out + 8 + 4 * i + 2), ==, 0);
    }
}

/*
 * The FM sees the GAE: Identify PBR Switch (Opcode 5700h) reports it in
 * the GAE Support Map (CXL r4.0 Table 7-114), and Get Physical Port State
 * (Opcode 5101h) in the GAE Support bit of the USP (Table 7-21). Without
 * gae=on, neither does.
 */
static void check_gae_support(const char *cmdline, bool gae)
{
    uint8_t in[2] = { 1, PBR0_USP }, out[4 + 0x10], id[0xc];
    size_t outlen = sizeof(out), idlen = sizeof(id);
    GFamState s;

    gae_boot(&s, cmdline);
    g_assert_cmphex(cxl_mbox_cmd(&s.mb, CXL_OP_IDENTIFY_PBR_SWITCH, NULL, 0,
                                 id, &idlen), ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmpuint(idlen, ==, sizeof(id));
    g_assert_cmphex(ldq_le_p(id), ==, gae ? BIT(0) : 0);

    g_assert_cmphex(cxl_mbox_cmd(&s.mb, CXL_OP_GET_PHYSICAL_PORT_STATE,
                                 in, sizeof(in), out, &outlen),
                    ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmpuint(outlen, ==, sizeof(out));
    /* Current Port Configuration State 4h, USP, and bit 4, GAE Support */
    g_assert_cmpuint(out[4 + 0x0], ==, PBR0_USP);
    g_assert_cmphex(out[4 + 0x1], ==, 0x4 | (gae ? BIT(4) : 0));

    gfam_shutdown(&s);
}

static void test_gae_support(void)
{
    check_gae_support(GAE_BASE, true);
    check_gae_support(GFAM_BASE, false);
}

/*
 * CXL r4.0 Sections 7.7.15.1 and 7.7.14.1: Identify VCS GAE (Opcode 5900h)
 * for the FM, and Identify GAE (Opcode 5800h) for the host, report the
 * same: 64 PIDs, the GIM bit configurable, 2 threads, all free, and the
 * FAST of the upstream port only. vPPBs and VCSs that do not exist, or
 * have no GAE, are Invalid Input. Without gaes=on, the switch has no GAE
 * Management Command Set; without gae=on, the host no GAE Command Set.
 */
static void test_gae_identify(void)
{
    uint8_t vcs_in[3] = { 0, 0, GAE_VCS0_VPPBS };
    uint8_t in[2] = { 0, GAE_VCS0_VPPBS };
    uint8_t out[8 + 4 * 4];
    size_t outlen = sizeof(out);
    GFamState s;

    gae_boot(&s, GAE_BASE);
    g_assert_cmphex(cxl_mbox_cmd(&s.mb, CXL_OP_IDENTIFY_VCS_GAE, vcs_in,
                                 sizeof(vcs_in), out, &outlen),
                    ==, CXL_MBOX_RC_SUCCESS);
    check_identify_gae(out, outlen, GAE_THREADS, 0, 0, GAE_VCS0_VPPBS);

    outlen = sizeof(out);
    g_assert_cmphex(cxl_mbox_cmd(&s.mb, CXL_OP_IDENTIFY_GAE, in, sizeof(in),
                                 out, &outlen), ==, CXL_MBOX_RC_SUCCESS);
    check_identify_gae(out, outlen, GAE_THREADS, 0, 0, GAE_VCS0_VPPBS);

    in[0] = 1;
    in[1] = 1;
    outlen = sizeof(out);
    g_assert_cmphex(cxl_mbox_cmd(&s.mb, CXL_OP_IDENTIFY_GAE, in, sizeof(in),
                                 out, &outlen), ==, CXL_MBOX_RC_SUCCESS);
    check_identify_gae(out, outlen, GAE_THREADS, 0, 1, 1);

    /* No vPPB 2, no VCS 1 */
    in[1] = 2;
    g_assert_cmphex(cxl_mbox_cmd(&s.mb, CXL_OP_IDENTIFY_GAE, in, sizeof(in),
                                 NULL, NULL), ==, CXL_MBOX_RC_INVALID_INPUT);
    vcs_in[2] = GAE_VCS0_VPPBS + 1;
    g_assert_cmphex(cxl_mbox_cmd(&s.mb, CXL_OP_IDENTIFY_VCS_GAE, vcs_in,
                                 sizeof(vcs_in), NULL, NULL),
                    ==, CXL_MBOX_RC_INVALID_INPUT);
    vcs_in[0] = 1;
    vcs_in[2] = 1;
    g_assert_cmphex(cxl_mbox_cmd(&s.mb, CXL_OP_IDENTIFY_VCS_GAE, vcs_in,
                                 sizeof(vcs_in), NULL, NULL),
                    ==, CXL_MBOX_RC_INVALID_INPUT);
    vcs_in[0] = 0xff;
    g_assert_cmphex(cxl_mbox_cmd(&s.mb, CXL_OP_IDENTIFY_VCS_GAE, vcs_in,
                                 sizeof(vcs_in), NULL, NULL),
                    ==, CXL_MBOX_RC_INVALID_INPUT);
    gfam_shutdown(&s);

    gae_boot(&s, GFAM_BASE);
    vcs_in[0] = 0;
    g_assert_cmphex(cxl_mbox_cmd(&s.mb, CXL_OP_IDENTIFY_VCS_GAE, vcs_in,
                                 sizeof(vcs_in), NULL, NULL),
                    ==, CXL_MBOX_RC_UNSUPPORTED);
    in[0] = 0;
    g_assert_cmphex(cxl_mbox_cmd(&s.mb, CXL_OP_IDENTIFY_GAE, in, sizeof(in),
                                 NULL, NULL), ==, CXL_MBOX_RC_UNSUPPORTED);
    gfam_shutdown(&s);
}

/*
 * CXL r4.0 Section 7.7.15.3: Configure VCS PID Access (Opcode 5902h)
 * enables and disables PIDs in the GMV and the VTV, which the FM reads
 * with Get VCS PID Access Vectors (Opcode 5901h) and the host with Get
 * PID Access Vectors (Opcode 5802h), up to 64 PIDs at once
 */
static void test_gae_access(void)
{
    uint8_t vcs_in[0xc] = { 0 }, in[8];
    uint8_t out[4 + 0x400];
    size_t outlen = sizeof(out);
    GFamState s;
    int i;

    gae_boot(&s, GAE_BASE);
    g_assert_cmphex(access_byte(&s, false, GAE_PID_A), ==, 0);

    g_assert_cmphex(pid_access(&s, 0, GAE_PID_A, GMV_ENABLE, 100, 10),
                    ==, CXL_MBOX_RC_SUCCESS);
    /* PID 200h is bit 0 of byte 40h of the GMV */
    g_assert_cmphex(access_byte(&s, false, GAE_PID_A), ==, 0x01);
    g_assert_cmphex(access_byte(&s, true, GAE_PID_A), ==, 0);
    g_assert_cmphex(pid_access(&s, 0, GAE_PID_B, VTV_ENABLE, 100, 10),
                    ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmphex(access_byte(&s, false, GAE_PID_B), ==, 0x01);
    g_assert_cmphex(access_byte(&s, true, GAE_PID_B), ==, 0x02);

    /* Update Latency/BW of an enabled PID only */
    g_assert_cmphex(pid_access(&s, 0, GAE_PID_A, UPDATE_LAT_BW, 200, 20),
                    ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmphex(pid_access(&s, 0, 0x300, UPDATE_LAT_BW, 200, 20),
                    ==, CXL_MBOX_RC_INVALID_INPUT);
    /* Operation 5h is reserved, as is PID FFFh; VCS 1 has no GAE */
    g_assert_cmphex(pid_access(&s, 0, GAE_PID_A, 0x5, 0, 0),
                    ==, CXL_MBOX_RC_INVALID_INPUT);
    g_assert_cmphex(pid_access(&s, 0, CXL_PBR_PID_NONE, GMV_ENABLE, 0, 0),
                    ==, CXL_MBOX_RC_INVALID_INPUT);
    g_assert_cmphex(pid_access(&s, 1, GAE_PID_A, GMV_ENABLE, 0, 0),
                    ==, CXL_MBOX_RC_INVALID_INPUT);

    g_assert_cmphex(pid_access(&s, 0, GAE_PID_A, GMV_DISABLE, 0, 0),
                    ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmphex(access_byte(&s, false, GAE_PID_A), ==, 0);
    g_assert_cmphex(pid_access(&s, 0, GAE_PID_A, UPDATE_LAT_BW, 0, 0),
                    ==, CXL_MBOX_RC_INVALID_INPUT);
    g_assert_cmphex(pid_access(&s, 0, GAE_PID_B, VTV_DISABLE, 0, 0),
                    ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmphex(access_byte(&s, true, GAE_PID_B), ==, 0);

    /*
     * 64 PIDs may be enabled at once, in the GMV or the VTV: PID 201h, in
     * the VTV, and 63 more
     */
    g_assert_cmphex(pid_access(&s, 0, GAE_PID_B, VTV_ENABLE, 1, 1),
                    ==, CXL_MBOX_RC_SUCCESS);
    for (i = 0; i < GAE_MAX_PIDS - 1; i++) {
        g_assert_cmphex(pid_access(&s, 0, 0x400 + i, GMV_ENABLE, 1, 1),
                        ==, CXL_MBOX_RC_SUCCESS);
    }
    g_assert_cmphex(pid_access(&s, 0, 0x400 + i, GMV_ENABLE, 1, 1),
                    ==, CXL_MBOX_RC_INVALID_INPUT);
    /* Enabling one of them in the VTV takes no more */
    g_assert_cmphex(pid_access(&s, 0, 0x400, VTV_ENABLE, 1, 1),
                    ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmphex(pid_access(&s, 0, GAE_PID_B, GMV_DISABLE, 0, 0),
                    ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmphex(pid_access(&s, 0, 0x400 + i, GMV_ENABLE, 1, 1),
                    ==, CXL_MBOX_RC_INVALID_INPUT);
    g_assert_cmphex(pid_access(&s, 0, GAE_PID_B, VTV_DISABLE, 0, 0),
                    ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmphex(pid_access(&s, 0, 0x400 + i, GMV_ENABLE, 1, 1),
                    ==, CXL_MBOX_RC_SUCCESS);

    /* The whole PID Access Vector, 400h bytes */
    stl_le_p(vcs_in + 0x4, 0);
    stl_le_p(vcs_in + 0x8, 0x400);
    g_assert_cmphex(cxl_mbox_cmd(&s.mb, CXL_OP_GET_VCS_ACCESS_VECTORS,
                                 vcs_in, sizeof(vcs_in), out, &outlen),
                    ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmpuint(outlen, ==, 4 + 0x400);
    g_assert_cmpuint(ldl_le_p(out), ==, 0x400);
    /* PIDs 400h to 43Fh, bytes 80h to 87h of the GMV; 400h in the VTV */
    for (i = 0; i < 0x200; i++) {
        g_assert_cmphex(out[4 + i], ==, i >= 0x80 && i < 0x88 ? 0xff : 0);
    }
    for (i = 0x200; i < 0x400; i++) {
        g_assert_cmphex(out[4 + i], ==, i == 0x280 ? 0x01 : 0);
    }

    /* Past the end of the vector */
    stl_le_p(vcs_in + 0x4, 0x3ff);
    stl_le_p(vcs_in + 0x8, 2);
    g_assert_cmphex(cxl_mbox_cmd(&s.mb, CXL_OP_GET_VCS_ACCESS_VECTORS,
                                 vcs_in, sizeof(vcs_in), NULL, NULL),
                    ==, CXL_MBOX_RC_INVALID_INPUT);
    stl_le_p(vcs_in + 0x4, 0xffffffff);
    stl_le_p(vcs_in + 0x8, 2);
    g_assert_cmphex(cxl_mbox_cmd(&s.mb, CXL_OP_GET_VCS_ACCESS_VECTORS,
                                 vcs_in, sizeof(vcs_in), NULL, NULL),
                    ==, CXL_MBOX_RC_INVALID_INPUT);
    stl_le_p(in + 0x0, 0x3ff);
    stl_le_p(in + 0x4, 2);
    g_assert_cmphex(cxl_mbox_cmd(&s.mb, CXL_OP_GET_PID_ACCESS_VECTORS,
                                 in, sizeof(in), NULL, NULL),
                    ==, CXL_MBOX_RC_INVALID_INPUT);
    stl_le_p(in + 0x0, 1);
    stl_le_p(in + 0x4, 0xffffffff);
    g_assert_cmphex(cxl_mbox_cmd(&s.mb, CXL_OP_GET_PID_ACCESS_VECTORS,
                                 in, sizeof(in), NULL, NULL),
                    ==, CXL_MBOX_RC_INVALID_INPUT);
    vcs_in[0] = 1;
    stl_le_p(vcs_in + 0x4, 0);
    stl_le_p(vcs_in + 0x8, 1);
    g_assert_cmphex(cxl_mbox_cmd(&s.mb, CXL_OP_GET_VCS_ACCESS_VECTORS,
                                 vcs_in, sizeof(vcs_in), NULL, NULL),
                    ==, CXL_MBOX_RC_INVALID_INPUT);

    gfam_shutdown(&s);
}

/*
 * CXL r4.0 Section 7.7.14.2: Get PID Interrupt Vector (Opcode 5801h): no
 * GAM is received, so it is clear. A range past its 200h bytes is
 * Invalid Input.
 */
static void test_gae_pid_int_vector(void)
{
    uint8_t in[9] = { 0 }, out[4 + 0x200], zero[0x200] = { 0 };
    size_t outlen = sizeof(out);
    GFamState s;

    gae_boot(&s, GAE_BASE);
    stl_le_p(in + 0x4, 0x200);
    in[0x8] = BIT(0);
    g_assert_cmphex(cxl_mbox_cmd(&s.mb, CXL_OP_GET_PID_INT_VECTOR, in,
                                 sizeof(in), out, &outlen),
                    ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmpuint(outlen, ==, sizeof(out));
    g_assert_cmpuint(ldl_le_p(out), ==, 0x200);
    g_assert_cmpmem(out + 4, 0x200, zero, sizeof(zero));

    stl_le_p(in + 0x0, 0x100);
    stl_le_p(in + 0x4, 0x101);
    g_assert_cmphex(cxl_mbox_cmd(&s.mb, CXL_OP_GET_PID_INT_VECTOR, in,
                                 sizeof(in), NULL, NULL),
                    ==, CXL_MBOX_RC_INVALID_INPUT);
    gfam_shutdown(&s);
}

/*
 * CXL r4.0 Sections 7.7.15.4 and 7.7.15.5: Get and Set VendPrefixL0
 * State (Opcodes 5903h, 5904h). Identify GAE reports what the FM set,
 * and the host may enable no more with Set FAST/IDT Configuration
 * (Opcode 5804h), which Get FAST/IDT Capabilities (Opcode 5803h) reports.
 */
static uint8_t get_vp_l0(GFamState *s)
{
    uint8_t in[1] = { 0 }, out[1];
    size_t outlen = sizeof(out);

    g_assert_cmphex(cxl_mbox_cmd(&s->mb, CXL_OP_GET_VENDPREFIXL0_STATE, in,
                                 sizeof(in), out, &outlen),
                    ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmpuint(outlen, ==, 1);

    return out[0];
}

static uint16_t set_vp_l0(GFamState *s, uint8_t vcs, uint8_t state)
{
    uint8_t in[3] = { vcs, 0, state };

    return cxl_mbox_cmd(&s->mb, CXL_OP_SET_VENDPREFIXL0_STATE, in,
                        sizeof(in), NULL, NULL);
}

/*
 * CXL r4.0 Section 7.7.14.5: Set FAST/IDT Configuration (Opcode 5804h),
 * Table 7-170
 */
static uint16_t set_fast_config(GFamState *s, uint8_t vppb, uint8_t fsegsz,
                                uint8_t vp_l0, uint64_t base,
                                uint64_t limit)
{
    uint8_t in[0x14] = { vppb, fsegsz, vp_l0 };

    stq_le_p(in + 0x4, base);
    stq_le_p(in + 0xc, limit);

    return cxl_mbox_cmd(&s->mb, CXL_OP_SET_FAST_IDT_CONFIG, in, sizeof(in),
                        NULL, NULL);
}

/*
 * CXL r4.0 Section 7.7.14.4: Get FAST/IDT Capabilities (Opcode 5803h),
 * Table 7-168, of vPPB @vppb, into @out of 1Ah + 16 bytes. Returns its
 * length.
 */
static size_t get_fast_caps(GFamState *s, uint8_t vppb, uint8_t *out)
{
    uint8_t in[4] = { vppb };
    size_t outlen = 0x1a + 16;

    g_assert_cmphex(cxl_mbox_cmd(&s->mb, CXL_OP_GET_FAST_IDT_CAPS, in,
                                 sizeof(in), out, &outlen),
                    ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmpuint(out[0x0], ==, vppb);

    return outlen;
}

static void test_gae_vendprefixl0(void)
{
    uint8_t in[2] = { 0, 1 }, out[0x1a + 16];
    size_t outlen = sizeof(out);
    GFamState s;

    gae_boot(&s, GAE_BASE);
    g_assert_cmphex(get_vp_l0(&s), ==, 0);
    g_assert_cmphex(set_fast_config(&s, 0, 0, BIT(0), 0, 0),
                    ==, CXL_MBOX_RC_INVALID_INPUT);

    g_assert_cmphex(set_vp_l0(&s, 0, 0x3), ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmphex(get_vp_l0(&s), ==, 0x3);
    g_assert_cmphex(cxl_mbox_cmd(&s.mb, CXL_OP_IDENTIFY_GAE, in, sizeof(in),
                                 out, &outlen), ==, CXL_MBOX_RC_SUCCESS);
    check_identify_gae(out, outlen, GAE_THREADS, 0x3, 0, 1);

    g_assert_cmphex(set_fast_config(&s, 0, 0, BIT(0), 0, 0),
                    ==, CXL_MBOX_RC_SUCCESS);
    get_fast_caps(&s, 0, out);
    g_assert_cmphex(out[0x7], ==, BIT(0));

    /* What the FM disables, the host loses */
    g_assert_cmphex(set_vp_l0(&s, 0, BIT(1)), ==, CXL_MBOX_RC_SUCCESS);
    get_fast_caps(&s, 0, out);
    g_assert_cmphex(out[0x7], ==, 0);
    g_assert_cmphex(set_fast_config(&s, 0, 0, BIT(0), 0, 0),
                    ==, CXL_MBOX_RC_INVALID_INPUT);

    /* Bits[7:2] are reserved, and ignored; VCS 1 has no GAE */
    g_assert_cmphex(set_vp_l0(&s, 0, 0xfc | BIT(1)), ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmphex(set_vp_l0(&s, 1, 0), ==, CXL_MBOX_RC_INVALID_INPUT);
    g_assert_cmphex(get_vp_l0(&s), ==, BIT(1));
    gfam_shutdown(&s);
}

/*
 * CXL r4.0 Sections 7.7.14.4 and 7.7.14.5: Get FAST/IDT Capabilities and
 * Set FAST/IDT Configuration (Opcodes 5803h, 5804h). vPPB 0, the upstream
 * port, has the FAST and the IDT, and the PIDs of its Host Edge Port;
 * dsp0, vPPB 1, the PID of its DS Edge Port, and no FAST.
 */
static void test_gae_fast_config(void)
{
    uint8_t out[0x1a + 16], in[4] = { GAE_VCS0_VPPBS };
    size_t len;
    GFamState s;

    gae_boot(&s, GAE_BASE);
    len = get_fast_caps(&s, 0, out);
    g_assert_cmpuint(len, ==, 0x1a);
    g_assert_cmpuint(lduw_le_p(out + 0x1), ==, GAE_FAST_SEGS);
    g_assert_cmpuint(out[0x3], ==, 0);
    g_assert_cmpuint(lduw_le_p(out + 0x4), ==, GAE_IDT_ENTRIES);
    g_assert_cmpuint(out[0x6], ==, 0);
    g_assert_cmphex(ldq_le_p(out + 0xa), ==, 0);
    g_assert_cmphex(ldq_le_p(out + 0x12), ==, 0);

    assign_pid(&s, PBR0_TARGET_USP, HOST_PID);
    assign_pid(&s, PBR0_TARGET_DSP0, DSP0_PID);
    len = get_fast_caps(&s, 0, out);
    g_assert_cmpuint(len, ==, 0x1a + 2);
    g_assert_cmpuint(out[0x6], ==, 1);
    g_assert_cmphex(lduw_le_p(out + 0x1a), ==, HOST_PID);
    len = get_fast_caps(&s, 1, out);
    g_assert_cmpuint(len, ==, 0x1a + 2);
    g_assert_cmpuint(lduw_le_p(out + 0x1), ==, 0);
    g_assert_cmpuint(lduw_le_p(out + 0x4), ==, 0);
    g_assert_cmpuint(out[0x6], ==, 1);
    g_assert_cmphex(lduw_le_p(out + 0x1a), ==, DSP0_PID);
    g_assert_cmphex(cxl_mbox_cmd(&s.mb, CXL_OP_GET_FAST_IDT_CAPS, in,
                                 sizeof(in), NULL, NULL),
                    ==, CXL_MBOX_RC_INVALID_INPUT);

    /* 16 segments of 128 GB from 1 TB */
    g_assert_cmphex(set_fast_config(&s, 0, 1, 0, 1024 * GiB,
                                    (1024 + 16 * 128) * GiB),
                    ==, CXL_MBOX_RC_SUCCESS);
    get_fast_caps(&s, 0, out);
    g_assert_cmpuint(out[0x3], ==, 1);
    g_assert_cmphex(ldq_le_p(out + 0xa), ==, 1024 * GiB);
    g_assert_cmphex(ldq_le_p(out + 0x12), ==, (1024 + 16 * 128) * GiB);

    /* Not aligned, Limit not above Base, more segments than the FAST has */
    g_assert_cmphex(set_fast_config(&s, 0, 0, 0, SEG_64G + 4096,
                                    4 * SEG_64G),
                    ==, CXL_MBOX_RC_INVALID_INPUT);
    g_assert_cmphex(set_fast_config(&s, 0, 0, 0, SEG_64G, SEG_64G + 4096),
                    ==, CXL_MBOX_RC_INVALID_INPUT);
    g_assert_cmphex(set_fast_config(&s, 0, 0, 0, 4 * SEG_64G, 4 * SEG_64G),
                    ==, CXL_MBOX_RC_INVALID_INPUT);
    g_assert_cmphex(set_fast_config(&s, 0, 0, 0, 4 * SEG_64G, 2 * SEG_64G),
                    ==, CXL_MBOX_RC_INVALID_INPUT);
    g_assert_cmphex(set_fast_config(&s, 0, 0, 0, SEG_64G, 18 * SEG_64G),
                    ==, CXL_MBOX_RC_INVALID_INPUT);
    g_assert_cmphex(set_fast_config(&s, 0, 0, 0, SEG_64G, 17 * SEG_64G),
                    ==, CXL_MBOX_RC_SUCCESS);
    /* Only vPPB 0 has a FAST */
    g_assert_cmphex(set_fast_config(&s, 1, 0, 0, 0, 0),
                    ==, CXL_MBOX_RC_INVALID_INPUT);
    /* 0 disables the FAST */
    g_assert_cmphex(set_fast_config(&s, 0, 7, 0, 0, 0),
                    ==, CXL_MBOX_RC_SUCCESS);
    get_fast_caps(&s, 0, out);
    g_assert_cmpuint(out[0x3], ==, 7);
    g_assert_cmphex(ldq_le_p(out + 0xa), ==, 0);
    g_assert_cmphex(ldq_le_p(out + 0x12), ==, 0);
    gfam_shutdown(&s);
}

/* A FAST entry, CXL r4.0 Table 7-173 */
typedef struct FastEntry {
    uint8_t valid;
    uint8_t intlv;
    uint8_t gran;
    uint16_t dpid;
} FastEntry;

#define FAST_VALID                      BIT(0)
#define FAST_GIM                        BIT(1)

/*
 * CXL r4.0 Section 7.7.14.7: Set FAST Segment Entries (Opcode 5806h),
 * Table 7-174, of vPPB @vppb, from @start
 */
static uint16_t set_fast(GFamState *s, uint8_t vppb, uint16_t start,
                         const FastEntry *e, uint16_t n)
{
    size_t inlen = 6 + 8 * n;
    g_autofree uint8_t *in = g_malloc0(inlen);
    int i;

    in[0x0] = vppb;
    stw_le_p(in + 0x2, n);
    stw_le_p(in + 0x4, start);
    for (i = 0; i < n; i++) {
        uint8_t *f = in + 6 + 8 * i;

        f[0x0] = e[i].valid;
        f[0x1] = e[i].intlv;
        f[0x2] = e[i].gran;
        stw_le_p(f + 0x4, e[i].dpid);
    }

    return cxl_mbox_cmd(&s->mb, CXL_OP_SET_FAST_ENTRIES, in, inlen,
                        NULL, NULL);
}

/*
 * CXL r4.0 Sections 7.7.14.6 and 7.7.14.8: Get FAST Segment Entries or
 * Get IDT DPID Entries (@opcode), Tables 7-171 and 7-175, of vPPB @vppb
 */
static uint16_t get_entries(GFamState *s, uint16_t opcode, uint8_t vppb,
                            uint16_t start, uint16_t count, uint8_t *out,
                            size_t *outlen)
{
    uint8_t in[6] = { vppb };

    stw_le_p(in + 0x2, count);
    stw_le_p(in + 0x4, start);

    return cxl_mbox_cmd(&s->mb, opcode, in, sizeof(in), out, outlen);
}

/*
 * The FAST entries of a GAE: a direct segment must name a PID that the FM
 * enabled, in the GMV, or in the VTV for a GIM segment; an interleaved
 * one, an interleave set in the IDT. Interleave Mode and Granularity must
 * not be reserved, nor the entries lie past the FAST. Get FAST Segment
 * Entries returns them as set, without the fields of the invalid ones.
 */
static void test_gae_fast_entries(void)
{
    const FastEntry direct[] = { { FAST_VALID, 0, 0, GAE_PID_A } };
    const FastEntry gim[] = { { FAST_VALID | FAST_GIM, 0, 0, GAE_PID_A } };
    const FastEntry set[] = {
        { FAST_VALID, 0, 2, GAE_PID_A },
        { 0, 3, 3, 0x123 },
        { FAST_VALID, 2, 6, 60 },
        { FAST_VALID | FAST_GIM, 0, 0, GAE_PID_B },
    };
    const uint8_t expect[4][8] = {
        { 0x01, 0, 2, 0, 0x00, 0x02 },
        { 0 },
        { 0x01, 2, 6, 0, 60, 0 },
        { 0x03, 0, 0, 0, 0x01, 0x02 },
    };
    const uint8_t expect_direct[8] = { 0x01, 0, 0, 0, 0x00, 0x02 };
    const FastEntry bad[] = {
        /* Table 7-84: Intlv 9h to Fh are reserved */
        { FAST_VALID, 9, 0, 0 },
        /* Table 7-85: Gran 7h to Fh are reserved */
        { FAST_VALID, 1, 7, 0 },
        /* An 8-way interleave set from IDT entry 57 is past the IDT */
        { FAST_VALID, 3, 0, GAE_IDT_ENTRIES - 7 },
    };
    uint8_t out[4 + 8 * GAE_FAST_SEGS], in[6 + 8] = { 0 };
    size_t outlen = sizeof(out);
    GFamState s;
    int i;

    gae_boot(&s, GAE_BASE);
    g_assert_cmphex(set_fast(&s, 0, 0, direct, 1),
                    ==, CXL_MBOX_RC_INVALID_INPUT);
    g_assert_cmphex(pid_access(&s, 0, GAE_PID_A, GMV_ENABLE, 1, 1),
                    ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmphex(set_fast(&s, 0, 0, direct, 1), ==, CXL_MBOX_RC_SUCCESS);
    /* A GIM segment needs the PID in the VTV */
    g_assert_cmphex(set_fast(&s, 0, 0, gim, 1),
                    ==, CXL_MBOX_RC_INVALID_INPUT);
    g_assert_cmphex(pid_access(&s, 0, GAE_PID_B, VTV_ENABLE, 1, 1),
                    ==, CXL_MBOX_RC_SUCCESS);
    for (i = 0; i < ARRAY_SIZE(bad); i++) {
        g_assert_cmphex(set_fast(&s, 0, 4, &bad[i], 1),
                        ==, CXL_MBOX_RC_INVALID_INPUT);
    }
    /* Past the FAST, none, or of another vPPB */
    g_assert_cmphex(set_fast(&s, 0, GAE_FAST_SEGS - 1, set, 2),
                    ==, CXL_MBOX_RC_INVALID_INPUT);
    g_assert_cmphex(set_fast(&s, 0, 0, set, 0),
                    ==, CXL_MBOX_RC_INVALID_INPUT);
    g_assert_cmphex(set_fast(&s, 1, 0, set, 1),
                    ==, CXL_MBOX_RC_INVALID_INPUT);
    /* One bad entry, and none is set */
    g_assert_cmphex(set_fast(&s, 0, 4, set, ARRAY_SIZE(set)),
                    ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmphex(set_fast(&s, 0, 8, bad, ARRAY_SIZE(bad)),
                    ==, CXL_MBOX_RC_INVALID_INPUT);

    /* Count 2 entries, with one in the payload */
    stw_le_p(in + 0x2, 2);
    g_assert_cmphex(cxl_mbox_cmd(&s.mb, CXL_OP_SET_FAST_ENTRIES, in,
                                 sizeof(in), NULL, NULL),
                    ==, CXL_MBOX_RC_INVALID_PAYLOAD_LEN);
    g_assert_cmphex(cxl_mbox_cmd(&s.mb, CXL_OP_SET_FAST_ENTRIES, in, 4,
                                 NULL, NULL),
                    ==, CXL_MBOX_RC_INVALID_PAYLOAD_LEN);

    g_assert_cmphex(get_entries(&s, CXL_OP_GET_FAST_ENTRIES, 0, 0,
                                GAE_FAST_SEGS, out, &outlen),
                    ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmpuint(outlen, ==, sizeof(out));
    g_assert_cmpuint(lduw_le_p(out + 0x0), ==, GAE_FAST_SEGS);
    g_assert_cmpuint(lduw_le_p(out + 0x2), ==, 0);
    g_assert_cmpmem(out + 4, 8, expect_direct, 8);
    for (i = 0; i < 4; i++) {
        g_assert_cmpmem(out + 4 + 8 * (4 + i), 8, expect[i], 8);
    }
    for (i = 1; i < GAE_FAST_SEGS; i++) {
        if (i < 4 || i >= 8) {
            g_assert_cmpmem(out + 4 + 8 * i, 8, expect[1], 8);
        }
    }

    /* Disabling a PID leaves the segments that name it */
    g_assert_cmphex(pid_access(&s, 0, GAE_PID_A, GMV_DISABLE, 0, 0),
                    ==, CXL_MBOX_RC_SUCCESS);
    outlen = sizeof(out);
    g_assert_cmphex(get_entries(&s, CXL_OP_GET_FAST_ENTRIES, 0, 4, 1, out,
                                &outlen), ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmpuint(outlen, ==, 4 + 8);
    g_assert_cmpuint(lduw_le_p(out + 0x2), ==, 4);
    g_assert_cmpmem(out + 4, 8, expect[0], 8);

    g_assert_cmphex(get_entries(&s, CXL_OP_GET_FAST_ENTRIES, 0, 0, 0, out,
                                &outlen), ==, CXL_MBOX_RC_INVALID_INPUT);
    g_assert_cmphex(get_entries(&s, CXL_OP_GET_FAST_ENTRIES, 0, 1,
                                GAE_FAST_SEGS, out, &outlen),
                    ==, CXL_MBOX_RC_INVALID_INPUT);
    g_assert_cmphex(get_entries(&s, CXL_OP_GET_FAST_ENTRIES, 1, 0, 1, out,
                                &outlen), ==, CXL_MBOX_RC_INVALID_INPUT);
    gfam_shutdown(&s);
}

/*
 * CXL r4.0 Section 7.7.14.9: Set IDT DPID Entries (Opcode 5808h), Table
 * 7-177, of vPPB @vppb, from @start: the DPIDs are at 8h
 */
static uint16_t set_idt(GFamState *s, uint8_t vppb, uint16_t start,
                        const uint16_t *dpids, uint16_t n)
{
    size_t inlen = 8 + 2 * n;
    g_autofree uint8_t *in = g_malloc0(inlen);
    int i;

    in[0x0] = vppb;
    stw_le_p(in + 0x2, n);
    stw_le_p(in + 0x4, start);
    for (i = 0; i < n; i++) {
        stw_le_p(in + 8 + 2 * i, dpids[i]);
    }

    return cxl_mbox_cmd(&s->mb, CXL_OP_SET_IDT_ENTRIES, in, inlen,
                        NULL, NULL);
}

/*
 * The IDT of a GAE holds the DPIDs of interleaved GFDs, which must be
 * enabled in the GMV or the VTV, and Get IDT DPID Entries (Opcode 5807h)
 * returns them, its list at 04h
 */
static void test_gae_idt(void)
{
    const uint16_t dpids[] = { GAE_PID_A, GAE_PID_B, GAE_PID_A, 0x302 };
    uint8_t out[4 + 2 * GAE_IDT_ENTRIES], in[8 + 2] = { 0 };
    size_t outlen = sizeof(out);
    GFamState s;
    int i;

    gae_boot(&s, GAE_BASE);
    g_assert_cmphex(pid_access(&s, 0, GAE_PID_A, GMV_ENABLE, 1, 1),
                    ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmphex(pid_access(&s, 0, GAE_PID_B, VTV_ENABLE, 1, 1),
                    ==, CXL_MBOX_RC_SUCCESS);
    /* PID 302h is in neither vector: no entry is set */
    g_assert_cmphex(set_idt(&s, 0, 8, dpids, 4), ==,
                    CXL_MBOX_RC_INVALID_INPUT);
    g_assert_cmphex(set_idt(&s, 0, 8, dpids, 3), ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmphex(set_idt(&s, 0, GAE_IDT_ENTRIES - 2, dpids, 3),
                    ==, CXL_MBOX_RC_INVALID_INPUT);
    g_assert_cmphex(set_idt(&s, 0, 0, dpids, 0), ==,
                    CXL_MBOX_RC_INVALID_INPUT);
    g_assert_cmphex(set_idt(&s, 1, 0, dpids, 1), ==,
                    CXL_MBOX_RC_INVALID_INPUT);

    /* Count 2 DPIDs, with one in the payload, and no full header */
    stw_le_p(in + 0x2, 2);
    stw_le_p(in + 0x8, GAE_PID_A);
    g_assert_cmphex(cxl_mbox_cmd(&s.mb, CXL_OP_SET_IDT_ENTRIES, in,
                                 sizeof(in), NULL, NULL),
                    ==, CXL_MBOX_RC_INVALID_PAYLOAD_LEN);
    g_assert_cmphex(cxl_mbox_cmd(&s.mb, CXL_OP_SET_IDT_ENTRIES, in, 4,
                                 NULL, NULL),
                    ==, CXL_MBOX_RC_INVALID_PAYLOAD_LEN);

    g_assert_cmphex(get_entries(&s, CXL_OP_GET_IDT_ENTRIES, 0, 0,
                                GAE_IDT_ENTRIES, out, &outlen),
                    ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmpuint(outlen, ==, sizeof(out));
    g_assert_cmpuint(lduw_le_p(out + 0x0), ==, GAE_IDT_ENTRIES);
    for (i = 0; i < GAE_IDT_ENTRIES; i++) {
        g_assert_cmphex(lduw_le_p(out + 4 + 2 * i), ==,
                        i >= 8 && i < 11 ? dpids[i - 8] : 0);
    }
    outlen = sizeof(out);
    g_assert_cmphex(get_entries(&s, CXL_OP_GET_IDT_ENTRIES, 0, 9, 2, out,
                                &outlen), ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmpuint(outlen, ==, 4 + 2 * 2);
    g_assert_cmpuint(lduw_le_p(out + 0x0), ==, 2);
    g_assert_cmpuint(lduw_le_p(out + 0x2), ==, 9);
    g_assert_cmphex(lduw_le_p(out + 4), ==, GAE_PID_B);
    g_assert_cmphex(lduw_le_p(out + 6), ==, GAE_PID_A);
    g_assert_cmphex(get_entries(&s, CXL_OP_GET_IDT_ENTRIES, 0,
                                GAE_IDT_ENTRIES, 1, out, &outlen),
                    ==, CXL_MBOX_RC_INVALID_INPUT);
    gfam_shutdown(&s);
}

/*
 * CXL r4.0 Section 8.2.10.2.11: Get GAM Buffer (Opcode 0109h), Table
 * 8-242: Valid, Buffer Overflow, the address and Head Index
 */
static uint64_t get_gam_buffer(GFamState *s)
{
    uint8_t out[8];
    size_t outlen = sizeof(out);

    g_assert_cmphex(cxl_mbox_cmd(&s->mb, CXL_OP_GET_GAM_BUFFER, NULL, 0,
                                 out, &outlen), ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmpuint(outlen, ==, sizeof(out));

    return ldq_le_p(out);
}

/* CXL r4.0 Section 8.2.10.2.12: Set GAM Buffer (Opcode 010Ah) */
static uint16_t set_gam_buffer(GFamState *s, uint64_t val)
{
    uint8_t in[8];

    stq_le_p(in, val);
    return cxl_mbox_cmd(&s->mb, CXL_OP_SET_GAM_BUFFER, in, sizeof(in),
                        NULL, NULL);
}

#define GAM_VALID                       BIT_ULL(0)
#define GAM_CLEAR_OVERFLOW              BIT_ULL(1)
#define GAM_INDEX(i)                    ((uint64_t)(i) << 56)
#define GAM_ADDR_A                      0x100000ULL
#define GAM_ADDR_B                      0x200020ULL

/*
 * The GAM Buffer: a buffer that becomes valid, or moves, starts empty, at
 * its Tail; Tail then moves alone. Tail Index lies in the buffer, of 4
 * entries here. Reserved bits are not kept.
 */
static void test_gae_gam_buffer(void)
{
    GFamState s;

    gae_boot(&s, GAE_BASE);
    g_assert_cmphex(get_gam_buffer(&s), ==, 0);

    g_assert_cmphex(set_gam_buffer(&s, GAM_VALID | GAM_ADDR_A | GAM_INDEX(2)
                                   | BIT_ULL(4) | BIT_ULL(52)),
                    ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmphex(get_gam_buffer(&s), ==,
                    GAM_VALID | GAM_ADDR_A | GAM_INDEX(2));
    g_assert_cmphex(set_gam_buffer(&s, GAM_VALID | GAM_ADDR_A | GAM_INDEX(3)),
                    ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmphex(get_gam_buffer(&s), ==,
                    GAM_VALID | GAM_ADDR_A | GAM_INDEX(2));
    g_assert_cmphex(set_gam_buffer(&s, GAM_VALID | GAM_ADDR_A |
                                   GAM_INDEX(GAE_GAM_ENTRIES)),
                    ==, CXL_MBOX_RC_INVALID_INPUT);

    g_assert_cmphex(set_gam_buffer(&s, GAM_VALID | GAM_ADDR_B | GAM_INDEX(1)),
                    ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmphex(get_gam_buffer(&s), ==,
                    GAM_VALID | GAM_ADDR_B | GAM_INDEX(1));

    /* Valid 0 stops logging; becoming valid again starts empty */
    g_assert_cmphex(set_gam_buffer(&s, GAM_ADDR_B | GAM_INDEX(0)),
                    ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmphex(get_gam_buffer(&s), ==, GAM_ADDR_B | GAM_INDEX(1));
    g_assert_cmphex(set_gam_buffer(&s, GAM_VALID | GAM_ADDR_B | GAM_INDEX(3)
                                   | GAM_CLEAR_OVERFLOW),
                    ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmphex(get_gam_buffer(&s), ==,
                    GAM_VALID | GAM_ADDR_B | GAM_INDEX(3));
    gfam_shutdown(&s);
}

/*
 * The opcodes of the commands of a GAE, which a host sends: CXL r4.0
 * Tables 8-215 and 8-397
 */
static const uint16_t gae_ops[] = {
    CXL_OP_GET_GAM_BUFFER, CXL_OP_SET_GAM_BUFFER, CXL_OP_IDENTIFY_GAE,
    CXL_OP_GET_PID_INT_VECTOR, CXL_OP_GET_PID_ACCESS_VECTORS,
    CXL_OP_GET_FAST_IDT_CAPS, CXL_OP_SET_FAST_IDT_CONFIG,
    CXL_OP_GET_FAST_ENTRIES, CXL_OP_SET_FAST_ENTRIES,
    CXL_OP_GET_IDT_ENTRIES, CXL_OP_SET_IDT_ENTRIES, CXL_OP_PROXY_GFD_MGMT,
    CXL_OP_GET_PROXY_THREAD_STATUS, CXL_OP_CANCEL_PROXY_THREAD,
};

/* The five commands that any FM may send (CXL r4.0 Section 7.7.12.2) */
static const uint16_t unowned_ops[] = {
    CXL_OP_IDENTIFY, CXL_OP_GET_SUPPORTED_LOGS, CXL_OP_GET_LOG,
    CXL_OP_IDENTIFY_PBR_COMPONENT, CXL_OP_CLAIM_OWNERSHIP,
};

/*
 * The primary FM of pbr0 claims it through the mailbox of us1, while the
 * host of us0 uses its GAE: the commands of the GAE are accepted on the
 * mailbox of us0, and listed in its CEL, with the five that any FM may
 * send (CXL r4.0 Section 7.7.12.2). Every other command is Unsupported
 * there, the GAE Management Command Set included. The mailbox of us1,
 * whose VCS has no GAE, lists every command but those of the GAE.
 */
static void test_gae_gate(void)
{
    g_autoptr(GArray) ops0 = NULL;
    g_autoptr(GArray) ops1 = NULL;
    uint8_t in[2] = { 0, 1 }, vcs_in[3] = { 0, 0, 1 };
    uint8_t out[8 + 4];
    size_t outlen = sizeof(out);
    QCXLMbox mb1;
    GFamState s;
    int i;

    s.qs = qtest_pc_boot("%s", GAE_TWO_VCS);
    cxl_mbox_init_at(&s.mb, s.qs->pcibus, SWCCI1_DEVFN, SWCCI_BAR);
    claim_pbr0(&s);
    mb1 = s.mb;
    cxl_mbox_init_at(&s.mb, s.qs->pcibus, SWCCI0_DEVFN, SWCCI_BAR);

    g_assert_cmphex(cxl_mbox_cmd(&s.mb, CXL_OP_IDENTIFY_GAE, in, sizeof(in),
                                 out, &outlen), ==, CXL_MBOX_RC_SUCCESS);
    check_identify_gae(out, outlen, GAE_THREADS, 0, 0, 1);
    g_assert_cmphex(get_gam_buffer(&s), ==, 0);
    g_assert_cmphex(set_gam_buffer(&s, GAM_VALID | GAM_ADDR_A), ==,
                    CXL_MBOX_RC_SUCCESS);
    g_assert_cmphex(cxl_mbox_cmd(&s.mb, CXL_OP_IDENTIFY_SWITCH_DEVICE, NULL,
                                 0, NULL, NULL), ==, CXL_MBOX_RC_UNSUPPORTED);
    g_assert_cmphex(cxl_mbox_cmd(&s.mb, CXL_OP_IDENTIFY_VCS_GAE, vcs_in,
                                 sizeof(vcs_in), NULL, NULL),
                    ==, CXL_MBOX_RC_UNSUPPORTED);

    ops0 = get_cel(&s, NULL, 0);
    g_assert_cmpuint(ops0->len, ==,
                     ARRAY_SIZE(unowned_ops) + ARRAY_SIZE(gae_ops));
    for (i = 0; i < ARRAY_SIZE(unowned_ops); i++) {
        g_assert_true(cel_has(ops0, unowned_ops[i]));
    }
    for (i = 0; i < ARRAY_SIZE(gae_ops); i++) {
        g_assert_true(cel_has(ops0, gae_ops[i]));
    }

    cxl_mbox_uninit(&s.mb);
    s.mb = mb1;
    ops1 = get_cel(&s, NULL, 0);
    g_assert_true(cel_has(ops1, CXL_OP_IDENTIFY_SWITCH_DEVICE));
    g_assert_true(cel_has(ops1, CXL_OP_IDENTIFY_VCS_GAE));
    for (i = 0; i < ARRAY_SIZE(gae_ops); i++) {
        g_assert_false(cel_has(ops1, gae_ops[i]));
    }
    /* The FM sees the GAE of VCS 0, configured by the host */
    outlen = sizeof(out);
    g_assert_cmphex(cxl_mbox_cmd(&s.mb, CXL_OP_IDENTIFY_VCS_GAE, vcs_in,
                                 sizeof(vcs_in), out, &outlen),
                    ==, CXL_MBOX_RC_SUCCESS);
    check_identify_gae(out, outlen, GAE_THREADS, 0, 0, 1);
    vcs_in[0] = 1;
    g_assert_cmphex(cxl_mbox_cmd(&s.mb, CXL_OP_IDENTIFY_VCS_GAE, vcs_in,
                                 sizeof(vcs_in), NULL, NULL),
                    ==, CXL_MBOX_RC_INVALID_INPUT);
    g_assert_cmphex(cxl_mbox_cmd(&s.mb, CXL_OP_IDENTIFY_GAE, in, sizeof(in),
                                 NULL, NULL), ==, CXL_MBOX_RC_UNSUPPORTED);

    gfam_shutdown(&s);
}

/* The FM reaches the GAE Management Command Set on the MCTP-based CCI */
static void test_gae_fm_cci(void)
{
    const QCXLTunnel to_self[] = { CRAWL(CRAWL_PID, PBR0_PID) };
    uint8_t vcs_in[3] = { 0, 0, 1 };
    uint8_t out[8 + 4];
    size_t outlen = sizeof(out);
    GFamState s;

    gae_boot(&s, GAE_BASE);
    g_assert_cmphex(via_cmd(&s, to_self, 1, CXL_OP_IDENTIFY_VCS_GAE, vcs_in,
                            sizeof(vcs_in), out, &outlen),
                    ==, CXL_MBOX_RC_SUCCESS);
    check_identify_gae(out, outlen, GAE_THREADS, 0, 0, 1);
    gfam_shutdown(&s);
}

/*
 * The state of the GAE of VCS 0 that the FM and the host read, as bytes:
 * the PID Access Vector, VendPrefixL0, the FAST/IDT configuration and
 * entries, and the GAM Buffer
 */
static GByteArray *gae_state(GFamState *s)
{
    GByteArray *state = g_byte_array_new();
    uint8_t vcs_in[0xc] = { 0 };
    uint8_t out[4 + 0x400];
    uint64_t gam = get_gam_buffer(s);
    size_t outlen = sizeof(out);
    uint8_t vp_l0 = get_vp_l0(s);

    stl_le_p(vcs_in + 0x8, 0x400);
    g_assert_cmphex(cxl_mbox_cmd(&s->mb, CXL_OP_GET_VCS_ACCESS_VECTORS,
                                 vcs_in, sizeof(vcs_in), out, &outlen),
                    ==, CXL_MBOX_RC_SUCCESS);
    g_byte_array_append(state, out, outlen);
    outlen = get_fast_caps(s, 0, out);
    g_byte_array_append(state, out, outlen);
    outlen = sizeof(out);
    g_assert_cmphex(get_entries(s, CXL_OP_GET_FAST_ENTRIES, 0, 0,
                                GAE_FAST_SEGS, out, &outlen),
                    ==, CXL_MBOX_RC_SUCCESS);
    g_byte_array_append(state, out, outlen);
    outlen = sizeof(out);
    g_assert_cmphex(get_entries(s, CXL_OP_GET_IDT_ENTRIES, 0, 0,
                                GAE_IDT_ENTRIES, out, &outlen),
                    ==, CXL_MBOX_RC_SUCCESS);
    g_byte_array_append(state, out, outlen);
    g_byte_array_append(state, &vp_l0, 1);
    g_byte_array_append(state, (uint8_t *)&gam, sizeof(gam));

    return state;
}

/* Change all the state of the GAE, from its defaults */
static void gae_change_all(GFamState *s)
{
    const FastEntry fast[] = {
        { FAST_VALID, 0, 1, GAE_PID_A },
        { FAST_VALID | FAST_GIM, 1, 0, 6 },
    };
    const uint16_t idt[] = { GAE_PID_A, GAE_PID_B };

    g_assert_cmphex(pid_access(s, 0, GAE_PID_A, GMV_ENABLE, 1, 1),
                    ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmphex(pid_access(s, 0, GAE_PID_B, VTV_ENABLE, 1, 1),
                    ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmphex(set_vp_l0(s, 0, 0x3), ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmphex(set_fast_config(s, 0, 2, 0x2, 4 * SEG_64G,
                                    4 * SEG_64G + 16 * 4 * SEG_64G),
                    ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmphex(set_fast(s, 0, 3, fast, ARRAY_SIZE(fast)),
                    ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmphex(set_idt(s, 0, 6, idt, ARRAY_SIZE(idt)),
                    ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmphex(set_gam_buffer(s, GAM_VALID | GAM_ADDR_A | GAM_INDEX(3)),
                    ==, CXL_MBOX_RC_SUCCESS);
}

/* The GAE is reset with the machine, back to its defaults */
static void test_gae_reset(void)
{
    g_autoptr(GByteArray) defaults = NULL;
    g_autoptr(GByteArray) changed = NULL;
    g_autoptr(GByteArray) after = NULL;
    GFamState s;

    gae_boot(&s, GAE_BASE);
    defaults = gae_state(&s);
    gae_change_all(&s);
    changed = gae_state(&s);
    g_assert_cmpint(memcmp(changed->data, defaults->data, defaults->len),
                    !=, 0);

    cxl_mbox_uninit(&s.mb);
    qtest_system_reset(s.qs->qts);
    cxl_mbox_init_at(&s.mb, s.qs->pcibus, SWCCI0_DEVFN, SWCCI_BAR);
    claim_pbr0(&s);
    after = gae_state(&s);
    g_assert_cmpmem(after->data, after->len, defaults->data, defaults->len);

    gfam_shutdown(&s);
}

/*
 * Migrate a VM with its GAE configured to a destination started with
 * @dst_cmdline, which completes the migration, or fails it, as @status
 * says. Returns the state of the GAE on the source.
 */
static GByteArray *gae_migrate(GFamState *dst, const char *dst_cmdline,
                               const char *status)
{
    g_autofree char *path = NULL;
    g_autofree char *uri = NULL;
    GByteArray *state;
    GFamState src;
    int fd;

    fd = g_file_open_tmp("cxl-gfam-test-XXXXXX", &path, NULL);
    g_assert(fd >= 0);
    close(fd);
    uri = g_strdup_printf("file:%s", path);

    gae_boot(&src, GAE_BASE);
    gae_change_all(&src);
    state = gae_state(&src);
    qtest_qmp_assert_success(src.qs->qts, "{ 'execute': 'migrate', "
                             "'arguments': { 'uri': %s } }", uri);
    wait_migration(src.qs->qts, "completed");
    gfam_shutdown(&src);

    dst->qs = qtest_pc_boot("%s -incoming defer", dst_cmdline);
    qtest_qmp_assert_success(dst->qs->qts, "{ 'execute': 'migrate-incoming', "
                             "'arguments': { 'uri': %s, "
                             "'exit-on-error': false } }", uri);
    wait_migration(dst->qs->qts, status);
    unlink(path);

    return state;
}

/*
 * The GAE is migrated: the destination's host and FM find it as they
 * left it. A destination whose GAE has other resources, or that has no
 * GAE, refuses it.
 */
static void test_gae_migrate(void)
{
    g_autoptr(GByteArray) src_state = NULL;
    g_autoptr(GByteArray) dst_state = NULL;
    GByteArray *state;
    GFamState dst;

    src_state = gae_migrate(&dst, GAE_BASE, "completed");
    cxl_mbox_init_at(&dst.mb, dst.qs->pcibus, SWCCI0_DEVFN, SWCCI_BAR);
    dst_state = gae_state(&dst);
    g_assert_cmpmem(dst_state->data, dst_state->len, src_state->data,
                    src_state->len);
    gfam_shutdown(&dst);

    state = gae_migrate(&dst, GAE_BASE_PROPS(GAE_PROPS ",gae-max-pids=32"),
                        "failed");
    g_byte_array_unref(state);
    qtest_shutdown(dst.qs);
    state = gae_migrate(&dst, GFAM_BASE, "failed");
    g_byte_array_unref(state);
    qtest_shutdown(dst.qs);
}

/* The DMP sizes that Identify GFD is checked with */
static const uint64_t dmp_size_default = GFD_DMP_SIZE;
static const uint64_t dmp_size_2g = 2 * GiB;

int main(int argc, char **argv)
{
    int i;

    g_test_init(&argc, &argv, NULL);

    for (i = 0; i < ARRAY_SIZE(bad_configs); i++) {
        g_autofree char *path = g_strdup_printf("/cxl/gfam/bad-config/%s",
                                                bad_configs[i].name);

        qtest_add_data_func(path, &bad_configs[i], test_bad_config);
    }
    qtest_add_func("/cxl/gfam/create", test_gfd_create);
    qtest_add_func("/cxl/gfam/identify-switch-device",
                   test_gfd_identify_switch_device);
    qtest_add_func("/cxl/gfam/port-state", test_gfd_port_state);
    qtest_add_func("/cxl/gfam/no-pid-target", test_gfd_no_pid_target);
    qtest_add_func("/cxl/gfam/link-partner", test_gfd_link_partner);
    qtest_add_func("/cxl/gfam/crawl-port-unclaimed",
                   test_gfd_crawl_port_unclaimed);
    qtest_add_func("/cxl/gfam/claim", test_gfd_claim);
    qtest_add_func("/cxl/gfam/read-cdat", test_gfd_read_cdat);
    qtest_add_func("/cxl/gfam/crawl-pid", test_gfd_crawl_pid);
    qtest_add_func("/cxl/gfam/crawl-multi-hop", test_gfd_crawl_multi_hop);
    qtest_add_func("/cxl/gfam/crawl-layers", test_gfd_crawl_layers);
    qtest_add_func("/cxl/gfam/reset", test_gfd_reset);
    qtest_add_func("/cxl/gfam/migrate", test_gfd_migrate);
    qtest_add_data_func("/cxl/gfam/dc/identify/default", &dmp_size_default,
                        test_gfd_dc_identify);
    qtest_add_data_func("/cxl/gfam/dc/identify/dmp-size-2g", &dmp_size_2g,
                        test_gfd_dc_identify);
    qtest_add_func("/cxl/gfam/dc/dmp-config", test_gfd_dmp_config);
    qtest_add_func("/cxl/gfam/dc/region-config", test_gfd_region_config);
    qtest_add_func("/cxl/gfam/dc/add", test_gfd_dc_add);
    qtest_add_func("/cxl/gfam/dc/sharing", test_gfd_dc_sharing);
    qtest_add_func("/cxl/gfam/dc/release", test_gfd_dc_release);
    qtest_add_func("/cxl/gfam/dc/sat", test_gfd_sat);
    qtest_add_func("/cxl/gfam/dc/qos", test_gfd_qos);
    qtest_add_func("/cxl/gfam/dc/memdev-events", test_gfd_memdev_events);
    qtest_add_func("/cxl/gfam/dc/reset", test_gfd_dc_reset);
    qtest_add_func("/cxl/gfam/dc/migrate", test_gfd_dc_migrate);
    qtest_add_func("/cxl/gfam/gae/support", test_gae_support);
    qtest_add_func("/cxl/gfam/gae/identify", test_gae_identify);
    qtest_add_func("/cxl/gfam/gae/access", test_gae_access);
    qtest_add_func("/cxl/gfam/gae/pid-int-vector", test_gae_pid_int_vector);
    qtest_add_func("/cxl/gfam/gae/vendprefixl0", test_gae_vendprefixl0);
    qtest_add_func("/cxl/gfam/gae/fast-config", test_gae_fast_config);
    qtest_add_func("/cxl/gfam/gae/fast-entries", test_gae_fast_entries);
    qtest_add_func("/cxl/gfam/gae/idt", test_gae_idt);
    qtest_add_func("/cxl/gfam/gae/gam-buffer", test_gae_gam_buffer);
    qtest_add_func("/cxl/gfam/gae/gate", test_gae_gate);
    qtest_add_func("/cxl/gfam/gae/fm-cci", test_gae_fm_cci);
    qtest_add_func("/cxl/gfam/gae/reset", test_gae_reset);
    qtest_add_func("/cxl/gfam/gae/migrate", test_gae_migrate);

    return g_test_run();
}
