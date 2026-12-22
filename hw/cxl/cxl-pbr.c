/*
 * CXL Port-Based Routing (PBR) components
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qapi/error.h"
#include "migration/vmstate.h"
#include "hw/cxl/cxl_pbr.h"
#include "hw/pci-bridge/cxl_upstream_port.h"

CXLPBRComponentState *cxl_pbr_get_state(Object *obj)
{
    CXLPBRComponentClass *k;

    if (!obj || !object_dynamic_cast(obj, TYPE_CXL_PBR_COMPONENT)) {
        return NULL;
    }
    k = CXL_PBR_COMPONENT_GET_CLASS(obj);

    return k->get_state(obj);
}

/* The MCTP-based CCI of the PBR component @obj, NULL if it has none */
CXLCCI *cxl_pbr_get_fm_cci(Object *obj)
{
    CXLPBRComponentClass *k;

    if (!obj || !object_dynamic_cast(obj, TYPE_CXL_PBR_COMPONENT)) {
        return NULL;
    }
    k = CXL_PBR_COMPONENT_GET_CLASS(obj);

    return k->get_fm_cci ? k->get_fm_cci(obj) : NULL;
}

/*
 * The state of the PBR component hosting @cci, or NULL if the device
 * hosting it is not a PBR component. The CCI of a Switch Mailbox CCI
 * function is hosted by the upstream port it targets, whose PBR switch,
 * if any, is the component.
 */
CXLPBRComponentState *cxl_pbr_state_from_cci(CXLCCI *cci)
{
    Object *obj = OBJECT(cci->d);

    if (object_dynamic_cast(obj, TYPE_CXL_USP)) {
        obj = OBJECT(CXL_USP(obj)->pbr);
    }

    return cxl_pbr_get_state(obj);
}

static void cxl_pbr_fm_reg_clear(CXLPBRFMReg *reg)
{
    reg->pid = CXL_PBR_PID_NONE;
    memset(&reg->uuid, 0, sizeof(reg->uuid));
}

/* Called once, before any CCI is added */
void cxl_pbr_component_init(CXLPBRComponentState *s)
{
    memset(s, 0, sizeof(*s));
    cxl_pbr_component_reset(s);
}

/*
 * No PID assigned and no FM registered. The CCIs stay added, and the FM
 * using each of them is forgotten unless it was preset.
 */
void cxl_pbr_component_reset(CXLPBRComponentState *s)
{
    int i;

    s->pid = CXL_PBR_PID_NONE;
    cxl_pbr_fm_reg_clear(&s->primary);
    cxl_pbr_fm_reg_clear(&s->secondary);
    for (i = 0; i < s->num_ingress; i++) {
        s->ingress[i].fm_pid = s->ingress[i].preset;
    }
}

/* Index of @cci in the ingress table, -1 if not added */
static int cxl_pbr_ingress_find(const CXLPBRComponentState *s,
                                const CXLCCI *cci)
{
    int i;

    for (i = 0; i < s->num_ingress; i++) {
        if (s->ingress[i].cci == cci) {
            return i;
        }
    }

    return -1;
}

/*
 * Add @cci as a CCI through which requests reach the component directly.
 * @preset is the PID of the FM taken to use it after reset, or
 * CXL_PBR_PID_NONE.
 */
bool cxl_pbr_ingress_add(CXLPBRComponentState *s, CXLCCI *cci,
                         uint16_t preset, Error **errp)
{
    CXLPBRIngress *in;

    if (preset > CXL_PBR_PID_MASK) {
        error_setg(errp, "FM PID 0x%x is not a 12-bit PID", preset);
        return false;
    }
    if (cxl_pbr_ingress_find(s, cci) >= 0) {
        error_setg(errp, "CCI already added to the PBR component");
        return false;
    }
    if (s->num_ingress == CXL_PBR_MAX_INGRESS) {
        error_setg(errp, "PBR component has more than %d CCIs",
                   CXL_PBR_MAX_INGRESS);
        return false;
    }

    in = &s->ingress[s->num_ingress++];
    in->cci = cci;
    in->preset = preset;
    in->fm_pid = preset;

    return true;
}

/*
 * Remove @cci, whose device is being unplugged, keeping the order of the
 * others. Nothing to do if it was not added.
 */
void cxl_pbr_ingress_del(CXLPBRComponentState *s, const CXLCCI *cci)
{
    int i = cxl_pbr_ingress_find(s, cci);

    if (i < 0) {
        return;
    }
    memmove(&s->ingress[i], &s->ingress[i + 1],
            (s->num_ingress - i - 1) * sizeof(s->ingress[0]));
    s->num_ingress--;
    memset(&s->ingress[s->num_ingress], 0, sizeof(s->ingress[0]));
}

/* PID of the FM using @cci, CXL_PBR_PID_NONE if unknown */
uint16_t cxl_pbr_ingress_lookup(const CXLPBRComponentState *s,
                                const CXLCCI *cci)
{
    int i = cxl_pbr_ingress_find(s, cci);

    return i < 0 ? CXL_PBR_PID_NONE : s->ingress[i].fm_pid;
}

/* Record that the FM with PID @fm_pid uses @cci */
void cxl_pbr_ingress_set_fm(CXLPBRComponentState *s, const CXLCCI *cci,
                            uint16_t fm_pid)
{
    int i = cxl_pbr_ingress_find(s, cci);

    if (i >= 0) {
        s->ingress[i].fm_pid = fm_pid;
    }
}

/*
 * PID of the FM that sent the request being processed on @cci,
 * CXL_PBR_PID_NONE if unknown.
 *
 * A request forwarded to @cci by a tunnelling command, such as Fabric
 * Crawl Out, comes from the FM that sent the tunnelling command, whose
 * PID the forwarder gives in place of the SPID that a request over a PBR
 * link carries (CXL r4.0 Section 7.7.11.6). The spec does not say whether
 * that SPID is the PID of the FM or of the forwarding switch: it is the
 * FM's, which consumes a PID (Section 7.7.6.5), so that the component
 * tells its primary FM from others (PBR design, section 17, S20).
 *
 * Any other request comes from the FM using @cci, as does a forwarded
 * request whose forwarder did not know its FM, rather than from no FM.
 */
uint16_t cxl_pbr_requester(const CXLPBRComponentState *s, const CXLCCI *cci)
{
    if (cci->pbr_forwarded && cci->pbr_spid != CXL_PBR_PID_NONE) {
        return cci->pbr_spid;
    }
    return cxl_pbr_ingress_lookup(s, cci);
}

/*
 * PID of the FM that sent the request being processed on @cci, for a
 * tunnelling command to forward with the request it carries, whether
 * @cci is a CCI of a PBR component or not. CXL_PBR_PID_NONE if unknown.
 */
uint16_t cxl_pbr_cci_requester(CXLCCI *cci)
{
    CXLPBRComponentState *s = cxl_pbr_state_from_cci(cci);

    if (s) {
        return cxl_pbr_requester(s, cci);
    }
    return cci->pbr_forwarded ? cci->pbr_spid : CXL_PBR_PID_NONE;
}

/*
 * Whether @req is the registered primary FM. Never true when no primary
 * FM is registered, even if @req is CXL_PBR_PID_NONE.
 */
bool cxl_pbr_is_primary(const CXLPBRComponentState *s, uint16_t req)
{
    return s->primary.pid != CXL_PBR_PID_NONE && req == s->primary.pid;
}

/* As cxl_pbr_is_primary(), for the secondary FM */
bool cxl_pbr_is_secondary(const CXLPBRComponentState *s, uint16_t req)
{
    return s->secondary.pid != CXL_PBR_PID_NONE && req == s->secondary.pid;
}

/*
 * Whether command @set:@cmd is accepted from an FM that is not registered
 * as the primary FM. CXL r4.0 Section 7.7.12.2: "A PBR device shall accept
 * only the following commands from an FM that is not registered as the
 * primary FM: Identify, Get Supported Logs, Get Log, Identify PBR
 * Component, Claim Ownership. All other commands shall fail with
 * Unsupported Request."
 */
bool cxl_pbr_cmd_allowed_unowned(uint8_t set, uint8_t cmd)
{
    switch (set << 8 | cmd) {
    case 0x0001: /* Identify */
    case 0x0400: /* Get Supported Logs */
    case 0x0401: /* Get Log */
    case 0x0700: /* Identify PBR Component */
    case 0x0701: /* Claim Ownership */
        return true;
    default:
        return false;
    }
}

/*
 * Whether command @set:@cmd is one that a host sends to its GAE: those of
 * the GAE Command Set, "used by a host" (CXL r4.0 Section 7.7.14), and
 * Get and Set GAM Buffer, "supported only by GAEs" (Sections 8.2.10.2.11
 * and 8.2.10.2.12)
 */
static bool cxl_gae_cmd(uint8_t set, uint8_t cmd)
{
    return set == 0x58 || (set << 8 | cmd) == 0x0109 ||
        (set << 8 | cmd) == 0x010a;
}

/*
 * Whether command @set:@cmd is accepted on @cci from an FM that is not
 * registered as the primary FM: those of cxl_pbr_cmd_allowed_unowned(),
 * and, on a CCI of an upstream port whose VCS has a GAE, the commands of
 * the GAE. CXL r4.0 Section 7.7.12.2 restricts the commands "from an FM",
 * and these come from the host, to which the primary FM of the switch is
 * no concern: a host could not use its GAE otherwise, unless its mailbox
 * were the one the primary FM claimed the switch through.
 */
bool cxl_pbr_cmd_allowed_restricted(CXLCCI *cci, uint8_t set, uint8_t cmd)
{
    return cxl_pbr_cmd_allowed_unowned(set, cmd) ||
        (cxl_gae_cmd(set, cmd) && cxl_gae_from_cci(cci));
}

/*
 * Whether requests on @cci come from an FM that is not registered as the
 * primary FM of a PBR component, which then accepts only the commands of
 * cxl_pbr_cmd_allowed_restricted() (CXL r4.0 Section 7.7.12.2). Never for
 * a CCI of a component that is not a PBR component, nor for the Host
 * Interface of a GFD: its requests come from hosts, not FMs, and the spec
 * does not say that the primary FM restricts them, which would leave the
 * hosts with no use of the Host Interface.
 */
bool cxl_pbr_cci_restricted(CXLCCI *cci)
{
    CXLPBRComponentState *s = cxl_pbr_state_from_cci(cci);

    if (cci->pbr_host_interface) {
        return false;
    }
    return s && !cxl_pbr_is_primary(s, cxl_pbr_requester(s, cci));
}

static const VMStateDescription vmstate_cxl_pbr_fm_reg = {
    .name = "cxl-pbr-fm-reg",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT16(pid, CXLPBRFMReg),
        VMSTATE_UINT8_ARRAY(uuid.data, CXLPBRFMReg, sizeof(QemuUUID)),
        VMSTATE_END_OF_LIST()
    },
};

static const VMStateDescription vmstate_cxl_pbr_ingress = {
    .name = "cxl-pbr-ingress",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT16(fm_pid, CXLPBRIngress),
        VMSTATE_END_OF_LIST()
    },
};

/*
 * The CCIs are added as the machine is built and removed as their devices
 * are unplugged, so the source and a destination built with the same
 * devices have the same number of them, in the same order.
 */
const VMStateDescription vmstate_cxl_pbr_component = {
    .name = "cxl-pbr-component",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT16(pid, CXLPBRComponentState),
        VMSTATE_STRUCT(primary, CXLPBRComponentState, 1,
                       vmstate_cxl_pbr_fm_reg, CXLPBRFMReg),
        VMSTATE_STRUCT(secondary, CXLPBRComponentState, 1,
                       vmstate_cxl_pbr_fm_reg, CXLPBRFMReg),
        VMSTATE_UINT8_EQUAL(num_ingress, CXLPBRComponentState),
        VMSTATE_STRUCT_VARRAY_UINT8(ingress, CXLPBRComponentState,
                                    num_ingress, 1, vmstate_cxl_pbr_ingress,
                                    CXLPBRIngress),
        VMSTATE_END_OF_LIST()
    },
};

static const TypeInfo cxl_pbr_component_info = {
    .name = TYPE_CXL_PBR_COMPONENT,
    .parent = TYPE_INTERFACE,
    .class_size = sizeof(CXLPBRComponentClass),
};

static void cxl_pbr_register_types(void)
{
    type_register_static(&cxl_pbr_component_info);
}

type_init(cxl_pbr_register_types)
