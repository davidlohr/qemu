/*
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Emulation of a CXL Switch Mailbox CCI PCIe function.
 *
 * Copyright (c) 2023 Huawei Technologies.
 *
 * From www.computeexpresslink.org
 * Compute Express Link (CXL) Specification revision 3.0 Version 1.0
 */
#include "qemu/osdep.h"
#include "hw/pci/pci.h"
#include "hw/pci-bridge/cxl_upstream_port.h"
#include "qapi/error.h"
#include "qemu/host-utils.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "migration/vmstate.h"
#include "hw/core/qdev-properties.h"
#include "hw/cxl/cxl.h"
#include "hw/cxl/cxl_pbr.h"
#include "trace.h"

#define CXL_SWCCI_MSIX_MBOX 3

/*
 * The GAE of the VCS whose upstream port hosts @cci, NULL if there is
 * none, or if @cci is no CCI of the upstream port of a PBR switch. Found
 * through the VCS, so that it is the same for every CCI of the port.
 */
CXLGAE *cxl_gae_from_cci(CXLCCI *cci)
{
    CXLUpstreamPort *usp;
    int vcs;

    if (!cci->d || !object_dynamic_cast(OBJECT(cci->d), TYPE_CXL_USP)) {
        return NULL;
    }
    usp = CXL_USP(cci->d);
    if (!usp->pbr) {
        return NULL;
    }
    vcs = cxl_pbr_switch_usp_vcs(usp->pbr, PCI_DEVICE(usp));

    return vcs < 0 ? NULL : usp->pbr->vcs[vcs].gae;
}

/*
 * Stop tracking the proxy thread @t: the GAE "shall discard any
 * transactions associated with threads that are not being tracked as 'In
 * Progress'" (CXL r4.0 Section 7.7.14.12), so nothing is ever written for
 * it
 */
void cxl_gae_thread_free(CXLGAEThread *t)
{
    timer_del(t->timer);
    t->active = false;
    t->pending = false;
    t->pid = 0;
    t->csn = 0;
    t->spid = 0;
    t->req_addr = 0;
    t->req_size = 0;
    t->rsp_addr = 0;
    t->rsp_max = 0;
    t->deadline = 0;
}

static void cxl_gae_thread_timer(void *opaque)
{
    cxl_gae_proxy_complete(opaque);
}

/*
 * After a machine reset no PID is enabled, the FAST and IDT are
 * uninitialized, VendPrefixL0 is disabled ("By default, VendPrefixL0 usage
 * is disabled", CXL r4.0 Section 7.7.3.3), there is no GAM Buffer, and no
 * proxy thread is In Progress: whatever was in flight is dropped.
 */
void cxl_gae_reset(CXLGAE *gae)
{
    int i;

    for (i = 0; i < gae->num_threads; i++) {
        cxl_gae_thread_free(&gae->threads[i]);
    }
    memset(gae->csn_next, 0, sizeof(gae->csn_next));

    memset(gae->access, 0, sizeof(gae->access));
    memset(gae->pid_int, 0, sizeof(gae->pid_int));
    for (i = 0; i < gae->max_pids; i++) {
        gae->paths[i] = (CXLGAEPath) { .pid = CXL_PBR_PID_NONE };
    }
    gae->vp_l0_fm = 0;
    gae->vp_l0_host = 0;
    gae->fsegsz = 0;
    gae->fabric_base = 0;
    gae->fabric_limit = 0;
    memset(gae->fast, 0, gae->fast_bytes);
    memset(gae->idt, 0, gae->idt_bytes);
    gae->gam_buf = 0;
    gae->gam_head = 0;
    gae->gam_tail = 0;
}

/* Whether @pid is enabled in the GMV, or in the VTV if @vtv */
bool cxl_gae_pid_enabled(const CXLGAE *gae, bool vtv, uint16_t pid)
{
    const uint8_t *vec = gae->access + (vtv ? CXL_GAE_VECTOR_BYTES : 0);

    pid &= CXL_PBR_PID_MASK;
    return vec[pid / 8] & BIT(pid % 8);
}

/*
 * Log the GFD Async Message @gam that @gae received (CXL r4.0 Section
 * 7.7.2.7): "All GAM VDMs that are received by the GAE are logged into
 * the same GAM Buffer, regardless of their SPID", which the GMV does not
 * filter either. The bit of the PID of the GFD it is from is set in the
 * PID Interrupt Vector, as "the GAE has received a GAM VDM from the
 * corresponding PID" (Table 7-163), and, if the GAM Buffer is valid, the
 * GAM is written at Head, which then moves on, with the GAE function.
 * "The buffer is full when the head index is immediately before the tail
 * index. Old entries are not overwritten ... The GAE will report a buffer
 * overflow condition if a GAM VDM is received when the buffer is full",
 * and drops it. A GAM that cannot be written is dropped too, leaving Head
 * where it was. No interrupt is raised: the spec defines none.
 */
void cxl_gae_log_gam(CXLGAE *gae, const uint8_t *gam)
{
    uint16_t pid = lduw_le_p(gam) & CXL_PBR_PID_MASK;
    uint8_t next = (gae->gam_head + 1) % gae->gam_entries;
    uint64_t addr;

    gae->pid_int[pid / 8] |= BIT(pid % 8);
    if (!(gae->gam_buf & CXL_GAE_GAM_VALID)) {
        return;
    }
    if (next == gae->gam_tail) {
        trace_cxl_gae_gam_overflow(gae->vcs_id, pid);
        gae->gam_buf |= CXL_GAE_GAM_OVERFLOW;
        return;
    }
    addr = (gae->gam_buf & CXL_GAE_GAM_ADDR_MASK) +
        gae->gam_head * CXL_GAE_GAM_SIZE;
    if (pci_dma_write(gae->fn, addr, gam, CXL_GAE_GAM_SIZE) != MEMTX_OK) {
        qemu_log_mask(LOG_GUEST_ERROR, "GAE of VCS %u: GAM from PID 0x%03x "
                      "not written at 0x%" PRIx64 "\n", gae->vcs_id, pid,
                      addr);
        return;
    }
    trace_cxl_gae_gam_logged(gae->vcs_id, pid, gae->gam_head);
    gae->gam_head = next;
}

/*
 * The Fabric Segment Size of FSegSz @fsegsz, 64 GB to 8 TB (CXL r4.0
 * Table 7-83)
 */
uint64_t cxl_gae_seg_size(uint8_t fsegsz)
{
    return (64ULL << 30) << (fsegsz & 0x7);
}

/*
 * Whether the FAST of @gae may decode FabricBase @base to FabricLimit
 * @limit with segments of FSegSz @fsegsz. Both are aligned to the
 * segment size, and either being 0 disables the FAST (CXL r4.0 Table
 * 7-170). Otherwise Limit is above Base, and the FAST has a segment for
 * each segment between them. The spec has HPAs "between FabricBase and
 * FabricLimit inclusive" hit the FAST (Section 7.7.2.4), but in its
 * example, FabricBase 1 PB and FabricLimit 3 PB map HPAs 1 PB to 3 PB - 1,
 * and an aligned Limit can only be the end of a range: QEMU takes it to
 * be exclusive.
 */
bool cxl_gae_fast_window_valid(const CXLGAE *gae, uint8_t fsegsz,
                               uint64_t base, uint64_t limit)
{
    uint64_t seg;

    if (fsegsz > 7) {
        return false;
    }
    seg = cxl_gae_seg_size(fsegsz);
    if (base % seg || limit % seg) {
        return false;
    }
    if (!base || !limit) {
        return true;
    }

    return limit > base && (limit - base) / seg <= gae->fast_segs;
}

/*
 * Whether the FAST entry @entry (CXL r4.0 Table 7-173) is one that Set
 * FAST Segment Entries may set, but for the PID Access Vector, whose
 * checks hold when it is set only: an Interleave Mode and a Granularity
 * that are not reserved (Tables 7-84 and 7-85), and, for an interleaved
 * segment, an IDT index whose interleave set lies in the IDT. Reserved
 * bits are 0, as the command stores the entries.
 */
bool cxl_gae_fast_entry_valid(const CXLGAE *gae, const uint8_t *entry)
{
    uint8_t intlv = entry[1], gran = entry[2];
    uint16_t ix = lduw_le_p(entry + 4);

    if ((entry[0] & ~0x3) || entry[3] || (ix & ~CXL_PBR_PID_MASK) ||
        entry[6] || entry[7]) {
        return false;
    }
    if (!(entry[0] & BIT(0))) {
        return !intlv && !gran && !ix;
    }
    /* 0h to 8h, no interleaving to 256-way; 0h to 6h, 256 B to 16 KB */
    if (intlv > 8 || gran > 6) {
        return false;
    }

    return !intlv || ix + (1U << intlv) <= gae->idt_entries;
}

/*
 * The function is the GAE of the VCS of its target, an upstream port of
 * a PBR switch, its Host Edge Port, if gae=on. The switch must support
 * GAEs, gaes=on, as the GAE Management Command Set of its MCTP-based CCI,
 * built before the GAEs, depends on it.
 */
static bool cswmbcci_gae_check(CSWMBCCIDev *cswmb, CXLUpstreamPort *usp,
                               Error **errp)
{
    int vcs;

    if (!usp->pbr) {
        error_setg(errp, "gae=on needs a target that is an upstream port of "
                   "a PBR switch");
        return false;
    }
    if (!usp->pbr->gaes) {
        error_setg(errp, "gae=on needs PBR switch '%s' with gaes=on",
                   object_get_canonical_path_component(OBJECT(usp->pbr)));
        return false;
    }
    vcs = cxl_pbr_switch_usp_vcs(usp->pbr, PCI_DEVICE(usp));
    if (vcs < 0) {
        error_setg(errp, "'%s' is no upstream port of a VCS of PBR switch "
                   "'%s'", object_get_canonical_path_component(OBJECT(usp)),
                   object_get_canonical_path_component(OBJECT(usp->pbr)));
        return false;
    }
    /*
     * The GAE of the vUSP of a Downstream ES VCS configures the FAST and
     * the LDST of its Edge DSPs (CXL r4.0 Section 7.7.2.6): neither is
     * modeled.
     */
    if (usp->pbr->vcs[vcs].downstream_es) {
        error_setg(errp, "gae=on: '%s' is the vUSP of a Downstream ES VCS, "
                   "whose GAE is not modeled",
                   object_get_canonical_path_component(OBJECT(usp)));
        return false;
    }
    /* Total Number of Supported Threads is 16-bit (CXL r4.0 Table 7-159) */
    if (cswmb->gae_threads < 1 || cswmb->gae_threads > 256) {
        error_setg(errp, "gae-threads must be 1 to 256");
        return false;
    }
    /*
     * Total Number of Supported Enabled PIDs is 12-bit (Table 7-159), and
     * PID FFFh is reserved (Section 7.7.6.5)
     */
    if (cswmb->gae_max_pids < 1 || cswmb->gae_max_pids > CXL_PBR_PID_NONE) {
        error_setg(errp, "gae-max-pids must be 1 to %d", CXL_PBR_PID_NONE);
        return false;
    }
    /*
     * "The number of entries must be 0 or a power of 2" (Table 7-168), and
     * "It is recommended that the FAST have 4K to 16K entries" and the IDT
     * as many (Section 7.7.2.4)
     */
    if (!is_power_of_2(cswmb->gae_fast_segs) ||
        cswmb->gae_fast_segs > 16384) {
        error_setg(errp, "gae-fast-segments must be a power of 2 up to "
                   "16384");
        return false;
    }
    if (cswmb->gae_idt_entries < 1 || cswmb->gae_idt_entries > 16384) {
        error_setg(errp, "gae-idt-entries must be 1 to 16384");
        return false;
    }
    /*
     * The spec gives no size for the GAM Buffer (Section 7.7.2.7), but its
     * Head and Tail Index are 8-bit (Tables 8-242 and 8-243), and it is
     * full when Head is just before Tail
     */
    if (cswmb->x_gae_gam_entries < 2 ||
        cswmb->x_gae_gam_entries > CXL_GAE_GAM_MAX_ENTRIES) {
        error_setg(errp, "x-gae-gam-entries must be 2 to %d",
                   CXL_GAE_GAM_MAX_ENTRIES);
        return false;
    }

    return true;
}

/* Make @cswmb the GAE of the VCS of its target @usp, checked as above */
static void cswmbcci_gae_init(CSWMBCCIDev *cswmb, CXLUpstreamPort *usp)
{
    CXLGAE *gae = g_new0(CXLGAE, 1);
    int vcs = cxl_pbr_switch_usp_vcs(usp->pbr, PCI_DEVICE(usp));
    int i;

    gae->fn = PCI_DEVICE(cswmb);
    gae->pbr = usp->pbr;
    gae->vcs_id = vcs;
    gae->num_threads = cswmb->gae_threads;
    gae->max_pids = cswmb->gae_max_pids;
    gae->fast_segs = cswmb->gae_fast_segs;
    gae->idt_entries = cswmb->gae_idt_entries;
    gae->gam_entries = cswmb->x_gae_gam_entries;
    gae->paths = g_new0(CXLGAEPath, gae->max_pids);
    gae->fast_bytes = gae->fast_segs * CXL_GAE_FAST_ENTRY_SIZE;
    gae->fast = g_malloc0(gae->fast_bytes);
    gae->idt_bytes = gae->idt_entries * CXL_GAE_IDT_ENTRY_SIZE;
    gae->idt = g_malloc0(gae->idt_bytes);
    gae->proxy_delay_ms = cswmb->x_gae_proxy_delay_ms;
    gae->threads = g_new0(CXLGAEThread, gae->num_threads);
    for (i = 0; i < gae->num_threads; i++) {
        gae->threads[i].gae = gae;
        gae->threads[i].timer = timer_new_ns(QEMU_CLOCK_VIRTUAL,
                                             cxl_gae_thread_timer,
                                             &gae->threads[i]);
    }
    cxl_gae_reset(gae);

    cswmb->gae = gae;
    usp->pbr->vcs[vcs].gae = gae;
}

static void cswmbcci_gae_exit(CSWMBCCIDev *cswmb)
{
    CXLGAE *gae = cswmb->gae;
    int i;

    if (!gae) {
        return;
    }
    gae->pbr->vcs[gae->vcs_id].gae = NULL;
    for (i = 0; i < gae->num_threads; i++) {
        timer_free(gae->threads[i].timer);
    }
    g_free(gae->threads);
    g_free(gae->paths);
    g_free(gae->fast);
    g_free(gae->idt);
    g_free(gae);
    cswmb->gae = NULL;
}

static void cswmbcci_reset(DeviceState *dev)
{
    CSWMBCCIDev *cswmb = CXL_SWITCH_MAILBOX_CCI(dev);
    cxl_device_register_init_swcci(cswmb, CXL_SWCCI_MSIX_MBOX);
}

static void cswbcci_realize(PCIDevice *pci_dev, Error **errp)
{
    CSWMBCCIDev *cswmb = CXL_SWITCH_MAILBOX_CCI(pci_dev);
    CXLComponentState *cxl_cstate = &cswmb->cxl_cstate;
    CXLDeviceState *cxl_dstate = &cswmb->cxl_dstate;
    CXLDVSECRegisterLocator *regloc_dvsec;
    CXLUpstreamPort *usp;

    if (!cswmb->target) {
        error_setg(errp, "Target not set");
        return;
    }
    usp = CXL_USP(cswmb->target);

    if (cswmb->gae_on && !cswmbcci_gae_check(cswmb, usp, errp)) {
        return;
    }
    if (usp->pbr) {
        CXLPBRComponentState *pbr = cxl_pbr_get_state(OBJECT(usp->pbr));

        /*
         * Every function targeting the USP shares its CCI, which is one
         * ingress of the PBR switch, identified by the FM using it. The
         * ingresses are fixed when the machine is built, so that they are
         * the same on both sides of a migration.
         */
        if (DEVICE(pci_dev)->hotplugged) {
            error_setg(errp, "A Switch Mailbox CCI of PBR switch '%s' "
                       "cannot be hotplugged",
                       object_get_canonical_path_component(OBJECT(usp->pbr)));
            return;
        }
        if (usp->swcci.initialized) {
            error_setg(errp, "'%s', an upstream port of PBR switch '%s', "
                       "already has a Switch Mailbox CCI",
                       object_get_canonical_path_component(OBJECT(usp)),
                       object_get_canonical_path_component(OBJECT(usp->pbr)));
            return;
        }
        if (!cxl_pbr_ingress_add(pbr, &usp->swcci, cswmb->x_ingress_fm_pid,
                                 errp)) {
            return;
        }
    } else if (cswmb->x_ingress_fm_pid != CXL_PBR_PID_NONE) {
        error_setg(errp, "x-ingress-fm-pid needs a target that is an "
                   "upstream port of a PBR switch");
        return;
    }

    pcie_endpoint_cap_init(pci_dev, 0x80);
    cxl_cstate->dvsec_offset = 0x100;
    cxl_cstate->pdev = pci_dev;
    cswmb->cci = &usp->swcci;
    cxl_device_register_block_init(OBJECT(pci_dev), cxl_dstate, cswmb->cci);
    pci_register_bar(pci_dev, 0,
                     PCI_BASE_ADDRESS_SPACE_MEMORY |
                         PCI_BASE_ADDRESS_MEM_TYPE_64,
                     &cxl_dstate->device_registers);
    regloc_dvsec = &(CXLDVSECRegisterLocator) {
        .rsvd         = 0,
        .reg0_base_lo = RBI_CXL_DEVICE_REG | 0,
        .reg0_base_hi = 0,
    };
    cxl_component_create_dvsec(cxl_cstate, CXL3_SWITCH_MAILBOX_CCI,
                               REG_LOC_DVSEC_LENGTH, REG_LOC_DVSEC,
                               REG_LOC_DVSEC_REVID, (uint8_t *)regloc_dvsec);

    /* The commands of the CCI depend on the GAE */
    if (cswmb->gae_on) {
        cswmbcci_gae_init(cswmb, usp);
    }
    cxl_initialize_mailbox_swcci(cswmb->cci, DEVICE(pci_dev),
                                 DEVICE(cswmb->target),
                                 CXL_MAILBOX_MAX_PAYLOAD_SIZE);
}

static void cswmbcci_exit(PCIDevice *pci_dev)
{
    CSWMBCCIDev *cswmb = CXL_SWITCH_MAILBOX_CCI(pci_dev);
    CXLUpstreamPort *usp = CXL_USP(cswmb->target);

    /*
     * The guest may unplug the function, powering off its slot: the CCI is
     * then no longer an ingress of the PBR switch.
     */
    if (usp->pbr) {
        cxl_pbr_ingress_del(cxl_pbr_get_state(OBJECT(usp->pbr)), &usp->swcci);
    }
    cswmbcci_gae_exit(cswmb);
}

/* The timer of a proxy thread is armed again in post_load */
static const VMStateDescription vmstate_cxl_gae_thread = {
    .name = "cxl-gae-thread",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_BOOL(active, CXLGAEThread),
        VMSTATE_BOOL(pending, CXLGAEThread),
        VMSTATE_UINT16(pid, CXLGAEThread),
        VMSTATE_UINT8(csn, CXLGAEThread),
        VMSTATE_UINT16(spid, CXLGAEThread),
        VMSTATE_UINT64(req_addr, CXLGAEThread),
        VMSTATE_UINT16(req_size, CXLGAEThread),
        VMSTATE_UINT64(rsp_addr, CXLGAEThread),
        VMSTATE_UINT16(rsp_max, CXLGAEThread),
        VMSTATE_INT64(deadline, CXLGAEThread),
        VMSTATE_END_OF_LIST()
    },
};

/*
 * Whether the proxy threads of @gae, and the Command Sequence Numbers, are
 * as Proxy GFD Management and the completion of requests leave them: a
 * free thread all 0, and an active one for a PID other than FFFh, which
 * no other active thread is for, with a 3-bit CSN, the SPID of a Host
 * Edge Port, and the sizes that Proxy GFD Management accepts
 */
static bool cxl_gae_threads_valid(const CXLGAE *gae)
{
    uint32_t i, j;

    for (i = 0; i < ARRAY_SIZE(gae->csn_next); i++) {
        if (gae->csn_next[i] > 7) {
            return false;
        }
    }
    for (i = 0; i < gae->num_threads; i++) {
        const CXLGAEThread *t = &gae->threads[i];

        if (!t->active) {
            if (t->pending || t->pid || t->csn || t->spid || t->req_addr ||
                t->req_size || t->rsp_addr || t->rsp_max || t->deadline) {
                return false;
            }
            continue;
        }
        if (t->pid >= CXL_PBR_PID_NONE || t->csn > 7 ||
            t->spid >= CXL_PBR_PID_NONE ||
            t->req_size < CXL_CCI_MSG_HDR_SIZE ||
            t->req_size > CXL_GAE_PROXY_MSG_MAX ||
            t->rsp_max < CXL_CCI_MSG_HDR_SIZE) {
            return false;
        }
        for (j = 0; j < i; j++) {
            if (gae->threads[j].active && gae->threads[j].pid == t->pid) {
                return false;
            }
        }
    }
    return true;
}

static const VMStateDescription vmstate_cxl_gae_path = {
    .name = "cxl-gae-path",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT16(pid, CXLGAEPath),
        VMSTATE_UINT16(lat, CXLGAEPath),
        VMSTATE_UINT16(bw, CXLGAEPath),
        VMSTATE_UINT64(lat_base, CXLGAEPath),
        VMSTATE_UINT64(bw_base, CXLGAEPath),
        VMSTATE_END_OF_LIST()
    },
};

/*
 * The state of the GAE that came from the source must be one that its
 * commands leave: a path for each PID enabled in the GMV or the VTV, and
 * for no other, PID FFFh in neither, the host enabling no VendPrefixL0
 * that the FM does not allow, and FAST, IDT and GAM Buffer as the host
 * may set them. A FAST entry may name a PID that the FM disabled since.
 */
static int cxl_gae_post_load(void *opaque, int version_id)
{
    CXLGAE *gae = opaque;
    unsigned int enabled = 0, paths = 0;
    uint32_t i, j;

    for (i = 0; i < CXL_GAE_VECTOR_BYTES; i++) {
        enabled += ctpop8(gae->access[i] |
                          gae->access[CXL_GAE_VECTOR_BYTES + i]);
    }
    if (cxl_gae_pid_enabled(gae, false, CXL_PBR_PID_NONE) ||
        cxl_gae_pid_enabled(gae, true, CXL_PBR_PID_NONE)) {
        return -EINVAL;
    }
    for (i = 0; i < gae->max_pids; i++) {
        uint16_t pid = gae->paths[i].pid;

        if (pid == CXL_PBR_PID_NONE) {
            continue;
        }
        if (pid > CXL_PBR_PID_MASK ||
            (!cxl_gae_pid_enabled(gae, false, pid) &&
             !cxl_gae_pid_enabled(gae, true, pid))) {
            return -EINVAL;
        }
        for (j = 0; j < i; j++) {
            if (gae->paths[j].pid == pid) {
                return -EINVAL;
            }
        }
        paths++;
    }
    if (paths != enabled) {
        return -EINVAL;
    }
    if ((gae->vp_l0_fm & ~0x3) || (gae->vp_l0_host & ~gae->vp_l0_fm)) {
        return -EINVAL;
    }
    if (!cxl_gae_fast_window_valid(gae, gae->fsegsz, gae->fabric_base,
                                   gae->fabric_limit)) {
        return -EINVAL;
    }
    for (i = 0; i < gae->fast_segs; i++) {
        if (!cxl_gae_fast_entry_valid(gae, gae->fast +
                                      i * CXL_GAE_FAST_ENTRY_SIZE)) {
            return -EINVAL;
        }
    }
    for (i = 0; i < gae->idt_entries; i++) {
        if (lduw_le_p(gae->idt + i * CXL_GAE_IDT_ENTRY_SIZE) &
            ~CXL_PBR_PID_MASK) {
            return -EINVAL;
        }
    }
    if ((gae->gam_buf & ~(CXL_GAE_GAM_VALID | CXL_GAE_GAM_OVERFLOW |
                          CXL_GAE_GAM_ADDR_MASK)) ||
        gae->gam_head >= gae->gam_entries ||
        gae->gam_tail >= gae->gam_entries) {
        return -EINVAL;
    }
    if (!cxl_gae_threads_valid(gae)) {
        return -EINVAL;
    }

    /*
     * A pending request is forwarded when it was due, now that the state
     * of the device is complete: its deadline is on QEMU_CLOCK_VIRTUAL,
     * which is migrated
     */
    for (i = 0; i < gae->num_threads; i++) {
        CXLGAEThread *t = &gae->threads[i];

        if (t->active && t->pending) {
            timer_mod_ns(t->timer, t->deadline);
        }
    }

    return 0;
}

/*
 * The resources of the GAE come from the properties of the function,
 * which must be the same on the destination
 */
static const VMStateDescription vmstate_cxl_gae = {
    .name = "cxl-gae",
    .version_id = 1,
    .minimum_version_id = 1,
    .post_load = cxl_gae_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT16_EQUAL(num_threads, CXLGAE),
        VMSTATE_UINT16_EQUAL(max_pids, CXLGAE),
        VMSTATE_UINT16_EQUAL(fast_segs, CXLGAE),
        VMSTATE_UINT16_EQUAL(idt_entries, CXLGAE),
        VMSTATE_UINT16_EQUAL(gam_entries, CXLGAE),
        VMSTATE_UINT8_ARRAY(access, CXLGAE, 2 * CXL_GAE_VECTOR_BYTES),
        VMSTATE_STRUCT_VARRAY_POINTER_UINT16(paths, CXLGAE, max_pids,
                                             vmstate_cxl_gae_path,
                                             CXLGAEPath),
        VMSTATE_UINT8_ARRAY(pid_int, CXLGAE, CXL_GAE_VECTOR_BYTES),
        VMSTATE_UINT8(vp_l0_fm, CXLGAE),
        VMSTATE_UINT8(vp_l0_host, CXLGAE),
        VMSTATE_UINT8(fsegsz, CXLGAE),
        VMSTATE_UINT64(fabric_base, CXLGAE),
        VMSTATE_UINT64(fabric_limit, CXLGAE),
        VMSTATE_VBUFFER_UINT32(fast, CXLGAE, 1, NULL, fast_bytes),
        VMSTATE_VBUFFER_UINT32(idt, CXLGAE, 1, NULL, idt_bytes),
        VMSTATE_UINT64(gam_buf, CXLGAE),
        VMSTATE_UINT8(gam_head, CXLGAE),
        VMSTATE_UINT8(gam_tail, CXLGAE),
        VMSTATE_STRUCT_VARRAY_POINTER_UINT16(threads, CXLGAE, num_threads,
                                             vmstate_cxl_gae_thread,
                                             CXLGAEThread),
        VMSTATE_UINT8_ARRAY(csn_next, CXLGAE, CXL_PBR_PID_NONE + 1),
        VMSTATE_END_OF_LIST()
    },
};

static bool cswmbcci_gae_needed(void *opaque)
{
    return CXL_SWITCH_MAILBOX_CCI(opaque)->gae;
}

/* A GAE comes only to a function that is a GAE */
static int cswmbcci_gae_pre_load(void *opaque)
{
    return CXL_SWITCH_MAILBOX_CCI(opaque)->gae ? 0 : -EINVAL;
}

static const VMStateDescription vmstate_cswmbcci_gae = {
    .name = TYPE_CXL_SWITCH_MAILBOX_CCI "/gae",
    .version_id = 1,
    .minimum_version_id = 1,
    .needed = cswmbcci_gae_needed,
    .pre_load = cswmbcci_gae_pre_load,
    .fields = (const VMStateField[]) {
        VMSTATE_STRUCT_POINTER(gae, CSWMBCCIDev, vmstate_cxl_gae, CXLGAE),
        VMSTATE_END_OF_LIST()
    },
};

/*
 * Only the GAE of the function is migrated, the state of a PBR switch
 * that it holds. The rest of the function never was.
 */
static const VMStateDescription vmstate_cswmbcci = {
    .name = TYPE_CXL_SWITCH_MAILBOX_CCI,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_END_OF_LIST()
    },
    .subsections = (const VMStateDescription * const []) {
        &vmstate_cswmbcci_gae,
        NULL
    },
};

static const Property cxl_switch_cci_props[] = {
    DEFINE_PROP_LINK("target", CSWMBCCIDev,
                     target, TYPE_CXL_USP, PCIDevice *),
    DEFINE_PROP_UINT16("x-ingress-fm-pid", CSWMBCCIDev, x_ingress_fm_pid,
                       CXL_PBR_PID_NONE),
    /*
     * A GAE (CXL r4.0 Section 7.7.2.6) with four proxy threads, 64 PIDs
     * that may be enabled at once, a FAST of 16 segments, an IDT of 64
     * entries, fewer than "4K to 16K entries" (Section 7.7.2.4) so that
     * they are read in one response, and a GAM Buffer of 256 entries,
     * all that its 8-bit indexes address (Table 8-242)
     */
    DEFINE_PROP_BOOL("gae", CSWMBCCIDev, gae_on, false),
    DEFINE_PROP_UINT16("gae-threads", CSWMBCCIDev, gae_threads, 4),
    DEFINE_PROP_UINT16("gae-max-pids", CSWMBCCIDev, gae_max_pids, 64),
    DEFINE_PROP_UINT16("gae-fast-segments", CSWMBCCIDev, gae_fast_segs, 16),
    DEFINE_PROP_UINT16("gae-idt-entries", CSWMBCCIDev, gae_idt_entries, 64),
    DEFINE_PROP_UINT16("x-gae-gam-entries", CSWMBCCIDev, x_gae_gam_entries,
                       CXL_GAE_GAM_MAX_ENTRIES),
    /*
     * Test only: a proxied request takes 3 s to complete, so that a host
     * sees it In Progress (CXL r4.0 Section 7.7.14.11)
     */
    DEFINE_PROP_UINT32("x-gae-proxy-delay-ms", CSWMBCCIDev,
                       x_gae_proxy_delay_ms, 3000),
};

static void cswmbcci_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);
    PCIDeviceClass *pc = PCI_DEVICE_CLASS(oc);

    pc->realize = cswbcci_realize;
    pc->exit = cswmbcci_exit;
    /* Serial bus, CXL Switch CCI */
    pc->class_id = 0x0c0b;
    /*
     * Huawei Technologies
     * CXL Switch Mailbox CCI - DID assigned for emulation only.
     * No real hardware will ever use this ID.
     */
    pc->vendor_id = 0x19e5;
    pc->device_id = 0xa123;
    pc->revision = 0;
    dc->desc = "CXL Switch Mailbox CCI";
    device_class_set_legacy_reset(dc, cswmbcci_reset);
    device_class_set_props(dc, cxl_switch_cci_props);
    dc->vmsd = &vmstate_cswmbcci;
}

static const TypeInfo cswmbcci_info = {
    .name = TYPE_CXL_SWITCH_MAILBOX_CCI,
    .parent = TYPE_PCI_DEVICE,
    .class_init = cswmbcci_class_init,
    .instance_size = sizeof(CSWMBCCIDev),
    .interfaces = (const InterfaceInfo[]) {
        { INTERFACE_PCIE_DEVICE },
        { }
    },
};

static void cxl_switch_mailbox_cci_register(void)
{
    type_register_static(&cswmbcci_info);
}
type_init(cxl_switch_mailbox_cci_register);
