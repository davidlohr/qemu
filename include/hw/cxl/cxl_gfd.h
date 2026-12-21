/*
 * CXL G-FAM device (GFD)
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef CXL_GFD_H
#define CXL_GFD_H

#include "qemu/units.h"
#include "hw/cxl/cxl_cdat.h"
#include "hw/cxl/cxl_pbr.h"

/*
 * The Device Media Partitions (DMPs) of a GFD (CXL r4.0 Section 7.7.2.3),
 * as they are until an FM configures them: two of 4 GiB, DRAM, then
 * persistent memory, one after the other, all Dynamic Capacity
 */
#define CXL_GFD_NUM_DMPS        2
#define CXL_GFD_DMP_SIZE        (4 * GiB)

/*
 * A G-FAM device, a cxl-pbr-component (CXL r4.0 Section 7.7.2). It is
 * connected over a PBR link, a GFD link, to a downstream port of a PBR
 * switch (Section 7.7.5), and has no PCIe function (Section 7.7.11.6), so
 * it sits on no bus.
 */
#define TYPE_CXL_GFD "cxl-gfd"
OBJECT_DECLARE_SIMPLE_TYPE(CXLGFD, CXL_GFD)

struct CXLGFD {
    /*< private >*/
    DeviceState parent_obj;

    /*< public >*/
    /* The PBR switch and the physical port number of its DSP above */
    CXLPBRSwitch *pbr;
    uint8_t pbr_port;
    uint64_t sn;
    /*
     * The PCIe IDs that Identify reports (CXL r4.0 Table 8-216). A GFD has
     * no PCIe function, so they are arbitrary.
     */
    uint16_t vid;
    uint16_t did;

    CXLPBRComponentState comp;
    /*
     * The CCI that FMs reach over the PBR link of the GFD with Fabric
     * Crawl Out, its FM Interface (CXL r4.0 Table 8-215, footnote 3). Its
     * maximum message payload, which Set Response Message Limit may
     * change, is migrated through fm_cci_payload_max.
     */
    CXLCCI fm_cci;
    uint32_t fm_cci_payload_max;

    /*
     * The CDAT of the GFD, which reports its own characteristics (CXL r4.0
     * Section 7.7.12.4.2), read with Read CDAT on its FM Interface
     */
    CDATObject cdat;
};

#endif /* CXL_GFD_H */
