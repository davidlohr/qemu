/*
 * CXL G-FAM device (GFD)
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * A G-FAM device (CXL r4.0 Section 7.7.2), a PBR component connected to a
 * downstream port of a PBR switch over a GFD link. It implements no PCIe
 * configuration space nor PCIe function (Sections 7.7.2.1 and 7.7.11.6),
 * so it sits on no bus: FMs reach it over its link, with Fabric Crawl Out.
 */

#include "qemu/osdep.h"
#include "qapi/error.h"
#include "qemu/module.h"
#include "qemu/units.h"
#include "migration/vmstate.h"
#include "hw/core/qdev-properties.h"
#include "hw/cxl/cxl.h"
#include "system/numa.h"
#include "hw/cxl/cxl_gfd.h"
#include "system/reset.h"

#define UI64_NULL (~0ULL)

/* The CDAT structures of a DMP: a DSMAS, and four DSLBIS */
#define CXL_GFD_CDAT_PER_DMP    5

/*
 * The latencies and bandwidths of all DMPs, those that QEMU gives the
 * memory of a Type 3 device (hw/mem/cxl_type3.c)
 */
static const struct {
    uint8_t data_type;
    uint64_t base_unit;
    uint16_t entry;
} cxl_gfd_lb[CXL_GFD_CDAT_PER_DMP - 1] = {
    { HMAT_LB_DATA_READ_LATENCY, 10000, 15 },   /* 150 ns */
    { HMAT_LB_DATA_WRITE_LATENCY, 10000, 25 },  /* 250 ns */
    { HMAT_LB_DATA_READ_BANDWIDTH, 1000, 16 },  /* 16 GB/s */
    { HMAT_LB_DATA_WRITE_BANDWIDTH, 1000, 16 },
};

/*
 * The media attributes of DMP @dmp of @gfd (CXL r4.0 Table 8-363), which
 * its media fixes: the DMPs alternate DRAM and persistent memory, DMP 0
 * being DRAM that is Sharable, so that capacity may be shared between
 * hosts (Section 8.2.10.9.10.8)
 */
uint8_t cxl_gfd_dmp_flags(const CXLGFD *gfd, int dmp)
{
    if (!dmp) {
        return BIT(CXL_DSMAS_FLAGS_SHARABLE);
    }

    return dmp % 2 ? BIT(CXL_DSMAS_FLAGS_NONVOLATILE) : 0;
}

/*
 * The DMP that region @region of @gfd lies in, by its DPA range (CXL r4.0
 * Section 8.2.10.9.10.6), or -1 if it is unavailable, or lies in none
 */
int cxl_gfd_region_dmp(const CXLGFD *gfd, int region)
{
    const CXLGFDRegion *r = &gfd->region[region];
    int i;

    if (!r->decode_len) {
        return -1;
    }
    for (i = 0; i < gfd->num_dmps; i++) {
        const CXLGFDDMP *d = &gfd->dmp[i];

        if (r->base >= d->base &&
            r->base + r->decode_len <= d->base + d->decode_len) {
            return i;
        }
    }

    return -1;
}

/*
 * The memory attributes of region @region of @gfd (CXL r4.0 Table 8-357),
 * which Set GFD DC Region Configuration does not set: "On a GFD, DC Region
 * block size and memory attributes shall align with those of the DMP that
 * sources the media capacity" (Section 8.2.10.9.10.6), so they are those
 * of the DMP the region lies in, and none if it is unavailable.
 */
uint8_t cxl_gfd_region_flags(const CXLGFD *gfd, int region)
{
    int dmp = cxl_gfd_region_dmp(gfd, region);

    return dmp >= 0 ? cxl_gfd_dmp_flags(gfd, dmp) : 0;
}

/*
 * The Dynamic Capacity of @gfd as it is until an FM configures it, and
 * after a reset: no extent is assigned, no RPID has access to a group in
 * the SAT, and
 * - DMP i lies at DPA i * dmp-size, of dmp-size bytes, with blocks of
 *   256 MB;
 * - regions 0 and 1 are the two halves of DMP 0, or region 0 all of it if
 *   the GFD has one region only, and region i, from 2 on, all of DMP
 *   i - 1, while there is one. Other regions are unavailable.
 * With the default two DMPs and three regions, regions 0 and 1 are
 * Sharable DRAM, and region 2 persistent memory.
 */
static void cxl_gfd_reset_dc(CXLGFD *gfd)
{
    int i;

    memset(gfd->dmp, 0, sizeof(gfd->dmp));
    for (i = 0; i < gfd->num_dmps; i++) {
        gfd->dmp[i] = (CXLGFDDMP) {
            .base = i * gfd->dmp_size,
            .decode_len = gfd->dmp_size,
            .len = gfd->dmp_size,
            .blk_size = CXL_GFD_CAPACITY_UNIT,
        };
    }

    memset(gfd->region, 0, sizeof(gfd->region));
    for (i = 0; i < gfd->num_regions; i++) {
        CXLGFDRegion *r = &gfd->region[i];
        uint64_t size = gfd->dmp_size;
        int dmp = 0;

        if (i <= 1 && gfd->num_regions > 1) {
            size /= 2;
        } else if (i >= 2) {
            dmp = i - 1;
            if (dmp >= gfd->num_dmps) {
                continue;
            }
        }
        r->base = gfd->dmp[dmp].base + (i == 1 ? size : 0);
        r->decode_len = size;
        r->len = size;
        r->blk_size = gfd->dmp[dmp].blk_size;
    }

    gfd->nr_extents = 0;
    memset(gfd->ext, 0, gfd->max_extents * sizeof(*gfd->ext));
    memset(gfd->alloc, 0, gfd->max_extents * sizeof(*gfd->alloc));
    memset(gfd->grp_gen, 0, sizeof(gfd->grp_gen));
    gfd->tags_gen = 0;
    memset(gfd->sat, 0, sizeof(gfd->sat));
}

/*
 * Build the CDAT structures of the GFD: "GFDs are responsible for
 * providing CDAT information covering their own characteristics" (CXL r4.0
 * Section 7.7.12.4.2). For each DMP, a DSMAS, with the DMP index as its
 * DSMAD Handle and the DPA range of the DMP, Dynamic Capacity, as all of
 * the memory of a GFD is, NV if it is persistent memory, Shareable if it
 * is Sharable, and the four DSLBIS that QEMU gives the memory of a Type 3
 * device. A GFD has no EFI memory type for a host to use: G-FAM is mapped
 * by the GAE of each host (Section 7.7.2.4), so there is no DSEMTS.
 */
static int cxl_gfd_build_cdat_table(CDATSubHeader ***cdat_table, void *priv)
{
    CXLGFD *gfd = priv;
    CDATSubHeader **table;
    int dmp, i, n = 0;

    table = g_new0(CDATSubHeader *, gfd->num_dmps * CXL_GFD_CDAT_PER_DMP);
    for (dmp = 0; dmp < gfd->num_dmps; dmp++) {
        CDATDsmas *dsmas = g_new0(CDATDsmas, 1);
        /* Table 8-363 has the DSMAS flags */
        uint8_t flags = cxl_gfd_dmp_flags(gfd, dmp) &
                        (CDAT_DSMAS_FLAG_NV | CDAT_DSMAS_FLAG_SHAREABLE);

        *dsmas = (CDATDsmas) {
            .header = {
                .type = CDAT_TYPE_DSMAS,
                .length = sizeof(*dsmas),
            },
            .DSMADhandle = dmp,
            .flags = CDAT_DSMAS_FLAG_DYNAMIC_CAP | flags,
            .DPA_base = gfd->dmp[dmp].base,
            .DPA_length = gfd->dmp[dmp].len,
        };
        table[n++] = (CDATSubHeader *)dsmas;

        for (i = 0; i < ARRAY_SIZE(cxl_gfd_lb); i++) {
            CDATDslbis *dslbis = g_new0(CDATDslbis, 1);

            *dslbis = (CDATDslbis) {
                .header = {
                    .type = CDAT_TYPE_DSLBIS,
                    .length = sizeof(*dslbis),
                },
                .handle = dmp,
                .flags = HMAT_LB_MEM_MEMORY,
                .data_type = cxl_gfd_lb[i].data_type,
                .entry_base_unit = cxl_gfd_lb[i].base_unit,
                .entry[0] = cxl_gfd_lb[i].entry,
            };
            table[n++] = (CDATSubHeader *)dslbis;
        }
    }

    *cdat_table = table;
    return n;
}

/*
 * Build the CDAT of @gfd again, from the configuration of its DMPs, once it
 * has changed. Its CDAT Sequence is incremented.
 */
void cxl_gfd_update_cdat(CXLGFD *gfd)
{
    gfd->cdat.to_update = true;
    cxl_cdat_update(&gfd->cdat, &error_abort);
}

static void cxl_gfd_free_cdat_table(CDATSubHeader **cdat_table, int num,
                                    void *priv)
{
    int i;

    for (i = 0; i < num; i++) {
        g_free(cdat_table[i]);
    }
    g_free(cdat_table);
}

/*
 * The alert configuration of a GFD after a reset: the thresholds that QEMU
 * gives a Type 3 device (hw/mem/cxl_type3.c), no warning enabled
 */
static void cxl_gfd_reset_alert_config(CXLGFD *gfd)
{
    gfd->alert_config = (CXLAlertConfig) {
        .life_used_crit_alert_thresh = 75,
        .life_used_warn_thresh = 40,
        .over_temp_crit_alert_thresh = 35,
        .under_temp_crit_alert_thresh = 10,
        .over_temp_warn_thresh = 25,
        .under_temp_warn_thresh = 20,
    };
}

/*
 * The QoS controls of a GFD after a reset, the defaults of CXL r4.0 Table
 * 8-379, and no QoS Limit Fraction, its default (Table 8-382)
 */
static void cxl_gfd_reset_qos(CXLGFD *gfd)
{
    gfd->qos_ctl = (CXLGFDQoSControl) {
        .telemetry_ctl = 0,
        .egress_moderate_pct = 10,
        .egress_severe_pct = 25,
        .sample_interval = 8,
        .req_cmp_basis = { 0 },
        .completion_interval = 64,
    };
    memset(gfd->qos_limit, 0, sizeof(gfd->qos_limit));
}

/*
 * Whether the GDT entry @entry (CXL r4.0 Table 8-386) is one that Set GDT
 * Configuration stores, but for the DC Regions, which the FM may
 * reconfigure afterwards: reserved bits 0, and either invalid, with all
 * but its GDT Index 0, or valid, with an Intlv and a Gran that are not
 * reserved (Tables 7-84 and 7-85), a Way in the interleave set, and a
 * DPA range that is not empty and does not wrap.
 */
bool cxl_gfd_gdt_entry_valid(const uint8_t *entry)
{
    uint64_t dpa = ldq_le_p(entry + 0x0c), len = ldq_le_p(entry + 0x14);
    uint8_t intlv = entry[0x1c], gran = entry[0x1d];
    static const uint8_t zero[CXL_GFD_GDT_ENTRY_SIZE];

    if ((entry[0x01] & ~1) || (entry[0x02] & ~1) || entry[0x03] ||
        (ldq_le_p(entry + 0x04) & 0x3f) || (dpa & 0x3f) || (len & 0x3f) ||
        (intlv & 0xf0) || (gran & 0xf0) || entry[0x1f]) {
        return false;
    }
    if (!(entry[0x01] & 1)) {
        return !memcmp(entry + 1, zero, CXL_GFD_GDT_ENTRY_SIZE - 1);
    }

    return intlv <= 8 && gran <= 6 && entry[0x1e] < (1U << intlv) &&
        len && dpa + len > dpa;
}

/* No RPID holds GDT decoders */
static void cxl_gfd_reset_gdt(CXLGFD *gfd)
{
    int i;

    memset(gfd->gdt, 0, gfd->gdt_rpids * sizeof(*gfd->gdt));
    for (i = 0; i < gfd->gdt_rpids; i++) {
        gfd->gdt[i].rpid = CXL_PBR_PID_NONE;
    }
}

/*
 * Check the properties that size the Dynamic Capacity of @gfd, named
 * @name, against CXL r4.0 Table 8-353 and Section 7.7.2.3, and against the
 * default layout of its regions (see cxl_gfd_reset_dc())
 */
static bool cxl_gfd_check_props(CXLGFD *gfd, const char *name, Error **errp)
{
    /* Bits 5:0 and 63:52 of a Supported Block Size Mask shall be 0 */
    const uint64_t blk_mask_valid = MAKE_64BIT_MASK(6, 52 - 6);

    if (gfd->num_dmps < 1 || gfd->num_dmps > CXL_GFD_MAX_DMPS) {
        error_setg(errp, "GFD '%s': num-dmps must be 1 to %d", name,
                   CXL_GFD_MAX_DMPS);
        return false;
    }
    if (gfd->num_regions < 1 || gfd->num_regions > CXL_GFD_MAX_REGIONS) {
        error_setg(errp, "GFD '%s': num-regions must be 1 to %d", name,
                   CXL_GFD_MAX_REGIONS);
        return false;
    }
    if (gfd->num_grpids < 1 || gfd->num_grpids > CXL_GFD_MAX_GRPIDS) {
        error_setg(errp, "GFD '%s': num-grpids must be 1 to %d", name,
                   CXL_GFD_MAX_GRPIDS);
        return false;
    }
    if (gfd->dmp_blk_mask & ~blk_mask_valid ||
        !(gfd->dmp_blk_mask & CXL_GFD_CAPACITY_UNIT)) {
        error_setg(errp, "GFD '%s': dmp-block-size-mask must have bits 5:0 "
                   "and 63:52 clear, and bit 28 set: 256 MiB blocks", name);
        return false;
    }
    /* So that each half of a DMP is a multiple of 256 MB */
    if (!gfd->dmp_size || gfd->dmp_size > 1 * PiB ||
        !QEMU_IS_ALIGNED(gfd->dmp_size, 2 * CXL_GFD_CAPACITY_UNIT)) {
        error_setg(errp, "GFD '%s': dmp-size must be a multiple of 512 MiB, "
                   "up to 1 PiB", name);
        return false;
    }
    if (gfd->max_extents < 1 || gfd->max_extents > CXL_GFD_MAX_EXTENTS ||
        gfd->max_tags < 1 || gfd->max_tags > CXL_GFD_MAX_EXTENTS) {
        error_setg(errp, "GFD '%s': max-extents and max-tags must be 1 to "
                   "%d", name, CXL_GFD_MAX_EXTENTS);
        return false;
    }
    /*
     * A GDT slot for each of up to gdt-rpids RPIDs, of the 4K the GDT is
     * indexed by (CXL r4.0 Figure 7-31), PID FFFh being reserved, with "up
     * to 8 decoders per RPID" (Section 7.7.2.4)
     */
    if (gfd->gdt_rpids < 1 || gfd->gdt_rpids > CXL_PBR_PID_NONE) {
        error_setg(errp, "GFD '%s': gdt-rpids must be 1 to %d", name,
                   CXL_PBR_PID_NONE);
        return false;
    }
    if (gfd->gdt_per_rpid < 1 ||
        gfd->gdt_per_rpid > CXL_GFD_GDT_MAX_PER_RPID) {
        error_setg(errp, "GFD '%s': gdt-per-rpid must be 1 to %d", name,
                   CXL_GFD_GDT_MAX_PER_RPID);
        return false;
    }

    return true;
}

static void cxl_gfd_realize(DeviceState *dev, Error **errp)
{
    CXLGFD *gfd = CXL_GFD(dev);
    const char *name = object_get_canonical_path_component(OBJECT(dev));

    /* "GFD may be connected only to a PBR DSP" (CXL r4.0 Section 7.7.5) */
    if (!gfd->pbr) {
        error_setg(errp, "GFD '%s' must be connected to a PBR switch with "
                   "pbr-switch", name);
        return;
    }
    /* The Link Partner ID of a GFD is unique (Section 7.7.11.5.1) */
    if (gfd->sn == UI64_NULL) {
        error_setg(errp, "GFD '%s' must have a serial number with sn", name);
        return;
    }

    if (!cxl_gfd_check_props(gfd, name, errp)) {
        return;
    }

    /*
     * The ports of the switch are found when the machine is built, and a
     * port number used twice on a switch is an error then
     */
    if (!cxl_pbr_switch_add_gfd(gfd->pbr, gfd, errp)) {
        return;
    }

    gfd->ext = g_new0(CXLGFDExtent, gfd->max_extents);
    gfd->alloc = g_new0(CXLGFDAlloc, gfd->max_extents);
    gfd->gdt = g_new0(CXLGFDGDTSlot, gfd->gdt_rpids);
    cxl_gfd_reset_dc(gfd);
    cxl_gfd_reset_gdt(gfd);
    cxl_gfd_reset_alert_config(gfd);
    cxl_gfd_reset_qos(gfd);

    gfd->cdat.build_cdat_table = cxl_gfd_build_cdat_table;
    gfd->cdat.free_cdat_table = cxl_gfd_free_cdat_table;
    gfd->cdat.private = gfd;
    if (!cxl_cdat_init(&gfd->cdat, errp)) {
        cxl_pbr_switch_del_gfd(gfd->pbr, gfd);
        g_free(gfd->ext);
        g_free(gfd->alloc);
        g_free(gfd->gdt);
        return;
    }

    /*
     * The CCI that FMs reach over the GFD link, its FM Interface, and the
     * ingress of the GFD for these FMs, which all arrive by Fabric Crawl
     * Out, so that the FM using it is never known
     */
    cxl_initialize_gfd_fm_cci(&gfd->fm_cci, dev, CXL_PBR_FM_CCI_PAYLOAD_MAX);
    cxl_pbr_ingress_add(&gfd->comp, &gfd->fm_cci, CXL_PBR_PID_NONE,
                        &error_abort);
    /*
     * The CCI that hosts reach with Proxy GFD Management, its Host
     * Interface. Its requests come from hosts, not FMs: it is no ingress.
     */
    cxl_initialize_gfd_host_cci(&gfd->host_cci, dev,
                                CXL_PBR_FM_CCI_PAYLOAD_MAX);

    /*
     * The GFD is reset with the machine only: no guest sees it. Not being
     * on a bus, it must register for that itself.
     */
    qemu_register_resettable(OBJECT(dev));
}

static void cxl_gfd_unrealize(DeviceState *dev)
{
    CXLGFD *gfd = CXL_GFD(dev);

    qemu_unregister_resettable(OBJECT(dev));
    cxl_pbr_switch_del_gfd(gfd->pbr, gfd);
    cxl_pbr_ingress_del(&gfd->comp, &gfd->fm_cci);
    cxl_destroy_cci(&gfd->fm_cci);
    cxl_destroy_cci(&gfd->host_cci);
    cxl_cdat_release(&gfd->cdat);
    g_free(gfd->ext);
    g_free(gfd->alloc);
    g_free(gfd->gdt);
}

static void cxl_gfd_reset_hold(Object *obj, ResetType type)
{
    CXLGFD *gfd = CXL_GFD(obj);
    CXLGFDDMP dmp[CXL_GFD_MAX_DMPS];

    cxl_pbr_component_reset(&gfd->comp);
    /* The CDAT changes only if the DMPs do */
    memcpy(dmp, gfd->dmp, sizeof(dmp));
    cxl_gfd_reset_dc(gfd);
    if (memcmp(dmp, gfd->dmp, sizeof(dmp))) {
        cxl_gfd_update_cdat(gfd);
    }
    cxl_gfd_reset_gdt(gfd);
    cxl_gfd_reset_alert_config(gfd);
    cxl_gfd_reset_qos(gfd);
    gfd->mctp_event_int_policy = 0;
    /* Set Response Message Limit lasts until reset */
    gfd->fm_cci.payload_max = CXL_PBR_FM_CCI_PAYLOAD_MAX;
}

static void cxl_gfd_instance_init(Object *obj)
{
    cxl_pbr_component_init(&CXL_GFD(obj)->comp);
}

static CXLPBRComponentState *cxl_gfd_get_state(Object *obj)
{
    return &CXL_GFD(obj)->comp;
}

static CXLCCI *cxl_gfd_get_fm_cci(Object *obj)
{
    return &CXL_GFD(obj)->fm_cci;
}

/* Sent only once Set Response Message Limit has changed it */
static bool cxl_gfd_fm_cci_needed(void *opaque)
{
    CXLGFD *gfd = opaque;

    return gfd->fm_cci.payload_max != CXL_PBR_FM_CCI_PAYLOAD_MAX;
}

static int cxl_gfd_fm_cci_pre_save(void *opaque)
{
    CXLGFD *gfd = opaque;

    gfd->fm_cci_payload_max = gfd->fm_cci.payload_max;
    return 0;
}

/* A limit Set Response Message Limit may set: 2^8 to 2^10 bytes */
static int cxl_gfd_fm_cci_post_load(void *opaque, int version_id)
{
    CXLGFD *gfd = opaque;
    uint32_t max = gfd->fm_cci_payload_max;

    if (!is_power_of_2(max) || max < 256 || max > CXL_PBR_FM_CCI_PAYLOAD_MAX) {
        return -EINVAL;
    }
    gfd->fm_cci.payload_max = max;
    return 0;
}

static const VMStateDescription vmstate_cxl_gfd_fm_cci = {
    .name = TYPE_CXL_GFD "/fm-cci",
    .version_id = 1,
    .minimum_version_id = 1,
    .needed = cxl_gfd_fm_cci_needed,
    .pre_save = cxl_gfd_fm_cci_pre_save,
    .post_load = cxl_gfd_fm_cci_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32(fm_cci_payload_max, CXLGFD),
        VMSTATE_END_OF_LIST()
    },
};

static const VMStateDescription vmstate_cxl_gfd_dmp = {
    .name = TYPE_CXL_GFD "/dmp",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT64(base, CXLGFDDMP),
        VMSTATE_UINT64(decode_len, CXLGFDDMP),
        VMSTATE_UINT64(len, CXLGFDDMP),
        VMSTATE_UINT64(blk_size, CXLGFDDMP),
        VMSTATE_END_OF_LIST()
    },
};

static const VMStateDescription vmstate_cxl_gfd_region = {
    .name = TYPE_CXL_GFD "/region",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT64(base, CXLGFDRegion),
        VMSTATE_UINT64(decode_len, CXLGFDRegion),
        VMSTATE_UINT64(len, CXLGFDRegion),
        VMSTATE_UINT64(blk_size, CXLGFDRegion),
        VMSTATE_BOOL(sanitize_on_release, CXLGFDRegion),
        VMSTATE_END_OF_LIST()
    },
};

static const VMStateDescription vmstate_cxl_gfd_extent = {
    .name = TYPE_CXL_GFD "/extent",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT64(dpa, CXLGFDExtent),
        VMSTATE_UINT64(len, CXLGFDExtent),
        VMSTATE_UINT32(alloc, CXLGFDExtent),
        VMSTATE_END_OF_LIST()
    },
};

static const VMStateDescription vmstate_cxl_gfd_alloc = {
    .name = TYPE_CXL_GFD "/alloc",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_BOOL(valid, CXLGFDAlloc),
        VMSTATE_UINT8_ARRAY(tag, CXLGFDAlloc, 0x10),
        VMSTATE_UINT8(region, CXLGFDAlloc),
        VMSTATE_BOOL(fm_ref, CXLGFDAlloc),
        VMSTATE_UINT32(groups, CXLGFDAlloc),
        VMSTATE_END_OF_LIST()
    },
};

/*
 * Whether region @region of @gfd is as Set GFD DC Region Configuration
 * leaves a region: unavailable, with all its fields 0, or in one DMP, with
 * the block size of that DMP, its base and length blocks of it, and no
 * longer than its decode length (CXL r4.0 Section 7.7.2.3, Table 8-347)
 */
static bool cxl_gfd_region_valid(const CXLGFD *gfd, int region)
{
    const CXLGFDRegion *r = &gfd->region[region];
    int dmp;

    if (!r->decode_len) {
        return !r->base && !r->len && !r->blk_size;
    }
    if (region >= gfd->num_regions || !r->len || r->len > r->decode_len ||
        r->base + r->decode_len < r->base ||
        !QEMU_IS_ALIGNED(r->base, CXL_GFD_CAPACITY_UNIT) ||
        !QEMU_IS_ALIGNED(r->decode_len, CXL_GFD_CAPACITY_UNIT) ||
        !is_power_of_2(r->blk_size) ||
        !QEMU_IS_ALIGNED(r->base, r->blk_size) ||
        !QEMU_IS_ALIGNED(r->len, r->blk_size)) {
        return false;
    }
    dmp = cxl_gfd_region_dmp(gfd, region);

    return dmp >= 0 && r->blk_size == gfd->dmp[dmp].blk_size;
}

/*
 * Whether extent @i of @gfd is blocks of the region of its allocation,
 * after the extent before it, as extents are kept in DPA order
 */
static bool cxl_gfd_extent_valid(const CXLGFD *gfd, uint32_t i)
{
    const CXLGFDExtent *x = &gfd->ext[i];
    const CXLGFDRegion *r;

    if (x->alloc >= gfd->max_extents || !gfd->alloc[x->alloc].valid ||
        gfd->alloc[x->alloc].region >= gfd->num_regions) {
        return false;
    }
    r = &gfd->region[gfd->alloc[x->alloc].region];
    if (!x->len || !r->len || x->dpa < r->base || x->len > r->len ||
        x->dpa - r->base > r->len - x->len ||
        !QEMU_IS_ALIGNED(x->dpa, r->blk_size) ||
        !QEMU_IS_ALIGNED(x->len, r->blk_size)) {
        return false;
    }

    return !i || x->dpa >= gfd->ext[i - 1].dpa + gfd->ext[i - 1].len;
}

/*
 * The Dynamic Capacity state that came from the source must be that of a
 * GFD with the same properties, and as the commands that change it leave
 * it: DMPs and regions as Set GFD DMP and DC Region Configuration do,
 * every extent blocks of the region of its allocation, every allocation
 * with extents, access to its groups only. The CDAT is built from the
 * DMPs it brought.
 */
static int cxl_gfd_dc_post_load(void *opaque, int version_id)
{
    CXLGFD *gfd = opaque;
    uint32_t i, j;

    for (i = 0; i < gfd->num_dmps; i++) {
        const CXLGFDDMP *d = &gfd->dmp[i];

        if (!is_power_of_2(d->blk_size) ||
            d->base + d->decode_len < d->base) {
            return -EINVAL;
        }
    }
    for (i = 0; i < CXL_GFD_MAX_REGIONS; i++) {
        if (!cxl_gfd_region_valid(gfd, i)) {
            return -EINVAL;
        }
    }
    if (gfd->nr_extents > gfd->max_extents) {
        return -EINVAL;
    }
    for (i = 0; i < gfd->nr_extents; i++) {
        if (!cxl_gfd_extent_valid(gfd, i)) {
            return -EINVAL;
        }
    }
    for (i = 0; i < gfd->max_extents; i++) {
        if (!gfd->alloc[i].valid) {
            continue;
        }
        if (gfd->alloc[i].groups & ~MAKE_64BIT_MASK(0, gfd->num_grpids)) {
            return -EINVAL;
        }
        for (j = 0; j < gfd->nr_extents; j++) {
            if (gfd->ext[j].alloc == i) {
                break;
            }
        }
        if (j == gfd->nr_extents) {
            return -EINVAL;
        }
    }
    for (i = 0; i < CXL_GFD_SAT_ENTRIES; i++) {
        if (gfd->sat[i] & ~MAKE_64BIT_MASK(0, gfd->num_grpids)) {
            return -EINVAL;
        }
    }

    cxl_gfd_update_cdat(gfd);
    return 0;
}

static const VMStateDescription vmstate_cxl_gfd_dc = {
    .name = TYPE_CXL_GFD "/dc",
    .version_id = 1,
    .minimum_version_id = 1,
    .post_load = cxl_gfd_dc_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_STRUCT_ARRAY(dmp, CXLGFD, CXL_GFD_MAX_DMPS, 1,
                             vmstate_cxl_gfd_dmp, CXLGFDDMP),
        VMSTATE_STRUCT_ARRAY(region, CXLGFD, CXL_GFD_MAX_REGIONS, 1,
                             vmstate_cxl_gfd_region, CXLGFDRegion),
        VMSTATE_UINT32(nr_extents, CXLGFD),
        VMSTATE_STRUCT_VARRAY_POINTER_UINT32(ext, CXLGFD, max_extents,
                                             vmstate_cxl_gfd_extent,
                                             CXLGFDExtent),
        VMSTATE_STRUCT_VARRAY_POINTER_UINT32(alloc, CXLGFD, max_extents,
                                             vmstate_cxl_gfd_alloc,
                                             CXLGFDAlloc),
        VMSTATE_UINT32_ARRAY(grp_gen, CXLGFD, CXL_GFD_MAX_GRPIDS),
        VMSTATE_UINT32(tags_gen, CXLGFD),
        VMSTATE_UINT32_ARRAY(sat, CXLGFD, CXL_GFD_SAT_ENTRIES),
        VMSTATE_END_OF_LIST()
    },
};

/* VMSTATE_UINT16 accesses the 16-bit fields of the packed CXLAlertConfig */
QEMU_BUILD_BUG_ON(offsetof(CXLGFD, alert_config) % 2 ||
                  offsetof(CXLAlertConfig, over_temp_crit_alert_thresh) % 2);

static const VMStateDescription vmstate_cxl_alert_config = {
    .name = TYPE_CXL_GFD "/alert-config",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT8(valid_alerts, CXLAlertConfig),
        VMSTATE_UINT8(enable_alerts, CXLAlertConfig),
        VMSTATE_UINT8(life_used_crit_alert_thresh, CXLAlertConfig),
        VMSTATE_UINT8(life_used_warn_thresh, CXLAlertConfig),
        VMSTATE_UINT16(over_temp_crit_alert_thresh, CXLAlertConfig),
        VMSTATE_UINT16(under_temp_crit_alert_thresh, CXLAlertConfig),
        VMSTATE_UINT16(over_temp_warn_thresh, CXLAlertConfig),
        VMSTATE_UINT16(under_temp_warn_thresh, CXLAlertConfig),
        VMSTATE_UINT16(cor_vmem_err_warn_thresh, CXLAlertConfig),
        VMSTATE_UINT16(cor_pmem_err_warn_thresh, CXLAlertConfig),
        VMSTATE_END_OF_LIST()
    },
};

static const VMStateDescription vmstate_cxl_gfd_health = {
    .name = TYPE_CXL_GFD "/health",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_STRUCT(alert_config, CXLGFD, 1, vmstate_cxl_alert_config,
                       CXLAlertConfig),
        VMSTATE_END_OF_LIST()
    },
};

static const VMStateDescription vmstate_cxl_gfd_qos = {
    .name = TYPE_CXL_GFD "/qos",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT8(qos_ctl.telemetry_ctl, CXLGFD),
        VMSTATE_UINT8(qos_ctl.egress_moderate_pct, CXLGFD),
        VMSTATE_UINT8(qos_ctl.egress_severe_pct, CXLGFD),
        VMSTATE_UINT8(qos_ctl.sample_interval, CXLGFD),
        VMSTATE_UINT8_ARRAY(qos_ctl.req_cmp_basis, CXLGFD, 2),
        VMSTATE_UINT8(qos_ctl.completion_interval, CXLGFD),
        VMSTATE_UINT8_ARRAY(qos_limit, CXLGFD, CXL_GFD_SAT_ENTRIES),
        VMSTATE_END_OF_LIST()
    },
};

static const VMStateDescription vmstate_cxl_gfd_events = {
    .name = TYPE_CXL_GFD "/events",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT16(mctp_event_int_policy, CXLGFD),
        VMSTATE_END_OF_LIST()
    },
};

static const VMStateDescription vmstate_cxl_gfd_gdt_slot = {
    .name = TYPE_CXL_GFD "/gdt-slot",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT16(rpid, CXLGFDGDTSlot),
        VMSTATE_UINT8_ARRAY(entries, CXLGFDGDTSlot,
                            CXL_GFD_GDT_MAX_PER_RPID * CXL_GFD_GDT_ENTRY_SIZE),
        VMSTATE_END_OF_LIST()
    },
};

/* Sent only once an RPID holds GDT decoders */
static bool cxl_gfd_gdt_needed(void *opaque)
{
    CXLGFD *gfd = opaque;
    int i;

    for (i = 0; i < gfd->gdt_rpids; i++) {
        if (gfd->gdt[i].rpid != CXL_PBR_PID_NONE) {
            return true;
        }
    }
    return false;
}

/*
 * The GDT must be one that Set GDT Configuration leaves: a slot is free,
 * with all its entries 0, or holds the decoders of one RPID, which no
 * other slot holds, at least one of them valid, each entry with its own
 * GDT Index, and as cxl_gfd_gdt_entry_valid() says, and none past
 * gdt-per-rpid. Their DPA ranges are not checked against the DC Regions,
 * which the FM may have reconfigured since, but none has Coh set: no DMP
 * of a GFD has hardware coherency (see cxl_gfd_dmp_flags()), so Set GDT
 * Configuration never stores it.
 */
static int cxl_gfd_gdt_post_load(void *opaque, int version_id)
{
    CXLGFD *gfd = opaque;
    static const uint8_t zero[CXL_GFD_GDT_ENTRY_SIZE];
    int i, j;

    for (i = 0; i < gfd->gdt_rpids; i++) {
        const CXLGFDGDTSlot *slot = &gfd->gdt[i];
        bool valid = false;

        if (slot->rpid == CXL_PBR_PID_NONE) {
            for (j = 0; j < CXL_GFD_GDT_MAX_PER_RPID; j++) {
                if (memcmp(slot->entries + j * CXL_GFD_GDT_ENTRY_SIZE, zero,
                           CXL_GFD_GDT_ENTRY_SIZE)) {
                    return -EINVAL;
                }
            }
            continue;
        }
        if (slot->rpid > CXL_PBR_PID_MASK) {
            return -EINVAL;
        }
        for (j = 0; j < i; j++) {
            if (gfd->gdt[j].rpid == slot->rpid) {
                return -EINVAL;
            }
        }
        for (j = 0; j < CXL_GFD_GDT_MAX_PER_RPID; j++) {
            const uint8_t *e = slot->entries + j * CXL_GFD_GDT_ENTRY_SIZE;

            if (j >= gfd->gdt_per_rpid) {
                if (memcmp(e, zero, CXL_GFD_GDT_ENTRY_SIZE)) {
                    return -EINVAL;
                }
                continue;
            }
            if (e[0] != j || !cxl_gfd_gdt_entry_valid(e) || (e[2] & 1)) {
                return -EINVAL;
            }
            valid |= e[1] & 1;
        }
        if (!valid) {
            return -EINVAL;
        }
    }

    return 0;
}

static const VMStateDescription vmstate_cxl_gfd_gdt = {
    .name = TYPE_CXL_GFD "/gdt",
    .version_id = 1,
    .minimum_version_id = 1,
    .needed = cxl_gfd_gdt_needed,
    .post_load = cxl_gfd_gdt_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT16_EQUAL(gdt_rpids, CXLGFD),
        VMSTATE_UINT8_EQUAL(gdt_per_rpid, CXLGFD),
        VMSTATE_STRUCT_VARRAY_POINTER_UINT16(gdt, CXLGFD, gdt_rpids,
                                             vmstate_cxl_gfd_gdt_slot,
                                             CXLGFDGDTSlot),
        VMSTATE_END_OF_LIST()
    },
};

static const VMStateDescription vmstate_cxl_gfd = {
    .name = TYPE_CXL_GFD,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_STRUCT(comp, CXLGFD, 1, vmstate_cxl_pbr_component,
                       CXLPBRComponentState),
        VMSTATE_END_OF_LIST()
    },
    .subsections = (const VMStateDescription * const []) {
        &vmstate_cxl_gfd_fm_cci,
        &vmstate_cxl_gfd_dc,
        &vmstate_cxl_gfd_health,
        &vmstate_cxl_gfd_qos,
        &vmstate_cxl_gfd_events,
        &vmstate_cxl_gfd_gdt,
        NULL
    },
};

static const Property cxl_gfd_props[] = {
    DEFINE_PROP_LINK("pbr-switch", CXLGFD, pbr, TYPE_CXL_PBR_SWITCH,
                     CXLPBRSwitch *),
    DEFINE_PROP_UINT8("pbr-port", CXLGFD, pbr_port, 0),
    DEFINE_PROP_UINT64("sn", CXLGFD, sn, UI64_NULL),
    /*
     * The IDs of the upstream port of a switch (hw/pci-bridge/
     * cxl_upstream.c), but for the Device ID, so that the Link Partner ID
     * of a GFD tells it from a switch with the same serial number
     */
    DEFINE_PROP_UINT16("vid", CXLGFD, vid, 0x19e5),
    DEFINE_PROP_UINT16("did", CXLGFD, did, 0xa129),
    /*
     * The media and Dynamic Capacity resources of the GFD (CXL r4.0 Table
     * 8-353): two DMPs of 4 GiB, with blocks of 64 MiB to 1 GiB ("DC Block
     * Size of 64 MB and up", Table 7-82), three regions, 31 Memory Groups,
     * 64 extents and 16 tags
     */
    DEFINE_PROP_UINT8("num-dmps", CXLGFD, num_dmps, 2),
    DEFINE_PROP_SIZE("dmp-size", CXLGFD, dmp_size, 4 * GiB),
    DEFINE_PROP_UINT64("dmp-block-size-mask", CXLGFD, dmp_blk_mask,
                       0x7c000000),
    DEFINE_PROP_UINT8("num-regions", CXLGFD, num_regions, 3),
    DEFINE_PROP_UINT16("num-grpids", CXLGFD, num_grpids, CXL_GFD_MAX_GRPIDS),
    DEFINE_PROP_UINT32("max-extents", CXLGFD, max_extents, 64),
    DEFINE_PROP_UINT32("max-tags", CXLGFD, max_tags, 16),
    /*
     * The GDT (CXL r4.0 Section 7.7.2.4): GDT decoders for 16 RPIDs at
     * once, 8 each, all that an RPID may have
     */
    DEFINE_PROP_UINT16("gdt-rpids", CXLGFD, gdt_rpids, 16),
    DEFINE_PROP_UINT8("gdt-per-rpid", CXLGFD, gdt_per_rpid,
                      CXL_GFD_GDT_MAX_PER_RPID),
};

static void cxl_gfd_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);
    ResettableClass *rc = RESETTABLE_CLASS(oc);
    CXLPBRComponentClass *pc = CXL_PBR_COMPONENT_CLASS(oc);

    dc->desc = "CXL G-FAM Device";
    dc->realize = cxl_gfd_realize;
    dc->unrealize = cxl_gfd_unrealize;
    dc->vmsd = &vmstate_cxl_gfd;
    /* The ports of the PBR switch are found when the machine is built */
    dc->hotpluggable = false;
    set_bit(DEVICE_CATEGORY_STORAGE, dc->categories);
    device_class_set_props(dc, cxl_gfd_props);
    rc->phases.hold = cxl_gfd_reset_hold;
    pc->get_state = cxl_gfd_get_state;
    pc->get_fm_cci = cxl_gfd_get_fm_cci;
}

static const TypeInfo cxl_gfd_info = {
    .name = TYPE_CXL_GFD,
    .parent = TYPE_DEVICE,
    .instance_size = sizeof(CXLGFD),
    .instance_init = cxl_gfd_instance_init,
    .class_init = cxl_gfd_class_init,
    .interfaces = (const InterfaceInfo[]) {
        { TYPE_CXL_PBR_COMPONENT },
        { }
    },
};

static void cxl_gfd_register_types(void)
{
    type_register_static(&cxl_gfd_info);
}

type_init(cxl_gfd_register_types)
