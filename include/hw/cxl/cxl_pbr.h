/*
 * CXL Port-Based Routing (PBR) components
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef CXL_PBR_H
#define CXL_PBR_H

#include "qemu/notify.h"
#include "qemu/uuid.h"
#include "qom/object.h"
#include "hw/cxl/cxl_device.h"

/*
 * PID field value for no PID assigned, or no FM registered.
 * CXL r4.0 Section 8.2.10.8.1, Table 8-303. PID FFFh is reserved
 * (CXL r4.0 Section 7.7.6.5), so it is never assigned.
 */
#define CXL_PBR_PID_NONE 0xfff
/* PIDs are 12 bits, CXL r4.0 Section 8.2.10.8.1, Table 8-303 */
#define CXL_PBR_PID_MASK 0xfff

/* An FM registration, CXL r4.0 Section 8.2.10.8.2 */
typedef struct CXLPBRFMReg {
    /* CXL_PBR_PID_NONE if no FM is registered */
    uint16_t pid;
    QemuUUID uuid;
} CXLPBRFMReg;

/*
 * A CCI through which requests reach the PBR component directly rather
 * than over a PBR link, such as a Switch Mailbox CCI.
 *
 * A request arriving over a PBR link carries the PID of its sender, but
 * the spec does not say how the requesting FM is identified on other
 * transports (CXL r4.0 Sections 7.7.12.2 and 8.2.10.8.2). QEMU takes each
 * such CCI to be used by one FM, whose PID is recorded here when it claims
 * ownership through the CCI.
 */
typedef struct CXLPBRIngress {
    /* Not migrated: the CCIs are added again when the machine is built */
    CXLCCI *cci;
    /* PID of the FM using the CCI, CXL_PBR_PID_NONE if unknown */
    uint16_t fm_pid;
    /* fm_pid after reset */
    uint16_t preset;
} CXLPBRIngress;

#define CXL_PBR_MAX_INGRESS 16

/*
 * The state of a PBR component, a PBR switch or a GFD. Registration of
 * FMs and assignment of a PID apply to all CCIs on a PBR component
 * (CXL r4.0 Section 8.2.10.8.2), so they are kept by the component.
 */
typedef struct CXLPBRComponentState {
    /* PID of the component, CXL_PBR_PID_NONE if none has been assigned */
    uint16_t pid;
    CXLPBRFMReg primary;
    CXLPBRFMReg secondary;
    CXLPBRIngress ingress[CXL_PBR_MAX_INGRESS];
    uint8_t num_ingress;
} CXLPBRComponentState;

extern const VMStateDescription vmstate_cxl_pbr_component;

/* Implemented by the devices that are PBR components */
#define TYPE_CXL_PBR_COMPONENT "cxl-pbr-component"

typedef struct CXLPBRComponentClass CXLPBRComponentClass;
DECLARE_CLASS_CHECKERS(CXLPBRComponentClass, CXL_PBR_COMPONENT,
                       TYPE_CXL_PBR_COMPONENT)
#define CXL_PBR_COMPONENT(obj) \
    INTERFACE_CHECK(CXLPBRComponent, (obj), TYPE_CXL_PBR_COMPONENT)

typedef struct CXLPBRComponent CXLPBRComponent;

struct CXLPBRComponentClass {
    InterfaceClass parent_class;

    /* The PBR component state of @obj */
    CXLPBRComponentState *(*get_state)(Object *obj);
    /*
     * The CCI of @obj that FMs reach over its PBR links (CXL r4.0 Section
     * 7.7.11.6), an MCTP-based CCI, or NULL if it has none
     */
    CXLCCI *(*get_fm_cci)(Object *obj);
};

CXLPBRComponentState *cxl_pbr_get_state(Object *obj);
CXLCCI *cxl_pbr_get_fm_cci(Object *obj);
CXLPBRComponentState *cxl_pbr_state_from_cci(CXLCCI *cci);

void cxl_pbr_component_init(CXLPBRComponentState *s);
void cxl_pbr_component_reset(CXLPBRComponentState *s);

bool cxl_pbr_ingress_add(CXLPBRComponentState *s, CXLCCI *cci,
                         uint16_t preset, Error **errp);
void cxl_pbr_ingress_del(CXLPBRComponentState *s, const CXLCCI *cci);
uint16_t cxl_pbr_ingress_lookup(const CXLPBRComponentState *s,
                                const CXLCCI *cci);
void cxl_pbr_ingress_set_fm(CXLPBRComponentState *s, const CXLCCI *cci,
                            uint16_t fm_pid);

uint16_t cxl_pbr_requester(const CXLPBRComponentState *s, const CXLCCI *cci);
uint16_t cxl_pbr_cci_requester(CXLCCI *cci);
bool cxl_pbr_is_primary(const CXLPBRComponentState *s, uint16_t req);
bool cxl_pbr_is_secondary(const CXLPBRComponentState *s, uint16_t req);
bool cxl_pbr_cmd_allowed_unowned(uint8_t set, uint8_t cmd);
bool cxl_pbr_cci_restricted(CXLCCI *cci);

/* Physical port numbers are 8-bit, CXL r4.0 Section 7.6.7.1.1 */
#define CXL_PBR_MAX_PORTS 256

/*
 * DRTs and RGTs a switch may have. Number of DRTs and Number of RGTs are
 * 8-bit (CXL r4.0 Table 7-114); QEMU supports fewer.
 */
#define CXL_PBR_MAX_DRTS 16
#define CXL_PBR_MAX_RGTS 16
/* An RGT has a power of 2 entries, up to 256 (CXL r4.0 Section 7.7.6.3) */
#define CXL_PBR_RGT_MAX_SIZE 256
/*
 * PIDs a Host Edge Port may be assigned, as instances of one PID target
 * (CXL r4.0 Section 7.7.6.5). Instance ID is 8-bit (Table 7-122); QEMU
 * supports fewer.
 */
#define CXL_PBR_MAX_HOST_PIDS 8

/*
 * VCSs a PBR switch may have. VCS IDs are 8-bit (CXL r4.0 Table 7-18,
 * Active VCS Bitmask); QEMU supports fewer.
 */
#define CXL_PBR_MAX_VCS 16
/* vcs-id of an upstream port whose VCS takes the lowest free VCS ID */
#define CXL_PBR_VCS_ID_AUTO 0xff

/*
 * A VCS of a PBR switch (CXL r4.0 Section 7.7.6.1): that of a Host ES,
 * whose upstream port is a Host Edge Port, below a root port, or that of
 * a Downstream ES, whose upstream port is a vUSP, below a vDSP of a Host
 * ES VCS of another PBR switch (Section 7.7.6.4).
 */
typedef struct CXLPBRVCS {
    /* The upstream port of the VCS, NULL if there is no VCS of this ID */
    PCIDevice *usp;
    bool downstream_es;
    /*
     * The vPPBs of the VCS, found when the machine is built: the upstream
     * port, vPPB 0, and its downstream ports
     */
    uint16_t num_vppbs;
    /*
     * For a Downstream ES VCS, its binding by the FM (CXL r4.0 Section
     * 7.7.13.7): the PID of the Host Edge Port of the Host ES VCS,
     * CXL_PBR_PID_NONE if unbound, and the latency and bandwidth of the
     * path between the two, as ACPI HMAT entries and their base units.
     */
    uint16_t bind_pid;
    uint64_t lat_base;
    uint16_t lat;
    uint64_t bw_base;
    uint16_t bw;
} CXLPBRVCS;

/* The role of a physical port of a PBR switch (CXL r4.0 Section 7.7.6.1) */
typedef enum CXLPBRPortRole {
    CXL_PBR_PORT_UNUSED = 0,
    /* The USP of a VCS, connected to a host root port */
    CXL_PBR_PORT_HOST_EDGE,
    /* A DSP of a VCS */
    CXL_PBR_PORT_DS_EDGE,
    /* A Fabric Port, linked to a Fabric Port of another PBR switch */
    CXL_PBR_PORT_FABRIC,
    /*
     * A DSP linked to a GFD, the switch end of a GFD link (Section
     * 7.7.11.1), which no VCS has
     */
    CXL_PBR_PORT_GFD_DSP,
} CXLPBRPortRole;

/* Target Type, CXL r4.0 Section 7.7.13.4, Table 7-122 */
#define CXL_PBR_TARGET_FABRIC_PORT          0x0
#define CXL_PBR_TARGET_HOST_EDGE_PORT       0x1
#define CXL_PBR_TARGET_DS_EDGE_PORT         0x2

/*
 * A target to which PIDs may be assigned (CXL r4.0 Section 7.7.13.4):
 * one per edge port, with one PID for each of its instances.
 */
typedef struct CXLPBRTarget {
    uint8_t type;
    uint8_t phys_port;
    /* Valid for a Host Edge Port only */
    uint8_t vcs_id;
    uint8_t ninst;
    /* CXL_PBR_PID_NONE if unassigned */
    uint16_t pid[CXL_PBR_MAX_HOST_PIDS];
} CXLPBRTarget;

/* A DPID Routing Table has an entry per DPID (CXL r4.0 Section 7.7.6.3) */
#define CXL_PBR_DRT_ENTRIES 4096

/* Entry Type of a DRT entry, CXL r4.0 Section 7.7.13.9, Table 7-133 */
#define CXL_PBR_DRT_INVALID                 0x0
#define CXL_PBR_DRT_PORT                    0x1
#define CXL_PBR_DRT_RGT                     0x2

/*
 * A DRT entry, as in CXL r4.0 Table 7-133: its Entry Type, and its
 * Routing Target, a physical port number or an RGT entry index. Bytes
 * only, so that the tables migrate as they are.
 */
typedef struct CXLPBRDRTEntry {
    uint8_t type;
    uint8_t target;
} CXLPBRDRTEntry;

/* An RGT entry lists up to eight egress ports (CXL r4.0 Table 7-137) */
#define CXL_PBR_RGT_PORTS 8

/*
 * An RGT entry, bytes 0h to 9h of CXL r4.0 Table 7-137: the egress
 * ports, Highest Valid Entry and Highest Primary Entry, and Dynamic
 * Routing Mode and Mix Setting.
 */
typedef struct CXLPBRRGTEntry {
    uint8_t egress[CXL_PBR_RGT_PORTS];
    uint8_t valid_primary;
    uint8_t mode_mix;
} CXLPBRRGTEntry;

/* Associated RGT Index of a DRT that has no RGT */
#define CXL_PBR_RGT_NONE 0xff

/*
 * The maximum message payload of the MCTP-based CCI of a PBR switch,
 * 1024 bytes, the largest Identify may report (CXL r4.0 Table 8-216)
 */
#define CXL_PBR_FM_CCI_PAYLOAD_MAX 1024

/* A PBR switch, a cxl-pbr-component */
#define TYPE_CXL_PBR_SWITCH "cxl-pbr-switch"
OBJECT_DECLARE_SIMPLE_TYPE(CXLPBRSwitch, CXL_PBR_SWITCH)

/*
 * A PBR link between Fabric Ports of two PBR switches, an Inter-Switch
 * Link (CXL r4.0 Section 7.7.5). Neither end is a PCI device: ISL PPBs
 * need no PCIe enumeration (Section 7.7.11.6).
 */
#define TYPE_CXL_PBR_LINK "cxl-pbr-link"
OBJECT_DECLARE_SIMPLE_TYPE(CXLPBRLink, CXL_PBR_LINK)

/* A G-FAM device, hw/cxl/cxl_gfd.h */
struct CXLGFD;

/*
 * vDSPs a PBR switch may have. vPPB indices are 8-bit (CXL r4.0 Table
 * 7-125), so a VCS has at most 255 vDSPs.
 */
#define CXL_PBR_MAX_VDSPS 256

/*
 * A vDSP of a Host ES VCS of a PBR switch: a downstream port with the
 * vUSP of a Downstream ES VCS of another PBR switch below it (CXL r4.0
 * Section 7.7.6.4). It is a vPPB of its VCS, but no physical port of the
 * switch, and has no PID.
 */
typedef struct CXLPBRVdsp {
    uint8_t vcs_id;
    /* The index of the vPPB in its VCS */
    uint8_t vppb;
    PCIDevice *dsp;
    /* The switch of the vUSP, and the ID of its VCS there */
    CXLPBRSwitch *remote;
    uint8_t remote_vcs;
    /*
     * Its binding by the FM (CXL r4.0 Section 7.7.13.7): the PID of a
     * Fabric Port of the remote switch, CXL_PBR_PID_NONE if unbound
     */
    uint16_t bind_pid;
} CXLPBRVdsp;

struct CXLPBRLink {
    /*< private >*/
    DeviceState parent_obj;

    /*< public >*/
    CXLPBRSwitch *a;
    CXLPBRSwitch *b;
    /* The physical port numbers of the Fabric Ports of a and b */
    uint8_t a_port;
    uint8_t b_port;
};

struct CXLPBRSwitch {
    /*< private >*/
    DeviceState parent_obj;

    /*< public >*/
    uint64_t sn;
    /*
     * The PCIe IDs that Identify reports on a CCI of the switch that is
     * not a function of its upstream port (CXL r4.0 Table 8-216)
     */
    uint16_t vid;
    uint16_t did;
    uint16_t ssvid;
    uint16_t ssid;
    uint8_t num_drts;
    uint8_t num_rgts;
    uint16_t rgt_size;
    /* PIDs that may be assigned to the Host Edge Port */
    uint8_t host_pids;
    /*
     * Test only: the PBR Switch Command Set on the Switch Mailbox CCI,
     * where CXL r4.0 Table 8-397 prohibits it.
     */
    bool x_mailbox_fmapi;
    /*
     * Test only: the DRT that each physical port uses, by port number, as
     * a list of DRT indices separated by ':', DRT 0 for the ports past the
     * end of the list. No command sets it (CXL r4.0 Section 7.7.13.8 only
     * reports it). Parsed into port_drt at realize.
     */
    char *x_port_drt;
    uint16_t num_port_drt;
    uint8_t port_drt[CXL_PBR_MAX_PORTS];

    CXLPBRComponentState comp;
    /*
     * The MCTP-based CCI of the switch, hosted by the switch itself,
     * which FMs reach over its PBR links. Its maximum message payload,
     * which Set Response Message Limit may change, is migrated through
     * fm_cci_payload_max.
     */
    CXLCCI fm_cci;
    uint32_t fm_cci_payload_max;
    /*
     * The routing tables, FM-programmed state: num_drts DRTs of
     * CXL_PBR_DRT_ENTRIES entries, then num_rgts RGTs of rgt_size entries,
     * as CXLPBRDRTEntry and CXLPBRRGTEntry. Byte buffers, with their sizes
     * in bytes, for migration.
     */
    uint8_t *drt;
    uint32_t drt_bytes;
    uint8_t *rgt;
    uint32_t rgt_bytes;
    /*
     * The VCSs of the switch, by VCS ID, as their upstream ports are
     * realized. A VCS keeps its ID until its upstream port is unplugged.
     */
    CXLPBRVCS vcs[CXL_PBR_MAX_VCS];
    /* The PBR links of the switch, as they are realized */
    CXLPBRLink *links[CXL_PBR_MAX_PORTS];
    uint16_t num_links;
    /* The GFDs connected to DSPs of the switch, as they are realized */
    struct CXLGFD *gfds[CXL_PBR_MAX_PORTS];
    uint16_t num_gfds;

    /*
     * The roles of the physical ports and the PID targets, found when the
     * machine is built, as is the topology (cxl_pbr_switch_build_ports()).
     * The PIDs of the targets are FM-assigned state, the rest is derived.
     */
    CXLPBRPortRole port_role[CXL_PBR_MAX_PORTS];
    /* The upstream or downstream port of each edge port */
    PCIDevice *port_dev[CXL_PBR_MAX_PORTS];
    /* The VCS of each Host Edge Port */
    uint8_t port_vcs[CXL_PBR_MAX_PORTS];
    /* The link of each Fabric Port */
    CXLPBRLink *port_link[CXL_PBR_MAX_PORTS];
    /* The GFD below each DSP linked to one */
    struct CXLGFD *port_gfd[CXL_PBR_MAX_PORTS];
    /* In ascending physical port order: at most one per port */
    CXLPBRTarget targets[CXL_PBR_MAX_PORTS];
    uint16_t ntargets;
    /* The vDSPs of the Host ES VCSs, by VCS ID and vPPB index */
    CXLPBRVdsp vdsp[CXL_PBR_MAX_VDSPS];
    uint16_t num_vdsp;
    Notifier machine_done;
};

CXLPBRSwitch *cxl_pbr_switch_from_cci(CXLCCI *cci);
bool cxl_pbr_switch_check_usp(CXLPBRSwitch *s, PCIDevice *usp,
                              uint8_t vcs_id, Error **errp);
void cxl_pbr_switch_add_usp(CXLPBRSwitch *s, PCIDevice *usp, uint8_t vcs_id);
int cxl_pbr_switch_num_vcs(const CXLPBRSwitch *s);
int cxl_pbr_switch_usp_vcs(const CXLPBRSwitch *s, const PCIDevice *usp);
bool cxl_pbr_usp_is_vusp(PCIDevice *usp);
void cxl_pbr_switch_count_vppbs(const CXLPBRSwitch *s, uint16_t *total,
                                uint16_t *bound);
CXLPBRVdsp *cxl_pbr_switch_vdsp(CXLPBRSwitch *s, uint8_t vcs_id,
                                uint8_t vppb);
PCIDevice *cxl_pbr_switch_vppb_dsp(CXLPBRSwitch *s, uint8_t vcs_id,
                                   unsigned int vppb);
int cxl_pbr_switch_ds_es_fport(CXLPBRSwitch *s, uint8_t vcs_id);
CXLPBRVdsp *cxl_pbr_switch_vusp_vdsp(CXLPBRSwitch *s, uint8_t vcs_id,
                                     CXLPBRSwitch **host_es);
bool cxl_pbr_switch_fport_has_pid(const CXLPBRSwitch *s, uint16_t pid);
bool cxl_pbr_switch_usp_has_pid(const CXLPBRSwitch *s, uint8_t vcs_id,
                                uint16_t pid);
const CXLPBRVCS *cxl_pbr_switch_bound_vcs(const CXLPBRSwitch *s,
                                          const PCIDevice *usp);
void cxl_pbr_switch_vcs_path_changed(CXLPBRSwitch *s, uint8_t vcs_id);
PCIDevice *cxl_pbr_switch_edge_port(const CXLPBRSwitch *s, uint8_t port);
void cxl_pbr_switch_del_usp(CXLPBRSwitch *s, PCIDevice *usp);
bool cxl_pbr_switch_add_link(CXLPBRSwitch *s, CXLPBRLink *link,
                             Error **errp);
void cxl_pbr_switch_del_link(CXLPBRSwitch *s, CXLPBRLink *link);
bool cxl_pbr_switch_add_gfd(CXLPBRSwitch *s, struct CXLGFD *gfd,
                            Error **errp);
void cxl_pbr_switch_del_gfd(CXLPBRSwitch *s, struct CXLGFD *gfd);
bool cxl_pbr_switch_target_has_pid(const CXLPBRSwitch *s, uint16_t pid);
uint16_t cxl_pbr_switch_port_pid(const CXLPBRSwitch *s, uint8_t port);
CXLPBRDRTEntry *cxl_pbr_switch_drt(CXLPBRSwitch *s, uint8_t drt);
CXLPBRRGTEntry *cxl_pbr_switch_rgt(CXLPBRSwitch *s, uint8_t rgt);
uint8_t cxl_pbr_switch_port_drt(const CXLPBRSwitch *s, uint8_t port);
uint8_t cxl_pbr_switch_drt_rgt(const CXLPBRSwitch *s, uint8_t drt);

#endif /* CXL_PBR_H */
