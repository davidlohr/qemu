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
};

CXLPBRComponentState *cxl_pbr_get_state(Object *obj);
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

/* The role of a physical port of a PBR switch (CXL r4.0 Section 7.7.6.1) */
typedef enum CXLPBRPortRole {
    CXL_PBR_PORT_UNUSED = 0,
    /* The USP of a VCS, connected to a host root port */
    CXL_PBR_PORT_HOST_EDGE,
    /* A DSP of a VCS */
    CXL_PBR_PORT_DS_EDGE,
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

/* A PBR switch, a cxl-pbr-component */
#define TYPE_CXL_PBR_SWITCH "cxl-pbr-switch"
OBJECT_DECLARE_SIMPLE_TYPE(CXLPBRSwitch, CXL_PBR_SWITCH)

struct CXLPBRSwitch {
    /*< private >*/
    DeviceState parent_obj;

    /*< public >*/
    uint64_t sn;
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

    CXLPBRComponentState comp;
    /* The upstream port of the switch's one VCS, NULL until it is realized */
    PCIDevice *usp;

    /*
     * The roles of the physical ports and the PID targets, found when the
     * machine is built, as is the topology (cxl_pbr_switch_build_ports()).
     * The PIDs of the targets are FM-assigned state, the rest is derived.
     */
    CXLPBRPortRole port_role[CXL_PBR_MAX_PORTS];
    /* In ascending physical port order: at most one per port */
    CXLPBRTarget targets[CXL_PBR_MAX_PORTS];
    uint16_t ntargets;
    Notifier machine_done;
};

CXLPBRSwitch *cxl_pbr_switch_from_cci(CXLCCI *cci);
bool cxl_pbr_switch_check_usp(CXLPBRSwitch *s, PCIDevice *usp, Error **errp);
void cxl_pbr_switch_del_usp(CXLPBRSwitch *s, PCIDevice *usp);
bool cxl_pbr_switch_target_has_pid(const CXLPBRSwitch *s, uint16_t pid);

#endif /* CXL_PBR_H */
