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
 * Build the CDAT structures of the GFD: "GFDs are responsible for
 * providing CDAT information covering their own characteristics" (CXL r4.0
 * Section 7.7.12.4.2). For each DMP, a DSMAS, with the DMP index as its
 * DSMAD Handle and the DPA range of the DMP, Dynamic Capacity, as all of
 * the memory of a GFD is, NV if it is persistent memory, and the four
 * DSLBIS that QEMU gives the memory of a Type 3 device. A GFD
 * has no EFI memory type for a host to use: G-FAM is mapped by the GAE of
 * each host (Section 7.7.2.4), so there is no DSEMTS.
 */
static int cxl_gfd_build_cdat_table(CDATSubHeader ***cdat_table, void *priv)
{
    CDATSubHeader **table;
    int dmp, i, n = 0;

    table = g_new0(CDATSubHeader *, CXL_GFD_NUM_DMPS * CXL_GFD_CDAT_PER_DMP);
    for (dmp = 0; dmp < CXL_GFD_NUM_DMPS; dmp++) {
        CDATDsmas *dsmas = g_new0(CDATDsmas, 1);

        *dsmas = (CDATDsmas) {
            .header = {
                .type = CDAT_TYPE_DSMAS,
                .length = sizeof(*dsmas),
            },
            .DSMADhandle = dmp,
            /* DMP0 is DRAM, DMP1 persistent memory */
            .flags = CDAT_DSMAS_FLAG_DYNAMIC_CAP |
                     (dmp ? CDAT_DSMAS_FLAG_NV : 0),
            .DPA_base = dmp * CXL_GFD_DMP_SIZE,
            .DPA_length = CXL_GFD_DMP_SIZE,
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

static void cxl_gfd_free_cdat_table(CDATSubHeader **cdat_table, int num,
                                    void *priv)
{
    int i;

    for (i = 0; i < num; i++) {
        g_free(cdat_table[i]);
    }
    g_free(cdat_table);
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

    /*
     * The ports of the switch are found when the machine is built, and a
     * port number used twice on a switch is an error then
     */
    if (!cxl_pbr_switch_add_gfd(gfd->pbr, gfd, errp)) {
        return;
    }

    gfd->cdat.build_cdat_table = cxl_gfd_build_cdat_table;
    gfd->cdat.free_cdat_table = cxl_gfd_free_cdat_table;
    gfd->cdat.private = gfd;
    if (!cxl_cdat_init(&gfd->cdat, errp)) {
        cxl_pbr_switch_del_gfd(gfd->pbr, gfd);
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
    cxl_cdat_release(&gfd->cdat);
}

static void cxl_gfd_reset_hold(Object *obj, ResetType type)
{
    CXLGFD *gfd = CXL_GFD(obj);

    cxl_pbr_component_reset(&gfd->comp);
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
