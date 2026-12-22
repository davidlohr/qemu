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
 * The Device Media Partitions (DMPs) of a GFD, 1 to 4 (CXL r4.0 Section
 * 7.7.2.3, Table 8-353), and its DC Regions, 1 to 8 "per host"
 */
#define CXL_GFD_MAX_DMPS        4
#define CXL_GFD_MAX_REGIONS     8

/*
 * The Memory Groups (GrpIDs) of a GFD. A SAT entry, GrpAccVec, has 32 bits,
 * and Set GFD SAT Entry uses bit 31 for Notify RPID (CXL r4.0 Tables 8-376
 * and 8-378), so no more than 31 groups can be given access.
 */
#define CXL_GFD_MAX_GRPIDS      31

/*
 * The SPID Access Table (SAT) of a GFD has an entry for each RPID, the PID
 * of a requester, indexed by SPID[11:0] (CXL r4.0 Section 7.7.2.5)
 */
#define CXL_GFD_SAT_ENTRIES     4096

/*
 * DMPs, DC Regions and the DPAs of their blocks are multiples of 256 MB
 * (CXL r4.0 Section 7.7.2.3), which Identify GFD reports capacities in,
 * and Decode Lengths are given in (Tables 8-347 and 8-353)
 */
#define CXL_GFD_CAPACITY_UNIT   (256 * MiB)

/*
 * The records each event log of a GFD holds (CXL r4.0 Table 8-309): "The
 * device shall support 1 or more events in each Event Log"
 */
#define CXL_GFD_EVENT_LOG_SIZE  1

/* The most extents and tags a GFD may be given with its properties */
#define CXL_GFD_MAX_EXTENTS     1024

/*
 * The GFD Decoder Table (GDT) "provides up to 8 decoders per RPID" (CXL
 * r4.0 Section 7.7.2.4), each a GDT entry (Table 8-386)
 */
#define CXL_GFD_GDT_MAX_PER_RPID    8
#define CXL_GFD_GDT_ENTRY_SIZE      0x20

/*
 * The GDT decoders of an RPID, as the host sets them with Set GDT
 * Configuration: the RPID, CXL_PBR_PID_NONE if the slot is free, and the
 * entries, in the format of CXL r4.0 Table 8-386
 */
typedef struct CXLGFDGDTSlot {
    uint16_t rpid;
    uint8_t entries[CXL_GFD_GDT_MAX_PER_RPID * CXL_GFD_GDT_ENTRY_SIZE];
} CXLGFDGDTSlot;

/*
 * A DMP (CXL r4.0 Table 8-363), as the FM configures it: in bytes, its
 * DPA base, decode length and length, and the Dynamic Capacity block size
 * of the regions in it. Its media attributes are those of its media,
 * fixed (see cxl_gfd_dmp_flags()).
 */
typedef struct CXLGFDDMP {
    uint64_t base;
    uint64_t decode_len;
    uint64_t len;
    uint64_t blk_size;
} CXLGFDDMP;

/*
 * A DC Region (CXL r4.0 Table 8-357), as the FM configures it, in bytes.
 * A region lies in one DMP, whose block size it has (Section 7.7.2.3).
 * One whose decode length is 0 is unavailable for Dynamic Capacity. Its
 * attributes are those of its DMP (see cxl_gfd_region_flags()).
 */
typedef struct CXLGFDRegion {
    uint64_t base;
    uint64_t decode_len;
    uint64_t len;
    uint64_t blk_size;
    bool sanitize_on_release;
} CXLGFDRegion;

/*
 * An extent of capacity assigned by GFD Dynamic Capacity Add (CXL r4.0
 * Table 8-230): its DPA range, in a region, and the allocation it is part
 * of. The extents of a GFD are kept in DPA order.
 */
typedef struct CXLGFDExtent {
    uint64_t dpa;
    uint64_t len;
    uint32_t alloc;
} CXLGFDExtent;

/*
 * The capacity added by one GFD Dynamic Capacity Add (CXL r4.0 Section
 * 8.2.10.9.10.8), in one region: its tag, all 0 if it has none, the
 * Memory Groups that access it, a bit for each GrpID, and whether the FM
 * holds a reference on it (Section 8.2.10.9.10.10). Tagged capacity in a
 * Sharable region may be accessed by more than one group. It is freed once
 * no group accesses it and the FM holds no reference.
 */
typedef struct CXLGFDAlloc {
    bool valid;
    uint8_t tag[0x10];
    uint8_t region;
    bool fm_ref;
    uint32_t groups;
} CXLGFDAlloc;

/*
 * The QoS controls of a GFD (CXL r4.0 Table 8-379), as Get and Set GFD QoS
 * Control carry them. Nothing uses ReqCmpBasis, which is kept as the
 * little-endian bytes of its 16-bit value, so the structure is all bytes.
 */
typedef struct CXLGFDQoSControl {
    uint8_t telemetry_ctl;
    uint8_t egress_moderate_pct;
    uint8_t egress_severe_pct;
    uint8_t sample_interval;
    uint8_t req_cmp_basis[2];
    uint8_t completion_interval;
} QEMU_PACKED CXLGFDQoSControl;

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
    /*
     * The media of the GFD: num_dmps DMPs of dmp_size bytes each, the
     * Dynamic Capacity block sizes they support, and how many DC Regions,
     * Memory Groups, extents and tags it supports
     */
    uint8_t num_dmps;
    uint64_t dmp_size;
    uint64_t dmp_blk_mask;
    uint8_t num_regions;
    uint16_t num_grpids;
    uint32_t max_extents;
    uint32_t max_tags;
    /*
     * The GDT: how many RPIDs may hold decoders at once, and how many
     * decoders each may have
     */
    uint16_t gdt_rpids;
    uint8_t gdt_per_rpid;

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
     * The CCI that hosts reach through the GAE of their Host Edge Port
     * with Proxy GFD Management, its Host Interface (CXL r4.0 Table 8-215,
     * footnote 2). Its requests come from the PID of that port.
     */
    CXLCCI host_cci;

    /*
     * The CDAT of the GFD, which reports its own characteristics (CXL r4.0
     * Section 7.7.12.4.2), read with Read CDAT on its FM Interface
     */
    CDATObject cdat;

    /*
     * The Dynamic Capacity of the GFD (CXL r4.0 Section 7.7.2.3): the
     * configuration of its DMPs and regions, the extents of capacity
     * assigned to Memory Groups, nr_extents of the max_extents in ext,
     * the allocations they are part of, as many as max_extents, the
     * Extent List Generation Number of each group (Table 8-360), and the
     * Generation Number of the list of tags (Table 8-372)
     */
    CXLGFDDMP dmp[CXL_GFD_MAX_DMPS];
    CXLGFDRegion region[CXL_GFD_MAX_REGIONS];
    CXLGFDExtent *ext;
    uint32_t nr_extents;
    CXLGFDAlloc *alloc;
    uint32_t grp_gen[CXL_GFD_MAX_GRPIDS];
    uint32_t tags_gen;

    /*
     * The SAT (CXL r4.0 Section 7.7.2.5): for each RPID, GrpAccVec, the
     * Memory Groups it has access to, a bit for each GrpID
     */
    uint32_t sat[CXL_GFD_SAT_ENTRIES];

    /*
     * The QoS controls, and the QoS Limit Fraction of each RPID (CXL r4.0
     * Section 3.3.4.3.7)
     */
    CXLGFDQoSControl qos_ctl;
    uint8_t qos_limit[CXL_GFD_SAT_ENTRIES];

    /*
     * The GDT (CXL r4.0 Section 7.7.2.4): gdt_rpids slots, one for each
     * RPID that holds decoders
     */
    CXLGFDGDTSlot *gdt;

    /* Set with Set MCTP Event Interrupt Policy (CXL r4.0 Table 8-236) */
    uint16_t mctp_event_int_policy;

    /*
     * Set with Set Alert Configuration (CXL r4.0 Section 8.2.10.9.3.3).
     * CXLAlertConfig is packed: aligned, its 16-bit fields are, as the
     * vmsd accesses them.
     */
    CXLAlertConfig alert_config QEMU_ALIGNED(2);
};

uint8_t cxl_gfd_dmp_flags(const CXLGFD *gfd, int dmp);
uint8_t cxl_gfd_region_flags(const CXLGFD *gfd, int region);
int cxl_gfd_region_dmp(const CXLGFD *gfd, int region);
void cxl_gfd_update_cdat(CXLGFD *gfd);
bool cxl_gfd_gdt_entry_valid(const uint8_t *entry);

#endif /* CXL_GFD_H */
