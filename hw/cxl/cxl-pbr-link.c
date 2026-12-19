/*
 * CXL Port-Based Routing (PBR) link
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * A PBR link between two PBR switches, an Inter-Switch Link (ISL). Its
 * ends are Fabric Ports of the switches, which are no PCI devices (CXL
 * r4.0 Section 7.7.11.6), so it sits on no bus.
 */

#include "qemu/osdep.h"
#include "qapi/error.h"
#include "qemu/module.h"
#include "hw/core/qdev-properties.h"
#include "hw/cxl/cxl_pbr.h"

static void cxl_pbr_link_realize(DeviceState *dev, Error **errp)
{
    CXLPBRLink *link = CXL_PBR_LINK(dev);
    const char *name = object_get_canonical_path_component(OBJECT(dev));

    if (!link->a || !link->b) {
        error_setg(errp, "PBR link '%s' must have both ends set", name);
        return;
    }
    /*
     * "PBR FPort may be connected only to a PBR FPort of a different PBR
     * switch" (CXL r4.0 Section 7.7.5)
     */
    if (link->a == link->b) {
        error_setg(errp, "PBR link '%s' must link two different PBR "
                   "switches", name);
        return;
    }

    /*
     * The ports of the switches are found once the machine is built, and
     * a port number used twice on a switch is an error then.
     */
    if (!cxl_pbr_switch_add_link(link->a, link, errp)) {
        return;
    }
    if (!cxl_pbr_switch_add_link(link->b, link, errp)) {
        cxl_pbr_switch_del_link(link->a, link);
        return;
    }
}

static void cxl_pbr_link_unrealize(DeviceState *dev)
{
    CXLPBRLink *link = CXL_PBR_LINK(dev);

    cxl_pbr_switch_del_link(link->a, link);
    cxl_pbr_switch_del_link(link->b, link);
}

static const Property cxl_pbr_link_props[] = {
    DEFINE_PROP_LINK("a", CXLPBRLink, a, TYPE_CXL_PBR_SWITCH,
                     CXLPBRSwitch *),
    DEFINE_PROP_UINT8("a-port", CXLPBRLink, a_port, 0),
    DEFINE_PROP_LINK("b", CXLPBRLink, b, TYPE_CXL_PBR_SWITCH,
                     CXLPBRSwitch *),
    DEFINE_PROP_UINT8("b-port", CXLPBRLink, b_port, 0),
};

static void cxl_pbr_link_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);

    dc->desc = "CXL PBR Link";
    dc->realize = cxl_pbr_link_realize;
    dc->unrealize = cxl_pbr_link_unrealize;
    /* The link has no state of its own: it is part of the topology */
    dc->hotpluggable = false;
    set_bit(DEVICE_CATEGORY_BRIDGE, dc->categories);
    device_class_set_props(dc, cxl_pbr_link_props);
}

static const TypeInfo cxl_pbr_link_info = {
    .name = TYPE_CXL_PBR_LINK,
    .parent = TYPE_DEVICE,
    .instance_size = sizeof(CXLPBRLink),
    .class_init = cxl_pbr_link_class_init,
};

static void cxl_pbr_link_register_types(void)
{
    type_register_static(&cxl_pbr_link_info);
}

type_init(cxl_pbr_link_register_types)
