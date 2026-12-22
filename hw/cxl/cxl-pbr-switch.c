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
#include "qemu/error-report.h"
#include "qemu/host-utils.h"
#include "qemu/cutils.h"
#include "qemu/module.h"
#include "migration/vmstate.h"
#include "hw/core/qdev-properties.h"
#include "hw/pci/pci_bridge.h"
#include "hw/pci/pcie_port.h"
#include "hw/cxl/cxl.h"
#include "hw/cxl/cxl_gfd.h"
#include "hw/cxl/cxl_pbr.h"
#include "hw/pci-bridge/cxl_upstream_port.h"
#include "system/reset.h"
#include "system/system.h"

#define UI64_NULL (~0ULL)

/*
 * The PBR switch hosting @cci, NULL if the device hosting it is not a PBR
 * switch. The CCI of a Switch Mailbox CCI function is hosted by the
 * upstream port it targets, and a CCI that is no function of the switch
 * by the switch itself.
 */
CXLPBRSwitch *cxl_pbr_switch_from_cci(CXLCCI *cci)
{
    if (object_dynamic_cast(OBJECT(cci->d), TYPE_CXL_PBR_SWITCH)) {
        return CXL_PBR_SWITCH(cci->d);
    }
    if (object_dynamic_cast(OBJECT(cci->d), TYPE_CXL_USP)) {
        return CXL_USP(cci->d)->pbr;
    }

    return NULL;
}

/*
 * The VCS ID that an upstream port with vcs-id @vcs_id takes in the PBR
 * switch @s, the lowest free one for CXL_PBR_VCS_ID_AUTO, -1 if none is
 * free
 */
static int cxl_pbr_switch_vcs_id(const CXLPBRSwitch *s, uint8_t vcs_id)
{
    int i;

    if (vcs_id != CXL_PBR_VCS_ID_AUTO) {
        return vcs_id < CXL_PBR_MAX_VCS && !s->vcs[vcs_id].usp ? vcs_id : -1;
    }
    for (i = 0; i < CXL_PBR_MAX_VCS; i++) {
        if (!s->vcs[i].usp) {
            return i;
        }
    }

    return -1;
}

/*
 * Whether the upstream port @usp of a PBR switch is a vUSP, that of a
 * Downstream ES VCS, below a downstream port (CXL r4.0 Section 7.7.6.4)
 */
bool cxl_pbr_usp_is_vusp(PCIDevice *usp)
{
    PCIDevice *parent = pci_bridge_get_device(pci_get_bus(usp));

    return parent && object_dynamic_cast(OBJECT(parent), TYPE_CXL_DSP);
}

/*
 * Check that @usp, with vcs-id @vcs_id, may be an upstream port of the
 * PBR switch @s, that of a VCS of its own. A PBR USP may be connected
 * only to a host root port (CXL r4.0 Section 7.7.5), as the Host Edge
 * Port of a Host ES VCS, or be the vUSP of a Downstream ES VCS, below a
 * vDSP of a Host ES VCS of another PBR switch (Sections 7.7.6.1 and
 * 7.7.6.4). A host sees at most these two layers of Edge Switches
 * (Section 7.7.6.1), so a Downstream ES VCS has no vDSP. The ports of the
 * switch are found when the machine is built, so an upstream port cannot
 * be hotplugged.
 */
bool cxl_pbr_switch_check_usp(CXLPBRSwitch *s, PCIDevice *usp,
                              uint8_t vcs_id, Error **errp)
{
    PCIDevice *parent = pci_bridge_get_device(pci_get_bus(usp));
    PCIDevice *up = NULL;
    CXLPBRSwitch *host_es = NULL;

    if (DEVICE(usp)->hotplugged) {
        error_setg(errp, "An upstream port of PBR switch '%s' cannot be "
                   "hotplugged",
                   object_get_canonical_path_component(OBJECT(s)));
        return false;
    }
    if (parent && object_dynamic_cast(OBJECT(parent), TYPE_CXL_DSP)) {
        up = pci_bridge_get_device(pci_get_bus(parent));
        if (up && object_dynamic_cast(OBJECT(up), TYPE_CXL_USP)) {
            host_es = CXL_USP(up)->pbr;
        }
    }
    if (host_es == s) {
        error_setg(errp, "'%s', an upstream port of PBR switch '%s', is "
                   "below a downstream port of that switch",
                   object_get_canonical_path_component(OBJECT(usp)),
                   object_get_canonical_path_component(OBJECT(s)));
        return false;
    }
    if (host_es && cxl_pbr_usp_is_vusp(up)) {
        error_setg(errp, "'%s', an upstream port of PBR switch '%s', is "
                   "below a Downstream ES, and a host sees at most two "
                   "layers of Edge Switches",
                   object_get_canonical_path_component(OBJECT(usp)),
                   object_get_canonical_path_component(OBJECT(s)));
        return false;
    }
    if (!host_es &&
        (!parent || !object_dynamic_cast(OBJECT(parent), TYPE_CXL_ROOT_PORT))) {
        error_setg(errp, "'%s', an upstream port of PBR switch '%s', must be "
                   "connected to a %s, or to a %s of another PBR switch",
                   object_get_canonical_path_component(OBJECT(usp)),
                   object_get_canonical_path_component(OBJECT(s)),
                   TYPE_CXL_ROOT_PORT, TYPE_CXL_DSP);
        return false;
    }
    if (vcs_id != CXL_PBR_VCS_ID_AUTO && vcs_id >= CXL_PBR_MAX_VCS) {
        error_setg(errp, "vcs-id must be below %d", CXL_PBR_MAX_VCS);
        return false;
    }
    if (cxl_pbr_switch_vcs_id(s, vcs_id) < 0) {
        if (vcs_id == CXL_PBR_VCS_ID_AUTO) {
            error_setg(errp, "PBR switch '%s' has %d VCSs already, the most "
                       "supported",
                       object_get_canonical_path_component(OBJECT(s)),
                       CXL_PBR_MAX_VCS);
        } else {
            error_setg(errp, "VCS %u of PBR switch '%s' already has upstream "
                       "port '%s'", vcs_id,
                       object_get_canonical_path_component(OBJECT(s)),
                       object_get_canonical_path_component(
                           OBJECT(s->vcs[vcs_id].usp)));
        }
        return false;
    }

    return true;
}

/*
 * Add @usp, a realized upstream port checked with
 * cxl_pbr_switch_check_usp(), to the PBR switch @s, as that of a VCS of
 * ID @vcs_id, or the lowest free one. Its ports are found with the others
 * when the machine is built.
 */
void cxl_pbr_switch_add_usp(CXLPBRSwitch *s, PCIDevice *usp, uint8_t vcs_id)
{
    int id = cxl_pbr_switch_vcs_id(s, vcs_id);

    assert(id >= 0);
    s->vcs[id].usp = usp;
    s->vcs[id].downstream_es = cxl_pbr_usp_is_vusp(usp);
    s->vcs[id].bind_pid = CXL_PBR_PID_NONE;
}

/* The VCS ID of the upstream port @usp of the PBR switch @s, -1 if none */
int cxl_pbr_switch_usp_vcs(const CXLPBRSwitch *s, const PCIDevice *usp)
{
    int i;

    for (i = 0; i < CXL_PBR_MAX_VCS; i++) {
        if (usp && s->vcs[i].usp == usp) {
            return i;
        }
    }

    return -1;
}

/*
 * The total number of vPPBs of the VCSs of the PBR switch @s, and of those
 * bound. A vUSP or a vDSP is bound once the FM binds it with Configure PID
 * Binding (CXL r4.0 Section 7.7.12.3): until then the switch reports it
 * unbound, though the host sees its link up (PBR design, section 11).
 */
void cxl_pbr_switch_count_vppbs(const CXLPBRSwitch *s, uint16_t *total,
                                uint16_t *bound)
{
    int i;

    *total = 0;
    *bound = 0;
    for (i = 0; i < CXL_PBR_MAX_VCS; i++) {
        if (!s->vcs[i].usp) {
            continue;
        }
        *total += s->vcs[i].num_vppbs;
        *bound += s->vcs[i].num_vppbs;
        if (s->vcs[i].downstream_es &&
            s->vcs[i].bind_pid == CXL_PBR_PID_NONE) {
            (*bound)--;
        }
    }
    for (i = 0; i < s->num_vdsp; i++) {
        if (s->vdsp[i].bind_pid == CXL_PBR_PID_NONE) {
            (*bound)--;
        }
    }
}

/* The vDSP that is vPPB @vppb of VCS @vcs_id of @s, NULL if none */
CXLPBRVdsp *cxl_pbr_switch_vdsp(CXLPBRSwitch *s, uint8_t vcs_id,
                                uint8_t vppb)
{
    int i;

    for (i = 0; i < s->num_vdsp; i++) {
        if (s->vdsp[i].vcs_id == vcs_id && s->vdsp[i].vppb == vppb) {
            return &s->vdsp[i];
        }
    }

    return NULL;
}

/*
 * The vDSP above the vUSP of the Downstream ES VCS @vcs_id of @s, and in
 * *@host_es its PBR switch, that of the Host ES
 */
CXLPBRVdsp *cxl_pbr_switch_vusp_vdsp(CXLPBRSwitch *s, uint8_t vcs_id,
                                     CXLPBRSwitch **host_es)
{
    PCIDevice *dsp = pci_bridge_get_device(pci_get_bus(s->vcs[vcs_id].usp));
    PCIDevice *up = pci_bridge_get_device(pci_get_bus(dsp));
    CXLPBRSwitch *h = CXL_USP(up)->pbr;
    int i;

    for (i = 0; i < h->num_vdsp; i++) {
        if (h->vdsp[i].dsp == dsp) {
            *host_es = h;
            return &h->vdsp[i];
        }
    }

    return NULL;
}

/*
 * The Downstream ES VCS of the switch whose upstream port, a vUSP, is
 * @usp, if the FM has bound it to a PID, with the latency and bandwidth
 * of its path to the Host ES VCS. NULL otherwise.
 */
const CXLPBRVCS *cxl_pbr_switch_bound_vcs(const CXLPBRSwitch *s,
                                          const PCIDevice *usp)
{
    int id = cxl_pbr_switch_usp_vcs(s, usp);

    if (id < 0 || !s->vcs[id].downstream_es ||
        s->vcs[id].bind_pid == CXL_PBR_PID_NONE) {
        return NULL;
    }

    return &s->vcs[id];
}

/*
 * The binding of the Downstream ES VCS @vcs_id of the switch changed, and
 * with it the latency and bandwidth that the CDAT of its vUSP reports
 * (CXL r4.0 Section 7.7.12.4.1): the CDAT is built again when next read,
 * unless it is the one loaded from a file.
 */
void cxl_pbr_switch_vcs_path_changed(CXLPBRSwitch *s, uint8_t vcs_id)
{
    PCIDevice *usp = s->vcs[vcs_id].usp;
    CDATObject *cdat;

    if (!usp || !s->vcs[vcs_id].downstream_es) {
        return;
    }
    cdat = &CXL_USP(usp)->cxl_cstate.cdat;
    if (!cdat->filename) {
        cdat->to_update = true;
    }
}

/* Whether a Fabric Port of the switch has been assigned @pid */
bool cxl_pbr_switch_fport_has_pid(const CXLPBRSwitch *s, uint16_t pid)
{
    int i;

    for (i = 0; i < s->ntargets; i++) {
        if (s->targets[i].type == CXL_PBR_TARGET_FABRIC_PORT &&
            s->targets[i].pid[0] == pid && pid != CXL_PBR_PID_NONE) {
            return true;
        }
    }

    return false;
}

/*
 * Whether the Host Edge Port of VCS @vcs_id of the switch has been
 * assigned @pid, as any of its instances
 */
bool cxl_pbr_switch_usp_has_pid(const CXLPBRSwitch *s, uint8_t vcs_id,
                                uint16_t pid)
{
    int i, j;

    for (i = 0; i < s->ntargets; i++) {
        const CXLPBRTarget *t = &s->targets[i];

        if (t->type != CXL_PBR_TARGET_HOST_EDGE_PORT || t->vcs_id != vcs_id) {
            continue;
        }
        for (j = 0; j < t->ninst; j++) {
            if (t->pid[j] == pid && pid != CXL_PBR_PID_NONE) {
                return true;
            }
        }
    }

    return false;
}

/*
 * The PID of the Host Edge Port of VCS @vcs_id of the PBR switch @s, that
 * of instance 0 of its target, CXL_PBR_PID_NONE if it has none: the SPID
 * of what its GAE sends (CXL r4.0 Section 3.1.11.1)
 */
uint16_t cxl_pbr_switch_usp_pid(const CXLPBRSwitch *s, uint8_t vcs_id)
{
    int i;

    for (i = 0; i < s->ntargets; i++) {
        const CXLPBRTarget *t = &s->targets[i];

        if (t->type == CXL_PBR_TARGET_HOST_EDGE_PORT && t->vcs_id == vcs_id) {
            return t->pid[0];
        }
    }

    return CXL_PBR_PID_NONE;
}

typedef struct CXLPBRVppbFind {
    unsigned int vppb;
    unsigned int seen;
    PCIDevice *dsp;
} CXLPBRVppbFind;

static void cxl_pbr_switch_find_vppb(PCIBus *bus, PCIDevice *d, void *opaque)
{
    CXLPBRVppbFind *find = opaque;

    if (object_dynamic_cast(OBJECT(d), TYPE_CXL_DSP) &&
        ++find->seen == find->vppb) {
        find->dsp = d;
    }
}

/*
 * The downstream port that is vPPB @vppb of VCS @vcs_id of @s, a vDSP or
 * not, numbered as cxl_pbr_switch_add_dsp() numbers them, NULL if none
 */
PCIDevice *cxl_pbr_switch_vppb_dsp(CXLPBRSwitch *s, uint8_t vcs_id,
                                   unsigned int vppb)
{
    CXLPBRVppbFind find = { .vppb = vppb };

    if (vcs_id >= CXL_PBR_MAX_VCS || !s->vcs[vcs_id].usp || !vppb ||
        vppb >= s->vcs[vcs_id].num_vppbs) {
        return NULL;
    }
    pci_for_each_device_under_bus(&PCI_BRIDGE(s->vcs[vcs_id].usp)->sec_bus,
                                  cxl_pbr_switch_find_vppb, &find);

    return find.dsp;
}

/*
 * The Fabric Port of the Downstream ES VCS @vcs_id of @s, -1 if the switch
 * has none: the lowest that has the PID to which the FM bound the vDSP
 * above the vUSP, "the PID of the desired Downstream ES FPort" (CXL r4.0
 * Section 7.7.12.3), which the host reaches the VCS through, and
 * otherwise the lowest Fabric Port. The spec does not say which Fabric
 * Port is that of a Downstream ES VCS (Table 7-34).
 */
int cxl_pbr_switch_ds_es_fport(CXLPBRSwitch *s, uint8_t vcs_id)
{
    CXLPBRSwitch *host_es;
    CXLPBRVdsp *vdsp = cxl_pbr_switch_vusp_vdsp(s, vcs_id, &host_es);
    uint16_t pid = vdsp ? vdsp->bind_pid : CXL_PBR_PID_NONE;
    int port, lowest = -1;

    for (port = 0; port < CXL_PBR_MAX_PORTS; port++) {
        if (s->port_role[port] != CXL_PBR_PORT_FABRIC) {
            continue;
        }
        if (pid != CXL_PBR_PID_NONE &&
            cxl_pbr_switch_port_pid(s, port) == pid) {
            return port;
        }
        if (lowest < 0) {
            lowest = port;
        }
    }

    return lowest;
}

/* The number of VCSs of the PBR switch @s */
int cxl_pbr_switch_num_vcs(const CXLPBRSwitch *s)
{
    int i, n = 0;

    for (i = 0; i < CXL_PBR_MAX_VCS; i++) {
        n += !!s->vcs[i].usp;
    }

    return n;
}

/*
 * The upstream or downstream port that is physical port @port of the PBR
 * switch @s, NULL if that is no edge port
 */
PCIDevice *cxl_pbr_switch_edge_port(const CXLPBRSwitch *s, uint8_t port)
{
    switch (s->port_role[port]) {
    case CXL_PBR_PORT_HOST_EDGE:
    case CXL_PBR_PORT_DS_EDGE:
        return s->port_dev[port];
    default:
        return NULL;
    }
}

/* No PID is assigned to any target */
static void cxl_pbr_switch_reset_targets(CXLPBRSwitch *s)
{
    int i, j;

    for (i = 0; i < s->ntargets; i++) {
        for (j = 0; j < ARRAY_SIZE(s->targets[i].pid); j++) {
            s->targets[i].pid[j] = CXL_PBR_PID_NONE;
        }
    }
}

/* The switch has no port, and so no target */
static void cxl_pbr_switch_clear_ports(CXLPBRSwitch *s)
{
    memset(s->port_role, 0, sizeof(s->port_role));
    memset(s->port_dev, 0, sizeof(s->port_dev));
    memset(s->port_vcs, 0, sizeof(s->port_vcs));
    memset(s->port_link, 0, sizeof(s->port_link));
    memset(s->port_gfd, 0, sizeof(s->port_gfd));
    memset(s->targets, 0, sizeof(s->targets));
    s->ntargets = 0;
    memset(s->vdsp, 0, sizeof(s->vdsp));
    s->num_vdsp = 0;
}

static void cxl_pbr_switch_build_ports(CXLPBRSwitch *s, PCIDevice *gone);

/*
 * Find the ports of the switch again, all but @gone, a device being
 * unplugged, if not NULL. The ports left keep their PIDs: the targets are
 * then those of a switch built without the device, as on the destination
 * of a migration.
 */
static void cxl_pbr_switch_rebuild(CXLPBRSwitch *s, PCIDevice *gone)
{
    g_autofree CXLPBRTarget *old = g_memdup2(s->targets, sizeof(s->targets));
    g_autofree CXLPBRVdsp *old_vdsp = g_memdup2(s->vdsp, sizeof(s->vdsp));
    uint16_t nold = s->ntargets, nold_vdsp = s->num_vdsp;
    int i, j;

    cxl_pbr_switch_build_ports(s, gone);
    /* The vDSPs left keep their bindings */
    for (i = 0; i < s->num_vdsp; i++) {
        for (j = 0; j < nold_vdsp; j++) {
            if (old_vdsp[j].dsp == s->vdsp[i].dsp) {
                s->vdsp[i].bind_pid = old_vdsp[j].bind_pid;
            }
        }
    }
    for (i = 0; i < s->ntargets; i++) {
        for (j = 0; j < nold; j++) {
            if (old[j].type == s->targets[i].type &&
                old[j].phys_port == s->targets[i].phys_port) {
                memcpy(s->targets[i].pid, old[j].pid,
                       sizeof(s->targets[i].pid));
            }
        }
    }
}

/*
 * The upstream port @usp of a VCS of the switch is being unplugged, and
 * the downstream ports below it with it: the VCS is removed. The other
 * VCSs keep their IDs, and the ports left their PIDs. A vUSP leaves its
 * vDSP, of the switch of the Host ES, a downstream port like any other.
 */
void cxl_pbr_switch_del_usp(CXLPBRSwitch *s, PCIDevice *usp)
{
    int id = cxl_pbr_switch_usp_vcs(s, usp);

    if (id < 0) {
        return;
    }

    if (s->vcs[id].downstream_es) {
        PCIDevice *vdsp = pci_bridge_get_device(pci_get_bus(usp));
        PCIDevice *up = pci_bridge_get_device(pci_get_bus(vdsp));

        cxl_pbr_switch_rebuild(CXL_USP(up)->pbr, usp);
    }
    memset(&s->vcs[id], 0, sizeof(s->vcs[id]));
    s->vcs[id].bind_pid = CXL_PBR_PID_NONE;
    cxl_pbr_switch_rebuild(s, NULL);
}

/*
 * Add @link, a PBR link being realized, to the links of the switch. Its
 * Fabric Port is found with the other ports when the machine is built.
 */
bool cxl_pbr_switch_add_link(CXLPBRSwitch *s, CXLPBRLink *link,
                             Error **errp)
{
    if (s->num_links == ARRAY_SIZE(s->links)) {
        error_setg(errp, "PBR switch '%s' has more than %zu links",
                   object_get_canonical_path_component(OBJECT(s)),
                   ARRAY_SIZE(s->links));
        return false;
    }
    s->links[s->num_links++] = link;

    return true;
}

/* Remove @link, being unrealized, from the links of the switch */
void cxl_pbr_switch_del_link(CXLPBRSwitch *s, CXLPBRLink *link)
{
    int i;

    for (i = 0; i < s->num_links; i++) {
        if (s->links[i] == link) {
            memmove(&s->links[i], &s->links[i + 1],
                    (s->num_links - i - 1) * sizeof(s->links[0]));
            s->links[--s->num_links] = NULL;
            return;
        }
    }
}

/*
 * Add @gfd, a GFD being realized, to the GFDs connected to DSPs of the
 * switch. Its DSP is found with the other ports when the machine is built.
 */
bool cxl_pbr_switch_add_gfd(CXLPBRSwitch *s, CXLGFD *gfd, Error **errp)
{
    if (s->num_gfds == ARRAY_SIZE(s->gfds)) {
        error_setg(errp, "PBR switch '%s' has more than %zu GFDs",
                   object_get_canonical_path_component(OBJECT(s)),
                   ARRAY_SIZE(s->gfds));
        return false;
    }
    s->gfds[s->num_gfds++] = gfd;

    return true;
}

/* Remove @gfd, being unrealized, from the GFDs of the switch */
void cxl_pbr_switch_del_gfd(CXLPBRSwitch *s, CXLGFD *gfd)
{
    int i;

    for (i = 0; i < s->num_gfds; i++) {
        if (s->gfds[i] == gfd) {
            memmove(&s->gfds[i], &s->gfds[i + 1],
                    (s->num_gfds - i - 1) * sizeof(s->gfds[0]));
            s->gfds[--s->num_gfds] = NULL;
            return;
        }
    }
}

/* Whether a target of the switch has been assigned @pid */
bool cxl_pbr_switch_target_has_pid(const CXLPBRSwitch *s, uint16_t pid)
{
    int i, j;

    for (i = 0; i < s->ntargets; i++) {
        for (j = 0; j < s->targets[i].ninst; j++) {
            if (s->targets[i].pid[j] == pid) {
                return true;
            }
        }
    }

    return false;
}

/*
 * The PID of Fabric Port @port of the switch, CXL_PBR_PID_NONE if it has
 * none or is no Fabric Port
 */
uint16_t cxl_pbr_switch_port_pid(const CXLPBRSwitch *s, uint8_t port)
{
    int i;

    for (i = 0; i < s->ntargets; i++) {
        if (s->targets[i].type == CXL_PBR_TARGET_FABRIC_PORT &&
            s->targets[i].phys_port == port) {
            return s->targets[i].pid[0];
        }
    }

    return CXL_PBR_PID_NONE;
}

/* The entries of DRT @drt of the switch */
CXLPBRDRTEntry *cxl_pbr_switch_drt(CXLPBRSwitch *s, uint8_t drt)
{
    assert(drt < s->num_drts);
    return (CXLPBRDRTEntry *)s->drt + drt * CXL_PBR_DRT_ENTRIES;
}

/* The entries of RGT @rgt of the switch */
CXLPBRRGTEntry *cxl_pbr_switch_rgt(CXLPBRSwitch *s, uint8_t rgt)
{
    assert(rgt < s->num_rgts);
    return (CXLPBRRGTEntry *)s->rgt + rgt * s->rgt_size;
}

/*
 * The DRT used by physical port @port. No command sets it, so it is a
 * property (PBR design, section 17, S14).
 */
uint8_t cxl_pbr_switch_port_drt(const CXLPBRSwitch *s, uint8_t port)
{
    return port < s->num_port_drt ? s->port_drt[port] : 0;
}

/*
 * The RGT used by DRT @drt, the RGT of the same index, or
 * CXL_PBR_RGT_NONE if there is none. No command sets it (PBR design,
 * section 17, S14).
 */
uint8_t cxl_pbr_switch_drt_rgt(const CXLPBRSwitch *s, uint8_t drt)
{
    return drt < s->num_rgts ? drt : CXL_PBR_RGT_NONE;
}

/* No vDSP or Downstream ES VCS is bound */
static void cxl_pbr_switch_reset_bindings(CXLPBRSwitch *s)
{
    int i;

    for (i = 0; i < CXL_PBR_MAX_VCS; i++) {
        if (s->vcs[i].bind_pid != CXL_PBR_PID_NONE) {
            cxl_pbr_switch_vcs_path_changed(s, i);
        }
        s->vcs[i].bind_pid = CXL_PBR_PID_NONE;
        s->vcs[i].lat_base = 0;
        s->vcs[i].lat = 0;
        s->vcs[i].bw_base = 0;
        s->vcs[i].bw = 0;
    }
    for (i = 0; i < s->num_vdsp; i++) {
        s->vdsp[i].bind_pid = CXL_PBR_PID_NONE;
    }
}

/* Every DRT entry Invalid, and every RGT entry 0 */
static void cxl_pbr_switch_reset_tables(CXLPBRSwitch *s)
{
    memset(s->drt, 0, s->drt_bytes);
    if (s->rgt) {
        memset(s->rgt, 0, s->rgt_bytes);
    }
}

typedef struct CXLPBRPortScan {
    CXLPBRSwitch *s;
    /* The device being unplugged, if any, which is not scanned */
    PCIDevice *gone;
    /* The VCS scanned, and the index of the last vPPB found in it */
    uint8_t vcs_id;
    uint16_t vppb;
    /* The device having each physical port number, while scanning */
    DeviceState *dev[CXL_PBR_MAX_PORTS];
} CXLPBRPortScan;

static void cxl_pbr_switch_add_port(CXLPBRPortScan *scan, DeviceState *d,
                                    uint8_t port, CXLPBRPortRole role)
{
    CXLPBRSwitch *s = scan->s;

    /* The physical ports of a switch have one number each */
    if (s->port_role[port] != CXL_PBR_PORT_UNUSED) {
        error_report("'%s' has physical port number %u of PBR switch '%s', "
                     "already used by '%s'",
                     object_get_canonical_path_component(OBJECT(d)), port,
                     object_get_canonical_path_component(OBJECT(s)),
                     object_get_canonical_path_component(
                         OBJECT(scan->dev[port])));
        exit(1);
    }
    s->port_role[port] = role;
    if (object_dynamic_cast(OBJECT(d), TYPE_PCI_DEVICE)) {
        s->port_dev[port] = PCI_DEVICE(d);
    }
    scan->dev[port] = d;
}

/*
 * Add the vDSP @dsp, vPPB @vppb of VCS @vcs_id of the switch, with the
 * vUSP @vusp of another PBR switch below it
 */
static void cxl_pbr_switch_add_vdsp(CXLPBRSwitch *s, PCIDevice *dsp,
                                    uint8_t vcs_id, uint8_t vppb,
                                    PCIDevice *vusp)
{
    CXLPBRSwitch *remote = CXL_USP(vusp)->pbr;
    CXLPBRVdsp *v;

    if (s->num_vdsp == ARRAY_SIZE(s->vdsp)) {
        error_report("PBR switch '%s' has more than %zu vDSPs",
                     object_get_canonical_path_component(OBJECT(s)),
                     ARRAY_SIZE(s->vdsp));
        exit(1);
    }
    v = &s->vdsp[s->num_vdsp++];
    v->vcs_id = vcs_id;
    v->vppb = vppb;
    v->dsp = dsp;
    v->remote = remote;
    v->remote_vcs = cxl_pbr_switch_usp_vcs(remote, vusp);
    v->bind_pid = CXL_PBR_PID_NONE;
}

/*
 * A downstream port of a VCS of the switch: a vDSP if the upstream port
 * of a VCS of another PBR switch is below it, which is no physical port
 * of the switch (PBR design, section 9.2), and a Downstream Edge Port
 * otherwise. Its vPPB index is its place among the downstream ports of
 * the VCS, by device number, the upstream port being vPPB 0, as in CXL
 * r4.0 Figure 7-6: the spec does not say how vPPBs are numbered.
 */
static void cxl_pbr_switch_add_dsp(PCIBus *bus, PCIDevice *d, void *opaque)
{
    CXLPBRPortScan *scan = opaque;
    PCIDevice *child;

    if (!object_dynamic_cast(OBJECT(d), TYPE_CXL_DSP)) {
        return;
    }

    scan->vppb++;
    if (scan->vppb > UINT8_MAX) {
        error_report("VCS %u of PBR switch '%s' has more than %d vPPBs",
                     scan->vcs_id,
                     object_get_canonical_path_component(OBJECT(scan->s)),
                     UINT8_MAX);
        exit(1);
    }
    child = pci_bridge_get_sec_bus(PCI_BRIDGE(d))->devices[0];
    if (child && child != scan->gone &&
        object_dynamic_cast(OBJECT(child), TYPE_CXL_USP) &&
        CXL_USP(child)->pbr) {
        cxl_pbr_switch_add_vdsp(scan->s, d, scan->vcs_id, scan->vppb, child);
        return;
    }
    cxl_pbr_switch_add_port(scan, DEVICE(d), PCIE_PORT(d)->port,
                            CXL_PBR_PORT_DS_EDGE);
}

/*
 * Find the roles of the physical ports of the switch, and the targets to
 * which PIDs may be assigned (CXL r4.0 Section 7.7.13.4), once the
 * machine is built, but for @gone, a device being unplugged, if not NULL:
 * the upstream port of each Host ES VCS, its Host Edge Port, the
 * downstream ports below the upstream ports, its Downstream Edge Ports,
 * but for its vDSPs, the ends of its PBR links, its Fabric Ports, and the
 * DSPs above its GFDs, which no VCS has. The physical ports of all VCSs,
 * and these, have one number each. A vUSP is no physical
 * port: the switch reaches the host of a Downstream ES VCS over Fabric
 * Ports, and "vDSPs and vUSPs are never assigned PIDs" (Section 7.7.6.4).
 */
static void cxl_pbr_switch_build_ports(CXLPBRSwitch *s, PCIDevice *gone)
{
    g_autofree CXLPBRPortScan *scan = g_new0(CXLPBRPortScan, 1);
    int i, port;

    cxl_pbr_switch_clear_ports(s);

    scan->s = s;
    scan->gone = gone;
    for (i = 0; i < CXL_PBR_MAX_VCS; i++) {
        PCIDevice *usp = s->vcs[i].usp;

        if (!usp) {
            continue;
        }
        if (!s->vcs[i].downstream_es) {
            port = PCIE_PORT(usp)->port;
            cxl_pbr_switch_add_port(scan, DEVICE(usp), port,
                                    CXL_PBR_PORT_HOST_EDGE);
            s->port_vcs[port] = i;
        }
        scan->vcs_id = i;
        scan->vppb = 0;
        pci_for_each_device_under_bus(&PCI_BRIDGE(usp)->sec_bus,
                                      cxl_pbr_switch_add_dsp, scan);
        s->vcs[i].num_vppbs = 1 + scan->vppb;
    }
    for (i = 0; i < s->num_links; i++) {
        CXLPBRLink *link = s->links[i];

        port = link->a == s ? link->a_port : link->b_port;
        cxl_pbr_switch_add_port(scan, DEVICE(link), port,
                                CXL_PBR_PORT_FABRIC);
        s->port_link[port] = link;
    }
    for (i = 0; i < s->num_gfds; i++) {
        CXLGFD *gfd = s->gfds[i];

        cxl_pbr_switch_add_port(scan, DEVICE(gfd), gfd->pbr_port,
                                CXL_PBR_PORT_GFD_DSP);
        s->port_gfd[gfd->pbr_port] = gfd;
    }

    /*
     * One target per port, in ascending physical port order. A Host Edge
     * Port may be assigned several PIDs, one per instance, and a
     * Downstream Edge Port one (CXL r4.0 Section 7.7.13.4). Section
     * 7.7.6.5 allows a DSP more for CacheID or BI-ID translation, which is
     * not modeled: QEMU follows Section 7.7.13.4 (PBR design, section
     * 17, S7). A Fabric Port may be assigned one PID, which it may share
     * with other Fabric Ports (Section 7.7.13.4).
     */
    for (port = 0; port < CXL_PBR_MAX_PORTS; port++) {
        CXLPBRTarget *t = &s->targets[s->ntargets];

        switch (s->port_role[port]) {
        case CXL_PBR_PORT_HOST_EDGE:
            t->type = CXL_PBR_TARGET_HOST_EDGE_PORT;
            t->vcs_id = s->port_vcs[port];
            t->ninst = s->host_pids;
            break;
        case CXL_PBR_PORT_DS_EDGE:
            t->type = CXL_PBR_TARGET_DS_EDGE_PORT;
            t->ninst = 1;
            break;
        case CXL_PBR_PORT_FABRIC:
            t->type = CXL_PBR_TARGET_FABRIC_PORT;
            t->ninst = 1;
            break;
        case CXL_PBR_PORT_GFD_DSP:
            /*
             * The DSP above a GFD is the end of a PBR link, a GFD link
             * (Section 7.7.11.1), which is routed to with the PID that the
             * GFD gets when an FM claims it (Section 7.7.12.3): Get PID
             * Target List reports only "additional possible PID
             * assignments", so it is no target (G-FAM design, G2).
             */
        default:
            continue;
        }
        t->phys_port = port;
        s->ntargets++;
    }
    cxl_pbr_switch_reset_targets(s);
}

/* Whether a path of PBR links leads from the switch @s to @dst */
static bool cxl_pbr_switch_reaches(CXLPBRSwitch *s, CXLPBRSwitch *dst)
{
    g_autoptr(GPtrArray) seen = g_ptr_array_new();
    unsigned int i;
    int j;

    g_ptr_array_add(seen, s);
    for (i = 0; i < seen->len; i++) {
        CXLPBRSwitch *sw = g_ptr_array_index(seen, i);

        if (sw == dst) {
            return true;
        }
        for (j = 0; j < sw->num_links; j++) {
            CXLPBRLink *link = sw->links[j];
            CXLPBRSwitch *peer = link->a == sw ? link->b : link->a;

            if (!g_ptr_array_find(seen, peer, NULL)) {
                g_ptr_array_add(seen, peer);
            }
        }
    }

    return false;
}

/*
 * Warn of a topology the spec does not allow, but that QEMU, which
 * models no data path, still runs: a Downstream ES VCS without the
 * Mailbox CCI that CXL r4.0 Section 7.7.6.1 requires in its vUSP, and a
 * vDSP leading to a switch that no PBR link path reaches, which no
 * binding could route to (PBR design, section 9.3).
 */
static void cxl_pbr_switch_check_topology(CXLPBRSwitch *s)
{
    int i;

    for (i = 0; i < CXL_PBR_MAX_VCS; i++) {
        if (s->vcs[i].downstream_es &&
            !CXL_USP(s->vcs[i].usp)->swcci.initialized) {
            warn_report("'%s', the upstream port of a Downstream ES VCS of "
                        "PBR switch '%s', has no Switch Mailbox CCI",
                        object_get_canonical_path_component(
                            OBJECT(s->vcs[i].usp)),
                        object_get_canonical_path_component(OBJECT(s)));
        }
    }
    for (i = 0; i < s->num_vdsp; i++) {
        if (!cxl_pbr_switch_reaches(s, s->vdsp[i].remote)) {
            warn_report("'%s', a vDSP of PBR switch '%s', leads to PBR "
                        "switch '%s', which its PBR links do not reach",
                        object_get_canonical_path_component(
                            OBJECT(s->vdsp[i].dsp)),
                        object_get_canonical_path_component(OBJECT(s)),
                        object_get_canonical_path_component(
                            OBJECT(s->vdsp[i].remote)));
        }
    }
}

static void cxl_pbr_switch_machine_done(Notifier *n, void *opaque)
{
    CXLPBRSwitch *s = container_of(n, CXLPBRSwitch, machine_done);

    cxl_pbr_switch_build_ports(s, NULL);
    cxl_pbr_switch_check_topology(s);
}

static CXLPBRComponentState *cxl_pbr_switch_get_state(Object *obj)
{
    return &CXL_PBR_SWITCH(obj)->comp;
}

static CXLCCI *cxl_pbr_switch_get_fm_cci(Object *obj)
{
    return &CXL_PBR_SWITCH(obj)->fm_cci;
}

/*
 * Parse x-port-drt, the DRT of each physical port, by port number: DRT
 * indices separated by ':', as a list property could not be set with the
 * -device options that the ports naming the switch are created after.
 */
static bool cxl_pbr_switch_parse_port_drt(CXLPBRSwitch *s, Error **errp)
{
    g_auto(GStrv) drts = NULL;
    unsigned int drt;
    int i;

    s->num_port_drt = 0;
    if (!s->x_port_drt) {
        return true;
    }

    drts = g_strsplit(s->x_port_drt, ":", -1);
    if (g_strv_length(drts) > CXL_PBR_MAX_PORTS) {
        error_setg(errp, "x-port-drt has more than %d ports",
                   CXL_PBR_MAX_PORTS);
        return false;
    }
    for (i = 0; drts[i]; i++) {
        if (qemu_strtoui(drts[i], NULL, 0, &drt)) {
            error_setg(errp, "x-port-drt: '%s' is not a DRT index", drts[i]);
            return false;
        }
        if (drt >= s->num_drts) {
            error_setg(errp, "x-port-drt: port %d uses DRT %u, but the "
                       "switch has %u", i, drt, s->num_drts);
            return false;
        }
        s->port_drt[i] = drt;
    }
    s->num_port_drt = i;

    return true;
}

static void cxl_pbr_switch_realize(DeviceState *dev, Error **errp)
{
    CXLPBRSwitch *s = CXL_PBR_SWITCH(dev);

    /* Number of DRTs "shall be greater than 0" (CXL r4.0 Table 7-114) */
    if (s->num_drts < 1 || s->num_drts > CXL_PBR_MAX_DRTS) {
        error_setg(errp, "num-drts must be between 1 and %d",
                   CXL_PBR_MAX_DRTS);
        return;
    }
    if (s->num_rgts > CXL_PBR_MAX_RGTS) {
        error_setg(errp, "num-rgts must be at most %d", CXL_PBR_MAX_RGTS);
        return;
    }
    /* "An RGT is a power-of-2-sized table with up to 256 entries" (7.7.6.3) */
    if (!is_power_of_2(s->rgt_size) || s->rgt_size > CXL_PBR_RGT_MAX_SIZE) {
        error_setg(errp, "rgt-size must be a power of 2 up to %d",
                   CXL_PBR_RGT_MAX_SIZE);
        return;
    }
    if (s->host_pids < 1 || s->host_pids > CXL_PBR_MAX_HOST_PIDS) {
        error_setg(errp, "host-pids must be between 1 and %d",
                   CXL_PBR_MAX_HOST_PIDS);
        return;
    }
    if (!cxl_pbr_switch_parse_port_drt(s, errp)) {
        return;
    }

    /* "A DRT has 4096 entries" (CXL r4.0 Section 7.7.6.3) */
    s->drt_bytes = s->num_drts * CXL_PBR_DRT_ENTRIES * sizeof(CXLPBRDRTEntry);
    s->drt = g_malloc0(s->drt_bytes);
    s->rgt_bytes = s->num_rgts * s->rgt_size * sizeof(CXLPBRRGTEntry);
    s->rgt = s->rgt_bytes ? g_malloc0(s->rgt_bytes) : NULL;

    /*
     * The MCTP-based CCI of the switch, which FMs reach over its PBR
     * links (CXL r4.0 Section 7.7.11.6): the first ingress of the
     * switch, as a Switch Mailbox CCI refers to the switch.
     */
    cxl_initialize_pbr_switch_fm_cci(&s->fm_cci, dev,
                                     CXL_PBR_FM_CCI_PAYLOAD_MAX);
    cxl_pbr_ingress_add(&s->comp, &s->fm_cci, CXL_PBR_PID_NONE,
                        &error_abort);

    /*
     * The ports of the switch refer to it, and so are realized after it:
     * they are known once the machine is built. The switch cannot be
     * hotplugged, so that is still to come.
     */
    s->machine_done.notify = cxl_pbr_switch_machine_done;
    qemu_add_machine_init_done_notifier(&s->machine_done);

    /*
     * The switch is reset with the machine only: the guest resetting the
     * ports or the devices below them leaves FM ownership and PIDs alone.
     * Not being on a bus, it must register for that itself.
     */
    qemu_register_resettable(OBJECT(dev));
}

static void cxl_pbr_switch_unrealize(DeviceState *dev)
{
    CXLPBRSwitch *s = CXL_PBR_SWITCH(dev);

    qemu_unregister_resettable(OBJECT(dev));
    qemu_remove_machine_init_done_notifier(&s->machine_done);
    cxl_pbr_ingress_del(&s->comp, &s->fm_cci);
    cxl_destroy_cci(&s->fm_cci);
    g_free(s->drt);
    s->drt = NULL;
    g_free(s->rgt);
    s->rgt = NULL;
}

static void cxl_pbr_switch_reset_hold(Object *obj, ResetType type)
{
    CXLPBRSwitch *s = CXL_PBR_SWITCH(obj);
    int i;

    cxl_pbr_component_reset(&s->comp);
    cxl_pbr_switch_reset_targets(s);
    cxl_pbr_switch_reset_tables(s);
    cxl_pbr_switch_reset_bindings(s);
    /* Set Response Message Limit lasts until reset */
    s->fm_cci.payload_max = CXL_PBR_FM_CCI_PAYLOAD_MAX;
    /*
     * The GAEs are functions of the upstream ports, but their state is
     * that of the switch, which the guest resetting them leaves alone
     */
    for (i = 0; i < CXL_PBR_MAX_VCS; i++) {
        if (s->vcs[i].gae) {
            cxl_gae_reset(s->vcs[i].gae);
        }
    }
}

static void cxl_pbr_switch_instance_init(Object *obj)
{
    CXLPBRSwitch *s = CXL_PBR_SWITCH(obj);

    cxl_pbr_component_init(&s->comp);
    cxl_pbr_switch_reset_bindings(s);
}

static const VMStateDescription vmstate_cxl_pbr_target = {
    .name = "cxl-pbr-target",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT16_ARRAY(pid, CXLPBRTarget, CXL_PBR_MAX_HOST_PIDS),
        VMSTATE_END_OF_LIST()
    },
};

/* Sent only once the FM has assigned a PID to a target */
static bool cxl_pbr_switch_targets_needed(void *opaque)
{
    CXLPBRSwitch *s = opaque;
    int i, j;

    for (i = 0; i < s->ntargets; i++) {
        for (j = 0; j < s->targets[i].ninst; j++) {
            if (s->targets[i].pid[j] != CXL_PBR_PID_NONE) {
                return true;
            }
        }
    }

    return false;
}

/*
 * The targets are found when the machine is built, before an incoming
 * migration is loaded, so a destination built with the same devices has
 * the same targets: only their PIDs are migrated.
 */
static const VMStateDescription vmstate_cxl_pbr_switch_targets = {
    .name = TYPE_CXL_PBR_SWITCH "/targets",
    .version_id = 1,
    .minimum_version_id = 1,
    .needed = cxl_pbr_switch_targets_needed,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT16_EQUAL(ntargets, CXLPBRSwitch),
        VMSTATE_STRUCT_VARRAY(targets, CXLPBRSwitch, ntargets, 1,
                              vmstate_cxl_pbr_target, CXLPBRTarget),
        VMSTATE_END_OF_LIST()
    },
};

/* Sent only once the FM has set an entry of a DRT or an RGT */
static bool cxl_pbr_switch_tables_needed(void *opaque)
{
    CXLPBRSwitch *s = opaque;

    return !buffer_is_zero(s->drt, s->drt_bytes) ||
        (s->rgt && !buffer_is_zero(s->rgt, s->rgt_bytes));
}

static bool cxl_pbr_switch_has_rgts(void *opaque, int version_id)
{
    return CXL_PBR_SWITCH(opaque)->num_rgts;
}

/*
 * The tables are allocated at realize, as large as the properties make
 * them, which must be the same on the destination. Which DRT each port
 * uses, and which RGT each DRT uses, follow from the properties, and are
 * not migrated.
 */
static const VMStateDescription vmstate_cxl_pbr_switch_tables = {
    .name = TYPE_CXL_PBR_SWITCH "/tables",
    .version_id = 1,
    .minimum_version_id = 1,
    .needed = cxl_pbr_switch_tables_needed,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT8_EQUAL(num_drts, CXLPBRSwitch),
        VMSTATE_UINT8_EQUAL(num_rgts, CXLPBRSwitch),
        VMSTATE_UINT16_EQUAL(rgt_size, CXLPBRSwitch),
        VMSTATE_VBUFFER_UINT32(drt, CXLPBRSwitch, 1, NULL, drt_bytes),
        VMSTATE_VBUFFER_UINT32(rgt, CXLPBRSwitch, 1, cxl_pbr_switch_has_rgts,
                               rgt_bytes),
        VMSTATE_END_OF_LIST()
    },
};

/* Sent only once Set Response Message Limit has changed it */
static bool cxl_pbr_switch_fm_cci_needed(void *opaque)
{
    CXLPBRSwitch *s = opaque;

    return s->fm_cci.payload_max != CXL_PBR_FM_CCI_PAYLOAD_MAX;
}

static int cxl_pbr_switch_fm_cci_pre_save(void *opaque)
{
    CXLPBRSwitch *s = opaque;

    s->fm_cci_payload_max = s->fm_cci.payload_max;
    return 0;
}

/* A limit Set Response Message Limit may set: 2^8 to 2^10 bytes */
static int cxl_pbr_switch_fm_cci_post_load(void *opaque, int version_id)
{
    CXLPBRSwitch *s = opaque;
    uint32_t max = s->fm_cci_payload_max;

    if (!is_power_of_2(max) || max < 256 || max > CXL_PBR_FM_CCI_PAYLOAD_MAX) {
        return -EINVAL;
    }
    s->fm_cci.payload_max = max;
    return 0;
}

static const VMStateDescription vmstate_cxl_pbr_switch_fm_cci = {
    .name = TYPE_CXL_PBR_SWITCH "/fm-cci",
    .version_id = 1,
    .minimum_version_id = 1,
    .needed = cxl_pbr_switch_fm_cci_needed,
    .pre_save = cxl_pbr_switch_fm_cci_pre_save,
    .post_load = cxl_pbr_switch_fm_cci_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32(fm_cci_payload_max, CXLPBRSwitch),
        VMSTATE_END_OF_LIST()
    },
};

static const VMStateDescription vmstate_cxl_pbr_vcs = {
    .name = "cxl-pbr-vcs",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT16(bind_pid, CXLPBRVCS),
        VMSTATE_UINT64(lat_base, CXLPBRVCS),
        VMSTATE_UINT16(lat, CXLPBRVCS),
        VMSTATE_UINT64(bw_base, CXLPBRVCS),
        VMSTATE_UINT16(bw, CXLPBRVCS),
        VMSTATE_END_OF_LIST()
    },
};

static const VMStateDescription vmstate_cxl_pbr_vdsp = {
    .name = "cxl-pbr-vdsp",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT16(bind_pid, CXLPBRVdsp),
        VMSTATE_END_OF_LIST()
    },
};

/* Sent only once the FM has bound a vDSP or a Downstream ES VCS */
static bool cxl_pbr_switch_bindings_needed(void *opaque)
{
    CXLPBRSwitch *s = opaque;
    int i;

    for (i = 0; i < CXL_PBR_MAX_VCS; i++) {
        if (s->vcs[i].bind_pid != CXL_PBR_PID_NONE) {
            return true;
        }
    }
    for (i = 0; i < s->num_vdsp; i++) {
        if (s->vdsp[i].bind_pid != CXL_PBR_PID_NONE) {
            return true;
        }
    }

    return false;
}

/*
 * Only a Downstream ES VCS of the switch, or a vDSP, as Configure PID
 * Binding sets them, may be bound to a PID
 */
static int cxl_pbr_switch_bindings_post_load(void *opaque, int version_id)
{
    CXLPBRSwitch *s = opaque;
    int i;

    for (i = 0; i < CXL_PBR_MAX_VCS; i++) {
        if (s->vcs[i].bind_pid == CXL_PBR_PID_NONE) {
            continue;
        }
        if (s->vcs[i].bind_pid > CXL_PBR_PID_MASK ||
            !s->vcs[i].usp || !s->vcs[i].downstream_es) {
            return -EINVAL;
        }
        /* The CDAT of its vUSP reports the path of the binding */
        cxl_pbr_switch_vcs_path_changed(s, i);
    }
    for (i = 0; i < s->num_vdsp; i++) {
        if (s->vdsp[i].bind_pid != CXL_PBR_PID_NONE &&
            s->vdsp[i].bind_pid > CXL_PBR_PID_MASK) {
            return -EINVAL;
        }
    }

    return 0;
}

/*
 * The VCSs and vDSPs are found when the machine is built, so a
 * destination built with the same devices has the same: only their
 * bindings are migrated, for each VCS ID, and each vDSP in order.
 */
static const VMStateDescription vmstate_cxl_pbr_switch_bindings = {
    .name = TYPE_CXL_PBR_SWITCH "/bindings",
    .version_id = 1,
    .minimum_version_id = 1,
    .needed = cxl_pbr_switch_bindings_needed,
    .post_load = cxl_pbr_switch_bindings_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_STRUCT_ARRAY(vcs, CXLPBRSwitch, CXL_PBR_MAX_VCS, 1,
                             vmstate_cxl_pbr_vcs, CXLPBRVCS),
        VMSTATE_UINT16_EQUAL(num_vdsp, CXLPBRSwitch),
        VMSTATE_STRUCT_VARRAY(vdsp, CXLPBRSwitch, num_vdsp, 1,
                              vmstate_cxl_pbr_vdsp, CXLPBRVdsp),
        VMSTATE_END_OF_LIST()
    },
};

static const VMStateDescription vmstate_cxl_pbr_switch = {
    .name = TYPE_CXL_PBR_SWITCH,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_STRUCT(comp, CXLPBRSwitch, 1, vmstate_cxl_pbr_component,
                       CXLPBRComponentState),
        VMSTATE_END_OF_LIST()
    },
    .subsections = (const VMStateDescription * const []) {
        &vmstate_cxl_pbr_switch_targets,
        &vmstate_cxl_pbr_switch_tables,
        &vmstate_cxl_pbr_switch_fm_cci,
        &vmstate_cxl_pbr_switch_bindings,
        NULL
    },
};

static const Property cxl_pbr_switch_props[] = {
    DEFINE_PROP_UINT64("sn", CXLPBRSwitch, sn, UI64_NULL),
    /*
     * By default the IDs that Identify reports on the Switch Mailbox CCI,
     * those of the upstream port (hw/pci-bridge/cxl_upstream.c)
     */
    DEFINE_PROP_UINT16("vid", CXLPBRSwitch, vid, 0x19e5),
    DEFINE_PROP_UINT16("did", CXLPBRSwitch, did, 0xa128),
    DEFINE_PROP_UINT16("ssvid", CXLPBRSwitch, ssvid, 0),
    DEFINE_PROP_UINT16("ssid", CXLPBRSwitch, ssid, 0),
    DEFINE_PROP_UINT8("num-drts", CXLPBRSwitch, num_drts, 1),
    DEFINE_PROP_UINT8("num-rgts", CXLPBRSwitch, num_rgts, 0),
    DEFINE_PROP_UINT16("rgt-size", CXLPBRSwitch, rgt_size,
                       CXL_PBR_RGT_MAX_SIZE),
    DEFINE_PROP_UINT8("host-pids", CXLPBRSwitch, host_pids, 1),
    DEFINE_PROP_BOOL("x-mailbox-fmapi", CXLPBRSwitch, x_mailbox_fmapi, false),
    DEFINE_PROP_BOOL("gaes", CXLPBRSwitch, gaes, false),
    DEFINE_PROP_STRING("x-port-drt", CXLPBRSwitch, x_port_drt),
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
    pc->get_fm_cci = cxl_pbr_switch_get_fm_cci;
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
