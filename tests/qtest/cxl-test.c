/*
 * QTest testcase for CXL
 *
 * This work is licensed under the terms of the GNU GPL, version 2 or later.
 * See the COPYING file in the top-level directory.
 */

#include "qemu/osdep.h"
#include "qemu/bitops.h"
#include "qemu/bswap.h"
#include "libqtest-single.h"
#include "libqos/libqos-pc.h"
#include "libqos/cxl-mbox.h"

#define QEMU_PXB_CMD \
    "-machine q35,cxl=on " \
    "-device pxb-cxl,id=cxl.0,bus=pcie.0,bus_nr=52 " \
    "-M cxl-fmw.0.targets.0=cxl.0,cxl-fmw.0.size=4G "

#define QEMU_2PXB_CMD \
    "-machine q35,cxl=on " \
    "-device pxb-cxl,id=cxl.0,bus=pcie.0,bus_nr=52 " \
    "-device pxb-cxl,id=cxl.1,bus=pcie.0,bus_nr=53 " \
    "-M cxl-fmw.0.targets.0=cxl.0,cxl-fmw.0.targets.1=cxl.1,cxl-fmw.0.size=4G "

#define QEMU_VIRT_2PXB_CMD \
    "-machine virt,cxl=on -cpu max " \
    "-device pxb-cxl,id=cxl.0,bus=pcie.0,bus_nr=52 " \
    "-device pxb-cxl,id=cxl.1,bus=pcie.0,bus_nr=53 " \
    "-M cxl-fmw.0.targets.0=cxl.0,cxl-fmw.0.targets.1=cxl.1,cxl-fmw.0.size=4G "

#define QEMU_RP \
    "-device cxl-rp,id=rp0,bus=cxl.0,chassis=0,slot=0 "

/* Dual ports on first pxb */
#define QEMU_2RP \
    "-device cxl-rp,id=rp0,bus=cxl.0,chassis=0,slot=0 " \
    "-device cxl-rp,id=rp1,bus=cxl.0,chassis=0,slot=1 "

/* Dual ports on each of the pxb instances */
#define QEMU_4RP \
    "-device cxl-rp,id=rp0,bus=cxl.0,chassis=0,slot=0 " \
    "-device cxl-rp,id=rp1,bus=cxl.0,chassis=0,slot=1 " \
    "-device cxl-rp,id=rp2,bus=cxl.1,chassis=0,slot=2 " \
    "-device cxl-rp,id=rp3,bus=cxl.1,chassis=0,slot=3 "

#define QEMU_T3D_DEPRECATED \
    "-object memory-backend-file,id=cxl-mem0,mem-path=%s,size=256M " \
    "-object memory-backend-file,id=lsa0,mem-path=%s,size=256M " \
    "-device cxl-type3,bus=rp0,memdev=cxl-mem0,lsa=lsa0,id=cxl-pmem0 "

#define QEMU_T3D_PMEM \
    "-object memory-backend-file,id=cxl-mem0,mem-path=%s,size=256M " \
    "-object memory-backend-file,id=lsa0,mem-path=%s,size=256M " \
    "-device cxl-type3,bus=rp0,persistent-memdev=cxl-mem0,lsa=lsa0,id=pmem0 "

#define QEMU_T3D_VMEM \
    "-object memory-backend-ram,id=cxl-mem0,size=256M " \
    "-device cxl-type3,bus=rp0,volatile-memdev=cxl-mem0,id=mem0 "

#define QEMU_T3D_VMEM_LSA \
    "-object memory-backend-ram,id=cxl-mem0,size=256M " \
    "-object memory-backend-file,id=lsa0,mem-path=%s,size=256M " \
    "-device cxl-type3,bus=rp0,volatile-memdev=cxl-mem0,lsa=lsa0,id=mem0 "

#define QEMU_2T3D \
    "-object memory-backend-file,id=cxl-mem0,mem-path=%s,size=256M " \
    "-object memory-backend-file,id=lsa0,mem-path=%s,size=256M " \
    "-device cxl-type3,bus=rp0,persistent-memdev=cxl-mem0,lsa=lsa0,id=pmem0 " \
    "-object memory-backend-file,id=cxl-mem1,mem-path=%s,size=256M " \
    "-object memory-backend-file,id=lsa1,mem-path=%s,size=256M " \
    "-device cxl-type3,bus=rp1,persistent-memdev=cxl-mem1,lsa=lsa1,id=pmem1 "

#define QEMU_4T3D \
    "-object memory-backend-file,id=cxl-mem0,mem-path=%s,size=256M " \
    "-object memory-backend-file,id=lsa0,mem-path=%s,size=256M " \
    "-device cxl-type3,bus=rp0,persistent-memdev=cxl-mem0,lsa=lsa0,id=pmem0 " \
    "-object memory-backend-file,id=cxl-mem1,mem-path=%s,size=256M " \
    "-object memory-backend-file,id=lsa1,mem-path=%s,size=256M " \
    "-device cxl-type3,bus=rp1,persistent-memdev=cxl-mem1,lsa=lsa1,id=pmem1 " \
    "-object memory-backend-file,id=cxl-mem2,mem-path=%s,size=256M " \
    "-object memory-backend-file,id=lsa2,mem-path=%s,size=256M " \
    "-device cxl-type3,bus=rp2,persistent-memdev=cxl-mem2,lsa=lsa2,id=pmem2 " \
    "-object memory-backend-file,id=cxl-mem3,mem-path=%s,size=256M " \
    "-object memory-backend-file,id=lsa3,mem-path=%s,size=256M " \
    "-device cxl-type3,bus=rp3,persistent-memdev=cxl-mem3,lsa=lsa3,id=pmem3 "

/* Single pxb + volatile type3 + one window; base for the CFMW tests. */
#define QEMU_CFMW \
    "-machine q35,cxl=on " \
    "-device pxb-cxl,id=cxl.0,bus=pcie.0,bus_nr=52 " \
    QEMU_RP QEMU_T3D_VMEM \
    "-M cxl-fmw.0.targets.0=cxl.0,cxl-fmw.0.size=4G"

static void cxl_basic_hb(void)
{
    qtest_start("-machine q35,cxl=on");
    qtest_end();
}

static void cxl_basic_pxb(void)
{
    qtest_start("-machine q35,cxl=on -device pxb-cxl,bus=pcie.0");
    qtest_end();
}

static void cxl_pxb_with_window(void)
{
    qtest_start(QEMU_PXB_CMD);
    qtest_end();
}

static void cxl_2pxb_with_window(void)
{
    qtest_start(QEMU_2PXB_CMD);
    qtest_end();
}

static void cxl_root_port(void)
{
    qtest_start(QEMU_PXB_CMD QEMU_RP);
    qtest_end();
}

static void cxl_2root_port(void)
{
    qtest_start(QEMU_PXB_CMD QEMU_2RP);
    qtest_end();
}

/*
 * CFMWS "Window Restrictions" (CXL r4.0 9.18.1.3) are configurable per
 * window; check that valid restriction sets are accepted.
 */
static void cxl_cfmw_default(void)
{
    /* No coherency flag advertises both HDM-D and HDM-H. */
    qtest_start(QEMU_CFMW);
    qtest_end();
}

static void cxl_cfmw_host_only_off(void)
{
    /* Disabling host-only leaves device-coherent (HDM-D). */
    qtest_start(QEMU_CFMW ",cxl-fmw.0.host-only=off");
    qtest_end();
}

static void cxl_cfmw_device_coherent_off(void)
{
    /* Disabling device-coherent leaves host-only (HDM-H). */
    qtest_start(QEMU_CFMW ",cxl-fmw.0.device-coherent=off");
    qtest_end();
}

static void cxl_cfmw_back_invalidate(void)
{
    /* Back-Invalidate implies device-coherent (HDM-DB). */
    qtest_start(QEMU_CFMW ",cxl-fmw.0.back-invalidate=on");
    qtest_end();
}

static void cxl_cfmw_fixed_config(void)
{
    qtest_start(QEMU_CFMW ",cxl-fmw.0.fixed-config=on");
    qtest_end();
}

static void cxl_cfmw_device_and_host(void)
{
    /*
     * device-coherent and host-only may both be advertised (the spec
     * permits multiple bits set); this must be accepted -- a regression
     * guard against reinstating a device/host-only mutual exclusion.
     */
    qtest_start(QEMU_CFMW
                ",cxl-fmw.0.device-coherent=on,cxl-fmw.0.host-only=on");
    qtest_end();
}

static void cxl_cfmw_volatile_only(void)
{
    qtest_start(QEMU_CFMW ",cxl-fmw.0.persistent=off");
    qtest_end();
}

static void cxl_cfmw_persistent_only(void)
{
    qtest_start(QEMU_CFMW ",cxl-fmw.0.volatile=off");
    qtest_end();
}

/* Two windows in one VM: a Back-Invalidate window and a host-only window. */
static void cxl_cfmw_two_windows(void)
{
    qtest_start("-machine q35,cxl=on "
                "-device pxb-cxl,id=cxl.0,bus=pcie.0,bus_nr=52 "
                "-device pxb-cxl,id=cxl.1,bus=pcie.0,bus_nr=53 "
                QEMU_RP QEMU_T3D_VMEM
                "-M cxl-fmw.0.targets.0=cxl.0,cxl-fmw.0.size=4G,"
                "cxl-fmw.0.back-invalidate=on,"
                "cxl-fmw.1.targets.0=cxl.1,cxl-fmw.1.size=4G");
    qtest_end();
}

#ifdef CONFIG_POSIX
static void cxl_t3d_deprecated(void)
{
    g_autoptr(GString) cmdline = g_string_new(NULL);
    g_autofree const char *tmpfs = NULL;

    tmpfs = g_dir_make_tmp("cxl-test-XXXXXX", NULL);

    g_string_printf(cmdline, QEMU_PXB_CMD QEMU_RP QEMU_T3D_DEPRECATED,
                    tmpfs, tmpfs);

    qtest_start(cmdline->str);
    qtest_end();
    rmdir(tmpfs);
}

static void cxl_t3d_persistent(void)
{
    g_autoptr(GString) cmdline = g_string_new(NULL);
    g_autofree const char *tmpfs = NULL;

    tmpfs = g_dir_make_tmp("cxl-test-XXXXXX", NULL);

    g_string_printf(cmdline, QEMU_PXB_CMD QEMU_RP QEMU_T3D_PMEM,
                    tmpfs, tmpfs);

    qtest_start(cmdline->str);
    qtest_end();
    rmdir(tmpfs);
}

static void cxl_t3d_volatile(void)
{
    g_autoptr(GString) cmdline = g_string_new(NULL);

    g_string_printf(cmdline, QEMU_PXB_CMD QEMU_RP QEMU_T3D_VMEM);

    qtest_start(cmdline->str);
    qtest_end();
}

static void cxl_t3d_volatile_lsa(void)
{
    g_autoptr(GString) cmdline = g_string_new(NULL);
    g_autofree const char *tmpfs = NULL;

    tmpfs = g_dir_make_tmp("cxl-test-XXXXXX", NULL);

    g_string_printf(cmdline, QEMU_PXB_CMD QEMU_RP QEMU_T3D_VMEM_LSA,
                    tmpfs);

    qtest_start(cmdline->str);
    qtest_end();
    rmdir(tmpfs);
}

static void cxl_1pxb_2rp_2t3d(void)
{
    g_autoptr(GString) cmdline = g_string_new(NULL);
    g_autofree const char *tmpfs = NULL;

    tmpfs = g_dir_make_tmp("cxl-test-XXXXXX", NULL);

    g_string_printf(cmdline, QEMU_PXB_CMD QEMU_2RP QEMU_2T3D,
                    tmpfs, tmpfs, tmpfs, tmpfs);

    qtest_start(cmdline->str);
    qtest_end();
    rmdir(tmpfs);
}

static void cxl_2pxb_4rp_4t3d(void)
{
    g_autoptr(GString) cmdline = g_string_new(NULL);
    g_autofree const char *tmpfs = NULL;

    tmpfs = g_dir_make_tmp("cxl-test-XXXXXX", NULL);

    g_string_printf(cmdline, QEMU_2PXB_CMD QEMU_4RP QEMU_4T3D,
                    tmpfs, tmpfs, tmpfs, tmpfs, tmpfs, tmpfs,
                    tmpfs, tmpfs);

    qtest_start(cmdline->str);
    qtest_end();
    rmdir(tmpfs);
}

static void cxl_virt_2pxb_4rp_4t3d(void)
{
    g_autoptr(GString) cmdline = g_string_new(NULL);
    g_autofree const char *tmpfs = NULL;

    tmpfs = g_dir_make_tmp("cxl-test-XXXXXX", NULL);

    g_string_printf(cmdline, QEMU_VIRT_2PXB_CMD QEMU_4RP QEMU_4T3D,
                    tmpfs, tmpfs, tmpfs, tmpfs, tmpfs, tmpfs,
                    tmpfs, tmpfs);

    qtest_start(cmdline->str);
    qtest_end();
    rmdir(tmpfs);
}
#endif /* CONFIG_POSIX */

/* cxl-type3, hw/mem/cxl_type3.c: the CXL Device Registers are in BAR 2 */
#define T3_VENDOR_ID                    0x8086
#define T3_DEVICE_ID                    0x0d93
#define T3_BAR                          2

/* The number of records QEMU keeps in an event log, hw/cxl/cxl-events.c */
#define T3_EVENT_LOG_RECORDS            8

#define CXL_OP_GET_EVENT_RECORDS        0x0100
#define CXL_OP_CLEAR_EVENT_RECORDS      0x0101
#define CXL_MBOX_RC_INVALID_HANDLE      0x000e

/* CXL r4.0 Table 8-232: Get Event Records Output Payload */
#define EVENT_RECORDS_HDR_LEN           0x20
#define EVENT_RECORD_LEN                0x80
#define EVENT_RECORDS_OVERFLOW          BIT(0)

/* CXL r4.0 Table 8-233: Clear Event Records Input Payload */
#define CLEAR_EVENTS_HDR_LEN            6
#define CLEAR_ALL_EVENTS                BIT(0)

static void t3_inject_event(QTestState *qts)
{
    qtest_qmp_assert_success(qts,
        "{ 'execute': 'cxl-inject-general-media-event', 'arguments': {"
        " 'path': '/machine/peripheral/t3', 'log': 'informational',"
        " 'flags': 1, 'dpa': 0, 'descriptor': 0, 'type': 0,"
        " 'transaction-type': 0, 'sub-type': 0 } }");
}

/*
 * Get Event Records of the Informational Event Log into @out, checking
 * that it holds @count records and has overflowed or not as @overflow
 * says. Returns the handle of the first record.
 */
static uint16_t t3_get_events(QCXLMbox *mb, uint8_t *out, int count,
                              bool overflow)
{
    uint8_t log = 0;
    size_t outlen = EVENT_RECORDS_HDR_LEN +
                    T3_EVENT_LOG_RECORDS * EVENT_RECORD_LEN;

    g_assert_cmphex(cxl_mbox_cmd(mb, CXL_OP_GET_EVENT_RECORDS, &log, 1,
                                 out, &outlen), ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmpuint(lduw_le_p(out + 0x14), ==, count);
    g_assert_cmpuint(outlen, ==,
                     EVENT_RECORDS_HDR_LEN + count * EVENT_RECORD_LEN);
    g_assert_cmpint(!!(out[0] & EVENT_RECORDS_OVERFLOW), ==, overflow);

    /* Table 8-221: Event Record Handle at offset 14h of the record */
    return count ? lduw_le_p(out + EVENT_RECORDS_HDR_LEN + 0x14) : 0;
}

/* Clear Event Records of the Informational Event Log */
static uint16_t t3_clear_events(QCXLMbox *mb, uint8_t flags, int nr,
                                const uint16_t *handles, size_t len)
{
    uint8_t in[CLEAR_EVENTS_HDR_LEN + 2 * 4] = { 0 };
    int i;

    g_assert_cmpint(nr, <=, 4);
    g_assert_cmpuint(len, <=, sizeof(in));
    in[1] = flags;
    in[2] = nr;
    for (i = 0; i < nr; i++) {
        stw_le_p(in + CLEAR_EVENTS_HDR_LEN + 2 * i, handles[i]);
    }

    return cxl_mbox_cmd(mb, CXL_OP_CLEAR_EVENT_RECORDS, in, len, NULL, NULL);
}

/*
 * CXL r4.0 Section 8.2.10.2.3: Clear Event Records (Opcode 0101h). Clear
 * All Events "is only allowed when the Event Log has overflowed; otherwise,
 * the device shall return Invalid Input" (Table 8-233), and handles that
 * are 0, name no record or leave an older record behind are Invalid
 * Handle.
 */
static void cxl_t3d_clear_events(void)
{
    uint8_t out[EVENT_RECORDS_HDR_LEN +
                T3_EVENT_LOG_RECORDS * EVENT_RECORD_LEN];
    uint16_t h[3], swapped[2], zero = 0;
    QCXLMbox mb;
    QOSState *qs;
    int i;

    qs = qtest_pc_boot("-machine q35,cxl=on "
                       "-object memory-backend-ram,id=vmem0,size=256M "
                       "-device cxl-type3,id=t3,bus=pcie.0,"
                       "volatile-memdev=vmem0");
    cxl_mbox_init(&mb, qs->pcibus, T3_VENDOR_ID, T3_DEVICE_ID, T3_BAR);

    /* An empty log: nothing to clear, and no overflow */
    t3_get_events(&mb, out, 0, false);
    g_assert_cmphex(t3_clear_events(&mb, 0, 0, NULL, CLEAR_EVENTS_HDR_LEN),
                    ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmphex(t3_clear_events(&mb, CLEAR_ALL_EVENTS, 0, NULL,
                                    CLEAR_EVENTS_HDR_LEN),
                    ==, CXL_MBOX_RC_INVALID_INPUT);

    /* Two records, not overflowed */
    t3_inject_event(qs->qts);
    t3_inject_event(qs->qts);
    h[0] = t3_get_events(&mb, out, 2, false);
    h[1] = lduw_le_p(out + EVENT_RECORDS_HDR_LEN + EVENT_RECORD_LEN + 0x14);
    g_assert_cmpuint(h[0], !=, 0);
    g_assert_cmpuint(h[1], !=, 0);
    g_assert_cmpuint(h[1], !=, h[0]);
    h[2] = h[1] + 1;

    g_assert_cmphex(t3_clear_events(&mb, CLEAR_ALL_EVENTS, 0, NULL,
                                    CLEAR_EVENTS_HDR_LEN),
                    ==, CXL_MBOX_RC_INVALID_INPUT);
    /* The newer record only, the handles out of order, or a handle of 0 */
    g_assert_cmphex(t3_clear_events(&mb, 0, 1, &h[1],
                                    CLEAR_EVENTS_HDR_LEN + 2),
                    ==, CXL_MBOX_RC_INVALID_HANDLE);
    swapped[0] = h[1];
    swapped[1] = h[0];
    g_assert_cmphex(t3_clear_events(&mb, 0, 2, swapped,
                                    CLEAR_EVENTS_HDR_LEN + 4),
                    ==, CXL_MBOX_RC_INVALID_HANDLE);
    g_assert_cmphex(t3_clear_events(&mb, 0, 1, &zero,
                                    CLEAR_EVENTS_HDR_LEN + 2),
                    ==, CXL_MBOX_RC_INVALID_HANDLE);
    /* A handle past the last record */
    g_assert_cmphex(t3_clear_events(&mb, 0, 3, h, CLEAR_EVENTS_HDR_LEN + 6),
                    ==, CXL_MBOX_RC_INVALID_HANDLE);
    /* Fewer or more handles than the payload holds */
    g_assert_cmphex(t3_clear_events(&mb, 0, 1, h, CLEAR_EVENTS_HDR_LEN),
                    ==, CXL_MBOX_RC_INVALID_PAYLOAD_LEN);
    g_assert_cmphex(t3_clear_events(&mb, 0, 1, h, CLEAR_EVENTS_HDR_LEN + 4),
                    ==, CXL_MBOX_RC_INVALID_PAYLOAD_LEN);
    /* None of these cleared anything */
    g_assert_cmpuint(t3_get_events(&mb, out, 2, false), ==, h[0]);

    /* The oldest record */
    g_assert_cmphex(t3_clear_events(&mb, 0, 1, h, CLEAR_EVENTS_HDR_LEN + 2),
                    ==, CXL_MBOX_RC_SUCCESS);
    g_assert_cmpuint(t3_get_events(&mb, out, 1, false), ==, h[1]);

    /* One more record than the log holds: it overflows */
    for (i = 0; i < T3_EVENT_LOG_RECORDS; i++) {
        t3_inject_event(qs->qts);
    }
    t3_get_events(&mb, out, T3_EVENT_LOG_RECORDS, true);
    g_assert_cmpuint(lduw_le_p(out + 0x2), ==, 1);

    /* Clear All Events takes no handle */
    g_assert_cmphex(t3_clear_events(&mb, CLEAR_ALL_EVENTS, 1, &h[1],
                                    CLEAR_EVENTS_HDR_LEN + 2),
                    ==, CXL_MBOX_RC_INVALID_INPUT);
    t3_get_events(&mb, out, T3_EVENT_LOG_RECORDS, true);

    g_assert_cmphex(t3_clear_events(&mb, CLEAR_ALL_EVENTS, 0, NULL,
                                    CLEAR_EVENTS_HDR_LEN),
                    ==, CXL_MBOX_RC_SUCCESS);
    t3_get_events(&mb, out, 0, false);
    /* The log no longer has overflowed */
    g_assert_cmphex(t3_clear_events(&mb, CLEAR_ALL_EVENTS, 0, NULL,
                                    CLEAR_EVENTS_HDR_LEN),
                    ==, CXL_MBOX_RC_INVALID_INPUT);

    cxl_mbox_uninit(&mb);
    qtest_shutdown(qs);
}

int main(int argc, char **argv)
{
    const char *arch = qtest_get_arch();

    g_test_init(&argc, &argv, NULL);
    if (strcmp(arch, "i386") == 0 || strcmp(arch, "x86_64") == 0) {
        qtest_add_func("/pci/cxl/basic_hostbridge", cxl_basic_hb);
        qtest_add_func("/pci/cxl/basic_pxb", cxl_basic_pxb);
        qtest_add_func("/pci/cxl/pxb_with_window", cxl_pxb_with_window);
        qtest_add_func("/pci/cxl/pxb_x2_with_window", cxl_2pxb_with_window);
        qtest_add_func("/pci/cxl/rp", cxl_root_port);
        qtest_add_func("/pci/cxl/rp_x2", cxl_2root_port);
        qtest_add_func("/pci/cxl/cfmw/default", cxl_cfmw_default);
        qtest_add_func("/pci/cxl/cfmw/host_only_off", cxl_cfmw_host_only_off);
        qtest_add_func("/pci/cxl/cfmw/device_coherent_off",
                       cxl_cfmw_device_coherent_off);
        qtest_add_func("/pci/cxl/cfmw/back_invalidate",
                       cxl_cfmw_back_invalidate);
        qtest_add_func("/pci/cxl/cfmw/fixed_config", cxl_cfmw_fixed_config);
        qtest_add_func("/pci/cxl/cfmw/device_and_host",
                       cxl_cfmw_device_and_host);
        qtest_add_func("/pci/cxl/cfmw/volatile_only", cxl_cfmw_volatile_only);
        qtest_add_func("/pci/cxl/cfmw/persistent_only",
                       cxl_cfmw_persistent_only);
        qtest_add_func("/pci/cxl/cfmw/two_windows", cxl_cfmw_two_windows);
        qtest_add_func("/pci/cxl/type3_device_clear_events",
                       cxl_t3d_clear_events);
#ifdef CONFIG_POSIX
        qtest_add_func("/pci/cxl/type3_device", cxl_t3d_deprecated);
        qtest_add_func("/pci/cxl/type3_device_pmem", cxl_t3d_persistent);
        qtest_add_func("/pci/cxl/type3_device_vmem", cxl_t3d_volatile);
        qtest_add_func("/pci/cxl/type3_device_vmem_lsa", cxl_t3d_volatile_lsa);
        qtest_add_func("/pci/cxl/rp_x2_type3_x2", cxl_1pxb_2rp_2t3d);
        qtest_add_func("/pci/cxl/pxb_x2_root_port_x4_type3_x4",
                       cxl_2pxb_4rp_4t3d);
#endif
    } else if (strcmp(arch, "aarch64") == 0) {
#ifdef CONFIG_POSIX
        qtest_add_func("/pci/cxl/virt/pxb_x2_root_port_x4_type3_x4",
                       cxl_virt_2pxb_4rp_4t3d);
#endif
    }

    return g_test_run();
}
