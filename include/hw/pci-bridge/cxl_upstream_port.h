
#ifndef CXL_USP_H
#define CXL_USP_H
#include "hw/pci/pcie.h"
#include "hw/pci/pcie_port.h"
#include "hw/cxl/cxl.h"
#include "hw/cxl/cxl_port.h"

struct CXLPBRSwitch;

typedef struct CXLUpstreamPort {
    /*< private >*/
    PCIEPort parent_obj;

    /*< public >*/
    CXLComponentState cxl_cstate;
    CXLCCI swcci;
    CXLPhyPortPerst perst;
    CXLCCI mctpcci;

    PCIExpLinkSpeed speed;
    PCIExpLinkWidth width;
    bool flitmode;

    DOECap doe_cdat;
    uint64_t sn;
    /* Timestamp of the switch, set and read over its CCI */
    CXLTimestamp timestamp;
    /* The PBR switch this is an upstream port of, NULL in an HBR switch */
    struct CXLPBRSwitch *pbr;
    /*
     * The ID of the VCS of the port in the PBR switch, CXL_PBR_VCS_ID_AUTO
     * for the lowest free one
     */
    uint8_t vcs_id;
} CXLUpstreamPort;

#endif /* CXL_SUP_H */
