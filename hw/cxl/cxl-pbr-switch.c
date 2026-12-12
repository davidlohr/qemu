/*
 * CXL Port-Based Routing (PBR) switch
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * The device holds the state of a PBR switch as a whole. The ports of the
 * switch and its Switch Mailbox CCIs are devices of their own, which
 * refer to it, so it sits on no bus.
 */

#include "qemu/osdep.h"
#include "qapi/error.h"
#include "qemu/module.h"
#include "migration/vmstate.h"
#include "hw/core/qdev-properties.h"
#include "hw/pci/pci_bridge.h"
#include "hw/cxl/cxl.h"
#include "hw/cxl/cxl_pbr.h"
#include "system/reset.h"

#define UI64_NULL (~0ULL)

/*
 * Check that @usp may be an upstream port of the PBR switch @s: a PBR USP
 * may be connected only to a host root port (CXL r4.0 Section 7.7.5).
 * Only one VCS is modeled, so the switch has a single upstream port.
 */
bool cxl_pbr_switch_check_usp(CXLPBRSwitch *s, PCIDevice *usp, Error **errp)
{
    PCIDevice *parent = pci_bridge_get_device(pci_get_bus(usp));

    if (s->usp && s->usp != usp) {
        error_setg(errp, "PBR switch '%s' already has upstream port '%s', "
                   "and more than one VCS is not supported",
                   object_get_canonical_path_component(OBJECT(s)),
                   object_get_canonical_path_component(OBJECT(s->usp)));
        return false;
    }
    if (!parent || !object_dynamic_cast(OBJECT(parent), TYPE_CXL_ROOT_PORT)) {
        error_setg(errp, "'%s', an upstream port of PBR switch '%s', must be "
                   "connected to a %s",
                   object_get_canonical_path_component(OBJECT(usp)),
                   object_get_canonical_path_component(OBJECT(s)),
                   TYPE_CXL_ROOT_PORT);
        return false;
    }

    return true;
}

static CXLPBRComponentState *cxl_pbr_switch_get_state(Object *obj)
{
    return &CXL_PBR_SWITCH(obj)->comp;
}

static void cxl_pbr_switch_realize(DeviceState *dev, Error **errp)
{
    /*
     * The switch is reset with the machine only: the guest resetting the
     * ports or the devices below them leaves FM ownership and PIDs alone.
     * Not being on a bus, it must register for that itself.
     */
    qemu_register_resettable(OBJECT(dev));
}

static void cxl_pbr_switch_unrealize(DeviceState *dev)
{
    qemu_unregister_resettable(OBJECT(dev));
}

static void cxl_pbr_switch_reset_hold(Object *obj, ResetType type)
{
    cxl_pbr_component_reset(&CXL_PBR_SWITCH(obj)->comp);
}

static void cxl_pbr_switch_instance_init(Object *obj)
{
    cxl_pbr_component_init(&CXL_PBR_SWITCH(obj)->comp);
}

static const VMStateDescription vmstate_cxl_pbr_switch = {
    .name = TYPE_CXL_PBR_SWITCH,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_STRUCT(comp, CXLPBRSwitch, 1, vmstate_cxl_pbr_component,
                       CXLPBRComponentState),
        VMSTATE_END_OF_LIST()
    },
};

static const Property cxl_pbr_switch_props[] = {
    DEFINE_PROP_UINT64("sn", CXLPBRSwitch, sn, UI64_NULL),
};

static void cxl_pbr_switch_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);
    ResettableClass *rc = RESETTABLE_CLASS(oc);
    CXLPBRComponentClass *pc = CXL_PBR_COMPONENT_CLASS(oc);

    dc->desc = "CXL PBR Switch";
    dc->realize = cxl_pbr_switch_realize;
    dc->unrealize = cxl_pbr_switch_unrealize;
    dc->vmsd = &vmstate_cxl_pbr_switch;
    dc->hotpluggable = false;
    set_bit(DEVICE_CATEGORY_BRIDGE, dc->categories);
    device_class_set_props(dc, cxl_pbr_switch_props);
    rc->phases.hold = cxl_pbr_switch_reset_hold;
    pc->get_state = cxl_pbr_switch_get_state;
}

static const TypeInfo cxl_pbr_switch_info = {
    .name = TYPE_CXL_PBR_SWITCH,
    .parent = TYPE_DEVICE,
    .instance_size = sizeof(CXLPBRSwitch),
    .instance_init = cxl_pbr_switch_instance_init,
    .class_init = cxl_pbr_switch_class_init,
    .interfaces = (const InterfaceInfo[]) {
        { TYPE_CXL_PBR_COMPONENT },
        { }
    },
};

static void cxl_pbr_switch_register_types(void)
{
    type_register_static(&cxl_pbr_switch_info);
}

type_init(cxl_pbr_switch_register_types)
