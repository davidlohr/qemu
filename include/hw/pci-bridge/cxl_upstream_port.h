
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

    PCIExpLinkSpeed speed;
    PCIExpLinkWidth width;
    bool flitmode;

    DOECap doe_cdat;
    uint64_t sn;
    /* Timestamp of the switch, set and read over its CCI */
    CXLTimestamp timestamp;
    /* The PBR switch this is an upstream port of, NULL in an HBR switch */
    struct CXLPBRSwitch *pbr;
} CXLUpstreamPort;

#endif /* CXL_SUP_H */
