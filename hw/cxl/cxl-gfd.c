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
#include "migration/vmstate.h"
#include "hw/core/qdev-properties.h"
#include "hw/cxl/cxl.h"
#include "hw/cxl/cxl_gfd.h"
#include "system/reset.h"

#define UI64_NULL (~0ULL)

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
