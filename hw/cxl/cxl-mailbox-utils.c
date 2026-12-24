/*
 * CXL Utility library for mailbox interface
 *
 * Copyright(C) 2020 Intel Corporation.
 *
 * This work is licensed under the terms of the GNU GPL, version 2. See the
 * COPYING file in the top-level directory.
 */

#include "qemu/osdep.h"
#include <math.h>
#include "qapi/error.h"

#include "hw/pci/msi.h"
#include "hw/pci/msix.h"
#include "hw/cxl/cxl.h"
#include "hw/cxl/cxl_events.h"
#include "hw/cxl/cxl_gfd.h"
#include "hw/cxl/cxl_mailbox.h"
#include "hw/cxl/cxl_pbr.h"
#include "hw/cxl/cxl_port.h"
#include "hw/pci/pci.h"
#include "hw/pci-bridge/cxl_downstream_port.h"
#include "hw/pci-bridge/cxl_upstream_port.h"
#include "qemu/cutils.h"
#include "qemu/host-utils.h"
#include "qemu/log.h"
#include "qemu/units.h"
#include "qemu/uuid.h"
#include "system/hostmem.h"
#include "qemu/range.h"
#include "qapi/qapi-types-cxl.h"
#include "trace.h"

#define CXL_CAPACITY_MULTIPLIER   (256 * MiB)
#define CXL_DC_EVENT_LOG_SIZE 8
#define CXL_NUM_TAGS_SUPPORTED 0
#define CXL_ALERTS_LIFE_USED_WARN_THRESH (1 << 0)
#define CXL_ALERTS_OVER_TEMP_WARN_THRESH (1 << 1)
#define CXL_ALERTS_UNDER_TEMP_WARN_THRESH (1 << 2)
#define CXL_ALERTS_COR_VMEM_ERR_WARN_THRESH (1 << 3)
#define CXL_ALERTS_COR_PMEM_ERR_WARN_THRESH (1 << 4)

/*
 * How to add a new command, example. The command set FOO, with cmd BAR.
 *  1. Add the command set and cmd to the enum.
 *     FOO    = 0x7f,
 *          #define BAR 0
 *  2. Implement the handler
 *    static CXLRetCode cmd_foo_bar(struct cxl_cmd *cmd,
 *                                  CXLDeviceState *cxl_dstate, uint16_t *len)
 *  3. Add the command to the cxl_cmd_set[][]
 *    [FOO][BAR] = { "FOO_BAR", cmd_foo_bar, x, y },
 *  4. Implement your handler
 *     define_mailbox_handler(FOO_BAR) { ... return CXL_MBOX_SUCCESS; }
 *
 *
 *  Writing the handler:
 *    The handler will provide the &struct cxl_cmd, the &CXLDeviceState, and the
 *    in/out length of the payload. The handler is responsible for consuming the
 *    payload from cmd->payload and operating upon it as necessary. It must then
 *    fill the output data into cmd->payload (overwriting what was there),
 *    setting the length, and returning a valid return code.
 *
 *  XXX: The handler need not worry about endianness. The payload is read out of
 *  a register interface that already deals with it.
 */

enum {
    INFOSTAT    = 0x00,
        #define IS_IDENTIFY   0x1
        #define BACKGROUND_OPERATION_STATUS    0x2
        #define GET_RESPONSE_MSG_LIMIT         0x3
        #define SET_RESPONSE_MSG_LIMIT         0x4
        #define BACKGROUND_OPERATION_ABORT     0x5
    EVENTS      = 0x01,
        #define GET_RECORDS   0x0
        #define CLEAR_RECORDS   0x1
        #define GET_INTERRUPT_POLICY   0x2
        #define SET_INTERRUPT_POLICY   0x3
        #define GET_MCTP_EVENT_INTERRUPT_POLICY 0x4
        #define SET_MCTP_EVENT_INTERRUPT_POLICY 0x5
        #define GET_GAM_BUFFER 0x9
        #define SET_GAM_BUFFER 0xA
    FIRMWARE_UPDATE = 0x02,
        #define GET_INFO      0x0
        #define TRANSFER      0x1
        #define ACTIVATE      0x2
    TIMESTAMP   = 0x03,
        #define GET           0x0
        #define SET           0x1
    LOGS        = 0x04,
        #define GET_SUPPORTED 0x0
        #define GET_LOG       0x1
    FEATURES    = 0x05,
        #define GET_SUPPORTED 0x0
        #define GET_FEATURE   0x1
        #define SET_FEATURE   0x2
    MAINTENANCE = 0x06,
        #define PERFORM 0x0
    PBR_COMPONENT = 0x07,
        #define IDENTIFY_PBR_COMPONENT 0x0
        #define CLAIM_OWNERSHIP 0x1
        #define READ_CDAT 0x2
    IDENTIFY    = 0x40,
        #define MEMORY_DEVICE 0x0
    CCLS        = 0x41,
        #define GET_PARTITION_INFO     0x0
        #define GET_LSA       0x2
        #define SET_LSA       0x3
    HEALTH_INFO_ALERTS = 0x42,
        #define GET_HEALTH_INFO 0x0
        #define GET_ALERT_CONFIG 0x1
        #define SET_ALERT_CONFIG 0x2
    SANITIZE    = 0x44,
        #define OVERWRITE     0x0
        #define SECURE_ERASE  0x1
        #define MEDIA_OPERATIONS 0x2
    PERSISTENT_MEM = 0x45,
        #define GET_SECURITY_STATE     0x0
    MEDIA_AND_POISON = 0x43,
        #define GET_POISON_LIST        0x0
        #define INJECT_POISON          0x1
        #define CLEAR_POISON           0x2
        #define GET_SCAN_MEDIA_CAPABILITIES 0x3
        #define SCAN_MEDIA             0x4
        #define GET_SCAN_MEDIA_RESULTS 0x5
    DCD_CONFIG  = 0x48,
        #define GET_DC_CONFIG          0x0
        #define GET_DYN_CAP_EXT_LIST   0x1
        #define ADD_DYN_CAP_RSP        0x2
        #define RELEASE_DYN_CAP        0x3
    GFD_COMPONENT_MGMT = 0x49,
        #define IDENTIFY_GFD                0x0
        #define GET_GFD_STATUS              0x1
        #define GET_GFD_DC_REGION_CONFIG    0x2
        #define SET_GFD_DC_REGION_CONFIG    0x3
        #define GET_GFD_DC_REGION_EXT_LISTS 0x4
        #define GET_GFD_DMP_CONFIG          0x5
        #define SET_GFD_DMP_CONFIG          0x6
        #define GFD_DC_ADD                  0x7
        #define GFD_DC_RELEASE              0x8
        #define GFD_DC_ADD_REFERENCE        0x9
        #define GFD_DC_REMOVE_REFERENCE     0xA
        #define GFD_DC_LIST_TAGS            0xB
        #define GET_GFD_SAT_ENTRY           0xC
        #define SET_GFD_SAT_ENTRY           0xD
        #define GET_GFD_QOS_CONTROL         0xE
        #define SET_GFD_QOS_CONTROL         0xF
        #define GET_GFD_QOS_STATUS          0x10
        #define GET_GFD_QOS_BW_LIMIT        0x11
        #define SET_GFD_QOS_BW_LIMIT        0x12
        #define GET_GDT_CONFIG              0x13
        #define SET_GDT_CONFIG              0x14
    PHYSICAL_SWITCH = 0x51,
        #define IDENTIFY_SWITCH_DEVICE      0x0
        #define GET_PHYSICAL_PORT_STATE     0x1
        #define PHYSICAL_PORT_CONTROL       0x2
    VIRTUAL_SWITCH = 0x52,
        #define GET_VIRTUAL_CXL_SWITCH_INFO 0x0
    TUNNEL = 0x53,
        #define MANAGEMENT_COMMAND     0x0
    FMAPI_DCD_MGMT = 0x56,
        #define GET_DCD_INFO    0x0
        #define GET_HOST_DC_REGION_CONFIG   0x1
        #define SET_DC_REGION_CONFIG        0x2
        #define GET_DC_REGION_EXTENT_LIST   0x3
        #define INITIATE_DC_ADD             0x4
        #define INITIATE_DC_RELEASE         0x5
    PBR_SWITCH = 0x57,
        #define IDENTIFY_PBR_SWITCH         0x0
        #define FABRIC_CRAWL_OUT            0x1
        #define GET_PBR_LINK_PARTNER_INFO   0x2
        #define GET_PID_TARGET_LIST         0x3
        #define CONFIGURE_PID_ASSIGNMENT    0x4
        #define GET_PID_BINDING             0x5
        #define CONFIGURE_PID_BINDING       0x6
        #define GET_TABLE_DESCRIPTORS       0x7
        #define GET_DRT                     0x8
        #define SET_DRT                     0x9
        #define GET_RGT                     0xA
        #define SET_RGT                     0xB
    GAE = 0x58,
        #define IDENTIFY_GAE                0x0
        #define GET_PID_INTERRUPT_VECTOR    0x1
        #define GET_PID_ACCESS_VECTORS      0x2
        #define GET_FAST_IDT_CAPABILITIES   0x3
        #define SET_FAST_IDT_CONFIG         0x4
        #define GET_FAST_SEGMENT_ENTRIES    0x5
        #define SET_FAST_SEGMENT_ENTRIES    0x6
        #define GET_IDT_DPID_ENTRIES        0x7
        #define SET_IDT_DPID_ENTRIES        0x8
        #define PROXY_GFD_MGMT_CMD          0x9
        #define GET_PROXY_THREAD_STATUS     0xA
        #define CANCEL_PROXY_THREAD         0xB
    GAE_MGMT = 0x59,
        #define IDENTIFY_VCS_GAE            0x0
        #define GET_VCS_PID_ACCESS_VECTORS  0x1
        #define CONFIGURE_VCS_PID_ACCESS    0x2
        #define GET_VENDPREFIXL0_STATE      0x3
        #define SET_VENDPREFIXL0_STATE      0x4
};

/* CCI Message Format CXL r3.1 Figure 7-19 */
typedef struct CXLCCIMessage CXLCCIMessage;
struct CXLCCIMessage {
    uint8_t category;
#define CXL_CCI_CAT_REQ 0
#define CXL_CCI_CAT_RSP 1
    uint8_t tag;
    uint8_t resv1;
    uint8_t command;
    uint8_t command_set;
    uint8_t pl_length[3];
    uint16_t rc;
    uint16_t vendor_specific;
    uint8_t payload[];
} QEMU_PACKED;
QEMU_BUILD_BUG_ON(sizeof(CXLCCIMessage) != CXL_CCI_MSG_HDR_SIZE);

/* Message Payload Length of CCI message @msg, CXL r4.0 Table 7-16 */
static size_t cxl_cci_msg_pl_length(const CXLCCIMessage *msg)
{
    return lduw_le_p(msg->pl_length) | (msg->pl_length[2] & 0x1f) << 16;
}

/*
 * Check @req, the CCI message (CXL r4.0 Table 7-16) of @req_len bytes that
 * a tunnelling command carries: a request, whose payload fills it.
 */
static CXLRetCode cxl_cci_tunnel_check(const uint8_t *req, size_t req_len)
{
    const CXLCCIMessage *msg = (const void *)req;

    /* Enough room for a minimum sized message, with no payload */
    if (req_len < sizeof(*msg) ||
        cxl_cci_msg_pl_length(msg) != req_len - sizeof(*msg)) {
        return CXL_MBOX_INVALID_PAYLOAD_LENGTH;
    }
    if ((msg->category & 0xf) != CXL_CCI_CAT_REQ) {
        return CXL_MBOX_INVALID_INPUT;
    }

    return CXL_MBOX_SUCCESS;
}

/*
 * "Components shall terminate the processing of a request that includes
 * more than two layers of tunneling and provide an Unsupported return
 * code" (CXL r4.0 Section 7.7.13.2). Each Tunnel Management Command or
 * Fabric Crawl Out is a layer (PBR design, section 7.5).
 */
#define CXL_CCI_MAX_TUNNEL_LAYERS 2

/*
 * Whether a tunnelling command on @cci would be one layer too many: one
 * on a CCI that a request reached through n layers is layer n + 1
 */
static bool cxl_cci_tunnel_too_deep(const CXLCCI *cci)
{
    return cci->tunnel_layers + 1 > CXL_CCI_MAX_TUNNEL_LAYERS;
}

/*
 * The smallest Response Message Limit, 2^8 bytes (CXL r4.0 Section
 * 8.2.10.1.4, Table 8-219)
 */
#define CXL_CCI_MIN_RSP_LIMIT 256

/*
 * Process the request @req, of @req_len bytes, that a tunnelling command,
 * or a proxy, carries, checked with cxl_cci_tunnel_check(), on the CCI
 * @target, and put the response message in @rsp, in at most @rsp_max
 * bytes, its length in *@rsp_len. The return code of the carried
 * command is in the response; that returned is for the tunnelling
 * command. @target sees the request as carried by @layers layers of
 * tunnelling, and as sent by @spid (see cxl_pbr_requester()).
 *
 * @req and @rsp may be in the same buffer, at different offsets, so the
 * request is copied first, and the response put in place last.
 *
 * The tunnelled response must fit in @rsp: while the command is processed,
 * the maximum response of @target is what fits, as a power of 2, which
 * Identify and Get Response Message Limit report it as (Tables 8-216 and
 * 8-218), but no less than the smallest response limit, which commands
 * rely on. A response that still does not fit is an Internal Error.
 *
 * That is also the maximum request: "The component shall return a
 * response message with the 'Invalid Payload Length' return code for all
 * received request messages with Message Payload Length that exceeds the
 * maximum size advertised" by Identify (Table 8-216). Such a request is
 * not processed, and the tunnelling command succeeds with that response.
 */
static CXLRetCode cxl_cci_forward_exec(CXLCCI *target, uint8_t layers,
                                       uint16_t spid,
                                       const uint8_t *req, size_t req_len,
                                       uint8_t *rsp, size_t rsp_max,
                                       size_t *rsp_len)
{
    g_autofree CXLCCIMessage *msg = g_memdup2(req, req_len);
    g_autofree uint8_t *pl_out = NULL;
    CXLCCIMessage *out = (void *)rsp;
    size_t payload_max = target->payload_max;
    uint8_t tunnel_layers = target->tunnel_layers;
    bool pbr_forwarded = target->pbr_forwarded;
    uint16_t pbr_spid = target->pbr_spid;
    size_t room, length_out;
    bool bg_started;
    int rc;

    if (rsp_max < sizeof(*out)) {
        return CXL_MBOX_INTERNAL_ERROR;
    }
    room = rsp_max - sizeof(*out);

    /* Commands write fixed size responses whatever their limit */
    pl_out = g_malloc0(MAX(payload_max, CXL_MAILBOX_MAX_PAYLOAD_SIZE));
    target->payload_max = MIN(payload_max,
                              MAX(pow2floor(room), CXL_CCI_MIN_RSP_LIMIT));
    target->tunnel_layers = layers;
    target->pbr_forwarded = true;
    target->pbr_spid = spid;
    if (cxl_cci_msg_pl_length(msg) > target->payload_max) {
        rc = CXL_MBOX_INVALID_PAYLOAD_LENGTH;
        length_out = 0;
    } else {
        rc = cxl_process_cci_message(target, msg->command_set, msg->command,
                                     cxl_cci_msg_pl_length(msg), msg->payload,
                                     &length_out, pl_out, &bg_started);
    }
    target->tunnel_layers = tunnel_layers;
    target->pbr_forwarded = pbr_forwarded;
    target->pbr_spid = pbr_spid;
    /* Set Response Message Limit sets it for good, other commands do not */
    if (msg->command_set != INFOSTAT ||
        msg->command != SET_RESPONSE_MSG_LIMIT || rc != CXL_MBOX_SUCCESS) {
        target->payload_max = payload_max;
    }
    if (length_out > room) {
        return CXL_MBOX_INTERNAL_ERROR;
    }

    /* The rest of the response message, CXL r4.0 Table 7-16 */
    memset(out, 0, sizeof(*out));
    out->category = CXL_CCI_CAT_RSP;
    out->tag = msg->tag;
    out->command = msg->command;
    out->command_set = msg->command_set;
    st24_le_p(out->pl_length, length_out);
    stw_le_p(&out->rc, rc);
    memcpy(out->payload, pl_out, length_out);
    *rsp_len = sizeof(*out) + length_out;

    return CXL_MBOX_SUCCESS;
}

/*
 * Process the request @req that a tunnelling command on @cci carries, as
 * cxl_cci_forward_exec() does: @target sees it as carried by one more
 * layer of tunnelling than @cci saw the tunnelling command, and as sent
 * by the FM that sent that command.
 */
static CXLRetCode cxl_cci_tunnel_exec(CXLCCI *cci, CXLCCI *target,
                                      const uint8_t *req, size_t req_len,
                                      uint8_t *rsp, size_t rsp_max,
                                      size_t *rsp_len)
{
    /* @target may be @cci itself: what @cci saw is read first */
    return cxl_cci_forward_exec(target, cci->tunnel_layers + 1,
                                cxl_pbr_cci_requester(cci), req, req_len,
                                rsp, rsp_max, rsp_len);
}

/*
 * CXL r4.0 Section 7.6.7.3.1: Tunnel Management Command (Opcode 5300h)
 *
 * This command is only defined to an MLD FM Owned LD or an MHD
 */
static CXLRetCode cmd_tunnel_management_cmd(const struct cxl_cmd *cmd,
                                            uint8_t *payload_in,
                                            size_t len_in,
                                            uint8_t *payload_out,
                                            size_t *len_out,
                                            CXLCCI *cci)
{
    PCIDevice *tunnel_target;
    CXLCCI *target_cci;
    struct {
        uint8_t port_or_ld_id;
        uint8_t target_type;
        uint16_t size;
        CXLCCIMessage ccimessage;
    } QEMU_PACKED *in;
    struct {
        uint16_t resp_len;
        uint8_t resv[2];
        CXLCCIMessage ccimessage;
    } QEMU_PACKED *out;
    size_t size, rsp_len;
    int rc;

    /*
     * A Multi-Headed device takes up to three layers (Section 7.6.7.3.1),
     * but none is modeled: the same two as for Fabric Crawl Out apply,
     * before anything else. No CCI that QEMU reaches through two layers
     * has this command yet, so this never fails.
     */
    if (cxl_cci_tunnel_too_deep(cci)) {
        return CXL_MBOX_UNSUPPORTED;
    }
    if (cmd->in < sizeof(*in)) {
        return CXL_MBOX_INVALID_INPUT;
    }
    in = (void *)payload_in;
    out = (void *)payload_out;

    if (len_in < sizeof(*in)) {
        return CXL_MBOX_INVALID_PAYLOAD_LENGTH;
    }
    size = lduw_le_p(&in->size);
    /* Length of input payload should be in->size + a wrapping tunnel header */
    if (size != len_in - offsetof(typeof(*in), ccimessage)) {
        return CXL_MBOX_INVALID_PAYLOAD_LENGTH;
    }
    rc = cxl_cci_tunnel_check((uint8_t *)&in->ccimessage, size);
    if (rc != CXL_MBOX_SUCCESS) {
        return rc;
    }

    if (in->target_type != 0) {
        qemu_log_mask(LOG_UNIMP,
                      "Tunneled Command sent to non existent FM-LD");
        return CXL_MBOX_INVALID_INPUT;
    }

    /*
     * Target of a tunnel unfortunately depends on type of CCI readint
     * the message.
     * If in a switch, then it's the port number.
     * If in an MLD it is the ld number.
     * If in an MHD target type indicate where we are going.
     */
    if (object_dynamic_cast(OBJECT(cci->d), TYPE_CXL_TYPE3)) {
        CXLType3Dev *ct3d = CXL_TYPE3(cci->d);
        if (in->port_or_ld_id != 0) {
            /* Only pretending to have one for now! */
            return CXL_MBOX_INVALID_INPUT;
        }
        target_cci = &ct3d->ld0_cci;
    } else if (object_dynamic_cast(OBJECT(cci->d), TYPE_CXL_USP)) {
        CXLUpstreamPort *usp = CXL_USP(cci->d);

        /*
         * The valid targets are "switch MLD Ports, valid LDs within an
         * MLD, and the LD Pool CCI in a Multi-Headed device" (CXL r4.0
         * Section 7.6.7.3.1). A PBR switch models no MLD port, so none
         * of its ports is one: a Type 3 device below it is an SLD.
         */
        if (usp->pbr) {
            return CXL_MBOX_INVALID_INPUT;
        }
        tunnel_target = pcie_find_port_by_pn(&PCI_BRIDGE(usp)->sec_bus,
                                             in->port_or_ld_id);
        if (!tunnel_target) {
            return CXL_MBOX_INVALID_INPUT;
        }
        tunnel_target =
            pci_bridge_get_sec_bus(PCI_BRIDGE(tunnel_target))->devices[0];
        if (!tunnel_target) {
            return CXL_MBOX_INVALID_INPUT;
        }
        if (object_dynamic_cast(OBJECT(tunnel_target), TYPE_CXL_TYPE3)) {
            CXLType3Dev *ct3d = CXL_TYPE3(tunnel_target);
            /* Tunneled VDMs always land on FM Owned LD */
            target_cci = &ct3d->vdm_fm_owned_ld_mctp_cci;
        } else {
            return CXL_MBOX_INVALID_INPUT;
        }
    } else {
        return CXL_MBOX_INVALID_INPUT;
    }

    rc = cxl_cci_tunnel_exec(cci, target_cci, (uint8_t *)&in->ccimessage,
                             size, (uint8_t *)&out->ccimessage,
                             cci->payload_max -
                             offsetof(typeof(*out), ccimessage), &rsp_len);
    if (rc != CXL_MBOX_SUCCESS) {
        return rc;
    }
    stw_le_p(&out->resp_len, rsp_len);
    memset(out->resv, 0, sizeof(out->resv));
    *len_out = offsetof(typeof(*out), ccimessage) + rsp_len;

    return CXL_MBOX_SUCCESS;
}

static CXLRetCode cmd_events_get_records(const struct cxl_cmd *cmd,
                                         uint8_t *payload_in, size_t len_in,
                                         uint8_t *payload_out, size_t *len_out,
                                         CXLCCI *cci)
{
    CXLDeviceState *cxlds = &CXL_TYPE3(cci->d)->cxl_dstate;
    CXLGetEventPayload *pl;
    uint8_t log_type;
    int max_recs;

    if (cmd->in < sizeof(log_type)) {
        return CXL_MBOX_INVALID_INPUT;
    }

    log_type = payload_in[0];

    pl = (CXLGetEventPayload *)payload_out;

    max_recs = (cxlds->payload_size - CXL_EVENT_PAYLOAD_HDR_SIZE) /
                CXL_EVENT_RECORD_SIZE;
    if (max_recs > 0xFFFF) {
        max_recs = 0xFFFF;
    }

    return cxl_event_get_records(cxlds, pl, log_type, max_recs, len_out);
}

static CXLRetCode cmd_events_clear_records(const struct cxl_cmd *cmd,
                                           uint8_t *payload_in,
                                           size_t len_in,
                                           uint8_t *payload_out,
                                           size_t *len_out,
                                           CXLCCI *cci)
{
    CXLDeviceState *cxlds = &CXL_TYPE3(cci->d)->cxl_dstate;
    CXLClearEventPayload *pl;

    pl = (CXLClearEventPayload *)payload_in;

    /* CXL r4.0 Table 8-233: 6 bytes and the Event Record Handles */
    if (len_in < sizeof(*pl) ||
        len_in != sizeof(*pl) + sizeof(*pl->handle) * pl->nr_recs) {
        return CXL_MBOX_INVALID_PAYLOAD_LENGTH;
    }

    *len_out = 0;
    return cxl_event_clear_records(cxlds, pl);
}

static CXLRetCode cmd_events_get_interrupt_policy(const struct cxl_cmd *cmd,
                                                  uint8_t *payload_in,
                                                  size_t len_in,
                                                  uint8_t *payload_out,
                                                  size_t *len_out,
                                                  CXLCCI *cci)
{
    CXLDeviceState *cxlds = &CXL_TYPE3(cci->d)->cxl_dstate;
    CXLEventInterruptPolicy *policy;
    CXLEventLog *log;

    policy = (CXLEventInterruptPolicy *)payload_out;

    log = &cxlds->event_logs[CXL_EVENT_TYPE_INFO];
    if (log->irq_enabled) {
        policy->info_settings = CXL_EVENT_INT_SETTING(log->irq_vec);
    }

    log = &cxlds->event_logs[CXL_EVENT_TYPE_WARN];
    if (log->irq_enabled) {
        policy->warn_settings = CXL_EVENT_INT_SETTING(log->irq_vec);
    }

    log = &cxlds->event_logs[CXL_EVENT_TYPE_FAIL];
    if (log->irq_enabled) {
        policy->failure_settings = CXL_EVENT_INT_SETTING(log->irq_vec);
    }

    log = &cxlds->event_logs[CXL_EVENT_TYPE_FATAL];
    if (log->irq_enabled) {
        policy->fatal_settings = CXL_EVENT_INT_SETTING(log->irq_vec);
    }

    log = &cxlds->event_logs[CXL_EVENT_TYPE_DYNAMIC_CAP];
    if (log->irq_enabled) {
        /* Dynamic Capacity borrows the same vector as info */
        policy->dyn_cap_settings = CXL_INT_MSI_MSIX;
    }

    *len_out = sizeof(*policy);
    return CXL_MBOX_SUCCESS;
}

static CXLRetCode cmd_events_set_interrupt_policy(const struct cxl_cmd *cmd,
                                                  uint8_t *payload_in,
                                                  size_t len_in,
                                                  uint8_t *payload_out,
                                                  size_t *len_out,
                                                  CXLCCI *cci)
{
    CXLDeviceState *cxlds = &CXL_TYPE3(cci->d)->cxl_dstate;
    CXLEventInterruptPolicy *policy;
    CXLEventLog *log;

    if (len_in < CXL_EVENT_INT_SETTING_MIN_LEN) {
        return CXL_MBOX_INVALID_PAYLOAD_LENGTH;
    }

    policy = (CXLEventInterruptPolicy *)payload_in;

    log = &cxlds->event_logs[CXL_EVENT_TYPE_INFO];
    log->irq_enabled = (policy->info_settings & CXL_EVENT_INT_MODE_MASK) ==
                        CXL_INT_MSI_MSIX;

    log = &cxlds->event_logs[CXL_EVENT_TYPE_WARN];
    log->irq_enabled = (policy->warn_settings & CXL_EVENT_INT_MODE_MASK) ==
                        CXL_INT_MSI_MSIX;

    log = &cxlds->event_logs[CXL_EVENT_TYPE_FAIL];
    log->irq_enabled = (policy->failure_settings & CXL_EVENT_INT_MODE_MASK) ==
                        CXL_INT_MSI_MSIX;

    log = &cxlds->event_logs[CXL_EVENT_TYPE_FATAL];
    log->irq_enabled = (policy->fatal_settings & CXL_EVENT_INT_MODE_MASK) ==
                        CXL_INT_MSI_MSIX;

    /* DCD is optional */
    if (len_in < sizeof(*policy)) {
        return CXL_MBOX_SUCCESS;
    }

    log = &cxlds->event_logs[CXL_EVENT_TYPE_DYNAMIC_CAP];
    log->irq_enabled = (policy->dyn_cap_settings & CXL_EVENT_INT_MODE_MASK) ==
                        CXL_INT_MSI_MSIX;

    *len_out = 0;
    return CXL_MBOX_SUCCESS;
}

/* CXL r4.0 Section 8.2.10.1.1, Table 8-216 */
typedef struct CXLIdentifyOut {
    uint16_t pcie_vid;
    uint16_t pcie_did;
    uint16_t pcie_subsys_vid;
    uint16_t pcie_subsys_id;
    uint64_t sn;
    uint8_t max_message_size;
    uint8_t component_type;
} QEMU_PACKED CXLIdentifyOut;
QEMU_BUILD_BUG_ON(sizeof(CXLIdentifyOut) != 18);

/* Component Type, Table 8-216 */
#define CXL_IDENTIFY_SWITCH     0x0
#define CXL_IDENTIFY_TYPE3      0x3
#define CXL_IDENTIFY_GFD        0x4

/*
 * Fill in the Identify response on @cci. A PBR switch, hosting a CCI that
 * is no PCI function, and a GFD, which has none, have PCIe IDs of their
 * own.
 */
static void cxl_cci_fill_identify(CXLCCI *cci, CXLIdentifyOut *out)
{
    memset(out, 0, sizeof(*out));
    if (object_dynamic_cast(OBJECT(cci->d), TYPE_CXL_PBR_SWITCH)) {
        CXLPBRSwitch *s = CXL_PBR_SWITCH(cci->d);

        stw_le_p(&out->pcie_vid, s->vid);
        stw_le_p(&out->pcie_did, s->did);
        stw_le_p(&out->pcie_subsys_vid, s->ssvid);
        stw_le_p(&out->pcie_subsys_id, s->ssid);
        stq_le_p(&out->sn, s->sn);
        out->component_type = CXL_IDENTIFY_SWITCH;
    } else if (object_dynamic_cast(OBJECT(cci->d), TYPE_CXL_GFD)) {
        CXLGFD *gfd = CXL_GFD(cci->d);

        stw_le_p(&out->pcie_vid, gfd->vid);
        stw_le_p(&out->pcie_did, gfd->did);
        stq_le_p(&out->sn, gfd->sn);
        out->component_type = CXL_IDENTIFY_GFD;
    } else if (object_dynamic_cast(OBJECT(cci->d), TYPE_CXL_USP)) {
        PCIDeviceClass *class = PCI_DEVICE_GET_CLASS(cci->d);

        stw_le_p(&out->pcie_vid, class->vendor_id);
        stw_le_p(&out->pcie_did, class->device_id);
        stq_le_p(&out->sn, CXL_USP(cci->d)->sn);
        /* Subsystem info not defined for a USP */
        out->component_type = CXL_IDENTIFY_SWITCH;
    } else if (object_dynamic_cast(OBJECT(cci->d), TYPE_CXL_TYPE3)) {
        PCIDeviceClass *class = PCI_DEVICE_GET_CLASS(cci->d);
        PCIDevice *pci_dev = PCI_DEVICE(cci->d);

        stw_le_p(&out->pcie_vid, class->vendor_id);
        stw_le_p(&out->pcie_did, class->device_id);
        stq_le_p(&out->sn, CXL_TYPE3(cci->d)->sn);
        /*
         * We can't always use class->subsystem_vendor_id as
         * it is not set if the defaults are used.
         */
        stw_le_p(&out->pcie_subsys_vid,
                 pci_get_word(pci_dev->config + PCI_SUBSYSTEM_VENDOR_ID));
        stw_le_p(&out->pcie_subsys_id,
                 pci_get_word(pci_dev->config + PCI_SUBSYSTEM_ID));
        out->component_type = CXL_IDENTIFY_TYPE3;
    }

    out->max_message_size = (uint8_t)log2(cci->payload_max);
}

/* CXL r4.0 Section 8.2.10.1.1: Identify (Opcode 0001h) */
static CXLRetCode cmd_infostat_identify(const struct cxl_cmd *cmd,
                                        uint8_t *payload_in,
                                        size_t len_in,
                                        uint8_t *payload_out,
                                        size_t *len_out,
                                        CXLCCI *cci)
{
    cxl_cci_fill_identify(cci, (CXLIdentifyOut *)payload_out);
    *len_out = sizeof(CXLIdentifyOut);
    return CXL_MBOX_SUCCESS;
}

/* CXL r3.1 section 8.2.9.1.3: Get Response Message Limit (Opcode 0003h) */
static CXLRetCode cmd_get_response_msg_limit(const struct cxl_cmd *cmd,
                                             uint8_t *payload_in,
                                             size_t len_in,
                                             uint8_t *payload_out,
                                             size_t *len_out,
                                             CXLCCI *cci)
{
    struct {
        uint8_t rsp_limit;
    } QEMU_PACKED *get_rsp_msg_limit = (void *)payload_out;
    QEMU_BUILD_BUG_ON(sizeof(*get_rsp_msg_limit) != 1);

    get_rsp_msg_limit->rsp_limit = (uint8_t)log2(cci->payload_max);

    *len_out = sizeof(*get_rsp_msg_limit);
    return CXL_MBOX_SUCCESS;
}

/* CXL r3.1 section 8.2.9.1.4: Set Response Message Limit (Opcode 0004h) */
static CXLRetCode cmd_set_response_msg_limit(const struct cxl_cmd *cmd,
                                             uint8_t *payload_in,
                                             size_t len_in,
                                             uint8_t *payload_out,
                                             size_t *len_out,
                                             CXLCCI *cci)
{
    struct {
        uint8_t rsp_limit;
    } QEMU_PACKED *in = (void *)payload_in;
    QEMU_BUILD_BUG_ON(sizeof(*in) != 1);
    struct {
        uint8_t rsp_limit;
    } QEMU_PACKED *out = (void *)payload_out;
    QEMU_BUILD_BUG_ON(sizeof(*out) != 1);

    if (in->rsp_limit < 8 || in->rsp_limit > 10) {
        return CXL_MBOX_INVALID_INPUT;
    }

    cci->payload_max = 1 << in->rsp_limit;
    out->rsp_limit = in->rsp_limit;

    *len_out = sizeof(*out);
    return CXL_MBOX_SUCCESS;
}

static void cxl_set_dsp_active_bm(PCIBus *b, PCIDevice *d,
                                  void *private)
{
    uint8_t *bm = private;
    if (object_dynamic_cast(OBJECT(d), TYPE_CXL_DSP)) {
        uint8_t port = PCIE_PORT(d)->port;
        bm[port / 8] |= 1 << (port % 8);
    }
}

/* CXL r4.0 Section 7.6.7.1.1, Table 7-18 */
typedef struct CXLIdentifySwitchDeviceOut {
    uint8_t ingress_port_id;
    uint8_t rsvd;
    uint8_t num_physical_ports;
    uint8_t num_vcss;
    uint8_t active_port_bitmask[0x20];
    uint8_t active_vcs_bitmask[0x20];
    uint16_t total_vppbs;
    uint16_t bound_vppbs;
    uint8_t num_hdm_decoders_per_usp;
} QEMU_PACKED CXLIdentifySwitchDeviceOut;
QEMU_BUILD_BUG_ON(sizeof(CXLIdentifySwitchDeviceOut) != 0x49);

/*
 * The ports, VCSs and vPPBs of the PBR switch @s, from the roles of its
 * physical ports and its VCSs: the switch may have ports that are no PCI
 * device, and no upstream port at all. The vDSPs and vUSPs of the
 * switch's VCSs are vPPBs, but no physical ports.
 */
static void cxl_pbr_identify_switch_ports(const CXLPBRSwitch *s,
                                          CXLIdentifySwitchDeviceOut *out)
{
    uint16_t vppbs, bound;
    int port, i;

    for (port = 0; port < CXL_PBR_MAX_PORTS; port++) {
        /*
         * An FPort, or the DSP above a GFD, is a physical port, but no
         * vPPB of a VCS
         */
        if (s->port_role[port] != CXL_PBR_PORT_UNUSED) {
            out->num_physical_ports++;
            out->active_port_bitmask[port / 8] |= 1 << (port % 8);
        }
    }

    /*
     * Number of VCSs is the most the switch supports (Table 7-18), whatever
     * VCSs it has: those are in the Active VCS Bitmask
     */
    out->num_vcss = CXL_PBR_MAX_VCS;
    for (i = 0; i < CXL_PBR_MAX_VCS; i++) {
        if (s->vcs[i].usp) {
            out->active_vcs_bitmask[i / 8] |= 1 << (i % 8);
        }
    }
    cxl_pbr_switch_count_vppbs(s, &vppbs, &bound);
    stw_le_p(&out->total_vppbs, vppbs);
    stw_le_p(&out->bound_vppbs, bound);
}

/* CXL r4.0 Section 7.6.7.1.1: Identify Switch Device (Opcode 5100h) */
static CXLRetCode cmd_identify_switch_device(const struct cxl_cmd *cmd,
                                             uint8_t *payload_in,
                                             size_t len_in,
                                             uint8_t *payload_out,
                                             size_t *len_out,
                                             CXLCCI *cci)
{
    CXLIdentifySwitchDeviceOut *out = (void *)payload_out;
    CXLPBRSwitch *pbr = cxl_pbr_switch_from_cci(cci);

    *out = (CXLIdentifySwitchDeviceOut) {
        .num_hdm_decoders_per_usp = 4,
    };

    /* Depends on the CCI type */
    if (object_dynamic_cast(OBJECT(cci->intf), TYPE_PCIE_PORT)) {
        out->ingress_port_id = PCIE_PORT(cci->intf)->port;
    } else {
        /* MCTP? */
        out->ingress_port_id = 0;
    }

    if (pbr) {
        cxl_pbr_identify_switch_ports(pbr, out);
    } else {
        PCIEPort *usp = PCIE_PORT(cci->d);
        PCIBus *bus = &PCI_BRIDGE(cci->d)->sec_bus;
        int num_phys_ports = pcie_count_ds_ports(bus);

        out->num_physical_ports = num_phys_ports + 1; /* 1 USP */
        /* Not yet support multiple VCS - potentially tricky */
        out->num_vcss = 1;
        out->active_vcs_bitmask[0] = 0x1;
        stw_le_p(&out->total_vppbs, num_phys_ports + 1);
        stw_le_p(&out->bound_vppbs, num_phys_ports + 1);
        pci_for_each_device_under_bus(bus, cxl_set_dsp_active_bm,
                                      out->active_port_bitmask);
        out->active_port_bitmask[usp->port / 8] |= (1 << usp->port % 8);
    }

    *len_out = sizeof(*out);

    return CXL_MBOX_SUCCESS;
}

/*
 * CXL r4.0 Table 7-21: Get Physical Port State Port Information Block
 * Format
 */
typedef struct CXLPortStateInfo {
    uint8_t port_id;
    uint8_t config_state;
    uint8_t connected_device_mode;
    uint8_t rsv1;
    uint8_t connected_device_type;
    uint8_t supported_cxl_mode_bitmask;
    uint8_t max_link_width;
    uint8_t negotiated_link_width;
    uint8_t supported_link_speeds_vector;
    uint8_t max_link_speed;
    uint8_t current_link_speed;
    uint8_t ltssm_state;
    uint8_t first_lane_num;
    uint16_t link_state;
    uint8_t supported_ld_count;
} QEMU_PACKED CXLPortStateInfo;
QEMU_BUILD_BUG_ON(sizeof(CXLPortStateInfo) != 0x10);

/* The state of the downstream port @port_dev of a switch */
static CXLRetCode cxl_port_state_dsp(PCIDevice *port_dev, bool pbr,
                                     CXLPortStateInfo *port)
{
    PCIDevice *ds_dev = pci_bridge_get_sec_bus(PCI_BRIDGE(port_dev))
        ->devices[0];

    port->config_state = CXL_PORT_CONFIG_STATE_DSP;
    if (ds_dev) {
        if (object_dynamic_cast(OBJECT(ds_dev), TYPE_CXL_TYPE3)) {
            uint16_t lnksta2;

            if (!port_dev->exp.exp_cap) {
                return CXL_MBOX_INTERNAL_ERROR;
            }

            lnksta2 = port_dev->config_read(port_dev,
                          port_dev->exp.exp_cap + PCI_EXP_LNKSTA2,
                          sizeof(lnksta2));

            /*
             * A PBR switch models no MLD port: no LD-ID CAM and no vPPB
             * per LD (CXL r4.0 Section 7.7.6.6, Table 7-94). A Type 3
             * device below it negotiates no MLD link, which makes it an
             * SLD (Table 7-113). Below an HBR switch, assume MLD for now.
             */
            port->connected_device_type = pbr ?
                CXL_PORT_CONNECTED_DEV_TYPE_3_SLD :
                CXL_PORT_CONNECTED_DEV_TYPE_3_MLD;
            if (lnksta2 & PCI_EXP_LNKSTA2_FLIT) {
                port->connected_device_mode =
                    CXL_PORT_CONNECTED_DEV_MODE_256B;
            } else {
                port->connected_device_mode =
                    CXL_PORT_CONNECTED_DEV_MODE_68B_VH;
            }
        } else {
            port->connected_device_type = CXL_PORT_CONNECTED_DEV_TYPE_PCIE;
            port->connected_device_mode =
                CXL_PORT_CONNECTED_DEV_MODE_NOT_CXL_OR_DISCONN;
        }
    } else {
        port->connected_device_type = CXL_PORT_CONNECTED_DEV_TYPE_NONE;
        port->connected_device_mode =
            CXL_PORT_CONNECTED_DEV_MODE_NOT_CXL_OR_DISCONN;
    }
    /* DSP currently always support modes implemented in QEMU */
    port->supported_cxl_mode_bitmask = CXL_PORT_SUPPORTS_68B_VH |
        CXL_PORT_SUPPORTS_256B;
    /* The ports of a PBR switch are PBR capable */
    if (pbr) {
        port->supported_cxl_mode_bitmask |= CXL_PORT_SUPPORTS_PBR;
    }
    /*
     * Number of additional LDs the port supports (Table 7-21): with no
     * MLD port, none on a PBR switch
     */
    port->supported_ld_count = pbr ? 0 : 3;

    return CXL_MBOX_SUCCESS;
}

/* The state of the upstream port @port_dev of a switch */
static void cxl_port_state_usp(PCIDevice *port_dev, bool pbr,
                               CXLPortStateInfo *port)
{
    CXLUpstreamPort *usp = CXL_USP(port_dev);

    port->config_state = CXL_PORT_CONFIG_STATE_USP;
    port->connected_device_type = 0; /* Reserved for USP */
    port->connected_device_mode = 0; /* Reserved for USP */
    port->supported_cxl_mode_bitmask = CXL_PORT_SUPPORTS_68B_VH |
        (usp->flitmode ? CXL_PORT_SUPPORTS_256B : 0);
    /*
     * PBR Flit mode relies on PCIe Flit mode (CXL r4.0 Section 7.7.11.1,
     * Table 6-13), so the USP of a PBR switch is PBR capable only if it is
     * 256B Flit capable. GAE Support, valid for the USP of a PBR switch,
     * is bit 4 of Current Port Configuration State (Table 7-21).
     */
    if (pbr && usp->flitmode) {
        port->supported_cxl_mode_bitmask |= CXL_PORT_SUPPORTS_PBR;
    }
    if (pbr) {
        int vcs = cxl_pbr_switch_usp_vcs(usp->pbr, port_dev);

        if (vcs >= 0 && usp->pbr->vcs[vcs].gae) {
            port->config_state |= CXL_PORT_CONFIG_STATE_GAE_SUPPORT;
        }
    }
}

/*
 * The link of the switch port @port_dev, from its PCIe Capability, and
 * the reset state @perst of the port, if it has one
 */
static CXLRetCode cxl_port_state_link(PCIDevice *port_dev,
                                      CXLPhyPortPerst *perst,
                                      CXLPortStateInfo *port)
{
    uint16_t lnkcap, lnkcap2, lnksta;

    /* Information on status of this port in lnksta, lnkcap */
    if (!port_dev->exp.exp_cap) {
        return CXL_MBOX_INTERNAL_ERROR;
    }
    lnksta = port_dev->config_read(port_dev,
                                   port_dev->exp.exp_cap + PCI_EXP_LNKSTA,
                                   sizeof(lnksta));
    lnkcap = port_dev->config_read(port_dev,
                                   port_dev->exp.exp_cap + PCI_EXP_LNKCAP,
                                   sizeof(lnkcap));
    lnkcap2 = port_dev->config_read(port_dev,
                                    port_dev->exp.exp_cap + PCI_EXP_LNKCAP2,
                                    sizeof(lnkcap2));

    port->max_link_width = (lnkcap & PCI_EXP_LNKCAP_MLW) >> 4;
    port->negotiated_link_width = (lnksta & PCI_EXP_LNKSTA_NLW) >> 4;
    /* No definition for SLS field in linux/pci_regs.h */
    port->supported_link_speeds_vector = (lnkcap2 & 0xFE) >> 1;
    port->max_link_speed = lnkcap & PCI_EXP_LNKCAP_SLS;
    port->current_link_speed = lnksta & PCI_EXP_LNKSTA_CLS;
    /* TODO: Track down if we can get the rest of the info */
    port->ltssm_state = 0x7;
    port->first_lane_num = 0;
    stw_le_p(&port->link_state,
             perst ? CXL_PORT_LINK_STATE_FLAG_PERST_ASSERTED : 0);

    return CXL_MBOX_SUCCESS;
}

/*
 * The state of a Fabric Port of a PBR switch, linked to a Fabric Port of
 * another PBR switch (CXL r4.0 Table 7-21). The link has no PCIe
 * registers: it is reported up, in L0, at x16 and 64 GT/s.
 */
static void cxl_port_state_fabric(CXLPortStateInfo *port)
{
    port->config_state = CXL_PORT_CONFIG_STATE_FABRIC_PORT;
    /*
     * Connected Device Mode is "reserved for all values of Current Port
     * Configuration State except DSP"
     */
    port->connected_device_mode = 0;
    port->connected_device_type = CXL_PORT_CONNECTED_DEV_PBR_COMPONENT;
    /*
     * PBR Flit mode relies on PCIe Flit mode (Section 7.7.11.1, Table
     * 6-13), so the port is 256B Flit capable as well as PBR capable.
     */
    port->supported_cxl_mode_bitmask = CXL_PORT_SUPPORTS_68B_VH |
        CXL_PORT_SUPPORTS_256B | CXL_PORT_SUPPORTS_PBR;
    port->max_link_width = QEMU_PCI_EXP_LNK_X16;
    port->negotiated_link_width = QEMU_PCI_EXP_LNK_X16;
    /* 2.5 GT/s to 64 GT/s, as Supported Link Speeds Vector bits 0 to 5 */
    port->supported_link_speeds_vector = (1 << QEMU_PCI_EXP_LNK_64GT) - 1;
    port->max_link_speed = QEMU_PCI_EXP_LNK_64GT;
    port->current_link_speed = QEMU_PCI_EXP_LNK_64GT;
    port->ltssm_state = CXL_PORT_LTSSM_L0;
    port->first_lane_num = 0;
    stw_le_p(&port->link_state, 0);
    /* No MLD across a PBR link */
    port->supported_ld_count = 0;
}

/*
 * The state of the DSP of a PBR switch above a GFD, the switch end of a
 * GFD link (CXL r4.0 Section 7.7.11.1). A GFD is detected below a DSP,
 * with a PBR-enabled link (Table 7-113): the port is a DSP, connected in
 * PBR mode to a PBR component (Table 7-21). The link has no PCIe
 * registers, and is reported as that of a Fabric Port is.
 */
static void cxl_port_state_gfd_dsp(CXLPortStateInfo *port)
{
    cxl_port_state_fabric(port);
    port->config_state = CXL_PORT_CONFIG_STATE_DSP;
    port->connected_device_mode = CXL_PORT_CONNECTED_DEV_MODE_PBR;
}

/*
 * The state of physical port @pn of the PBR switch @s, from the role of
 * the port: the switch may have ports that are no PCI device, and any
 * number of upstream ports, none included, one per VCS. Invalid Input
 * for a port the switch does not have.
 */
static CXLRetCode cxl_pbr_port_state(CXLPBRSwitch *s, uint8_t pn,
                                     CXLPortStateInfo *port)
{
    PCIDevice *port_dev;
    CXLPhyPortPerst *perst;
    CXLRetCode ret;

    port_dev = cxl_pbr_switch_edge_port(s, pn);
    switch (s->port_role[pn]) {
    case CXL_PBR_PORT_HOST_EDGE:
        cxl_port_state_usp(port_dev, true, port);
        perst = &CXL_USP(port_dev)->perst;
        break;
    case CXL_PBR_PORT_DS_EDGE:
        ret = cxl_port_state_dsp(port_dev, true, port);
        if (ret != CXL_MBOX_SUCCESS) {
            return ret;
        }
        perst = cxl_dsp_get_perst(CXL_DSP(port_dev));
        break;
    case CXL_PBR_PORT_FABRIC:
        cxl_port_state_fabric(port);
        return CXL_MBOX_SUCCESS;
    case CXL_PBR_PORT_GFD_DSP:
        cxl_port_state_gfd_dsp(port);
        return CXL_MBOX_SUCCESS;
    default:
        return CXL_MBOX_INVALID_INPUT;
    }

    return cxl_port_state_link(port_dev, perst, port);
}

/* The state of physical port @pn of the HBR switch of upstream port @usp */
static CXLRetCode cxl_hbr_port_state(PCIDevice *usp, uint8_t pn,
                                     CXLPortStateInfo *port)
{
    PCIDevice *port_dev = pcie_find_port_by_pn(&PCI_BRIDGE(usp)->sec_bus, pn);
    CXLPhyPortPerst *perst;
    CXLRetCode ret;

    if (port_dev) { /* DSP */
        ret = cxl_port_state_dsp(port_dev, false, port);
        if (ret != CXL_MBOX_SUCCESS) {
            return ret;
        }
        perst = cxl_dsp_get_perst(CXL_DSP(port_dev));
    } else if (PCIE_PORT(usp)->port == pn) { /* USP */
        port_dev = usp;
        cxl_port_state_usp(port_dev, false, port);
        perst = &CXL_USP(usp)->perst;
    } else {
        return CXL_MBOX_INVALID_INPUT;
    }

    return cxl_port_state_link(port_dev, perst, port);
}

/* CXL r4.0 Section 7.6.7.1.2: Get Physical Port State (Opcode 5101h) */
static CXLRetCode cmd_get_physical_port_state(const struct cxl_cmd *cmd,
                                              uint8_t *payload_in,
                                              size_t len_in,
                                              uint8_t *payload_out,
                                              size_t *len_out,
                                              CXLCCI *cci)
{
    /* CXL r4.0 Table 7-19: Get Physical Port State Request Payload */
    struct cxl_fmapi_get_phys_port_state_req_pl {
        uint8_t num_ports;
        uint8_t ports[];
    } QEMU_PACKED *in;

    /* CXL r4.0 Table 7-20: Get Physical Port State Response Payload */
    struct cxl_fmapi_get_phys_port_state_resp_pl {
        uint8_t num_ports;
        uint8_t rsv1[3];
        CXLPortStateInfo ports[];
    } QEMU_PACKED *out;
    CXLPBRSwitch *pbr = cxl_pbr_switch_from_cci(cci);
    size_t pl_size;
    int i;

    in = (struct cxl_fmapi_get_phys_port_state_req_pl *)payload_in;
    out = (struct cxl_fmapi_get_phys_port_state_resp_pl *)payload_out;

    /* Number of Ports, then as many port IDs (Table 7-19) */
    if (len_in < sizeof(*in) ||
        len_in != sizeof(*in) + in->num_ports * sizeof(in->ports[0])) {
        return CXL_MBOX_INVALID_PAYLOAD_LENGTH;
    }
    /* Check if what was requested can fit */
    if (sizeof(*out) + sizeof(*out->ports) * in->num_ports > cci->payload_max) {
        return CXL_MBOX_INVALID_INPUT;
    }

    /* For success there should be a match for each requested */
    out->num_ports = in->num_ports;

    for (i = 0; i < in->num_ports; i++) {
        CXLPortStateInfo *port = &out->ports[i];
        CXLRetCode ret;

        memset(port, 0, sizeof(*port));
        if (pbr) {
            ret = cxl_pbr_port_state(pbr, in->ports[i], port);
        } else {
            ret = cxl_hbr_port_state(PCI_DEVICE(cci->d), in->ports[i], port);
        }
        if (ret != CXL_MBOX_SUCCESS) {
            return ret;
        }
        port->port_id = in->ports[i];
    }

    pl_size = sizeof(*out) + sizeof(*out->ports) * in->num_ports;
    *len_out = pl_size;

    return CXL_MBOX_SUCCESS;
}

static void *bg_assertcb(void *opaque)
{
    CXLPhyPortPerst *perst = opaque;

    /* holding reset phase for 100ms */
    while (perst->asrt_time--) {
        usleep(1000);
    }
    perst->issued_assert_perst = true;
    return NULL;
}

static CXLRetCode cxl_deassert_perst(Object *obj, CXLPhyPortPerst *perst)
{
    if (!perst->issued_assert_perst) {
        return CXL_MBOX_INTERNAL_ERROR;
    }

    QEMU_LOCK_GUARD(&perst->lock);
    resettable_release_reset(obj, RESET_TYPE_COLD);
    perst->issued_assert_perst = false;
    perst->asrt_time = ASSERT_WAIT_TIME_MS;

    return CXL_MBOX_SUCCESS;
}

static CXLRetCode cxl_assert_perst(Object *obj, CXLPhyPortPerst *perst)
{
    if (cxl_perst_asserted(perst)) {
        return CXL_MBOX_INTERNAL_ERROR;
    }

    QEMU_LOCK_GUARD(&perst->lock);
    resettable_assert_reset(obj, RESET_TYPE_COLD);
    qemu_thread_create(&perst->asrt_thread, "assert_thread", bg_assertcb,
                       perst, QEMU_THREAD_DETACHED);

    return CXL_MBOX_SUCCESS;
}

static CXLDownstreamPort *cxl_find_dsp_on_bus(PCIBus *bus, uint8_t pn)
{

    PCIDevice *port_dev = pcie_find_port_by_pn(bus, pn);

    if (object_dynamic_cast(OBJECT(port_dev), TYPE_CXL_DSP)) {
        return CXL_DSP(port_dev);
    }

    return NULL;
}

/* CXL r3.2 Section 7.6.7.1.3: Get Physical Port Control (Opcode 5102h) */
static CXLRetCode cmd_physical_port_control(const struct cxl_cmd *cmd,
                                            uint8_t *payload_in,
                                            size_t len_in,
                                            uint8_t *payload_out,
                                            size_t *len_out,
                                            CXLCCI *cci)
{
   CXLUpstreamPort *pp = CXL_USP(cci->d);
   CXLPhyPortPerst *perst;
   PCIDevice *dev;

   struct cxl_fmapi_get_physical_port_control_req_pl {
        uint8_t ppb_id;
        uint8_t ports_op;
    } QEMU_PACKED *in = (void *)payload_in;

    if (len_in < sizeof(*in)) {
        return CXL_MBOX_INVALID_PAYLOAD_LENGTH;
    }

    /*
     * The PPBs of a PBR switch are those of all its VCSs, whichever the
     * CCI is a function of. Only the PPBs of the VCSs are modeled: not the
     * PPB of a Fabric Port of a PBR switch, an ISL PPB (PBR design,
     * section 3), nor that of the DSP above a GFD, the end of a GFD link,
     * Invalid Input as a port the switch does not have.
     */
    if (pp->pbr) {
        dev = cxl_pbr_switch_edge_port(pp->pbr, in->ppb_id);
        if (!dev) {
            return CXL_MBOX_INVALID_INPUT;
        }
        perst = object_dynamic_cast(OBJECT(dev), TYPE_CXL_USP) ?
            &CXL_USP(dev)->perst : cxl_dsp_get_perst(CXL_DSP(dev));
    } else if (PCIE_PORT(pp)->port == in->ppb_id) {
        dev = PCI_DEVICE(pp);
        perst = &pp->perst;
    } else {
        CXLDownstreamPort *dsp =
            cxl_find_dsp_on_bus(&PCI_BRIDGE(pp)->sec_bus, in->ppb_id);

        if (!dsp) {
            return CXL_MBOX_INVALID_INPUT;
        }
        dev = PCI_DEVICE(dsp);
        perst = cxl_dsp_get_perst(dsp);
    }

    switch (in->ports_op) {
    case 0:
        return cxl_assert_perst(OBJECT(&dev->qdev), perst);
    case 1:
        return cxl_deassert_perst(OBJECT(&dev->qdev), perst);
    case 2: {
        if (!perst) {
            return CXL_MBOX_INVALID_INPUT;
        }

        if (perst->issued_assert_perst ||
            perst->asrt_time < ASSERT_WAIT_TIME_MS) {
            return CXL_MBOX_INTERNAL_ERROR;
        }
        device_cold_reset(&dev->qdev);
        return CXL_MBOX_SUCCESS;
    }
    default:
        return CXL_MBOX_INVALID_INPUT;
    }
}

/* CXL r4.0 Section 7.6.7.2.1, Table 7-32 */
typedef struct CXLGetVCSInfoIn {
    uint8_t start_vppb;
    uint8_t vppb_list_limit;
    uint8_t num_vcs;
    uint8_t vcs_id[];
} QEMU_PACKED CXLGetVCSInfoIn;
QEMU_BUILD_BUG_ON(sizeof(CXLGetVCSInfoIn) != 0x3);

/* CXL r4.0 Section 7.6.7.2.1, Table 7-34: a vPPB information entry */
typedef struct CXLVPPBInfo {
    uint8_t status;
    /*
     * Bound Port ID in Bits[7:0] and Bound LD ID in Bits[15:8], or for a
     * PBR switch and Binding Status 04h, Bound PID in Bits[11:0]
     */
    uint16_t bound;
    uint8_t rsvd;
} QEMU_PACKED CXLVPPBInfo;
QEMU_BUILD_BUG_ON(sizeof(CXLVPPBInfo) != 0x4);

/* CXL r4.0 Section 7.6.7.2.1, Table 7-34: a VCS information block */
typedef struct CXLVCSInfoBlock {
    uint8_t vcs_id;
    uint8_t state;
    uint8_t usp_id;
    uint8_t num_vppbs;
    CXLVPPBInfo vppb[];
} QEMU_PACKED CXLVCSInfoBlock;
QEMU_BUILD_BUG_ON(sizeof(CXLVCSInfoBlock) != 0x4);

/* CXL r4.0 Section 7.6.7.2.1, Table 7-33 */
typedef struct CXLGetVCSInfoOut {
    uint8_t num_vcs;
    uint8_t rsvd[3];
    uint8_t blocks[];
} QEMU_PACKED CXLGetVCSInfoOut;
QEMU_BUILD_BUG_ON(sizeof(CXLGetVCSInfoOut) != 0x4);

/* VCS State, CXL r4.0 Table 7-34 */
#define CXL_VCS_STATE_DISABLED      0x00
#define CXL_VCS_STATE_ENABLED       0x01
#define CXL_VCS_STATE_INVALID       0xff

/* vPPB Binding Status, CXL r4.0 Table 7-34 */
#define CXL_VPPB_UNBOUND            0x00
#define CXL_VPPB_BOUND_PORT         0x02
#define CXL_VPPB_BOUND_PID          0x04

/*
 * Number of vPPBs of VCS @vcs_id of the PBR switch @s, as Get Virtual CXL
 * Switch Info reports it: 0 if it has no such VCS. The field is 8-bit
 * (Table 7-34), and a VCS has at most 256 vPPBs, vPPB 0 to 255: one with
 * 256 is reported with 255.
 */
static uint8_t cxl_pbr_vcs_info_num_vppbs(const CXLPBRSwitch *s,
                                          uint8_t vcs_id)
{
    if (vcs_id >= CXL_PBR_MAX_VCS || !s->vcs[vcs_id].usp) {
        return 0;
    }

    return MIN(s->vcs[vcs_id].num_vppbs, UINT8_MAX);
}

/*
 * The vPPB information entry of vPPB @vppb of VCS @vcs_id of the PBR
 * switch @s, in @e (CXL r4.0 Table 7-34). The vPPBs of a VCS are numbered
 * as in Figure 7-6: its upstream port is vPPB 0, and its downstream ports
 * follow in device and function order, vDSPs included.
 *
 * The upstream port of a Host ES VCS and the Downstream Edge Ports are
 * bound to their physical ports, 02h, with Bound LD ID FFh, as "the value
 * is FFh" but for 03h: QEMU binds no LD. A vDSP of a Host ES VCS and the
 * vUSP of a Downstream ES VCS, no physical ports, are bound to the PID
 * that Configure PID Binding gives them, 04h, with the PID in Bits[11:0]
 * and Bits[15:12] reserved, and Unbound, 00h, until then. Identify Switch
 * Device counts the same vPPBs bound.
 *
 * The vPPB List Entry Count is min(vPPB List Limit, Number of vPPBs),
 * whatever Start vPPB is (Table 7-34), so there may be entries past the
 * last vPPB of the VCS, which the spec does not define: they are Unbound,
 * the Number of vPPBs telling them from vPPBs. For 00h, which neither
 * reading of bytes 5h-6h covers for a PBR switch, they are FFFFh, no port
 * and, as the spec says of the LD ID but for 03h, FFh.
 */
static void cxl_pbr_vcs_info_vppb(CXLPBRSwitch *s, uint8_t vcs_id,
                                  unsigned int vppb, CXLVPPBInfo *e)
{
    const CXLPBRVCS *vcs = &s->vcs[vcs_id];
    uint16_t pid = CXL_PBR_PID_NONE;
    CXLPBRVdsp *vdsp;
    PCIDevice *dsp;
    int port = -1;

    if (vppb >= cxl_pbr_vcs_info_num_vppbs(s, vcs_id)) {
        /* Past the last vPPB */
    } else if (vppb == 0) {
        if (vcs->downstream_es) {
            pid = vcs->bind_pid;
        } else {
            port = PCIE_PORT(vcs->usp)->port;
        }
    } else {
        vdsp = cxl_pbr_switch_vdsp(s, vcs_id, vppb);
        if (vdsp) {
            pid = vdsp->bind_pid;
        } else {
            dsp = cxl_pbr_switch_vppb_dsp(s, vcs_id, vppb);
            if (dsp) {
                port = PCIE_PORT(dsp)->port;
            }
        }
    }

    e->rsvd = 0;
    if (port >= 0) {
        e->status = CXL_VPPB_BOUND_PORT;
        stw_le_p(&e->bound, 0xff00 | port);
    } else if (pid != CXL_PBR_PID_NONE) {
        e->status = CXL_VPPB_BOUND_PID;
        stw_le_p(&e->bound, pid & CXL_PBR_PID_MASK);
    } else {
        e->status = CXL_VPPB_UNBOUND;
        stw_le_p(&e->bound, 0xffff);
    }
}

/*
 * The VCS information block of VCS @vcs_id of the PBR switch @s, in @b,
 * with @count vPPB entries from vPPB @start on (CXL r4.0 Table 7-34).
 *
 * The switch supports as many VCSs as Identify Switch Device reports in
 * its Number of VCSs, CXL_PBR_MAX_VCS (Table 7-18): a VCS ID below with no
 * upstream port is that of a Disabled VCS, 00h, with no vPPB, and any
 * other an Invalid VCS ID, FFh, "all subsequent field values are
 * invalid", 0, but for Number of vPPBs, 0, as the size of the block
 * follows from it. The USP ID of a Disabled VCS is not valid, and 0.
 *
 * The USP ID of a Downstream ES VCS, "the current VCS's fabric physical
 * Port ID", is that of cxl_pbr_switch_ds_es_fport(), and FFh if the
 * switch has no Fabric Port: no FM then reaches it but through the Switch
 * Mailbox CCI of the vUSP, which has no Virtual Switch Command Set.
 */
static void cxl_pbr_vcs_info_block(CXLPBRSwitch *s, uint8_t vcs_id,
                                   uint8_t start, uint8_t count,
                                   CXLVCSInfoBlock *b)
{
    const CXLPBRVCS *vcs;
    int port, i;

    memset(b, 0, sizeof(*b));
    b->vcs_id = vcs_id;
    if (vcs_id >= CXL_PBR_MAX_VCS) {
        b->state = CXL_VCS_STATE_INVALID;
        return;
    }
    vcs = &s->vcs[vcs_id];
    if (!vcs->usp) {
        b->state = CXL_VCS_STATE_DISABLED;
        return;
    }

    b->state = CXL_VCS_STATE_ENABLED;
    if (vcs->downstream_es) {
        port = cxl_pbr_switch_ds_es_fport(s, vcs_id);
        b->usp_id = port < 0 ? 0xff : port;
    } else {
        b->usp_id = PCIE_PORT(vcs->usp)->port;
    }
    b->num_vppbs = cxl_pbr_vcs_info_num_vppbs(s, vcs_id);
    for (i = 0; i < count; i++) {
        cxl_pbr_vcs_info_vppb(s, vcs_id, start + i, &b->vppb[i]);
    }
}

/*
 * CXL r4.0 Section 7.6.7.2.1: Get Virtual CXL Switch Info (Opcode 5200h)
 *
 * The blocks of the response follow the VCS IDs of the request, in its
 * order, with min(vPPB List Limit, Number of vPPBs) vPPB entries from
 * Start vPPB on (Table 7-34). vPPB List Limit and Number of VCSs "shall have a
 * minimum value of 1" (Table 7-32): 0 is Invalid Input.
 *
 * The response does not exceed the Response Message Limit of the CCI
 * (Section 8.2.10.1.3), and its Number of VCSs is that of the "VCS
 * information blocks returned" (Table 7-33), so it holds the blocks that
 * fit whole, from the first VCS ID of the request on: a block is never
 * cut short, as its size follows from its Number of vPPBs. When not even
 * the first block fits, which the spec does not cover, the request is
 * Invalid Input, as a response of no block would report on no VCS.
 */
static CXLRetCode cmd_virtual_switch_get_info(const struct cxl_cmd *cmd,
                                              uint8_t *payload_in,
                                              size_t len_in,
                                              uint8_t *payload_out,
                                              size_t *len_out,
                                              CXLCCI *cci)
{
    CXLGetVCSInfoIn *in = (void *)payload_in;
    CXLGetVCSInfoOut *out = (void *)payload_out;
    CXLPBRSwitch *s = cxl_pbr_switch_from_cci(cci);
    uint8_t ids[UINT8_MAX];
    uint8_t start, limit, num_vcs, count;
    size_t len = sizeof(*out);
    uint8_t *p;
    int i;

    if (!s) {
        return CXL_MBOX_UNSUPPORTED;
    }
    if (len_in < sizeof(*in) || len_in != sizeof(*in) + in->num_vcs) {
        return CXL_MBOX_INVALID_PAYLOAD_LENGTH;
    }
    if (!in->vppb_list_limit || !in->num_vcs) {
        return CXL_MBOX_INVALID_INPUT;
    }

    /* The input and output payloads may be the same buffer */
    start = in->start_vppb;
    limit = in->vppb_list_limit;
    num_vcs = in->num_vcs;
    memcpy(ids, in->vcs_id, num_vcs);

    memset(out, 0, sizeof(*out));
    p = out->blocks;
    for (i = 0; i < num_vcs; i++) {
        size_t size;

        count = MIN(limit, cxl_pbr_vcs_info_num_vppbs(s, ids[i]));
        size = sizeof(CXLVCSInfoBlock) + count * sizeof(CXLVPPBInfo);
        if (len + size > cci->payload_max) {
            break;
        }
        cxl_pbr_vcs_info_block(s, ids[i], start, count, (void *)p);
        p += size;
        len += size;
    }
    if (!i) {
        return CXL_MBOX_INVALID_INPUT;
    }

    out->num_vcs = i;
    *len_out = len;
    return CXL_MBOX_SUCCESS;
}

/* CXL r3.1 Section 8.2.9.1.2: Background Operation Status (Opcode 0002h) */
static CXLRetCode cmd_infostat_bg_op_sts(const struct cxl_cmd *cmd,
                                         uint8_t *payload_in,
                                         size_t len_in,
                                         uint8_t *payload_out,
                                         size_t *len_out,
                                         CXLCCI *cci)
{
    struct {
        uint8_t status;
        uint8_t rsvd;
        uint16_t opcode;
        uint16_t returncode;
        uint16_t vendor_ext_status;
    } QEMU_PACKED *bg_op_status;
    QEMU_BUILD_BUG_ON(sizeof(*bg_op_status) != 8);

    bg_op_status = (void *)payload_out;
    bg_op_status->status = cci->bg.complete_pct << 1;
    if (cci->bg.runtime > 0) {
        bg_op_status->status |= 1U << 0;
    }
    bg_op_status->opcode = cci->bg.opcode;
    bg_op_status->returncode = cci->bg.ret_code;
    *len_out = sizeof(*bg_op_status);

    return CXL_MBOX_SUCCESS;
}

/*
 * CXL r3.1 Section 8.2.9.1.5:
 * Request Abort Background Operation (Opcode 0005h)
 */
static CXLRetCode cmd_infostat_bg_op_abort(const struct cxl_cmd *cmd,
                                           uint8_t *payload_in,
                                           size_t len_in,
                                           uint8_t *payload_out,
                                           size_t *len_out,
                                           CXLCCI *cci)
{
    int bg_set = cci->bg.opcode >> 8;
    int bg_cmd = cci->bg.opcode & 0xff;
    const struct cxl_cmd *bg_c = &cci->cxl_cmd_set[bg_set][bg_cmd];

    if (!(bg_c->effect & CXL_MBOX_BACKGROUND_OPERATION_ABORT)) {
        return CXL_MBOX_REQUEST_ABORT_NOTSUP;
    }

    qemu_mutex_lock(&cci->bg.lock);
    if (cci->bg.runtime) {
        /* operation is near complete, let it finish */
        if (cci->bg.complete_pct < 85) {
            timer_del(cci->bg.timer);
            cci->bg.ret_code = CXL_MBOX_ABORTED;
            cci->bg.starttime = 0;
            cci->bg.runtime = 0;
            cci->bg.aborted = true;
        }
    }
    qemu_mutex_unlock(&cci->bg.lock);

    return CXL_MBOX_SUCCESS;
}

#define CXL_FW_SLOTS 2
#define CXL_FW_SIZE  0x02000000 /* 32 mb */

/* CXL r3.1 Section 8.2.9.3.1: Get FW Info (Opcode 0200h) */
static CXLRetCode cmd_firmware_update_get_info(const struct cxl_cmd *cmd,
                                               uint8_t *payload_in,
                                               size_t len,
                                               uint8_t *payload_out,
                                               size_t *len_out,
                                               CXLCCI *cci)
{
    CXLType3Dev *ct3d = CXL_TYPE3(cci->d);
    CXLDeviceState *cxl_dstate = &ct3d->cxl_dstate;
    struct {
        uint8_t slots_supported;
        uint8_t slot_info;
        uint8_t caps;
        uint8_t rsvd[0xd];
        char fw_rev1[0x10];
        char fw_rev2[0x10];
        char fw_rev3[0x10];
        char fw_rev4[0x10];
    } QEMU_PACKED *fw_info;
    QEMU_BUILD_BUG_ON(sizeof(*fw_info) != 0x50);

    if (!QEMU_IS_ALIGNED(cxl_dstate->vmem_size, CXL_CAPACITY_MULTIPLIER) ||
        !QEMU_IS_ALIGNED(cxl_dstate->pmem_size, CXL_CAPACITY_MULTIPLIER) ||
        !QEMU_IS_ALIGNED(ct3d->dc.total_capacity, CXL_CAPACITY_MULTIPLIER)) {
        return CXL_MBOX_INTERNAL_ERROR;
    }

    fw_info = (void *)payload_out;

    fw_info->slots_supported = CXL_FW_SLOTS;
    fw_info->slot_info = (cci->fw.active_slot & 0x7) |
            ((cci->fw.staged_slot & 0x7) << 3);
    fw_info->caps = BIT(0);  /* online update supported */

    if (cci->fw.slot[0]) {
        pstrcpy(fw_info->fw_rev1, sizeof(fw_info->fw_rev1), "BWFW VERSION 0");
    }
    if (cci->fw.slot[1]) {
        pstrcpy(fw_info->fw_rev2, sizeof(fw_info->fw_rev2), "BWFW VERSION 1");
    }

    *len_out = sizeof(*fw_info);
    return CXL_MBOX_SUCCESS;
}

/* CXL r3.1 section 8.2.9.3.2: Transfer FW (Opcode 0201h) */
#define CXL_FW_XFER_ALIGNMENT   128

#define CXL_FW_XFER_ACTION_FULL     0x0
#define CXL_FW_XFER_ACTION_INIT     0x1
#define CXL_FW_XFER_ACTION_CONTINUE 0x2
#define CXL_FW_XFER_ACTION_END      0x3
#define CXL_FW_XFER_ACTION_ABORT    0x4

static CXLRetCode cmd_firmware_update_transfer(const struct cxl_cmd *cmd,
                                               uint8_t *payload_in,
                                               size_t len,
                                               uint8_t *payload_out,
                                               size_t *len_out,
                                               CXLCCI *cci)
{
    struct {
        uint8_t action;
        uint8_t slot;
        uint8_t rsvd1[2];
        uint32_t offset;
        uint8_t rsvd2[0x78];
        uint8_t data[];
    } QEMU_PACKED *fw_transfer = (void *)payload_in;
    size_t offset, length;

    if (len < sizeof(*fw_transfer)) {
        return CXL_MBOX_INVALID_PAYLOAD_LENGTH;
    }

    if (fw_transfer->action == CXL_FW_XFER_ACTION_ABORT) {
        /*
         * At this point there aren't any on-going transfers
         * running in the bg - this is serialized before this
         * call altogether. Just mark the state machine and
         * disregard any other input.
         */
        cci->fw.transferring = false;
        return CXL_MBOX_SUCCESS;
    }

    offset = fw_transfer->offset * CXL_FW_XFER_ALIGNMENT;
    length = len - sizeof(*fw_transfer);
    if (offset + length > CXL_FW_SIZE) {
        return CXL_MBOX_INVALID_INPUT;
    }

    if (cci->fw.transferring) {
        if (fw_transfer->action == CXL_FW_XFER_ACTION_FULL ||
            fw_transfer->action == CXL_FW_XFER_ACTION_INIT) {
            return CXL_MBOX_FW_XFER_IN_PROGRESS;
        }
        /*
         * Abort partitioned package transfer if over 30 secs
         * between parts. As opposed to the explicit ABORT action,
         * semantically treat this condition as an error - as
         * if a part action were passed without a previous INIT.
         */
        if (difftime(time(NULL), cci->fw.last_partxfer) > 30.0) {
            cci->fw.transferring = false;
            return CXL_MBOX_INVALID_INPUT;
        }
    } else if (fw_transfer->action == CXL_FW_XFER_ACTION_CONTINUE ||
               fw_transfer->action == CXL_FW_XFER_ACTION_END) {
        return CXL_MBOX_INVALID_INPUT;
    }

    /* allow back-to-back retransmission */
    if ((offset != cci->fw.prev_offset || length != cci->fw.prev_len) &&
        (fw_transfer->action == CXL_FW_XFER_ACTION_CONTINUE ||
         fw_transfer->action == CXL_FW_XFER_ACTION_END)) {
        /* verify no overlaps */
        if (offset < cci->fw.prev_offset + cci->fw.prev_len) {
            return CXL_MBOX_FW_XFER_OUT_OF_ORDER;
        }
    }

    switch (fw_transfer->action) {
    case CXL_FW_XFER_ACTION_FULL: /* ignores offset */
    case CXL_FW_XFER_ACTION_END:
        if (fw_transfer->slot == 0 ||
            fw_transfer->slot == cci->fw.active_slot ||
            fw_transfer->slot > CXL_FW_SLOTS) {
            return CXL_MBOX_FW_INVALID_SLOT;
        }

        /* mark the slot used upon bg completion */
        break;
    case CXL_FW_XFER_ACTION_INIT:
        if (offset != 0) {
            return CXL_MBOX_INVALID_INPUT;
        }

        cci->fw.transferring = true;
        cci->fw.prev_offset = offset;
        cci->fw.prev_len = length;
        break;
    case CXL_FW_XFER_ACTION_CONTINUE:
        cci->fw.prev_offset = offset;
        cci->fw.prev_len = length;
        break;
    default:
        return CXL_MBOX_INVALID_INPUT;
    }

    if (fw_transfer->action == CXL_FW_XFER_ACTION_FULL) {
        cci->bg.runtime = 10 * 1000UL;
    } else {
        cci->bg.runtime = 2 * 1000UL;
    }
    /* keep relevant context for bg completion */
    cci->fw.curr_action = fw_transfer->action;
    cci->fw.curr_slot = fw_transfer->slot;
    *len_out = 0;

    return CXL_MBOX_BG_STARTED;
}

static void __do_firmware_xfer(CXLCCI *cci)
{
    switch (cci->fw.curr_action) {
    case CXL_FW_XFER_ACTION_FULL:
    case CXL_FW_XFER_ACTION_END:
        cci->fw.slot[cci->fw.curr_slot - 1] = true;
        cci->fw.transferring = false;
        break;
    case CXL_FW_XFER_ACTION_INIT:
    case CXL_FW_XFER_ACTION_CONTINUE:
        time(&cci->fw.last_partxfer);
        break;
    default:
        break;
    }
}

/* CXL r3.1 section 8.2.9.3.3: Activate FW (Opcode 0202h) */
static CXLRetCode cmd_firmware_update_activate(const struct cxl_cmd *cmd,
                                               uint8_t *payload_in,
                                               size_t len,
                                               uint8_t *payload_out,
                                               size_t *len_out,
                                               CXLCCI *cci)
{
    struct {
        uint8_t action;
        uint8_t slot;
    } QEMU_PACKED *fw_activate = (void *)payload_in;
    QEMU_BUILD_BUG_ON(sizeof(*fw_activate) != 0x2);

    if (fw_activate->slot == 0 ||
        fw_activate->slot == cci->fw.active_slot ||
        fw_activate->slot > CXL_FW_SLOTS) {
        return CXL_MBOX_FW_INVALID_SLOT;
    }

    /* ensure that an actual fw package is there */
    if (!cci->fw.slot[fw_activate->slot - 1]) {
        return CXL_MBOX_FW_INVALID_SLOT;
    }

    switch (fw_activate->action) {
    case 0: /* online */
        cci->fw.active_slot = fw_activate->slot;
        break;
    case 1: /* reset */
        cci->fw.staged_slot = fw_activate->slot;
        break;
    default:
        return CXL_MBOX_INVALID_INPUT;
    }

    return CXL_MBOX_SUCCESS;
}

/*
 * The timestamp is the device's, whichever of its CCIs it is set or read
 * over: that of the Type 3 device, or of the switch.
 */
static CXLTimestamp *cxl_cci_get_timestamp(CXLCCI *cci)
{
    if (object_dynamic_cast(OBJECT(cci->d), TYPE_CXL_TYPE3)) {
        return &CXL_TYPE3(cci->d)->cxl_dstate.timestamp;
    }
    if (object_dynamic_cast(OBJECT(cci->d), TYPE_CXL_USP)) {
        return &CXL_USP(cci->d)->timestamp;
    }
    return NULL;
}

/* CXL r4.0 Section 8.2.10.4.1: Get Timestamp (Opcode 0300h) */
static CXLRetCode cmd_timestamp_get(const struct cxl_cmd *cmd,
                                    uint8_t *payload_in,
                                    size_t len_in,
                                    uint8_t *payload_out,
                                    size_t *len_out,
                                    CXLCCI *cci)
{
    CXLTimestamp *ts = cxl_cci_get_timestamp(cci);

    if (!ts) {
        return CXL_MBOX_UNSUPPORTED;
    }

    stq_le_p(payload_out, cxl_timestamp_get(ts));
    *len_out = 8;

    return CXL_MBOX_SUCCESS;
}

/* CXL r4.0 Section 8.2.10.4.2: Set Timestamp (Opcode 0301h) */
static CXLRetCode cmd_timestamp_set(const struct cxl_cmd *cmd,
                                    uint8_t *payload_in,
                                    size_t len_in,
                                    uint8_t *payload_out,
                                    size_t *len_out,
                                    CXLCCI *cci)
{
    CXLTimestamp *ts = cxl_cci_get_timestamp(cci);

    if (!ts) {
        return CXL_MBOX_UNSUPPORTED;
    }

    cxl_timestamp_set(ts, ldq_le_p(payload_in));

    *len_out = 0;
    return CXL_MBOX_SUCCESS;
}

/* CXL r3.1 Section 8.2.9.5.2.1: Command Effects Log (CEL) */
static const QemuUUID cel_uuid = {
    .data = UUID(0x0da9c0b5, 0xbf41, 0x4b78, 0x8f, 0x79,
                 0x96, 0xb1, 0x62, 0x3b, 0x3f, 0x17)
};

/*
 * The CEL as seen from an FM that is not registered as the primary FM of a
 * PBR component, which "shall only advertise the commands" accepted from
 * it (CXL r4.0 Section 7.7.12.2), and those of the GAE of the CCI, if it
 * has one: the entries of cci->cel_log for these commands, in the same
 * order. Fills @cel, if not NULL, with up to
 * cci->cel_size entries, and returns their number.
 */
static size_t cxl_cel_restricted(CXLCCI *cci, struct cel_log *cel)
{
    size_t n = 0;

    for (size_t i = 0; i < cci->cel_size; i++) {
        uint16_t opcode = cci->cel_log[i].opcode;

        if (!cxl_pbr_cmd_allowed_restricted(cci, opcode >> 8,
                                            opcode & 0xff)) {
            continue;
        }
        if (cel) {
            cel[n] = cci->cel_log[i];
        }
        n++;
    }

    return n;
}

/* CXL r3.1 Section 8.2.9.5.1: Get Supported Logs (Opcode 0400h) */
static CXLRetCode cmd_logs_get_supported(const struct cxl_cmd *cmd,
                                         uint8_t *payload_in,
                                         size_t len_in,
                                         uint8_t *payload_out,
                                         size_t *len_out,
                                         CXLCCI *cci)
{
    struct {
        uint16_t entries;
        uint8_t rsvd[6];
        struct {
            QemuUUID uuid;
            uint32_t size;
        } log_entries[1];
    } QEMU_PACKED *supported_logs = (void *)payload_out;
    QEMU_BUILD_BUG_ON(sizeof(*supported_logs) != 0x1c);

    /*
     * The CEL is the only log, and so the only one advertised to an FM
     * that is not registered as the primary FM of a PBR component (CXL
     * r4.0 Section 7.7.12.2). Its size is that of the CEL it gets.
     */
    supported_logs->entries = 1;
    supported_logs->log_entries[0].uuid = cel_uuid;
    if (cxl_pbr_cci_restricted(cci)) {
        supported_logs->log_entries[0].size =
            4 * cxl_cel_restricted(cci, NULL);
    } else {
        supported_logs->log_entries[0].size = 4 * cci->cel_size;
    }

    *len_out = sizeof(*supported_logs);
    return CXL_MBOX_SUCCESS;
}

/* CXL r3.1 Section 8.2.9.5.2: Get Log (Opcode 0401h) */
static CXLRetCode cmd_logs_get_log(const struct cxl_cmd *cmd,
                                   uint8_t *payload_in,
                                   size_t len_in,
                                   uint8_t *payload_out,
                                   size_t *len_out,
                                   CXLCCI *cci)
{
    /*
     * CXL r4.0 Table 8-251. The payload may be at any address: in a CCI
     * message, tunnelled or over MCTP, it follows a header of 12 bytes.
     */
    struct {
        QemuUUID uuid;
        uint32_t offset;
        uint32_t length;
    } QEMU_PACKED *get_log = (void *)payload_in;
    g_autofree struct cel_log *restricted = NULL;
    const struct cel_log *cel = cci->cel_log;
    size_t size = 4 * cci->cel_size;
    uint32_t offset, length;
    QemuUUID uuid;

    memcpy(&uuid, &get_log->uuid, sizeof(uuid));
    offset = ldl_le_p(&get_log->offset);
    length = ldl_le_p(&get_log->length);

    if (length > cci->payload_max) {
        return CXL_MBOX_INVALID_INPUT;
    }

    if (!qemu_uuid_is_equal(&uuid, &cel_uuid)) {
        return CXL_MBOX_INVALID_LOG;
    }

    /*
     * An FM that is not registered as the primary FM of a PBR component
     * gets the CEL of only the commands accepted from it (CXL r4.0 Section
     * 7.7.12.2).
     */
    if (cxl_pbr_cci_restricted(cci)) {
        restricted = g_new(struct cel_log, cci->cel_size);
        size = 4 * cxl_cel_restricted(cci, restricted);
        cel = restricted;
    }

    /*
     * CXL r3.1 Section 8.2.9.5.2: Get Log (Opcode 0401h)
     *   The device shall return Invalid Input if the Offset or Length
     *   fields attempt to access beyond the size of the log as reported by Get
     *   Supported Log.
     *
     * The log is as large as the entries built for this CCI, which is what
     * Get Supported Logs reports, not the cel_log array that holds them.
     * For an FM that is not the primary FM of a PBR component, that is
     * the restricted CEL built above.
     */
    if ((uint64_t)offset + length > size) {
        return CXL_MBOX_INVALID_INPUT;
    }

    /* Store off everything to local variables so we can wipe out the payload */
    *len_out = length;

    memmove(payload_out, (const uint8_t *)cel + offset, length);

    return CXL_MBOX_SUCCESS;
}

/* CXL r3.1 section 8.2.9.6: Features */
/*
 * Get Supported Features output payload
 * CXL r3.1 section 8.2.9.6.1 Table 8-96
 */
typedef struct CXLSupportedFeatureHeader {
    uint16_t entries;
    uint16_t nsuppfeats_dev;
    uint32_t reserved;
} QEMU_PACKED CXLSupportedFeatureHeader;

/*
 * Get Supported Features Supported Feature Entry
 * CXL r3.1 section 8.2.9.6.1 Table 8-97
 */
typedef struct CXLSupportedFeatureEntry {
    QemuUUID uuid;
    uint16_t feat_index;
    uint16_t get_feat_size;
    uint16_t set_feat_size;
    uint32_t attr_flags;
    uint8_t get_feat_version;
    uint8_t set_feat_version;
    uint16_t set_feat_effects;
    uint8_t rsvd[18];
} QEMU_PACKED CXLSupportedFeatureEntry;

/*
 * Get Supported Features Supported Feature Entry
 * CXL rev 3.1 section 8.2.9.6.1 Table 8-97
 */
/* Supported Feature Entry : attribute flags */
#define CXL_FEAT_ENTRY_ATTR_FLAG_CHANGABLE BIT(0)
#define CXL_FEAT_ENTRY_ATTR_FLAG_DEEPEST_RESET_PERSISTENCE_MASK GENMASK(3, 1)
#define CXL_FEAT_ENTRY_ATTR_FLAG_PERSIST_ACROSS_FIRMWARE_UPDATE BIT(4)
#define CXL_FEAT_ENTRY_ATTR_FLAG_SUPPORT_DEFAULT_SEL BIT(5)
#define CXL_FEAT_ENTRY_ATTR_FLAG_SUPPORT_SAVED_SEL BIT(6)

/* Supported Feature Entry : set feature effects */
#define CXL_FEAT_ENTRY_SFE_CONFIG_CHANGE_COLD_RESET BIT(0)
#define CXL_FEAT_ENTRY_SFE_IMMEDIATE_CONFIG_CHANGE BIT(1)
#define CXL_FEAT_ENTRY_SFE_IMMEDIATE_DATA_CHANGE BIT(2)
#define CXL_FEAT_ENTRY_SFE_IMMEDIATE_POLICY_CHANGE BIT(3)
#define CXL_FEAT_ENTRY_SFE_IMMEDIATE_LOG_CHANGE BIT(4)
#define CXL_FEAT_ENTRY_SFE_SECURITY_STATE_CHANGE BIT(5)
#define CXL_FEAT_ENTRY_SFE_BACKGROUND_OPERATION BIT(6)
#define CXL_FEAT_ENTRY_SFE_SUPPORT_SECONDARY_MAILBOX BIT(7)
#define CXL_FEAT_ENTRY_SFE_SUPPORT_ABORT_BACKGROUND_OPERATION BIT(8)
#define CXL_FEAT_ENTRY_SFE_CEL_VALID BIT(9)
#define CXL_FEAT_ENTRY_SFE_CONFIG_CHANGE_CONV_RESET BIT(10)
#define CXL_FEAT_ENTRY_SFE_CONFIG_CHANGE_CXL_RESET BIT(11)

enum CXL_SUPPORTED_FEATURES_LIST {
    CXL_FEATURE_PATROL_SCRUB = 0,
    CXL_FEATURE_ECS,
    CXL_FEATURE_SPPR,
    CXL_FEATURE_HPPR,
    CXL_FEATURE_CACHELINE_SPARING,
    CXL_FEATURE_ROW_SPARING,
    CXL_FEATURE_BANK_SPARING,
    CXL_FEATURE_RANK_SPARING,
    CXL_FEATURE_MAX
};

/* Get Feature CXL 3.1 Spec 8.2.9.6.2 */
/*
 * Get Feature input payload
 * CXL r3.1 section 8.2.9.6.2 Table 8-99
 */
/* Get Feature : Payload in selection */
enum CXL_GET_FEATURE_SELECTION {
    CXL_GET_FEATURE_SEL_CURRENT_VALUE,
    CXL_GET_FEATURE_SEL_DEFAULT_VALUE,
    CXL_GET_FEATURE_SEL_SAVED_VALUE,
    CXL_GET_FEATURE_SEL_MAX
};

/* Set Feature CXL 3.1 Spec 8.2.9.6.3 */
/*
 * Set Feature input payload
 * CXL r3.1 section 8.2.9.6.3 Table 8-101
 */
typedef struct CXLSetFeatureInHeader {
        QemuUUID uuid;
        uint32_t flags;
        uint16_t offset;
        uint8_t version;
        uint8_t rsvd[9];
} QEMU_PACKED CXLSetFeatureInHeader;

/* Set Feature : Payload in flags */
#define CXL_SET_FEATURE_FLAG_DATA_TRANSFER_MASK   0x7
enum CXL_SET_FEATURE_FLAG_DATA_TRANSFER {
    CXL_SET_FEATURE_FLAG_FULL_DATA_TRANSFER,
    CXL_SET_FEATURE_FLAG_INITIATE_DATA_TRANSFER,
    CXL_SET_FEATURE_FLAG_CONTINUE_DATA_TRANSFER,
    CXL_SET_FEATURE_FLAG_FINISH_DATA_TRANSFER,
    CXL_SET_FEATURE_FLAG_ABORT_DATA_TRANSFER,
    CXL_SET_FEATURE_FLAG_DATA_TRANSFER_MAX
};
#define CXL_SET_FEAT_DATA_SAVED_ACROSS_RESET BIT(3)

/* CXL r3.2 section 8.2.10.7.2.1: sPPR Feature Discovery and Configuration */
static const QemuUUID soft_ppr_uuid = {
    .data = UUID(0x892ba475, 0xfad8, 0x474e, 0x9d, 0x3e,
                 0x69, 0x2c, 0x91, 0x75, 0x68, 0xbb)
};

typedef struct CXLMemSoftPPRSetFeature {
        CXLSetFeatureInHeader hdr;
        CXLMemSoftPPRWriteAttrs feat_data;
} QEMU_PACKED CXLMemSoftPPRSetFeature;

/* CXL r3.2 section 8.2.10.7.2.2: hPPR Feature Discovery and Configuration */
static const QemuUUID hard_ppr_uuid = {
    .data = UUID(0x80ea4521, 0x786f, 0x4127, 0xaf, 0xb1,
                 0xec, 0x74, 0x59, 0xfb, 0x0e, 0x24)
};

typedef struct CXLMemHardPPRSetFeature {
        CXLSetFeatureInHeader hdr;
        CXLMemHardPPRWriteAttrs feat_data;
} QEMU_PACKED CXLMemHardPPRSetFeature;

/* CXL r3.1 section 8.2.9.9.11.1: Device Patrol Scrub Control Feature */
static const QemuUUID patrol_scrub_uuid = {
    .data = UUID(0x96dad7d6, 0xfde8, 0x482b, 0xa7, 0x33,
                 0x75, 0x77, 0x4e, 0x06, 0xdb, 0x8a)
};

typedef struct CXLMemPatrolScrubSetFeature {
        CXLSetFeatureInHeader hdr;
        CXLMemPatrolScrubWriteAttrs feat_data;
} QEMU_PACKED CXLMemPatrolScrubSetFeature;

/*
 * CXL r3.1 section 8.2.9.9.11.2:
 * DDR5 Error Check Scrub (ECS) Control Feature
 */
static const QemuUUID ecs_uuid = {
    .data = UUID(0xe5b13f22, 0x2328, 0x4a14, 0xb8, 0xba,
                 0xb9, 0x69, 0x1e, 0x89, 0x33, 0x86)
};

typedef struct CXLMemECSSetFeature {
        CXLSetFeatureInHeader hdr;
        CXLMemECSWriteAttrs feat_data[];
} QEMU_PACKED CXLMemECSSetFeature;

/*
 * CXL r3.2 section 8.2.10.7.2.3:
 * Memory Sparing Features Discovery and Configuration
 */
static const QemuUUID cacheline_sparing_uuid = {
    .data = UUID(0x96C33386, 0x91dd, 0x44c7, 0x9e, 0xcb,
                 0xfd, 0xaf, 0x65, 0x03, 0xba, 0xc4)
};

static const QemuUUID row_sparing_uuid = {
    .data = UUID(0x450ebf67, 0xb135, 0x4f97, 0xa4, 0x98,
                 0xc2, 0xd5, 0x7f, 0x27, 0x9b, 0xed)
};

static const QemuUUID bank_sparing_uuid = {
    .data = UUID(0x78b79636, 0x90ac, 0x4b64, 0xa4, 0xef,
                 0xfa, 0xac, 0x5d, 0x18, 0xa8, 0x63)
};

static const QemuUUID rank_sparing_uuid = {
    .data = UUID(0x34dbaff5, 0x0552, 0x4281, 0x8f, 0x76,
                 0xda, 0x0b, 0x5e, 0x7a, 0x76, 0xa7)
};

typedef struct CXLMemSparingSetFeature {
        CXLSetFeatureInHeader hdr;
        CXLMemSparingWriteAttrs feat_data;
} QEMU_PACKED CXLMemSparingSetFeature;

/* CXL r3.1 section 8.2.9.6.1: Get Supported Features (Opcode 0500h) */
static CXLRetCode cmd_features_get_supported(const struct cxl_cmd *cmd,
                                             uint8_t *payload_in,
                                             size_t len_in,
                                             uint8_t *payload_out,
                                             size_t *len_out,
                                             CXLCCI *cci)
{
    /*
     * CXL r4.0 Tables 8-274 and 8-275. The payloads may be at any address:
     * the output payload of a mailbox is only 8-byte aligned.
     */
    struct {
        uint32_t count;
        uint16_t start_index;
        uint16_t reserved;
    } QEMU_PACKED *get_feats_in = (void *)payload_in;

    struct {
        CXLSupportedFeatureHeader hdr;
        CXLSupportedFeatureEntry feat_entries[];
    } QEMU_PACKED *get_feats_out = (void *)payload_out;
    uint16_t index, req_entries;
    uint16_t entry;

    if (!object_dynamic_cast(OBJECT(cci->d), TYPE_CXL_TYPE3)) {
        return CXL_MBOX_UNSUPPORTED;
    }
    if (get_feats_in->count < sizeof(CXLSupportedFeatureHeader) ||
        get_feats_in->start_index >= CXL_FEATURE_MAX) {
        return CXL_MBOX_INVALID_INPUT;
    }

    req_entries = (get_feats_in->count -
                   sizeof(CXLSupportedFeatureHeader)) /
                   sizeof(CXLSupportedFeatureEntry);
    req_entries = MIN(req_entries,
                      (CXL_FEATURE_MAX - get_feats_in->start_index));

    for (entry = 0, index = get_feats_in->start_index;
         entry < req_entries; index++) {
        switch (index) {
        case CXL_FEATURE_SPPR:
            /* Fill supported feature entry for soft-PPR */
            get_feats_out->feat_entries[entry++] =
                           (struct CXLSupportedFeatureEntry) {
                .uuid = soft_ppr_uuid,
                .feat_index = index,
                .get_feat_size = sizeof(CXLMemSoftPPRReadAttrs),
                .set_feat_size = sizeof(CXLMemSoftPPRWriteAttrs),
                .attr_flags = CXL_FEAT_ENTRY_ATTR_FLAG_CHANGABLE |
                              CXL_FEAT_ENTRY_ATTR_FLAG_SUPPORT_DEFAULT_SEL,
                .get_feat_version = CXL_MEMDEV_SPPR_GET_FEATURE_VERSION,
                .set_feat_version = CXL_MEMDEV_SPPR_SET_FEATURE_VERSION,
                .set_feat_effects = CXL_FEAT_ENTRY_SFE_IMMEDIATE_CONFIG_CHANGE |
                                    CXL_FEAT_ENTRY_SFE_CEL_VALID,
            };
            break;
        case CXL_FEATURE_HPPR:
            /* Fill supported feature entry for hard-PPR */
            get_feats_out->feat_entries[entry++] =
                           (struct CXLSupportedFeatureEntry) {
                .uuid = hard_ppr_uuid,
                .feat_index = index,
                .get_feat_size = sizeof(CXLMemHardPPRReadAttrs),
                .set_feat_size = sizeof(CXLMemHardPPRWriteAttrs),
                .attr_flags = CXL_FEAT_ENTRY_ATTR_FLAG_CHANGABLE |
                              CXL_FEAT_ENTRY_ATTR_FLAG_SUPPORT_DEFAULT_SEL,
                .get_feat_version = CXL_MEMDEV_HPPR_GET_FEATURE_VERSION,
                .set_feat_version = CXL_MEMDEV_HPPR_SET_FEATURE_VERSION,
                .set_feat_effects = CXL_FEAT_ENTRY_SFE_IMMEDIATE_CONFIG_CHANGE |
                                    CXL_FEAT_ENTRY_SFE_CEL_VALID,
            };
            break;
        case  CXL_FEATURE_PATROL_SCRUB:
            /* Fill supported feature entry for device patrol scrub control */
            get_feats_out->feat_entries[entry++] =
                           (struct CXLSupportedFeatureEntry) {
                .uuid = patrol_scrub_uuid,
                .feat_index = index,
                .get_feat_size = sizeof(CXLMemPatrolScrubReadAttrs),
                .set_feat_size = sizeof(CXLMemPatrolScrubWriteAttrs),
                .attr_flags = CXL_FEAT_ENTRY_ATTR_FLAG_CHANGABLE,
                .get_feat_version = CXL_MEMDEV_PS_GET_FEATURE_VERSION,
                .set_feat_version = CXL_MEMDEV_PS_SET_FEATURE_VERSION,
                .set_feat_effects = CXL_FEAT_ENTRY_SFE_IMMEDIATE_CONFIG_CHANGE |
                                    CXL_FEAT_ENTRY_SFE_CEL_VALID,
            };
            break;
        case  CXL_FEATURE_ECS:
            /* Fill supported feature entry for device DDR5 ECS control */
            get_feats_out->feat_entries[entry++] =
                         (struct CXLSupportedFeatureEntry) {
                .uuid = ecs_uuid,
                .feat_index = index,
                .get_feat_size = sizeof(CXLMemECSReadAttrs),
                .set_feat_size = sizeof(CXLMemECSWriteAttrs),
                .attr_flags = CXL_FEAT_ENTRY_ATTR_FLAG_CHANGABLE,
                .get_feat_version = CXL_ECS_GET_FEATURE_VERSION,
                .set_feat_version = CXL_ECS_SET_FEATURE_VERSION,
                .set_feat_effects = CXL_FEAT_ENTRY_SFE_IMMEDIATE_CONFIG_CHANGE |
                                    CXL_FEAT_ENTRY_SFE_CEL_VALID,
            };
            break;
        case CXL_FEATURE_CACHELINE_SPARING:
            /* Fill supported feature entry for Cacheline Memory Sparing */
            get_feats_out->feat_entries[entry++] =
                           (struct CXLSupportedFeatureEntry) {
                .uuid = cacheline_sparing_uuid,
                .feat_index = index,
                .get_feat_size = sizeof(CXLMemSparingReadAttrs),
                .set_feat_size = sizeof(CXLMemSparingWriteAttrs),
                .attr_flags = CXL_FEAT_ENTRY_ATTR_FLAG_CHANGABLE |
                            CXL_FEAT_ENTRY_ATTR_FLAG_SUPPORT_DEFAULT_SEL,
                .get_feat_version = CXL_MEMDEV_SPARING_GET_FEATURE_VERSION,
                .set_feat_version = CXL_MEMDEV_SPARING_SET_FEATURE_VERSION,
                .set_feat_effects = CXL_FEAT_ENTRY_SFE_IMMEDIATE_CONFIG_CHANGE |
                                    CXL_FEAT_ENTRY_SFE_CEL_VALID,
            };
            break;
        case CXL_FEATURE_ROW_SPARING:
            /* Fill supported feature entry for Row Memory Sparing */
            get_feats_out->feat_entries[entry++] =
                           (struct CXLSupportedFeatureEntry) {
                .uuid = row_sparing_uuid,
                .feat_index = index,
                .get_feat_size = sizeof(CXLMemSparingReadAttrs),
                .set_feat_size = sizeof(CXLMemSparingWriteAttrs),
                .attr_flags = CXL_FEAT_ENTRY_ATTR_FLAG_CHANGABLE |
                            CXL_FEAT_ENTRY_ATTR_FLAG_SUPPORT_DEFAULT_SEL,
                .get_feat_version = CXL_MEMDEV_SPARING_GET_FEATURE_VERSION,
                .set_feat_version = CXL_MEMDEV_SPARING_SET_FEATURE_VERSION,
                .set_feat_effects = CXL_FEAT_ENTRY_SFE_IMMEDIATE_CONFIG_CHANGE |
                                    CXL_FEAT_ENTRY_SFE_CEL_VALID,
            };
            break;
        case CXL_FEATURE_BANK_SPARING:
            /* Fill supported feature entry for Bank Memory Sparing */
            get_feats_out->feat_entries[entry++] =
                           (struct CXLSupportedFeatureEntry) {
                .uuid = bank_sparing_uuid,
                .feat_index = index,
                .get_feat_size = sizeof(CXLMemSparingReadAttrs),
                .set_feat_size = sizeof(CXLMemSparingWriteAttrs),
                .attr_flags = CXL_FEAT_ENTRY_ATTR_FLAG_CHANGABLE |
                            CXL_FEAT_ENTRY_ATTR_FLAG_SUPPORT_DEFAULT_SEL,
                .get_feat_version = CXL_MEMDEV_SPARING_GET_FEATURE_VERSION,
                .set_feat_version = CXL_MEMDEV_SPARING_SET_FEATURE_VERSION,
                .set_feat_effects = CXL_FEAT_ENTRY_SFE_IMMEDIATE_CONFIG_CHANGE |
                                    CXL_FEAT_ENTRY_SFE_CEL_VALID,
            };
            break;
        case CXL_FEATURE_RANK_SPARING:
            /* Fill supported feature entry for Rank Memory Sparing */
            get_feats_out->feat_entries[entry++] =
                           (struct CXLSupportedFeatureEntry) {
                .uuid = rank_sparing_uuid,
                .feat_index = index,
                .get_feat_size = sizeof(CXLMemSparingReadAttrs),
                .set_feat_size = sizeof(CXLMemSparingWriteAttrs),
                .attr_flags = CXL_FEAT_ENTRY_ATTR_FLAG_CHANGABLE |
                            CXL_FEAT_ENTRY_ATTR_FLAG_SUPPORT_DEFAULT_SEL,
                .get_feat_version = CXL_MEMDEV_SPARING_GET_FEATURE_VERSION,
                .set_feat_version = CXL_MEMDEV_SPARING_SET_FEATURE_VERSION,
                .set_feat_effects = CXL_FEAT_ENTRY_SFE_IMMEDIATE_CONFIG_CHANGE |
                                    CXL_FEAT_ENTRY_SFE_CEL_VALID,
            };
            break;
        default:
            __builtin_unreachable();
        }
    }
    get_feats_out->hdr.nsuppfeats_dev = CXL_FEATURE_MAX;
    get_feats_out->hdr.entries = req_entries;
    *len_out = sizeof(CXLSupportedFeatureHeader) +
                      req_entries * sizeof(CXLSupportedFeatureEntry);

    return CXL_MBOX_SUCCESS;
}

/* CXL r3.1 section 8.2.9.6.2: Get Feature (Opcode 0501h) */
static CXLRetCode cmd_features_get_feature(const struct cxl_cmd *cmd,
                                           uint8_t *payload_in,
                                           size_t len_in,
                                           uint8_t *payload_out,
                                           size_t *len_out,
                                           CXLCCI *cci)
{
    struct {
        QemuUUID uuid;
        uint16_t offset;
        uint16_t count;
        uint8_t selection;
    } QEMU_PACKED *get_feature;
    uint16_t bytes_to_copy = 0;
    CXLType3Dev *ct3d;
    CXLSetFeatureInfo *set_feat_info;
    QemuUUID uuid;

    if (!object_dynamic_cast(OBJECT(cci->d), TYPE_CXL_TYPE3)) {
        return CXL_MBOX_UNSUPPORTED;
    }

    ct3d = CXL_TYPE3(cci->d);
    get_feature = (void *)payload_in;
    memcpy(&uuid, &get_feature->uuid, sizeof(uuid));

    set_feat_info = &ct3d->set_feat_info;
    if (qemu_uuid_is_equal(&uuid, &set_feat_info->uuid)) {
        return CXL_MBOX_FEATURE_TRANSFER_IN_PROGRESS;
    }

    if (get_feature->selection != CXL_GET_FEATURE_SEL_CURRENT_VALUE) {
        return CXL_MBOX_UNSUPPORTED;
    }
    if (get_feature->offset + get_feature->count > cci->payload_max) {
        return CXL_MBOX_INVALID_INPUT;
    }

    if (qemu_uuid_is_equal(&uuid, &patrol_scrub_uuid)) {
        if (get_feature->offset >= sizeof(CXLMemPatrolScrubReadAttrs)) {
            return CXL_MBOX_INVALID_INPUT;
        }
        bytes_to_copy = sizeof(CXLMemPatrolScrubReadAttrs) -
                                             get_feature->offset;
        bytes_to_copy = MIN(bytes_to_copy, get_feature->count);
        memcpy(payload_out,
               (uint8_t *)&ct3d->patrol_scrub_attrs + get_feature->offset,
               bytes_to_copy);
    } else if (qemu_uuid_is_equal(&uuid, &ecs_uuid)) {
        if (get_feature->offset >= sizeof(CXLMemECSReadAttrs)) {
            return CXL_MBOX_INVALID_INPUT;
        }
        bytes_to_copy = sizeof(CXLMemECSReadAttrs) - get_feature->offset;
        bytes_to_copy = MIN(bytes_to_copy, get_feature->count);
        memcpy(payload_out,
               (uint8_t *)&ct3d->ecs_attrs + get_feature->offset,
               bytes_to_copy);
    } else if (qemu_uuid_is_equal(&uuid, &soft_ppr_uuid)) {
        if (get_feature->offset >= sizeof(CXLMemSoftPPRReadAttrs)) {
            return CXL_MBOX_INVALID_INPUT;
        }
        bytes_to_copy = sizeof(CXLMemSoftPPRReadAttrs) -
                        get_feature->offset;
        bytes_to_copy = MIN(bytes_to_copy, get_feature->count);
        memcpy(payload_out,
               (uint8_t *)&ct3d->soft_ppr_attrs + get_feature->offset,
               bytes_to_copy);
    } else if (qemu_uuid_is_equal(&uuid, &hard_ppr_uuid)) {
        if (get_feature->offset >= sizeof(CXLMemHardPPRReadAttrs)) {
            return CXL_MBOX_INVALID_INPUT;
        }
        bytes_to_copy = sizeof(CXLMemHardPPRReadAttrs) -
                        get_feature->offset;
        bytes_to_copy = MIN(bytes_to_copy, get_feature->count);
        memcpy(payload_out,
               (uint8_t *)&ct3d->hard_ppr_attrs + get_feature->offset,
               bytes_to_copy);
    } else if (qemu_uuid_is_equal(&uuid,
                                  &cacheline_sparing_uuid)) {
        if (get_feature->offset >= sizeof(CXLMemSparingReadAttrs)) {
            return CXL_MBOX_INVALID_INPUT;
        }
        bytes_to_copy = sizeof(CXLMemSparingReadAttrs) -
                                             get_feature->offset;
        bytes_to_copy = MIN(bytes_to_copy, get_feature->count);
        memcpy(payload_out,
               (uint8_t *)&ct3d->cacheline_sparing_attrs + get_feature->offset,
               bytes_to_copy);
    } else if (qemu_uuid_is_equal(&uuid, &row_sparing_uuid)) {
        if (get_feature->offset >= sizeof(CXLMemSparingReadAttrs)) {
            return CXL_MBOX_INVALID_INPUT;
        }
        bytes_to_copy = sizeof(CXLMemSparingReadAttrs) -
                                             get_feature->offset;
        bytes_to_copy = MIN(bytes_to_copy, get_feature->count);
        memcpy(payload_out,
               (uint8_t *)&ct3d->row_sparing_attrs + get_feature->offset,
               bytes_to_copy);
    } else if (qemu_uuid_is_equal(&uuid, &bank_sparing_uuid)) {
        if (get_feature->offset >= sizeof(CXLMemSparingReadAttrs)) {
            return CXL_MBOX_INVALID_INPUT;
        }
        bytes_to_copy = sizeof(CXLMemSparingReadAttrs) -
                                             get_feature->offset;
        bytes_to_copy = MIN(bytes_to_copy, get_feature->count);
        memcpy(payload_out,
               (uint8_t *)&ct3d->bank_sparing_attrs + get_feature->offset,
               bytes_to_copy);
    } else if (qemu_uuid_is_equal(&uuid, &rank_sparing_uuid)) {
        if (get_feature->offset >= sizeof(CXLMemSparingReadAttrs)) {
            return CXL_MBOX_INVALID_INPUT;
        }
        bytes_to_copy = sizeof(CXLMemSparingReadAttrs) -
                                             get_feature->offset;
        bytes_to_copy = MIN(bytes_to_copy, get_feature->count);
        memcpy(payload_out,
               (uint8_t *)&ct3d->rank_sparing_attrs + get_feature->offset,
               bytes_to_copy);
    } else {
        return CXL_MBOX_UNSUPPORTED;
    }

    *len_out = bytes_to_copy;

    return CXL_MBOX_SUCCESS;
}

/* CXL r3.1 section 8.2.9.6.3: Set Feature (Opcode 0502h) */
static CXLRetCode cmd_features_set_feature(const struct cxl_cmd *cmd,
                                           uint8_t *payload_in,
                                           size_t len_in,
                                           uint8_t *payload_out,
                                           size_t *len_out,
                                           CXLCCI *cci)
{
    CXLSetFeatureInHeader *hdr = (void *)payload_in;
    CXLSetFeatureInfo *set_feat_info;
    uint16_t bytes_to_copy = 0;
    uint8_t data_transfer_flag;
    CXLType3Dev *ct3d;
    uint16_t count;
    QemuUUID uuid;

    if (len_in < sizeof(*hdr)) {
        return CXL_MBOX_INVALID_PAYLOAD_LENGTH;
    }
    memcpy(&uuid, &hdr->uuid, sizeof(uuid));

    if (!object_dynamic_cast(OBJECT(cci->d), TYPE_CXL_TYPE3)) {
        return CXL_MBOX_UNSUPPORTED;
    }
    ct3d = CXL_TYPE3(cci->d);
    set_feat_info = &ct3d->set_feat_info;

    if (!qemu_uuid_is_null(&set_feat_info->uuid) &&
        !qemu_uuid_is_equal(&uuid, &set_feat_info->uuid)) {
        return CXL_MBOX_FEATURE_TRANSFER_IN_PROGRESS;
    }
    if (hdr->flags & CXL_SET_FEAT_DATA_SAVED_ACROSS_RESET) {
        set_feat_info->data_saved_across_reset = true;
    } else {
        set_feat_info->data_saved_across_reset = false;
    }

    data_transfer_flag =
              hdr->flags & CXL_SET_FEATURE_FLAG_DATA_TRANSFER_MASK;
    if (data_transfer_flag == CXL_SET_FEATURE_FLAG_INITIATE_DATA_TRANSFER) {
        set_feat_info->uuid = uuid;
        set_feat_info->data_size = 0;
    }
    set_feat_info->data_transfer_flag = data_transfer_flag;
    set_feat_info->data_offset = hdr->offset;
    bytes_to_copy = len_in - sizeof(CXLSetFeatureInHeader);

    if (bytes_to_copy == 0) {
        return CXL_MBOX_INVALID_PAYLOAD_LENGTH;
    }

    if (qemu_uuid_is_equal(&uuid, &patrol_scrub_uuid)) {
        CXLMemPatrolScrubSetFeature *ps_set_feature = (void *)payload_in;
        CXLMemPatrolScrubWriteAttrs *ps_write_attrs =
                                &ps_set_feature->feat_data;

        if (hdr->version != CXL_MEMDEV_PS_SET_FEATURE_VERSION) {
            return CXL_MBOX_UNSUPPORTED;
        }

        if ((uint32_t)hdr->offset + bytes_to_copy >
            sizeof(ct3d->patrol_scrub_wr_attrs)) {
            return CXL_MBOX_INVALID_PAYLOAD_LENGTH;
        }
        memcpy((uint8_t *)&ct3d->patrol_scrub_wr_attrs + hdr->offset,
               ps_write_attrs,
               bytes_to_copy);
        set_feat_info->data_size += bytes_to_copy;

        if (data_transfer_flag == CXL_SET_FEATURE_FLAG_FULL_DATA_TRANSFER ||
            data_transfer_flag ==  CXL_SET_FEATURE_FLAG_FINISH_DATA_TRANSFER) {
            ct3d->patrol_scrub_attrs.scrub_cycle &= ~0xFF;
            ct3d->patrol_scrub_attrs.scrub_cycle |=
                          ct3d->patrol_scrub_wr_attrs.scrub_cycle_hr & 0xFF;
            ct3d->patrol_scrub_attrs.scrub_flags &= ~0x1;
            ct3d->patrol_scrub_attrs.scrub_flags |=
                          ct3d->patrol_scrub_wr_attrs.scrub_flags & 0x1;
        }
    } else if (qemu_uuid_is_equal(&uuid,
                                  &ecs_uuid)) {
        CXLMemECSSetFeature *ecs_set_feature = (void *)payload_in;
        CXLMemECSWriteAttrs *ecs_write_attrs = ecs_set_feature->feat_data;

        if (hdr->version != CXL_ECS_SET_FEATURE_VERSION) {
            return CXL_MBOX_UNSUPPORTED;
        }

        if ((uint32_t)hdr->offset + bytes_to_copy >
            sizeof(ct3d->ecs_wr_attrs)) {
            return CXL_MBOX_INVALID_PAYLOAD_LENGTH;
        }
        memcpy((uint8_t *)&ct3d->ecs_wr_attrs + hdr->offset,
               ecs_write_attrs,
               bytes_to_copy);
        set_feat_info->data_size += bytes_to_copy;

        if (data_transfer_flag == CXL_SET_FEATURE_FLAG_FULL_DATA_TRANSFER ||
            data_transfer_flag ==  CXL_SET_FEATURE_FLAG_FINISH_DATA_TRANSFER) {
            ct3d->ecs_attrs.ecs_log_cap = ct3d->ecs_wr_attrs.ecs_log_cap;
            for (count = 0; count < CXL_ECS_NUM_MEDIA_FRUS; count++) {
                ct3d->ecs_attrs.fru_attrs[count].ecs_config =
                        ct3d->ecs_wr_attrs.fru_attrs[count].ecs_config & 0x1F;
            }
        }
    } else if (qemu_uuid_is_equal(&uuid, &soft_ppr_uuid)) {
        CXLMemSoftPPRSetFeature *sppr_set_feature = (void *)payload_in;
        CXLMemSoftPPRWriteAttrs *sppr_write_attrs =
                            &sppr_set_feature->feat_data;

        if (hdr->version != CXL_MEMDEV_SPPR_SET_FEATURE_VERSION) {
            return CXL_MBOX_UNSUPPORTED;
        }

        if ((uint32_t)hdr->offset + bytes_to_copy >
            sizeof(ct3d->soft_ppr_wr_attrs)) {
            return CXL_MBOX_INVALID_PAYLOAD_LENGTH;
        }
        memcpy((uint8_t *)&ct3d->soft_ppr_wr_attrs + hdr->offset,
               sppr_write_attrs, bytes_to_copy);
        set_feat_info->data_size += bytes_to_copy;

        if (data_transfer_flag == CXL_SET_FEATURE_FLAG_FULL_DATA_TRANSFER ||
            data_transfer_flag ==  CXL_SET_FEATURE_FLAG_FINISH_DATA_TRANSFER) {
            ct3d->soft_ppr_attrs.op_mode = ct3d->soft_ppr_wr_attrs.op_mode;
            ct3d->soft_ppr_attrs.sppr_op_mode =
                    ct3d->soft_ppr_wr_attrs.sppr_op_mode;
        }
    } else if (qemu_uuid_is_equal(&uuid, &hard_ppr_uuid)) {
        CXLMemHardPPRSetFeature *hppr_set_feature = (void *)payload_in;
        CXLMemHardPPRWriteAttrs *hppr_write_attrs =
                            &hppr_set_feature->feat_data;

        if (hdr->version != CXL_MEMDEV_HPPR_SET_FEATURE_VERSION) {
            return CXL_MBOX_UNSUPPORTED;
        }

        if ((uint32_t)hdr->offset + bytes_to_copy >
            sizeof(ct3d->hard_ppr_wr_attrs)) {
            return CXL_MBOX_INVALID_PAYLOAD_LENGTH;
        }
        memcpy((uint8_t *)&ct3d->hard_ppr_wr_attrs + hdr->offset,
               hppr_write_attrs, bytes_to_copy);
        set_feat_info->data_size += bytes_to_copy;

        if (data_transfer_flag == CXL_SET_FEATURE_FLAG_FULL_DATA_TRANSFER ||
            data_transfer_flag ==  CXL_SET_FEATURE_FLAG_FINISH_DATA_TRANSFER) {
            ct3d->hard_ppr_attrs.op_mode = ct3d->hard_ppr_wr_attrs.op_mode;
            ct3d->hard_ppr_attrs.hppr_op_mode =
                    ct3d->hard_ppr_wr_attrs.hppr_op_mode;
        }
    } else if (qemu_uuid_is_equal(&uuid, &cacheline_sparing_uuid)) {
        CXLMemSparingSetFeature *mem_sparing_set_feature = (void *)payload_in;
        CXLMemSparingWriteAttrs *mem_sparing_write_attrs =
                            &mem_sparing_set_feature->feat_data;

        if (hdr->version != CXL_MEMDEV_SPARING_SET_FEATURE_VERSION) {
            return CXL_MBOX_UNSUPPORTED;
        }

        if ((uint32_t)hdr->offset + bytes_to_copy >
            sizeof(ct3d->cacheline_sparing_wr_attrs)) {
            return CXL_MBOX_INVALID_PAYLOAD_LENGTH;
        }
        memcpy((uint8_t *)&ct3d->cacheline_sparing_wr_attrs + hdr->offset,
               mem_sparing_write_attrs, bytes_to_copy);
        set_feat_info->data_size += bytes_to_copy;

        if (data_transfer_flag == CXL_SET_FEATURE_FLAG_FULL_DATA_TRANSFER ||
            data_transfer_flag == CXL_SET_FEATURE_FLAG_FINISH_DATA_TRANSFER) {
            ct3d->cacheline_sparing_attrs.op_mode =
                                    ct3d->cacheline_sparing_wr_attrs.op_mode;
        }
    } else if (qemu_uuid_is_equal(&uuid, &row_sparing_uuid)) {
        CXLMemSparingSetFeature *mem_sparing_set_feature = (void *)payload_in;
        CXLMemSparingWriteAttrs *mem_sparing_write_attrs =
                            &mem_sparing_set_feature->feat_data;

        if (hdr->version != CXL_MEMDEV_SPARING_SET_FEATURE_VERSION) {
            return CXL_MBOX_UNSUPPORTED;
        }

        if ((uint32_t)hdr->offset + bytes_to_copy >
            sizeof(ct3d->row_sparing_wr_attrs)) {
            return CXL_MBOX_INVALID_PAYLOAD_LENGTH;
        }
        memcpy((uint8_t *)&ct3d->row_sparing_wr_attrs + hdr->offset,
               mem_sparing_write_attrs, bytes_to_copy);
        set_feat_info->data_size += bytes_to_copy;

        if (data_transfer_flag == CXL_SET_FEATURE_FLAG_FULL_DATA_TRANSFER ||
            data_transfer_flag == CXL_SET_FEATURE_FLAG_FINISH_DATA_TRANSFER) {
            ct3d->row_sparing_attrs.op_mode =
                              ct3d->row_sparing_wr_attrs.op_mode;
        }
    } else if (qemu_uuid_is_equal(&uuid, &bank_sparing_uuid)) {
        CXLMemSparingSetFeature *mem_sparing_set_feature = (void *)payload_in;
        CXLMemSparingWriteAttrs *mem_sparing_write_attrs =
                            &mem_sparing_set_feature->feat_data;

        if (hdr->version != CXL_MEMDEV_SPARING_SET_FEATURE_VERSION) {
            return CXL_MBOX_UNSUPPORTED;
        }

        if ((uint32_t)hdr->offset + bytes_to_copy >
            sizeof(ct3d->bank_sparing_wr_attrs)) {
            return CXL_MBOX_INVALID_PAYLOAD_LENGTH;
        }
        memcpy((uint8_t *)&ct3d->bank_sparing_wr_attrs + hdr->offset,
               mem_sparing_write_attrs, bytes_to_copy);
        set_feat_info->data_size += bytes_to_copy;

        if (data_transfer_flag == CXL_SET_FEATURE_FLAG_FULL_DATA_TRANSFER ||
            data_transfer_flag == CXL_SET_FEATURE_FLAG_FINISH_DATA_TRANSFER) {
            ct3d->bank_sparing_attrs.op_mode =
                              ct3d->bank_sparing_wr_attrs.op_mode;
        }
    } else if (qemu_uuid_is_equal(&uuid, &rank_sparing_uuid)) {
        CXLMemSparingSetFeature *mem_sparing_set_feature = (void *)payload_in;
        CXLMemSparingWriteAttrs *mem_sparing_write_attrs =
                            &mem_sparing_set_feature->feat_data;

        if (hdr->version != CXL_MEMDEV_SPARING_SET_FEATURE_VERSION) {
            return CXL_MBOX_UNSUPPORTED;
        }

        if ((uint32_t)hdr->offset + bytes_to_copy >
            sizeof(ct3d->rank_sparing_wr_attrs)) {
            return CXL_MBOX_INVALID_PAYLOAD_LENGTH;
        }
        memcpy((uint8_t *)&ct3d->rank_sparing_wr_attrs + hdr->offset,
               mem_sparing_write_attrs, bytes_to_copy);
        set_feat_info->data_size += bytes_to_copy;

        if (data_transfer_flag == CXL_SET_FEATURE_FLAG_FULL_DATA_TRANSFER ||
            data_transfer_flag == CXL_SET_FEATURE_FLAG_FINISH_DATA_TRANSFER) {
            ct3d->rank_sparing_attrs.op_mode =
                             ct3d->rank_sparing_wr_attrs.op_mode;
        }
    } else {
        return CXL_MBOX_UNSUPPORTED;
    }

    if (data_transfer_flag == CXL_SET_FEATURE_FLAG_FULL_DATA_TRANSFER ||
        data_transfer_flag ==  CXL_SET_FEATURE_FLAG_FINISH_DATA_TRANSFER ||
        data_transfer_flag ==  CXL_SET_FEATURE_FLAG_ABORT_DATA_TRANSFER) {
        memset(&set_feat_info->uuid, 0, sizeof(QemuUUID));
        if (qemu_uuid_is_equal(&uuid, &patrol_scrub_uuid)) {
            memset(&ct3d->patrol_scrub_wr_attrs, 0, set_feat_info->data_size);
        } else if (qemu_uuid_is_equal(&uuid, &ecs_uuid)) {
            memset(&ct3d->ecs_wr_attrs, 0, set_feat_info->data_size);
        } else if (qemu_uuid_is_equal(&uuid, &soft_ppr_uuid)) {
            memset(&ct3d->soft_ppr_wr_attrs, 0, set_feat_info->data_size);
        } else if (qemu_uuid_is_equal(&uuid, &hard_ppr_uuid)) {
            memset(&ct3d->hard_ppr_wr_attrs, 0, set_feat_info->data_size);
        } else if (qemu_uuid_is_equal(&uuid, &cacheline_sparing_uuid)) {
            memset(&ct3d->cacheline_sparing_wr_attrs, 0,
                   set_feat_info->data_size);
        } else if (qemu_uuid_is_equal(&uuid, &row_sparing_uuid)) {
            memset(&ct3d->row_sparing_wr_attrs, 0, set_feat_info->data_size);
        } else if (qemu_uuid_is_equal(&uuid, &bank_sparing_uuid)) {
            memset(&ct3d->bank_sparing_wr_attrs, 0, set_feat_info->data_size);
        } else if (qemu_uuid_is_equal(&uuid, &rank_sparing_uuid)) {
            memset(&ct3d->rank_sparing_wr_attrs, 0, set_feat_info->data_size);
        }
        set_feat_info->data_transfer_flag = 0;
        set_feat_info->data_saved_across_reset = false;
        set_feat_info->data_offset = 0;
        set_feat_info->data_size = 0;
    }

    return CXL_MBOX_SUCCESS;
}

#define CXL_MEM_SPARING_FLAGS_QUERY_RESOURCES BIT(0)
#define CXL_MEM_SPARING_FLAGS_HARD_SPARING BIT(1)
#define CXL_MEM_SPARING_FLAGS_SUB_CHANNEL_VALID BIT(2)
#define CXL_MEM_SPARING_FLAGS_NIB_MASK_VALID BIT(3)

typedef struct CXLMemSparingMaintInPayload {
    uint8_t flags;
    uint8_t channel;
    uint8_t rank;
    uint8_t nibble_mask[3];
    uint8_t bank_group;
    uint8_t bank;
    uint8_t row[3];
    uint16_t column;
    uint8_t sub_channel;
} QEMU_PACKED CXLMemSparingMaintInPayload;

static void cxl_create_mem_sparing_event_records(CXLType3Dev *ct3d,
                            uint8_t maint_op_class, uint8_t maint_op_sub_class,
                            CXLMaintenance *ent,
                            CXLMemSparingMaintInPayload *sparing_pi)
{
    CXLEventSparing event_rec = {};

    cxl_assign_event_header(&event_rec.hdr,
                            &sparing_uuid,
                            (1 << CXL_EVENT_TYPE_INFO),
                            sizeof(event_rec),
                            cxl_device_get_timestamp(&ct3d->cxl_dstate),
                            1, maint_op_class, 1, maint_op_sub_class,
                            0, 0, 0, 0);
    if (ent) {
        event_rec.flags = 0;
        event_rec.result = 0;
        stw_le_p(&event_rec.res_avail, 2);
        stw_le_p(&event_rec.validity_flags, ent->validity_flags);
        event_rec.channel = ent->channel;
        event_rec.rank = ent->rank;
        st24_le_p(event_rec.nibble_mask, ent->nibble_mask);
        event_rec.bank_group = ent->bank_group;
        event_rec.bank = ent->bank;
        st24_le_p(event_rec.row, ent->row);
        stw_le_p(&event_rec.column, ent->column);
        event_rec.sub_channel = ent->sub_channel;
        if (ent->validity_flags & CXL_MSER_VALID_COMP_ID) {
            memcpy(event_rec.component_id, ent->component_id,
                   sizeof(event_rec.component_id));
        }
    } else if (sparing_pi) {
        event_rec.flags = CXL_MSER_FLAGS_QUERY_RESOURCES;
        event_rec.result = 0;
        event_rec.validity_flags = CXL_MSER_VALID_CHANNEL |
                                   CXL_MSER_VALID_RANK |
                                   CXL_MSER_VALID_NIB_MASK |
                                   CXL_MSER_VALID_BANK_GROUP |
                                   CXL_MSER_VALID_BANK |
                                   CXL_MSER_VALID_ROW |
                                   CXL_MSER_VALID_COLUMN;
        event_rec.res_avail = 1;
        event_rec.channel = sparing_pi->channel;
        event_rec.rank = sparing_pi->rank;
        if (sparing_pi->flags & CXL_MEM_SPARING_FLAGS_NIB_MASK_VALID) {
            memcpy(event_rec.nibble_mask, sparing_pi->nibble_mask,
                   sizeof(sparing_pi->nibble_mask));
        }
        event_rec.bank_group = sparing_pi->bank_group;
        event_rec.bank = sparing_pi->bank;
        event_rec.column = sparing_pi->column;
        memcpy(event_rec.row, sparing_pi->row, sizeof(sparing_pi->row));
        if (sparing_pi->flags & CXL_MEM_SPARING_FLAGS_SUB_CHANNEL_VALID) {
            event_rec.sub_channel = sparing_pi->sub_channel;
            event_rec.validity_flags |= CXL_MSER_VALID_SUB_CHANNEL;
        }
    } else {
        return;
    }

    if (cxl_event_insert(&ct3d->cxl_dstate,
                         CXL_EVENT_TYPE_INFO,
                         (CXLEventRecordRaw *)&event_rec)) {
        cxl_event_irq_assert(ct3d);
    }
}

static CXLRetCode cxl_perform_mem_sparing(CXLType3Dev *ct3d, uint8_t sub_class,
                                          void *maint_pi)
{
    switch (sub_class) {
    case CXL_MEMDEV_MAINT_SUBCLASS_CACHELINE_SPARING:
        qemu_log("Cacheline Memory Sparing\n");
        return CXL_MBOX_SUCCESS;
    case CXL_MEMDEV_MAINT_SUBCLASS_ROW_SPARING:
        qemu_log("Row Memory Sparing\n");
        return CXL_MBOX_SUCCESS;
    case CXL_MEMDEV_MAINT_SUBCLASS_BANK_SPARING:
        qemu_log("Bank Memory Sparing\n");
        return CXL_MBOX_SUCCESS;
    case CXL_MEMDEV_MAINT_SUBCLASS_RANK_SPARING:
        qemu_log("Rank Memory Sparing\n");
        return CXL_MBOX_SUCCESS;
    default:
        return CXL_MBOX_INVALID_INPUT;
    }
}

static void cxl_perform_ppr(CXLType3Dev *ct3d, uint64_t dpa)
{
    CXLMaintenance *ent, *next;

    QLIST_FOREACH_SAFE(ent, &ct3d->maint_list, node, next) {
        if (dpa == ent->dpa) {
            /* Produce a Memory Sparing Event Record */
            if (ct3d->soft_ppr_attrs.sppr_op_mode &
                CXL_MEMDEV_SPPR_OP_MODE_MEM_SPARING_EV_REC_EN) {
                cxl_create_mem_sparing_event_records(ct3d,
                                CXL_MEMDEV_MAINT_CLASS_SPARING,
                                CXL_MEMDEV_MAINT_SUBCLASS_CACHELINE_SPARING,
                                ent, NULL);
            }
            QLIST_REMOVE(ent, node);
            g_free(ent);
            break;
        }
    }
}

/* CXL r3.2 section 8.2.10.7.1 - Perform Maintenance (Opcode 0600h) */
#define MAINTENANCE_PPR_QUERY_RESOURCES BIT(0)

static CXLRetCode cmd_media_perform_maintenance(const struct cxl_cmd *cmd,
                                   uint8_t *payload_in, size_t len_in,
                                   uint8_t *payload_out, size_t *len_out,
                                   CXLCCI *cci)
{
    struct {
        uint8_t class;
        uint8_t subclass;
        union {
            struct {
                uint8_t flags;
                uint64_t dpa;
                uint8_t nibble_mask[3];
            } QEMU_PACKED ppr;
            CXLMemSparingMaintInPayload mem_sparing_pi;
        };
    } QEMU_PACKED *maint_in = (void *)payload_in;
    CXLType3Dev *ct3d = CXL_TYPE3(cci->d);

    if (maintenance_running(cci)) {
        return CXL_MBOX_BUSY;
    }

    switch (maint_in->class) {
    case CXL_MEMDEV_MAINT_CLASS_NO_OP:
        return CXL_MBOX_SUCCESS; /* nop */
    case CXL_MEMDEV_MAINT_CLASS_PPR:
        if (maint_in->ppr.flags & MAINTENANCE_PPR_QUERY_RESOURCES) {
            return CXL_MBOX_SUCCESS;
        }

        switch (maint_in->subclass) {
        case CXL_MEMDEV_MAINT_SUBCLASS_SPPR:
        case CXL_MEMDEV_MAINT_SUBCLASS_HPPR:
            cxl_perform_ppr(ct3d, ldq_le_p(&maint_in->ppr.dpa));
            return CXL_MBOX_SUCCESS;
        default:
            return CXL_MBOX_INVALID_INPUT;
        }
        break;
    case CXL_MEMDEV_MAINT_CLASS_SPARING:
        if (maint_in->mem_sparing_pi.flags &
            CXL_MEM_SPARING_FLAGS_QUERY_RESOURCES) {
            /*
             * CXL r3.2 sect 8.2.10.7.1.4 - Memory Sparing Maintenance Operation
             * Produce Memory Sparing Event record to report resources
             * availability.
             */
            cxl_create_mem_sparing_event_records(ct3d, maint_in->class,
                                                 maint_in->subclass, NULL,
                                                 &maint_in->mem_sparing_pi);

            return CXL_MBOX_SUCCESS;
        }

        switch (maint_in->subclass) {
        case CXL_MEMDEV_MAINT_SUBCLASS_CACHELINE_SPARING:
        case CXL_MEMDEV_MAINT_SUBCLASS_ROW_SPARING:
        case CXL_MEMDEV_MAINT_SUBCLASS_BANK_SPARING:
        case CXL_MEMDEV_MAINT_SUBCLASS_RANK_SPARING:
            return cxl_perform_mem_sparing(ct3d, maint_in->subclass,
                                           &maint_in->mem_sparing_pi);
        default:
            return CXL_MBOX_INVALID_INPUT;
        }
        break;
    default:
        return CXL_MBOX_INVALID_INPUT;
    }

    return CXL_MBOX_SUCCESS;
}

/* CXL r4.0 Section 8.2.10.8.1, Table 8-303 */
typedef struct CXLPBRIdentifyComponentOut {
    uint16_t pid;
    uint16_t primary_fm_pid;
    uint8_t primary_fm_uuid[0x10];
    uint16_t secondary_fm_pid;
    uint8_t secondary_fm_uuid[0x10];
} QEMU_PACKED CXLPBRIdentifyComponentOut;
QEMU_BUILD_BUG_ON(sizeof(CXLPBRIdentifyComponentOut) != 0x26);

/*
 * Fill in the Identify PBR Component response of the PBR component @s, or,
 * if @s is NULL, of a device that is not a PBR component.
 */
static void cxl_pbr_fill_identify(const CXLPBRComponentState *s,
                                  CXLPBRIdentifyComponentOut *out)
{
    memset(out, 0, sizeof(*out));
    if (!s) {
        /*
         * Not a PBR component: no PID has been assigned to the device and
         * no FM has registered with it, so the UUIDs are left zero.
         */
        stw_le_p(&out->pid, CXL_PBR_PID_NONE);
        stw_le_p(&out->primary_fm_pid, CXL_PBR_PID_NONE);
        stw_le_p(&out->secondary_fm_pid, CXL_PBR_PID_NONE);
        return;
    }

    stw_le_p(&out->pid, s->pid);
    stw_le_p(&out->primary_fm_pid, s->primary.pid);
    memcpy(out->primary_fm_uuid, s->primary.uuid.data,
           sizeof(out->primary_fm_uuid));
    stw_le_p(&out->secondary_fm_pid, s->secondary.pid);
    memcpy(out->secondary_fm_uuid, s->secondary.uuid.data,
           sizeof(out->secondary_fm_uuid));
}

/* CXL r4.0 Section 8.2.10.8.1: Identify PBR Component (Opcode 0700h) */
static CXLRetCode cmd_pbr_identify_component(const struct cxl_cmd *cmd,
                                             uint8_t *payload_in,
                                             size_t len_in,
                                             uint8_t *payload_out,
                                             size_t *len_out,
                                             CXLCCI *cci)
{
    CXLPBRIdentifyComponentOut *out = (void *)payload_out;

    cxl_pbr_fill_identify(cxl_pbr_state_from_cci(cci), out);

    *len_out = sizeof(*out);
    return CXL_MBOX_SUCCESS;
}

/* CXL r4.0 Section 8.2.10.8.2, Table 8-304 */
typedef struct CXLPBRClaimOwnershipIn {
    uint8_t op;
    uint16_t fm_pid;
    uint8_t fm_uuid[0x10];
    uint16_t assigned_pid;
} QEMU_PACKED CXLPBRClaimOwnershipIn;
QEMU_BUILD_BUG_ON(sizeof(CXLPBRClaimOwnershipIn) != 0x15);

/* CXL r4.0 Section 8.2.10.8.2, Table 8-305 */
typedef struct CXLPBRClaimOwnershipOut {
    uint16_t primary_fm_pid;
    uint8_t primary_fm_uuid[0x10];
    uint16_t secondary_fm_pid;
    uint8_t secondary_fm_uuid[0x10];
} QEMU_PACKED CXLPBRClaimOwnershipOut;
QEMU_BUILD_BUG_ON(sizeof(CXLPBRClaimOwnershipOut) != 0x24);

enum {
    CXL_PBR_CLAIM_REGISTER_PRIMARY = 0x0,
    CXL_PBR_CLAIM_REGISTER_SECONDARY = 0x1,
    CXL_PBR_CLAIM_UPDATE_PID = 0x2,
    CXL_PBR_CLAIM_PROMOTE_SECONDARY = 0x3,
};

/*
 * CXL r4.0 Section 8.2.10.8.2: Claim Ownership (Opcode 0701h)
 *
 * The registrations and the PID are those of the PBR component, shared by
 * all its CCIs. The requesting FM is the FM using the CCI, or that sent a
 * request forwarded to it (see cxl_pbr_requester()). The FM using the CCI
 * becomes the primary FM when it registers as such, or is promoted,
 * through it, but not when another FM does with a forwarded request.
 */
static CXLRetCode cmd_pbr_claim_ownership(const struct cxl_cmd *cmd,
                                          uint8_t *payload_in, size_t len_in,
                                          uint8_t *payload_out,
                                          size_t *len_out, CXLCCI *cci)
{
    CXLPBRClaimOwnershipIn *in = (void *)payload_in;
    CXLPBRClaimOwnershipOut *out = (void *)payload_out;
    CXLPBRComponentState *s = cxl_pbr_state_from_cci(cci);
    CXLPBRSwitch *sw = cxl_pbr_switch_from_cci(cci);
    uint16_t fm_pid, assigned_pid, req;
    bool target_pid;

    if (!s) {
        return CXL_MBOX_UNSUPPORTED;
    }

    fm_pid = lduw_le_p(&in->fm_pid) & CXL_PBR_PID_MASK;
    assigned_pid = lduw_le_p(&in->assigned_pid) & CXL_PBR_PID_MASK;
    req = cxl_pbr_requester(s, cci);
    /*
     * The spec does not say whether the switch may have a PID assigned to
     * one of its targets. It may not, as a target may not be assigned the
     * switch's (PBR design, section 17, S5).
     */
    target_pid = sw && cxl_pbr_switch_target_has_pid(sw, assigned_pid);

    /*
     * Every check is made before anything changes: the PID is only updated
     * if the registration succeeds. Registering or assigning PID FFFh is
     * Invalid Input.
     */
    switch (in->op) {
    case CXL_PBR_CLAIM_REGISTER_PRIMARY:
        /* Fails if a primary FM is registered */
        if (s->primary.pid != CXL_PBR_PID_NONE ||
            fm_pid == CXL_PBR_PID_NONE || assigned_pid == CXL_PBR_PID_NONE ||
            target_pid) {
            return CXL_MBOX_INVALID_INPUT;
        }
        s->primary.pid = fm_pid;
        memcpy(s->primary.uuid.data, in->fm_uuid, sizeof(in->fm_uuid));
        s->pid = assigned_pid;
        if (!cci->pbr_forwarded) {
            cxl_pbr_ingress_set_fm(s, cci, fm_pid);
        }
        break;
    case CXL_PBR_CLAIM_REGISTER_SECONDARY:
        /*
         * Fails if a secondary FM is registered, or if not requested by
         * the primary FM. The FM PID and UUID are those of the secondary
         * FM: the spec describes them as those of the FM requesting
         * ownership, which the primary FM does here on its behalf.
         */
        if (!cxl_pbr_is_primary(s, req) ||
            s->secondary.pid != CXL_PBR_PID_NONE ||
            fm_pid == CXL_PBR_PID_NONE) {
            return CXL_MBOX_INVALID_INPUT;
        }
        s->secondary.pid = fm_pid;
        memcpy(s->secondary.uuid.data, in->fm_uuid, sizeof(in->fm_uuid));
        break;
    case CXL_PBR_CLAIM_UPDATE_PID:
        /* Valid only from the primary FM */
        if (!cxl_pbr_is_primary(s, req) ||
            assigned_pid == CXL_PBR_PID_NONE || target_pid) {
            return CXL_MBOX_INVALID_INPUT;
        }
        s->pid = assigned_pid;
        break;
    case CXL_PBR_CLAIM_PROMOTE_SECONDARY:
        /*
         * Valid only from the secondary FM, which leaves the secondary FM
         * position unregistered.
         */
        if (!cxl_pbr_is_secondary(s, req)) {
            return CXL_MBOX_INVALID_INPUT;
        }
        s->primary = s->secondary;
        s->secondary.pid = CXL_PBR_PID_NONE;
        memset(&s->secondary.uuid, 0, sizeof(s->secondary.uuid));
        if (!cci->pbr_forwarded) {
            cxl_pbr_ingress_set_fm(s, cci, s->primary.pid);
        }
        break;
    default:
        /* Reserved */
        return CXL_MBOX_INVALID_INPUT;
    }

    stw_le_p(&out->primary_fm_pid, s->primary.pid);
    memcpy(out->primary_fm_uuid, s->primary.uuid.data,
           sizeof(out->primary_fm_uuid));
    stw_le_p(&out->secondary_fm_pid, s->secondary.pid);
    memcpy(out->secondary_fm_uuid, s->secondary.uuid.data,
           sizeof(out->secondary_fm_uuid));
    *len_out = sizeof(*out);

    return CXL_MBOX_SUCCESS;
}

/* CXL r4.0 Section 8.2.10.8.3, Table 8-306 */
typedef struct CXLPBRReadCDATIn {
    uint16_t target_pid;
    uint16_t rsvd;
    uint64_t start_byte;
    uint64_t num_bytes;
} QEMU_PACKED CXLPBRReadCDATIn;
QEMU_BUILD_BUG_ON(sizeof(CXLPBRReadCDATIn) != 0x14);

/* CXL r4.0 Section 8.2.10.8.3, Table 8-307 */
typedef struct CXLPBRReadCDATOut {
    uint64_t total_cdat_size;
    uint64_t num_bytes;
    uint8_t cdat_data[];
} QEMU_PACKED CXLPBRReadCDATOut;
QEMU_BUILD_BUG_ON(sizeof(CXLPBRReadCDATOut) != 0x10);

/*
 * Fill in the Read CDAT response from @cdat, for a request of the bytes of
 * the CDAT asked for by @in, in a response of at most @max_out bytes.
 * Target PID is for the caller to check.
 */
static CXLRetCode cxl_pbr_read_cdat(CDATObject *cdat,
                                    const CXLPBRReadCDATIn *in,
                                    CXLPBRReadCDATOut *out,
                                    size_t *len_out, size_t max_out)
{
    uint64_t start = ldq_le_p(&in->start_byte);
    uint64_t num = ldq_le_p(&in->num_bytes);
    uint64_t total = 0, off = 0, copied = 0;
    int ent;

    /* The CDAT is its header followed by its structures, in entry order */
    for (ent = 0; ent < cdat->entry_len; ent++) {
        total += cdat->entry[ent].length;
    }

    if (start > total) {
        return CXL_MBOX_INVALID_INPUT;
    }

    /* Return what there is from Start Byte, as much as fits in a response */
    num = MIN(num, total - start);
    num = MIN(num, max_out - sizeof(*out));

    for (ent = 0; ent < cdat->entry_len && copied < num; ent++) {
        uint64_t len = cdat->entry[ent].length;
        uint64_t pos = start + copied;

        if (pos < off + len) {
            uint64_t take = MIN(off + len - pos, num - copied);

            memcpy(out->cdat_data + copied,
                   (uint8_t *)cdat->entry[ent].base + (pos - off), take);
            copied += take;
        }
        off += len;
    }

    stq_le_p(&out->total_cdat_size, total);
    stq_le_p(&out->num_bytes, copied);
    *len_out = sizeof(*out) + copied;

    return CXL_MBOX_SUCCESS;
}

/*
 * The CDAT of the device hosting the CCI, if it has one. That of a switch
 * upstream port is built when first read, as over DOE. A PBR switch
 * hosting the CCI itself has that of the upstream port of its VCS, if it
 * has one: a switch no host sees has none (PBR design, section 17, S6).
 * Nor does one with several VCSs: no upstream port is that of the CCI,
 * and the spec does not say which to choose (S6 again).
 */
static CDATObject *cxl_cci_get_cdat(CXLCCI *cci, Error **errp)
{
    ERRP_GUARD();
    Object *obj = OBJECT(cci->d);

    if (object_dynamic_cast(obj, TYPE_CXL_PBR_SWITCH)) {
        CXLPBRSwitch *s = CXL_PBR_SWITCH(obj);
        int i;

        if (cxl_pbr_switch_num_vcs(s) != 1) {
            return NULL;
        }
        for (i = 0; !s->vcs[i].usp; i++) {
            continue;
        }
        obj = OBJECT(s->vcs[i].usp);
    }
    if (object_dynamic_cast(obj, TYPE_CXL_TYPE3)) {
        return &CXL_TYPE3(obj)->cxl_cstate.cdat;
    }
    if (object_dynamic_cast(obj, TYPE_CXL_GFD)) {
        return &CXL_GFD(obj)->cdat;
    }
    if (object_dynamic_cast(obj, TYPE_CXL_USP)) {
        CXLComponentState *cxl_cstate = &CXL_USP(obj)->cxl_cstate;

        cxl_doe_cdat_update(cxl_cstate, errp);
        return *errp ? NULL : &cxl_cstate->cdat;
    }
    return NULL;
}


/* CXL r4.0 Section 8.2.10.8.3: Read CDAT (Opcode 0702h) */
static CXLRetCode cmd_pbr_read_cdat(const struct cxl_cmd *cmd,
                                    uint8_t *payload_in, size_t len_in,
                                    uint8_t *payload_out, size_t *len_out,
                                    CXLCCI *cci)
{
    CXLPBRReadCDATIn *in = (void *)payload_in;
    CXLPBRSwitch *s = cxl_pbr_switch_from_cci(cci);
    CXLPBRComponentState *pbr = s ? &s->comp : NULL;
    Error *err = NULL;
    CDATObject *cdat;

    /*
     * Target PID is valid only for PBR switches (Table 8-306), and is
     * otherwise ignored, by a GFD for one, which returns its own CDAT
     * (Section 7.7.12.4.2). The G-FAM routing path CDAT that a GAE
     * produces (Section 7.7.12.4.2) is not modeled, so there is none to
     * report: for the switch itself, by its PID or FFFh, the CDAT of the
     * upstream port the CCI is reached through is returned, and any other
     * target is invalid.
     */
    if (pbr) {
        uint16_t target_pid = lduw_le_p(&in->target_pid) & CXL_PBR_PID_MASK;

        if (target_pid != CXL_PBR_PID_NONE && target_pid != pbr->pid) {
            return CXL_MBOX_INVALID_INPUT;
        }
    }

    cdat = cxl_cci_get_cdat(cci, &err);
    if (err) {
        error_report_err(err);
        return CXL_MBOX_INTERNAL_ERROR;
    }
    if (!cdat) {
        /*
         * A PBR switch with no upstream port, or several, has no CDAT to
         * return, and, with no routing path CDAT modeled, no other: as for
         * any other Target PID
         */
        return pbr ? CXL_MBOX_INVALID_INPUT : CXL_MBOX_UNSUPPORTED;
    }

    return cxl_pbr_read_cdat(cdat, in, (void *)payload_out, len_out,
                             cci->payload_max);
}

/* CXL r4.0 Section 7.7.13.1, Table 7-114 */
typedef struct CXLPBRIdentifySwitchOut {
    uint64_t gae_support_map;
    uint8_t num_drts;
    uint8_t num_rgts;
    uint8_t rsvd;
    uint8_t routing_modes;
} QEMU_PACKED CXLPBRIdentifySwitchOut;
QEMU_BUILD_BUG_ON(sizeof(CXLPBRIdentifySwitchOut) != 0x0c);

/* Byte Bh of Table 7-114: dynamic routing modes supported */
#define CXL_PBR_ROUTING_MODE_RANDOM BIT(0)

/* CXL r4.0 Section 7.7.13.1: Identify PBR Switch (Opcode 5700h) */
static CXLRetCode cmd_pbr_identify_switch(const struct cxl_cmd *cmd,
                                          uint8_t *payload_in, size_t len_in,
                                          uint8_t *payload_out,
                                          size_t *len_out, CXLCCI *cci)
{
    CXLPBRIdentifySwitchOut *out = (void *)payload_out;
    CXLPBRSwitch *s = cxl_pbr_switch_from_cci(cci);
    uint64_t gae_map = 0;
    int i;

    if (!s) {
        return CXL_MBOX_UNSUPPORTED;
    }

    /*
     * A GAE is modeled in the Host Edge Port of a VCS only, not in a vUSP.
     * Only Fabric Crawl Out is routed by the routing tables, statically,
     * but "PBR switches that implement RGTs shall support at least one of
     * the three architected dynamic routing modes" (Section 7.7.6.3), and
     * of those, Random is the one reported.
     */
    memset(out, 0, sizeof(*out));
    for (i = 0; i < CXL_PBR_MAX_VCS; i++) {
        if (s->vcs[i].gae) {
            gae_map |= BIT_ULL(i);
        }
    }
    stq_le_p(&out->gae_support_map, gae_map);
    out->num_drts = s->num_drts;
    out->num_rgts = s->num_rgts;
    if (s->num_rgts) {
        out->routing_modes = CXL_PBR_ROUTING_MODE_RANDOM;
    }

    *len_out = sizeof(*out);
    return CXL_MBOX_SUCCESS;
}

/* CXL r4.0 Section 7.7.13.2, Table 7-115 */
typedef struct CXLPBRCrawlOutIn {
    uint16_t target;
    uint8_t target_type;
    uint8_t rsvd;
    uint16_t size;
    uint8_t msg[];
} QEMU_PACKED CXLPBRCrawlOutIn;
QEMU_BUILD_BUG_ON(sizeof(CXLPBRCrawlOutIn) != 0x6);

/* CXL r4.0 Section 7.7.13.2, Table 7-116 */
typedef struct CXLPBRCrawlOutOut {
    uint16_t rsp_len;
    uint16_t rsvd;
    uint8_t msg[];
} QEMU_PACKED CXLPBRCrawlOutOut;
QEMU_BUILD_BUG_ON(sizeof(CXLPBRCrawlOutOut) != 0x4);

/* Target Type of Fabric Crawl Out, CXL r4.0 Table 7-115 */
#define CXL_PBR_CRAWL_PORT                  0x0
#define CXL_PBR_CRAWL_PID                   0x1

/*
 * The CCI that a command crawled out of port @port of the PBR switch @s
 * reaches, NULL if none: that of the PBR component at the other end of
 * the PBR link of the port, which FMs reach over its PBR links (Section
 * 7.7.11.6): the switch at the other end of the link of a Fabric Port, or
 * the GFD below a DSP linked to one, whose FM Interface it is. The
 * command is sent with DPID FFFh, which the component processes locally
 * (Section 7.7.6.5), whatever its PID. The spec describes this for "PBR
 * devices with no assigned PID" (Section 7.7.13.2), but does not say that
 * a GFD that has one ignores such a command from its link: it processes
 * it (G-FAM design, Q29).
 *
 * "Valid targets for the tunneled commands include PBR switch ports, and
 * PBR devices" (Section 7.7.13.2): the far end of an edge port is no PBR
 * component, and has no such CCI. The spec makes only a nonexistent port
 * Invalid Input, but such a port is no valid target either (PBR design,
 * section 17, S13). Nor does the Tunnel Management Command reach a Type
 * 3 device below a Downstream Edge Port, an SLD.
 */
static CXLCCI *cxl_pbr_crawl_port(CXLPBRSwitch *s, uint8_t port)
{
    CXLPBRLink *link;

    switch (s->port_role[port]) {
    case CXL_PBR_PORT_FABRIC:
        link = s->port_link[port];
        return cxl_pbr_get_fm_cci(OBJECT(link->a == s ? link->b : link->a));
    case CXL_PBR_PORT_GFD_DSP:
        return cxl_pbr_get_fm_cci(OBJECT(s->port_gfd[port]));
    default:
        return NULL;
    }
}

/*
 * The PBR links that a command crawled out by PID may cross. PBR has no
 * hop limit, so a loop in the DRTs would route it for ever: QEMU drops it
 * at this one (PBR design, section 8.5).
 */
#define CXL_PBR_CRAWL_MAX_HOPS              32

/*
 * The egress port that DRT @drt of the PBR switch @s gives for DPID
 * @dpid, -1 if none. An entry gives a physical port, or an RGT entry,
 * whose first egress port QEMU uses, as for static routing: "Cases that
 * require static routing must always use the first list entry" (CXL r4.0
 * Section 7.7.6.3). Dynamic routing is not modeled. An RGT entry has no
 * invalid encoding: one that was never set gives port 0.
 */
static int cxl_pbr_route(CXLPBRSwitch *s, uint8_t drt, uint16_t dpid)
{
    const CXLPBRDRTEntry *e = &cxl_pbr_switch_drt(s, drt)[dpid];
    uint8_t rgt;

    switch (e->type) {
    case CXL_PBR_DRT_PORT:
        return e->target;
    case CXL_PBR_DRT_RGT:
        rgt = cxl_pbr_switch_drt_rgt(s, drt);
        if (rgt == CXL_PBR_RGT_NONE || e->target >= s->rgt_size) {
            return -1;
        }
        return cxl_pbr_switch_rgt(s, rgt)[e->target].egress[0];
    default:
        return -1;
    }
}

/* Where a PBR-routed message ends, see cxl_pbr_route_pid() */
typedef enum CXLPBRRouteEnd {
    /* At the switch with the DPID, which processes it locally */
    CXL_PBR_ROUTE_SWITCH,
    /* Dropped by a switch, for the reason given */
    CXL_PBR_ROUTE_DROP,
    /* At a GFD, over its GFD link, whatever its PID */
    CXL_PBR_ROUTE_GFD,
    /*
     * Out of an edge port, which takes no message on to a PBR component,
     * but takes a GAM to the GAE of a Host Edge Port
     */
    CXL_PBR_ROUTE_EDGE,
} CXLPBRRouteEnd;

typedef struct CXLPBRRoute {
    CXLPBRRouteEnd end;
    /*
     * The switch where the message ends: reached, or dropping it, or that
     * of the GFD
     */
    CXLPBRSwitch *sw;
    /* The PBR links it crossed, the GFD link not included */
    int hops;
    /* For CXL_PBR_ROUTE_DROP and CXL_PBR_ROUTE_EDGE, why it is no PBR end */
    const char *why;
    /* For CXL_PBR_ROUTE_GFD, the GFD, below DSP port of sw */
    CXLGFD *gfd;
    /* For CXL_PBR_ROUTE_GFD and CXL_PBR_ROUTE_EDGE, the egress port */
    uint8_t port;
} CXLPBRRoute;

/*
 * Route a message with DPID @dpid from the PBR switch @s, where it leaves
 * with DRT @drt, and say in @r where it ends. Each switch it reaches over
 * a Fabric Port routes it on with the DRT of that port, unless it has the
 * DPID (CXL r4.0 Section 7.7.6.3). One routed out of a DSP above a GFD
 * crosses the GFD link to the GFD, the end of the link, which decides
 * what to do with it. One routed out of an edge port ends there: the port
 * leads to no PBR component, and what it does with the message depends on
 * the message. A switch drops a message it cannot route (Section
 * 7.7.12.6.3): one whose DPID has no valid DRT entry. PBR has no hop limit,
 * so a loop in the DRTs would route a message for ever: QEMU drops it
 * after CXL_PBR_CRAWL_MAX_HOPS links.
 */
static void cxl_pbr_route_pid(CXLPBRSwitch *s, uint8_t drt, uint16_t dpid,
                              CXLPBRRoute *r)
{
    CXLPBRSwitch *sw = s;
    int hop;

    for (hop = 0; dpid != sw->comp.pid; hop++) {
        int port = cxl_pbr_route(sw, drt, dpid);
        CXLPBRSwitch *peer;
        CXLPBRLink *link;
        uint8_t peer_port;

        r->sw = sw;
        r->hops = hop;
        r->why = NULL;
        r->gfd = NULL;
        if (port >= 0 && sw->port_role[port] == CXL_PBR_PORT_GFD_DSP) {
            r->end = CXL_PBR_ROUTE_GFD;
            r->gfd = sw->port_gfd[port];
            r->port = port;
            trace_cxl_pbr_crawl_out_hop(
                object_get_canonical_path_component(OBJECT(sw)), dpid, port,
                object_get_canonical_path_component(OBJECT(r->gfd)), 0);
            return;
        }
        if (port < 0) {
            r->end = CXL_PBR_ROUTE_DROP;
            r->why = "no valid DRT entry";
            return;
        }
        if (sw->port_role[port] != CXL_PBR_PORT_FABRIC) {
            r->end = sw->port_role[port] == CXL_PBR_PORT_UNUSED ?
                CXL_PBR_ROUTE_DROP : CXL_PBR_ROUTE_EDGE;
            r->why = "egress port is no Fabric Port";
            r->port = port;
            return;
        }
        if (hop == CXL_PBR_CRAWL_MAX_HOPS) {
            r->end = CXL_PBR_ROUTE_DROP;
            r->why = "too many hops";
            return;
        }

        link = sw->port_link[port];
        peer = link->a == sw ? link->b : link->a;
        peer_port = link->a == sw ? link->b_port : link->a_port;
        trace_cxl_pbr_crawl_out_hop(
            object_get_canonical_path_component(OBJECT(sw)), dpid, port,
            object_get_canonical_path_component(OBJECT(peer)), peer_port);
        sw = peer;
        drt = cxl_pbr_switch_port_drt(sw, peer_port);
    }

    r->end = CXL_PBR_ROUTE_SWITCH;
    r->sw = sw;
    r->hops = hop;
    r->why = NULL;
    r->gfd = NULL;
}

/*
 * The CCI that a command crawled out by PID @dpid from the PBR switch @s,
 * received on its CCI @cci, reaches, in *@target: the CCI that the PBR
 * component with PID @dpid has for its PBR links (CXL r4.0 Section
 * 7.7.11.6), that of @s if it is @s. That of a switch is its MCTP-based
 * CCI, and that of a GFD its FM Interface.
 *
 * "Switch shall determine egress port using DRT" (Section 7.7.13.2): the
 * DRT of the port the command arrived on. A Fabric Crawl Out on the Switch
 * Mailbox CCI arrived on the upstream port the CCI is a function of. One
 * on the MCTP-based CCI is processed by the switch itself, and the command
 * it carries leaves from the switch rather than from a port: the spec
 * does not say which DRT routes it, and it is DRT 0 (PBR design, section
 * 17, S14). The switches that the command reaches over Fabric Ports route
 * it on with the DRTs of these ports (cxl_pbr_route_pid()).
 *
 * "This command fails with Invalid Input if the target specifies ... a
 * PID with no valid entry in the DRT", as at @s it does. A switch further
 * on drops it (Section 7.7.12.6.3), and the command, which QEMU completes
 * at once, fails with Internal Error (PBR design, section 8.5). An egress
 * port that is an edge port leads to no valid target, as for Target Type
 * 0, and so does PID FFFh, which is reserved, and which no PBR component
 * has (Section 7.7.6.5).
 *
 * The switch forwards a command routed out of the DSP above a GFD to the
 * GFD, whatever the PID of the GFD: having had a valid DRT entry, that is
 * no Invalid Input, even at @s. A GFD that does not have PID @dpid, or
 * none, drops the command, which fails with Internal Error, as for a
 * drop further on. The spec does not say what a GFD does with a message
 * for another PID.
 */
static CXLRetCode cxl_pbr_crawl_pid(CXLPBRSwitch *s, CXLCCI *cci,
                                    uint16_t dpid, CXLCCI **target)
{
    const char *why;
    CXLPBRRoute r;
    Object *drop;
    uint8_t drt;

    if (dpid == CXL_PBR_PID_NONE) {
        return CXL_MBOX_INVALID_INPUT;
    }
    /*
     * A vUSP is no physical port: what reaches it arrives over the Fabric
     * Ports, and a Fabric Crawl Out on its CCI is routed with DRT 0, as
     * one leaving from no port (PBR design, section 17, S14).
     */
    if (object_dynamic_cast(OBJECT(cci->d), TYPE_CXL_USP) &&
        !cxl_pbr_usp_is_vusp(PCI_DEVICE(cci->d))) {
        drt = cxl_pbr_switch_port_drt(s, PCIE_PORT(cci->d)->port);
    } else {
        drt = 0;
    }

    cxl_pbr_route_pid(s, drt, dpid, &r);
    switch (r.end) {
    case CXL_PBR_ROUTE_SWITCH:
        trace_cxl_pbr_crawl_out_reached(
            object_get_canonical_path_component(OBJECT(r.sw)), dpid);
        *target = cxl_pbr_get_fm_cci(OBJECT(r.sw));
        return *target ? CXL_MBOX_SUCCESS : CXL_MBOX_INVALID_INPUT;
    case CXL_PBR_ROUTE_GFD:
        drop = OBJECT(r.gfd);
        if (r.gfd->comp.pid != dpid) {
            why = "the GFD does not have the PID";
            break;
        }
        trace_cxl_pbr_crawl_out_reached(
            object_get_canonical_path_component(drop), dpid);
        *target = cxl_pbr_get_fm_cci(drop);
        return *target ? CXL_MBOX_SUCCESS : CXL_MBOX_INVALID_INPUT;
    case CXL_PBR_ROUTE_DROP:
    case CXL_PBR_ROUTE_EDGE:
    default:
        /* The switch receiving the command did not forward it */
        if (!r.hops) {
            return CXL_MBOX_INVALID_INPUT;
        }
        drop = OBJECT(r.sw);
        why = r.why;
        break;
    }

    trace_cxl_pbr_crawl_out_drop(object_get_canonical_path_component(drop),
                                 dpid, why);
    qemu_log_mask(LOG_GUEST_ERROR, "%s: Fabric Crawl Out to PID 0x%03x "
                  "dropped: %s\n", object_get_canonical_path_component(drop),
                  dpid, why);
    return CXL_MBOX_INTERNAL_ERROR;
}

/*
 * CXL r4.0 Section 7.7.13.2: Fabric Crawl Out (Opcode 5701h)
 *
 * The command carried is processed by the CCI it reaches as if sent over
 * a PBR link by the FM that sent this one, and its response returned at
 * once: how the response is routed back is not said, and not modeled
 * (PBR design, section 17, S21). As with the Tunnel Management Command,
 * an inconsistent Command Size or Message Payload Length is Invalid
 * Payload Length.
 */
static CXLRetCode cmd_pbr_fabric_crawl_out(const struct cxl_cmd *cmd,
                                           uint8_t *payload_in,
                                           size_t len_in,
                                           uint8_t *payload_out,
                                           size_t *len_out,
                                           CXLCCI *cci)
{
    CXLPBRCrawlOutIn *in = (void *)payload_in;
    CXLPBRCrawlOutOut *out = (void *)payload_out;
    CXLPBRSwitch *s = cxl_pbr_switch_from_cci(cci);
    uint16_t target;
    CXLCCI *target_cci;
    size_t size, rsp_len;
    CXLRetCode rc;

    if (!s) {
        return CXL_MBOX_UNSUPPORTED;
    }
    if (cxl_cci_tunnel_too_deep(cci)) {
        return CXL_MBOX_UNSUPPORTED;
    }
    if (len_in < sizeof(*in)) {
        return CXL_MBOX_INVALID_PAYLOAD_LENGTH;
    }
    size = lduw_le_p(&in->size);
    if (size != len_in - sizeof(*in)) {
        return CXL_MBOX_INVALID_PAYLOAD_LENGTH;
    }
    rc = cxl_cci_tunnel_check(in->msg, size);
    if (rc != CXL_MBOX_SUCCESS) {
        return rc;
    }

    target = lduw_le_p(&in->target);
    /* Bits[7:4] of Target Type are reserved, as are other types */
    switch (in->target_type & 0xf) {
    case CXL_PBR_CRAWL_PORT:
        /* Bits[15:8] of Target are reserved */
        target_cci = cxl_pbr_crawl_port(s, target & 0xff);
        break;
    case CXL_PBR_CRAWL_PID:
        /* Bits[15:12] of Target are reserved */
        rc = cxl_pbr_crawl_pid(s, cci, target & CXL_PBR_PID_MASK,
                               &target_cci);
        if (rc != CXL_MBOX_SUCCESS) {
            return rc;
        }
        break;
    default:
        target_cci = NULL;
        break;
    }
    if (!target_cci) {
        return CXL_MBOX_INVALID_INPUT;
    }

    rc = cxl_cci_tunnel_exec(cci, target_cci, in->msg, size, out->msg,
                             cci->payload_max - sizeof(*out), &rsp_len);
    if (rc != CXL_MBOX_SUCCESS) {
        return rc;
    }
    stw_le_p(&out->rsp_len, rsp_len);
    stw_le_p(&out->rsvd, 0);
    *len_out = sizeof(*out) + rsp_len;

    return CXL_MBOX_SUCCESS;
}

/* CXL r4.0 Section 7.7.13.3, Table 7-117 */
typedef struct CXLPBRGetLinkPartnerIn {
    uint8_t num_ports;
    uint8_t ports[];
} QEMU_PACKED CXLPBRGetLinkPartnerIn;
QEMU_BUILD_BUG_ON(sizeof(CXLPBRGetLinkPartnerIn) != 0x1);

/* CXL r4.0 Section 7.7.13.3, Table 7-119 */
typedef struct CXLPBRLinkPartnerInfo {
    uint8_t port_id;
    uint8_t far_port_id;
    /* Bits[11:0] PID, Bits[15:12] Device Type */
    uint16_t pid_type;
    uint8_t link_partner_id[0x10];
    uint8_t std_fc_vc_list;
    uint8_t uio_fc_vc_list;
    uint8_t primary_fm_uuid[0x10];
    uint8_t secondary_fm_uuid[0x10];
} QEMU_PACKED CXLPBRLinkPartnerInfo;
QEMU_BUILD_BUG_ON(sizeof(CXLPBRLinkPartnerInfo) != 0x36);

/* CXL r4.0 Section 7.7.13.3, Table 7-118 */
typedef struct CXLPBRGetLinkPartnerOut {
    uint8_t num_ports;
    uint8_t rsvd[3];
    CXLPBRLinkPartnerInfo info[];
} QEMU_PACKED CXLPBRGetLinkPartnerOut;
QEMU_BUILD_BUG_ON(sizeof(CXLPBRGetLinkPartnerOut) != 0x4);

/* Device Type of the sender of Link Partner Info, Section 7.7.11.5.1 */
#define CXL_PBR_LPI_DEVICE_TYPE_SWITCH  0x0
#define CXL_PBR_LPI_DEVICE_TYPE_GFD     0x1

/*
 * The VC lists of Link Partner Info, whose encoding the spec does not
 * give (Section 7.7.11.5.1): a bitmap of the VCs, as VC0 only, for
 * standard flow control, and none for UIO, which is not modeled (PBR
 * design, section 8.6).
 */
#define CXL_PBR_LPI_STD_FC_VC_LIST      BIT(0)
#define CXL_PBR_LPI_UIO_FC_VC_LIST      0

/*
 * The Physical Port ID that a GFD sends in its Link Partner Info. A GFD
 * may have several ports (CXL r4.0 Section 7.7.6.5), but QEMU models one,
 * whose number the spec does not give: it is 0.
 */
#define CXL_PBR_LPI_GFD_PORT            0

/*
 * Fill in @info, the Link Partner Info that port @port of the PBR switch
 * @s, the end of a PBR link, has received from the other end of the link
 * (Section 7.7.11.5.1): a Fabric Port of another PBR switch, at the end of
 * an ISL, or a GFD, at the end of a GFD link. "Both send the same Link
 * Partner Info format but have a different value for the device type of
 * the sender." The VDM "is also sent whenever a payload field value is
 * updated", so that is what the other end currently is.
 */
static CXLRetCode cxl_pbr_fill_link_partner(CXLPBRSwitch *s, uint8_t port,
                                            CXLPBRLinkPartnerInfo *info)
{
    CXLPBRComponentState *peer_state;
    uint8_t far_port, type;
    CXLIdentifyOut id;
    CXLCCI *peer_cci;
    Object *peer;
    uint16_t pid;

    /*
     * The PID is that of the sending port, FFFh if it has none, rather
     * than that of the sending switch, which only the PTH SPID of the VDM
     * carries (PBR design, section 17, S18). The port of a GFD has the PID
     * of the GFD, the one PID that QEMU models for it.
     */
    switch (s->port_role[port]) {
    case CXL_PBR_PORT_FABRIC: {
        CXLPBRLink *link = s->port_link[port];
        CXLPBRSwitch *sw = link->a == s ? link->b : link->a;

        far_port = link->a == s ? link->b_port : link->a_port;
        pid = cxl_pbr_switch_port_pid(sw, far_port);
        type = CXL_PBR_LPI_DEVICE_TYPE_SWITCH;
        peer = OBJECT(sw);
        break;
    }
    case CXL_PBR_PORT_GFD_DSP: {
        CXLGFD *gfd = s->port_gfd[port];

        far_port = CXL_PBR_LPI_GFD_PORT;
        pid = gfd->comp.pid;
        type = CXL_PBR_LPI_DEVICE_TYPE_GFD;
        peer = OBJECT(gfd);
        break;
    }
    default:
        return CXL_MBOX_INVALID_INPUT;
    }
    peer_cci = cxl_pbr_get_fm_cci(peer);
    peer_state = cxl_pbr_get_state(peer);
    if (!peer_cci || !peer_state) {
        return CXL_MBOX_INTERNAL_ERROR;
    }

    memset(info, 0, sizeof(*info));
    info->port_id = port;
    info->far_port_id = far_port;
    stw_le_p(&info->pid_type, pid | type << 12);
    /* "the first 16 bytes of the Identify Output Payload" of the sender */
    cxl_cci_fill_identify(peer_cci, &id);
    QEMU_BUILD_BUG_ON(sizeof(id) < sizeof(info->link_partner_id));
    memcpy(info->link_partner_id, &id, sizeof(info->link_partner_id));
    info->std_fc_vc_list = CXL_PBR_LPI_STD_FC_VC_LIST;
    info->uio_fc_vc_list = CXL_PBR_LPI_UIO_FC_VC_LIST;
    /* All 0s if not initialized, as when no FM is registered */
    memcpy(info->primary_fm_uuid, peer_state->primary.uuid.data,
           sizeof(info->primary_fm_uuid));
    memcpy(info->secondary_fm_uuid, peer_state->secondary.uuid.data,
           sizeof(info->secondary_fm_uuid));

    return CXL_MBOX_SUCCESS;
}

/*
 * CXL r4.0 Section 7.7.13.3: Get PBR Link Partner Info (Opcode 5702h).
 * Only the ends of PBR links, Fabric Ports and DSPs above GFDs, receive
 * Link Partner Info: any other port is Invalid Input, as are more ports
 * than a response fits.
 */
static CXLRetCode cmd_pbr_get_link_partner_info(const struct cxl_cmd *cmd,
                                                uint8_t *payload_in,
                                                size_t len_in,
                                                uint8_t *payload_out,
                                                size_t *len_out,
                                                CXLCCI *cci)
{
    CXLPBRGetLinkPartnerIn *in = (void *)payload_in;
    CXLPBRGetLinkPartnerOut *out = (void *)payload_out;
    CXLPBRSwitch *s = cxl_pbr_switch_from_cci(cci);
    size_t out_len;
    int i;

    if (!s) {
        return CXL_MBOX_UNSUPPORTED;
    }
    if (len_in < sizeof(*in) ||
        len_in != sizeof(*in) + in->num_ports * sizeof(in->ports[0])) {
        return CXL_MBOX_INVALID_PAYLOAD_LENGTH;
    }
    out_len = sizeof(*out) + in->num_ports * sizeof(out->info[0]);
    if (out_len > cci->payload_max) {
        return CXL_MBOX_INVALID_INPUT;
    }

    for (i = 0; i < in->num_ports; i++) {
        if (s->port_role[in->ports[i]] != CXL_PBR_PORT_FABRIC &&
            s->port_role[in->ports[i]] != CXL_PBR_PORT_GFD_DSP) {
            return CXL_MBOX_INVALID_INPUT;
        }
    }

    /* The input and output payloads may be the same buffer */
    for (i = in->num_ports - 1; i >= 0; i--) {
        CXLRetCode ret = cxl_pbr_fill_link_partner(s, in->ports[i],
                                                   &out->info[i]);

        if (ret != CXL_MBOX_SUCCESS) {
            return ret;
        }
    }
    out->num_ports = in->num_ports;
    memset(out->rsvd, 0, sizeof(out->rsvd));

    *len_out = out_len;
    return CXL_MBOX_SUCCESS;
}

/* CXL r4.0 Section 7.7.13.4, Table 7-120 */
typedef struct CXLPBRGetPIDTargetsIn {
    uint16_t start;
    uint16_t num;
} QEMU_PACKED CXLPBRGetPIDTargetsIn;
QEMU_BUILD_BUG_ON(sizeof(CXLPBRGetPIDTargetsIn) != 0x4);

/* CXL r4.0 Section 7.7.13.4, Table 7-122 */
typedef struct CXLPBRPIDTargetEntry {
    uint16_t target_id;
    uint8_t type;
    uint8_t instance_id;
    uint8_t vcs_id;
    uint8_t phys_port;
    uint16_t pid;
} QEMU_PACKED CXLPBRPIDTargetEntry;
QEMU_BUILD_BUG_ON(sizeof(CXLPBRPIDTargetEntry) != 0x8);

/* CXL r4.0 Section 7.7.13.4, Table 7-121 */
typedef struct CXLPBRGetPIDTargetsOut {
    uint16_t total;
    uint16_t num;
    CXLPBRPIDTargetEntry entries[];
} QEMU_PACKED CXLPBRGetPIDTargetsOut;
QEMU_BUILD_BUG_ON(sizeof(CXLPBRGetPIDTargetsOut) != 0x4);

/*
 * CXL r4.0 Section 7.7.13.4: Get PID Target List (Opcode 5703h)
 *
 * The targets are the edge ports of the switch, not the switch itself. A
 * target that may be assigned several PIDs, a Host Edge Port, is listed
 * once per PID, by Instance ID, all with its Target ID: the spec does not
 * say otherwise (PBR design, section 17, S8). Start Index and the
 * numbers of targets count these entries.
 */
static CXLRetCode cmd_pbr_get_pid_target_list(const struct cxl_cmd *cmd,
                                              uint8_t *payload_in,
                                              size_t len_in,
                                              uint8_t *payload_out,
                                              size_t *len_out, CXLCCI *cci)
{
    CXLPBRGetPIDTargetsIn *in = (void *)payload_in;
    CXLPBRGetPIDTargetsOut *out = (void *)payload_out;
    CXLPBRSwitch *s = cxl_pbr_switch_from_cci(cci);
    size_t max = (cci->payload_max - sizeof(*out)) / sizeof(out->entries[0]);
    uint16_t start, num, total = 0, n = 0, idx = 0;
    int i, j;

    if (!s) {
        return CXL_MBOX_UNSUPPORTED;
    }

    start = lduw_le_p(&in->start);
    num = lduw_le_p(&in->num);
    for (i = 0; i < s->ntargets; i++) {
        total += s->targets[i].ninst;
    }
    if (start >= total) {
        return CXL_MBOX_INVALID_INPUT;
    }
    /* As many as asked for, from Start Index, that fit in a response */
    num = MIN(num, total - start);
    num = MIN(num, max);

    for (i = 0; i < s->ntargets && n < num; i++) {
        const CXLPBRTarget *t = &s->targets[i];

        for (j = 0; j < t->ninst && n < num; j++, idx++) {
            CXLPBRPIDTargetEntry *e = &out->entries[n];

            if (idx < start) {
                continue;
            }
            stw_le_p(&e->target_id, i);
            e->type = t->type;
            e->instance_id = j;
            e->vcs_id = t->type == CXL_PBR_TARGET_HOST_EDGE_PORT ?
                t->vcs_id : 0;
            e->phys_port = t->phys_port;
            stw_le_p(&e->pid, t->pid[j]);
            n++;
        }
    }

    stw_le_p(&out->total, total);
    stw_le_p(&out->num, n);
    *len_out = sizeof(*out) + n * sizeof(out->entries[0]);

    return CXL_MBOX_SUCCESS;
}

/* CXL r4.0 Section 7.7.13.5, Table 7-124 */
typedef struct CXLPBRPIDAssignment {
    uint16_t pid;
    uint16_t target_id;
    uint8_t instance_id;
} QEMU_PACKED CXLPBRPIDAssignment;
QEMU_BUILD_BUG_ON(sizeof(CXLPBRPIDAssignment) != 0x5);

/* CXL r4.0 Section 7.7.13.5, Table 7-123 */
typedef struct CXLPBRConfigurePIDsIn {
    uint8_t op;
    uint8_t rsvd;
    uint16_t num;
    CXLPBRPIDAssignment entries[];
} QEMU_PACKED CXLPBRConfigurePIDsIn;
QEMU_BUILD_BUG_ON(sizeof(CXLPBRConfigurePIDsIn) != 0x4);

enum {
    CXL_PBR_PID_ASSIGN = 0x0,
    CXL_PBR_PID_CLEAR = 0x1,
};

/*
 * Whether, in @targets of switch @s, the PID of instance @inst of target
 * @tid may be @pid, which another target, or instance, may have only if
 * both are Fabric Ports.
 */
static bool cxl_pbr_pid_assignable(const CXLPBRSwitch *s,
                                   const CXLPBRTarget *targets, int tid,
                                   int inst, uint16_t pid)
{
    int i, j;

    /* PID FFFh is reserved (CXL r4.0 Section 7.7.6.5) */
    if (pid == CXL_PBR_PID_NONE) {
        return false;
    }
    /*
     * Nor is the switch's own PID a target's: the spec does not say, and
     * Claim Ownership does not assign it either (PBR design, section 17,
     * S5).
     */
    if (pid == s->comp.pid) {
        return false;
    }

    /*
     * "PID has already been assigned to another target within the switch"
     * is Invalid Input (Section 7.7.13.5), but a "fabric port may be
     * assigned one PID that can be shared among multiple fabric ports"
     * (Section 7.7.13.4): the more specific rule is followed (PBR design,
     * section 17, S19). The PIDs of a Host Edge Port "must be unique", so
     * no two of its instances share one either.
     */
    for (i = 0; i < s->ntargets; i++) {
        for (j = 0; j < targets[i].ninst; j++) {
            if ((i == tid && j == inst) || targets[i].pid[j] != pid) {
                continue;
            }
            if (i == tid ||
                targets[i].type != CXL_PBR_TARGET_FABRIC_PORT ||
                targets[tid].type != CXL_PBR_TARGET_FABRIC_PORT) {
                return false;
            }
        }
    }

    return true;
}

/*
 * CXL r4.0 Section 7.7.13.5: Configure PID Assignment (Opcode 5704h)
 *
 * The assignments are made in the order listed, each checked against the
 * PIDs as the ones before it left them, and either all are made or, if
 * any is invalid, none: the spec does not say (PBR design, section 17,
 * S10). The DRT is not updated, as the spec says.
 */
static CXLRetCode cmd_pbr_configure_pid_assignment(const struct cxl_cmd *cmd,
                                                   uint8_t *payload_in,
                                                   size_t len_in,
                                                   uint8_t *payload_out,
                                                   size_t *len_out,
                                                   CXLCCI *cci)
{
    CXLPBRConfigurePIDsIn *in = (void *)payload_in;
    CXLPBRSwitch *s = cxl_pbr_switch_from_cci(cci);
    g_autofree CXLPBRTarget *targets = NULL;
    uint16_t num;
    uint8_t op;
    int i;

    if (!s) {
        return CXL_MBOX_UNSUPPORTED;
    }
    if (len_in < sizeof(*in)) {
        return CXL_MBOX_INVALID_PAYLOAD_LENGTH;
    }
    num = lduw_le_p(&in->num);
    if (len_in != sizeof(*in) + num * sizeof(in->entries[0])) {
        return CXL_MBOX_INVALID_PAYLOAD_LENGTH;
    }

    /*
     * Bits[7:3] of Operation are reserved, and so is byte 1h, which Table
     * 7-123 does not define (PBR design, section 17, S9).
     */
    op = in->op & 0x7;
    if (op != CXL_PBR_PID_ASSIGN && op != CXL_PBR_PID_CLEAR) {
        return CXL_MBOX_INVALID_INPUT;
    }

    targets = g_memdup2(s->targets, sizeof(s->targets));
    for (i = 0; i < num; i++) {
        const CXLPBRPIDAssignment *a = &in->entries[i];
        uint16_t pid = lduw_le_p(&a->pid) & CXL_PBR_PID_MASK;
        uint16_t tid = lduw_le_p(&a->target_id);
        uint8_t inst = a->instance_id;

        /* The specified target is invalid */
        if (tid >= s->ntargets || inst >= targets[tid].ninst) {
            return CXL_MBOX_INVALID_INPUT;
        }
        if (op == CXL_PBR_PID_CLEAR) {
            targets[tid].pid[inst] = CXL_PBR_PID_NONE;
            continue;
        }
        if (!cxl_pbr_pid_assignable(s, targets, tid, inst, pid)) {
            return CXL_MBOX_INVALID_INPUT;
        }
        targets[tid].pid[inst] = pid;
    }
    memcpy(s->targets, targets, sizeof(s->targets));

    *len_out = 0;
    return CXL_MBOX_SUCCESS;
}

/* CXL r4.0 Section 7.7.13.6, Table 7-125 */
typedef struct CXLPBRGetPIDBindingIn {
    uint8_t vcs;
    uint8_t vppb;
} QEMU_PACKED CXLPBRGetPIDBindingIn;
QEMU_BUILD_BUG_ON(sizeof(CXLPBRGetPIDBindingIn) != 0x2);

/* CXL r4.0 Section 7.7.13.6, Table 7-126 */
typedef struct CXLPBRGetPIDBindingOut {
    uint16_t pid;
    uint16_t rsvd;
    uint64_t lat_base;
    uint16_t lat;
    uint64_t bw_base;
    uint16_t bw;
} QEMU_PACKED CXLPBRGetPIDBindingOut;
QEMU_BUILD_BUG_ON(sizeof(CXLPBRGetPIDBindingOut) != 0x18);

/* CXL r4.0 Section 7.7.13.7, Table 7-127 */
typedef struct CXLPBRConfigurePIDBindingIn {
    uint8_t op;
    uint8_t vcs;
    uint8_t vppb;
    uint8_t rsvd;
    uint16_t pid;
    uint16_t rsvd2;
    uint64_t lat_base;
    uint16_t lat;
    uint64_t bw_base;
    uint16_t bw;
} QEMU_PACKED CXLPBRConfigurePIDBindingIn;
QEMU_BUILD_BUG_ON(sizeof(CXLPBRConfigurePIDBindingIn) != 0x1c);

/* Operation of Configure PID Binding, CXL r4.0 Table 7-127 */
enum {
    CXL_PBR_PID_BIND = 0x0,
    CXL_PBR_PID_UNBIND = 0x1,
};

/*
 * The VCS @vcs_id of the PBR switch @s, if it may be bound to a PID: any
 * VCS with an upstream port, a Host ES VCS through its vDSPs, a
 * Downstream ES VCS itself. NULL if there is no such VCS.
 */
static CXLPBRVCS *cxl_pbr_binding_vcs(CXLPBRSwitch *s, uint8_t vcs_id)
{
    if (vcs_id >= CXL_PBR_MAX_VCS || !s->vcs[vcs_id].usp) {
        return NULL;
    }
    return &s->vcs[vcs_id];
}

/*
 * CXL r4.0 Section 7.7.13.6: Get PID Binding (Opcode 5705h)
 *
 * The binding target is a vDSP of a Host ES VCS, which Target vPPB
 * gives, or a Downstream ES VCS, for which Target vPPB is reserved. Table
 * 7-125 says the opposite, that Target vPPB is reserved for a Host ES VCS,
 * but the vPPBs bound to PIDs are the vDSPs of the Host ES (Sections
 * 7.7.6.4 and 7.7.12.3), as Configure PID Binding has it (Table 7-127):
 * QEMU follows Table 7-127 (PBR design, section 17, S16). Latency and
 * bandwidth are valid for a Downstream ES VCS only, and 0 otherwise. Any
 * other target is Invalid Input.
 *
 * The command has the Background Operation Command Effect, but completes
 * at once, as Background Command Started is not one of its return codes
 * (PBR design, section 17, S15).
 */
static CXLRetCode cmd_pbr_get_pid_binding(const struct cxl_cmd *cmd,
                                          uint8_t *payload_in, size_t len_in,
                                          uint8_t *payload_out,
                                          size_t *len_out, CXLCCI *cci)
{
    CXLPBRGetPIDBindingIn *in = (void *)payload_in;
    CXLPBRGetPIDBindingOut *out = (void *)payload_out;
    CXLPBRSwitch *s = cxl_pbr_switch_from_cci(cci);
    CXLPBRVCS *vcs;
    CXLPBRVdsp *vdsp;
    uint8_t vcs_id, vppb;

    if (!s) {
        return CXL_MBOX_UNSUPPORTED;
    }

    /* The input and output payloads may be the same buffer */
    vcs_id = in->vcs;
    vppb = in->vppb;
    vcs = cxl_pbr_binding_vcs(s, vcs_id);
    if (!vcs) {
        return CXL_MBOX_INVALID_INPUT;
    }

    memset(out, 0, sizeof(*out));
    if (vcs->downstream_es) {
        stw_le_p(&out->pid, vcs->bind_pid);
        stq_le_p(&out->lat_base, vcs->lat_base);
        stw_le_p(&out->lat, vcs->lat);
        stq_le_p(&out->bw_base, vcs->bw_base);
        stw_le_p(&out->bw, vcs->bw);
    } else {
        vdsp = cxl_pbr_switch_vdsp(s, vcs_id, vppb);
        if (!vdsp) {
            return CXL_MBOX_INVALID_INPUT;
        }
        stw_le_p(&out->pid, vdsp->bind_pid);
    }

    *len_out = sizeof(*out);
    return CXL_MBOX_SUCCESS;
}

/*
 * CXL r4.0 Section 7.7.13.7: Configure PID Binding (Opcode 5706h)
 *
 * Bind a vDSP of a Host ES VCS, which Target vPPB gives, to the PID of
 * the Downstream ES FPort that it is to route to, or a Downstream ES VCS,
 * for which Target vPPB is reserved, to the PID of the Host Edge Port of
 * the Host ES VCS, with the latency and bandwidth of the path between the
 * two (Sections 7.7.6.4, 7.7.12.3 and 7.7.12.4.1). Table 7-127 is followed
 * for Get PID Binding too (PBR design, section 17, S16).
 *
 * The host sees the vDSP, the vUSP and what is below as the command line
 * builds them, so a binding must agree with that topology (PBR design,
 * section 8.7): the PID must be one assigned to a Fabric Port of the
 * switch of the vUSP below the vDSP, or to the Host Edge Port of the VCS
 * of the vDSP above the vUSP. Anything else is Invalid Input, as is
 * Unbind: the spec models it as a hot-remove (Section 7.7.12.6.2), which
 * QEMU cannot do to what the command line built. Binding a bound target
 * again replaces its binding, as for a new path: the spec does not say
 * otherwise. A binding is not checked again once the FM assigns other
 * PIDs.
 *
 * The vDSP or vUSP is not put in Hot Reset (Section 7.7.11.3.4): QEMU
 * models no vDSP/vUSP link. The command has the Background Operation
 * Command Effect, but completes at once (PBR design, section 17, S15).
 */
static CXLRetCode cmd_pbr_configure_pid_binding(const struct cxl_cmd *cmd,
                                                uint8_t *payload_in,
                                                size_t len_in,
                                                uint8_t *payload_out,
                                                size_t *len_out,
                                                CXLCCI *cci)
{
    CXLPBRConfigurePIDBindingIn *in = (void *)payload_in;
    CXLPBRSwitch *s = cxl_pbr_switch_from_cci(cci);
    CXLPBRSwitch *host_es;
    CXLPBRVCS *vcs;
    CXLPBRVdsp *vdsp;
    uint16_t pid;

    if (!s) {
        return CXL_MBOX_UNSUPPORTED;
    }

    /* Bits[7:3] of Operation and Bits[15:12] of PID are reserved */
    if ((in->op & 0x7) != CXL_PBR_PID_BIND) {
        return CXL_MBOX_INVALID_INPUT;
    }
    pid = lduw_le_p(&in->pid) & CXL_PBR_PID_MASK;
    vcs = cxl_pbr_binding_vcs(s, in->vcs);
    /* PID FFFh is reserved (Section 7.7.6.5), and no target has it */
    if (!vcs || pid == CXL_PBR_PID_NONE) {
        return CXL_MBOX_INVALID_INPUT;
    }

    if (vcs->downstream_es) {
        vdsp = cxl_pbr_switch_vusp_vdsp(s, in->vcs, &host_es);
        if (!vdsp ||
            !cxl_pbr_switch_usp_has_pid(host_es, vdsp->vcs_id, pid)) {
            return CXL_MBOX_INVALID_INPUT;
        }
        vcs->bind_pid = pid;
        vcs->lat_base = ldq_le_p(&in->lat_base);
        vcs->lat = lduw_le_p(&in->lat);
        vcs->bw_base = ldq_le_p(&in->bw_base);
        vcs->bw = lduw_le_p(&in->bw);
        cxl_pbr_switch_vcs_path_changed(s, in->vcs);
    } else {
        /* Latency and bandwidth are reserved for a Host ES VCS */
        vdsp = cxl_pbr_switch_vdsp(s, in->vcs, in->vppb);
        if (!vdsp || !cxl_pbr_switch_fport_has_pid(vdsp->remote, pid)) {
            return CXL_MBOX_INVALID_INPUT;
        }
        vdsp->bind_pid = pid;
    }

    return CXL_MBOX_SUCCESS;
}

/* CXL r4.0 Section 7.7.13.8, Table 7-128 */
typedef struct CXLPBRGetTableDescsIn {
    uint16_t start;
    uint16_t num;
} QEMU_PACKED CXLPBRGetTableDescsIn;
QEMU_BUILD_BUG_ON(sizeof(CXLPBRGetTableDescsIn) != 0x4);

/* CXL r4.0 Section 7.7.13.8, Table 7-130 */
typedef struct CXLPBRTableDesc {
    uint8_t type;
    uint16_t index;
    uint8_t active_port_mask[CXL_PBR_MAX_PORTS / BITS_PER_BYTE];
    uint8_t rsvd[4];
} QEMU_PACKED CXLPBRTableDesc;
QEMU_BUILD_BUG_ON(sizeof(CXLPBRTableDesc) != 0x27);

/* CXL r4.0 Section 7.7.13.8, Table 7-129 */
typedef struct CXLPBRGetTableDescsOut {
    uint16_t start;
    uint16_t num;
    CXLPBRTableDesc descs[];
} QEMU_PACKED CXLPBRGetTableDescsOut;
QEMU_BUILD_BUG_ON(sizeof(CXLPBRGetTableDescsOut) != 0x4);

/* Table Type, CXL r4.0 Section 7.7.13.8, Table 7-130 */
enum {
    CXL_PBR_TABLE_DRT = 0x0,
    CXL_PBR_TABLE_RGT = 0x1,
};

/*
 * Set in @mask the physical ports of switch @s that use DRT @drt: those
 * the switch has, by x-port-drt.
 */
static void cxl_pbr_drt_port_mask(const CXLPBRSwitch *s, uint8_t drt,
                                  uint8_t *mask)
{
    int port;

    for (port = 0; port < CXL_PBR_MAX_PORTS; port++) {
        if (s->port_role[port] != CXL_PBR_PORT_UNUSED &&
            cxl_pbr_switch_port_drt(s, port) == drt) {
            mask[port / BITS_PER_BYTE] |= BIT(port % BITS_PER_BYTE);
        }
    }
}

/*
 * CXL r4.0 Section 7.7.13.8: Get Table Descriptors (Opcode 5707h)
 *
 * The descriptors are those of the DRTs, then of the RGTs, by index. An
 * RGT is used by the ports that use the DRTs associated with it.
 */
static CXLRetCode cmd_pbr_get_table_descriptors(const struct cxl_cmd *cmd,
                                                uint8_t *payload_in,
                                                size_t len_in,
                                                uint8_t *payload_out,
                                                size_t *len_out, CXLCCI *cci)
{
    CXLPBRGetTableDescsIn *in = (void *)payload_in;
    CXLPBRGetTableDescsOut *out = (void *)payload_out;
    CXLPBRSwitch *s = cxl_pbr_switch_from_cci(cci);
    size_t max = (cci->payload_max - sizeof(*out)) / sizeof(out->descs[0]);
    uint16_t start, num, total;
    int i, drt;

    if (!s) {
        return CXL_MBOX_UNSUPPORTED;
    }

    start = lduw_le_p(&in->start);
    num = lduw_le_p(&in->num);
    total = s->num_drts + s->num_rgts;
    if (start >= total) {
        return CXL_MBOX_INVALID_INPUT;
    }
    /* As many as asked for, from Start Index, that fit in a response */
    num = MIN(num, total - start);
    num = MIN(num, max);

    memset(out->descs, 0, num * sizeof(out->descs[0]));
    for (i = 0; i < num; i++) {
        CXLPBRTableDesc *d = &out->descs[i];
        uint16_t idx = start + i;

        if (idx < s->num_drts) {
            d->type = CXL_PBR_TABLE_DRT;
            stw_le_p(&d->index, idx);
            cxl_pbr_drt_port_mask(s, idx, d->active_port_mask);
            continue;
        }
        idx -= s->num_drts;
        d->type = CXL_PBR_TABLE_RGT;
        stw_le_p(&d->index, idx);
        for (drt = 0; drt < s->num_drts; drt++) {
            if (cxl_pbr_switch_drt_rgt(s, drt) == idx) {
                cxl_pbr_drt_port_mask(s, drt, d->active_port_mask);
            }
        }
    }

    stw_le_p(&out->start, start);
    stw_le_p(&out->num, num);
    *len_out = sizeof(*out) + num * sizeof(out->descs[0]);

    return CXL_MBOX_SUCCESS;
}

/* CXL r4.0 Section 7.7.13.9, Table 7-131 */
typedef struct CXLPBRGetDRTIn {
    uint8_t drt;
    uint8_t rsvd;
    uint16_t num;
    uint16_t start;
} QEMU_PACKED CXLPBRGetDRTIn;
QEMU_BUILD_BUG_ON(sizeof(CXLPBRGetDRTIn) != 0x6);

/* CXL r4.0 Section 7.7.13.9, Table 7-132 */
typedef struct CXLPBRGetDRTOut {
    uint8_t drt;
    uint8_t rsvd;
    uint16_t num;
    uint16_t start;
    uint8_t rgt;
    uint8_t rsvd2;
    CXLPBRDRTEntry entries[];
} QEMU_PACKED CXLPBRGetDRTOut;
QEMU_BUILD_BUG_ON(sizeof(CXLPBRGetDRTOut) != 0x8);
/* CXL r4.0 Section 7.7.13.9, Table 7-133 */
QEMU_BUILD_BUG_ON(sizeof(CXLPBRDRTEntry) != 0x2);

/* CXL r4.0 Section 7.7.13.10, Table 7-134 */
typedef struct CXLPBRSetDRTIn {
    uint8_t drt;
    uint8_t rsvd;
    uint16_t num;
    uint16_t start;
    CXLPBRDRTEntry entries[];
} QEMU_PACKED CXLPBRSetDRTIn;
QEMU_BUILD_BUG_ON(sizeof(CXLPBRSetDRTIn) != 0x6);

/*
 * Whether @num entries from @start are in a table of @size entries. A
 * Start Entry past the end is not, even for no entry, as no Start Index
 * past the end is for Get PID Target List.
 */
static bool cxl_pbr_entries_valid(uint32_t start, uint32_t num,
                                  uint32_t size)
{
    return start < size && start + num <= size;
}

/*
 * CXL r4.0 Section 7.7.13.9: Get DRT (Opcode 5708h)
 *
 * The entries asked for, from Start Entry, that fit in a response.
 */
static CXLRetCode cmd_pbr_get_drt(const struct cxl_cmd *cmd,
                                  uint8_t *payload_in, size_t len_in,
                                  uint8_t *payload_out, size_t *len_out,
                                  CXLCCI *cci)
{
    CXLPBRGetDRTIn *in = (void *)payload_in;
    CXLPBRGetDRTOut *out = (void *)payload_out;
    CXLPBRSwitch *s = cxl_pbr_switch_from_cci(cci);
    size_t max = (cci->payload_max - sizeof(*out)) / sizeof(out->entries[0]);
    uint16_t start, num;

    if (!s) {
        return CXL_MBOX_UNSUPPORTED;
    }

    num = lduw_le_p(&in->num);
    start = lduw_le_p(&in->start);
    if (in->drt >= s->num_drts ||
        !cxl_pbr_entries_valid(start, num, CXL_PBR_DRT_ENTRIES)) {
        return CXL_MBOX_INVALID_INPUT;
    }
    num = MIN(num, max);

    out->drt = in->drt;
    out->rsvd = 0;
    stw_le_p(&out->num, num);
    stw_le_p(&out->start, start);
    /*
     * The spec does not say what Associated RGT Index is for a DRT with
     * no RGT: it is CXL_PBR_RGT_NONE, FFh, which is not the index of any
     * RGT, as Number of RGTs is at most FFh (Table 7-114).
     */
    out->rgt = cxl_pbr_switch_drt_rgt(s, in->drt);
    out->rsvd2 = 0;
    memcpy(out->entries, cxl_pbr_switch_drt(s, in->drt) + start,
           num * sizeof(out->entries[0]));
    *len_out = sizeof(*out) + num * sizeof(out->entries[0]);

    return CXL_MBOX_SUCCESS;
}

/*
 * CXL r4.0 Section 7.7.13.10: Set DRT (Opcode 5709h)
 *
 * An entry may route to a physical port the switch has, or to an entry of
 * the RGT the DRT uses. Entry Type 11b is reserved. The entries are set
 * either all or, if any is invalid, none: the spec does not say (PBR
 * design, section 17, S10). QEMU routes only Fabric Crawl Out by the
 * routing tables.
 */
static CXLRetCode cmd_pbr_set_drt(const struct cxl_cmd *cmd,
                                  uint8_t *payload_in, size_t len_in,
                                  uint8_t *payload_out, size_t *len_out,
                                  CXLCCI *cci)
{
    CXLPBRSetDRTIn *in = (void *)payload_in;
    CXLPBRSwitch *s = cxl_pbr_switch_from_cci(cci);
    CXLPBRDRTEntry *drt;
    uint16_t start, num;
    uint8_t rgt;
    int i;

    if (!s) {
        return CXL_MBOX_UNSUPPORTED;
    }
    if (len_in < sizeof(*in)) {
        return CXL_MBOX_INVALID_PAYLOAD_LENGTH;
    }
    num = lduw_le_p(&in->num);
    if (len_in != sizeof(*in) + num * sizeof(in->entries[0])) {
        return CXL_MBOX_INVALID_PAYLOAD_LENGTH;
    }

    start = lduw_le_p(&in->start);
    if (in->drt >= s->num_drts ||
        !cxl_pbr_entries_valid(start, num, CXL_PBR_DRT_ENTRIES)) {
        return CXL_MBOX_INVALID_INPUT;
    }

    rgt = cxl_pbr_switch_drt_rgt(s, in->drt);
    for (i = 0; i < num; i++) {
        const CXLPBRDRTEntry *e = &in->entries[i];

        /* Bits[7:2] of Entry Type are reserved */
        switch (e->type & 0x3) {
        case CXL_PBR_DRT_INVALID:
            break;
        case CXL_PBR_DRT_PORT:
            if (s->port_role[e->target] == CXL_PBR_PORT_UNUSED) {
                return CXL_MBOX_INVALID_INPUT;
            }
            break;
        case CXL_PBR_DRT_RGT:
            if (rgt == CXL_PBR_RGT_NONE || e->target >= s->rgt_size) {
                return CXL_MBOX_INVALID_INPUT;
            }
            break;
        default:
            return CXL_MBOX_INVALID_INPUT;
        }
    }

    drt = cxl_pbr_switch_drt(s, in->drt) + start;
    for (i = 0; i < num; i++) {
        drt[i].type = in->entries[i].type & 0x3;
        /* Routing Target is reserved for an Invalid entry */
        drt[i].target = drt[i].type == CXL_PBR_DRT_INVALID ?
            0 : in->entries[i].target;
    }

    *len_out = 0;
    return CXL_MBOX_SUCCESS;
}

/* CXL r4.0 Section 7.7.13.11, Table 7-137 */
typedef struct CXLPBRRGTEntryPayload {
    uint8_t egress[CXL_PBR_RGT_PORTS];
    uint8_t valid_primary;
    uint8_t mode_mix;
    uint16_t rsvd;
} QEMU_PACKED CXLPBRRGTEntryPayload;
QEMU_BUILD_BUG_ON(sizeof(CXLPBRRGTEntryPayload) != 0x0c);

/* CXL r4.0 Section 7.7.13.11, Table 7-135 */
typedef struct CXLPBRGetRGTIn {
    uint8_t rgt;
    uint8_t rsvd;
    uint16_t num;
    uint16_t start;
} QEMU_PACKED CXLPBRGetRGTIn;
QEMU_BUILD_BUG_ON(sizeof(CXLPBRGetRGTIn) != 0x6);

/* CXL r4.0 Section 7.7.13.11, Table 7-136 */
typedef struct CXLPBRGetRGTOut {
    uint8_t rgt;
    uint8_t rsvd;
    uint16_t num;
    uint16_t start;
    CXLPBRRGTEntryPayload entries[];
} QEMU_PACKED CXLPBRGetRGTOut;
QEMU_BUILD_BUG_ON(sizeof(CXLPBRGetRGTOut) != 0x6);

/* CXL r4.0 Section 7.7.13.12, Table 7-138 */
typedef struct CXLPBRSetRGTIn {
    uint8_t rgt;
    uint8_t rsvd;
    uint16_t num;
    uint16_t start;
    CXLPBRRGTEntryPayload entries[];
} QEMU_PACKED CXLPBRSetRGTIn;
QEMU_BUILD_BUG_ON(sizeof(CXLPBRSetRGTIn) != 0x6);

/* Fields of bytes 8h and 9h of an RGT entry, CXL r4.0 Table 7-137 */
#define CXL_PBR_RGT_HIGHEST_VALID(vp)       extract8(vp, 0, 3)
#define CXL_PBR_RGT_HIGHEST_PRIMARY(vp)     extract8(vp, 3, 3)
#define CXL_PBR_RGT_MODE(mm)                extract8(mm, 0, 3)
/* Bits[7:6] of bytes 8h and 9h are reserved */
#define CXL_PBR_RGT_FIELDS_MASK             0x3f

/* Dynamic Routing Mode, CXL r4.0 Table 7-137 */
#define CXL_PBR_RGT_MODE_RANDOM             0x0

/*
 * CXL r4.0 Section 7.7.13.11: Get RGT (Opcode 570Ah)
 *
 * The entries asked for, from Start Entry, that fit in a response.
 */
static CXLRetCode cmd_pbr_get_rgt(const struct cxl_cmd *cmd,
                                  uint8_t *payload_in, size_t len_in,
                                  uint8_t *payload_out, size_t *len_out,
                                  CXLCCI *cci)
{
    CXLPBRGetRGTIn *in = (void *)payload_in;
    CXLPBRGetRGTOut *out = (void *)payload_out;
    CXLPBRSwitch *s = cxl_pbr_switch_from_cci(cci);
    size_t max = (cci->payload_max - sizeof(*out)) / sizeof(out->entries[0]);
    const CXLPBRRGTEntry *rgt;
    uint16_t start, num;
    int i;

    if (!s) {
        return CXL_MBOX_UNSUPPORTED;
    }

    num = lduw_le_p(&in->num);
    start = lduw_le_p(&in->start);
    if (in->rgt >= s->num_rgts ||
        !cxl_pbr_entries_valid(start, num, s->rgt_size)) {
        return CXL_MBOX_INVALID_INPUT;
    }
    num = MIN(num, max);

    out->rgt = in->rgt;
    out->rsvd = 0;
    stw_le_p(&out->num, num);
    stw_le_p(&out->start, start);
    rgt = cxl_pbr_switch_rgt(s, in->rgt) + start;
    for (i = 0; i < num; i++) {
        CXLPBRRGTEntryPayload *e = &out->entries[i];

        memcpy(e->egress, rgt[i].egress, sizeof(e->egress));
        e->valid_primary = rgt[i].valid_primary;
        e->mode_mix = rgt[i].mode_mix;
        e->rsvd = 0;
    }
    *len_out = sizeof(*out) + num * sizeof(out->entries[0]);

    return CXL_MBOX_SUCCESS;
}

/*
 * CXL r4.0 Section 7.7.13.12: Set RGT (Opcode 570Bh)
 *
 * Table 7-138 has the entries "as defined in Table 7-136", the response
 * of Get RGT: they are as defined in Table 7-137, which it refers to
 * (PBR design, section 17, S12).
 *
 * The egress ports up to Highest Valid Entry must be ports the switch
 * has, and Highest Primary Entry may not be past it. Only the Random
 * dynamic routing mode is supported, as Identify PBR Switch reports, and
 * the others are Invalid Input: the architected modes not supported, the
 * reserved ones, the vendor-specific ones, and 100b, which Table 7-137
 * does not list (PBR design, section 17, S11). Any Mix Setting is
 * accepted. The entries are set either all or, if any is invalid, none:
 * the spec does not say (PBR design, section 17, S10).
 */
static CXLRetCode cmd_pbr_set_rgt(const struct cxl_cmd *cmd,
                                  uint8_t *payload_in, size_t len_in,
                                  uint8_t *payload_out, size_t *len_out,
                                  CXLCCI *cci)
{
    CXLPBRSetRGTIn *in = (void *)payload_in;
    CXLPBRSwitch *s = cxl_pbr_switch_from_cci(cci);
    CXLPBRRGTEntry *rgt;
    uint16_t start, num;
    int i, j;

    if (!s) {
        return CXL_MBOX_UNSUPPORTED;
    }
    if (len_in < sizeof(*in)) {
        return CXL_MBOX_INVALID_PAYLOAD_LENGTH;
    }
    num = lduw_le_p(&in->num);
    if (len_in != sizeof(*in) + num * sizeof(in->entries[0])) {
        return CXL_MBOX_INVALID_PAYLOAD_LENGTH;
    }

    start = lduw_le_p(&in->start);
    if (in->rgt >= s->num_rgts ||
        !cxl_pbr_entries_valid(start, num, s->rgt_size)) {
        return CXL_MBOX_INVALID_INPUT;
    }

    for (i = 0; i < num; i++) {
        const CXLPBRRGTEntryPayload *e = &in->entries[i];
        uint8_t valid = CXL_PBR_RGT_HIGHEST_VALID(e->valid_primary);

        if (CXL_PBR_RGT_HIGHEST_PRIMARY(e->valid_primary) > valid ||
            CXL_PBR_RGT_MODE(e->mode_mix) != CXL_PBR_RGT_MODE_RANDOM) {
            return CXL_MBOX_INVALID_INPUT;
        }
        for (j = 0; j <= valid; j++) {
            if (s->port_role[e->egress[j]] == CXL_PBR_PORT_UNUSED) {
                return CXL_MBOX_INVALID_INPUT;
            }
        }
    }

    rgt = cxl_pbr_switch_rgt(s, in->rgt) + start;
    for (i = 0; i < num; i++) {
        const CXLPBRRGTEntryPayload *e = &in->entries[i];

        memcpy(rgt[i].egress, e->egress, sizeof(rgt[i].egress));
        rgt[i].valid_primary = e->valid_primary & CXL_PBR_RGT_FIELDS_MASK;
        rgt[i].mode_mix = e->mode_mix & CXL_PBR_RGT_FIELDS_MASK;
    }

    *len_out = 0;
    return CXL_MBOX_SUCCESS;
}

/*
 * The GAE of VCS @vcs_id of the PBR switch that hosts @cci, NULL if the
 * switch has no such VCS, or the VCS no GAE
 */
static CXLGAE *cxl_gae_of_vcs(CXLCCI *cci, uint8_t vcs_id)
{
    CXLPBRSwitch *s = cxl_pbr_switch_from_cci(cci);

    if (!s || vcs_id >= CXL_PBR_MAX_VCS) {
        return NULL;
    }

    return s->vcs[vcs_id].gae;
}

/* CXL r4.0 Section 7.7.14.1, Table 7-159, and Table 7-160 */
typedef struct CXLGAEIdentifyOut {
    uint16_t caps;
    uint16_t total_threads;
    uint16_t avail_threads;
    uint8_t start_vppb;
    uint8_t num_vppbs;
    struct {
        uint16_t num_segs;
        uint8_t rsvd[2];
    } QEMU_PACKED vppb[];
} QEMU_PACKED CXLGAEIdentifyOut;
QEMU_BUILD_BUG_ON(sizeof(CXLGAEIdentifyOut) != 0x08);

/* Bits of the first field of Table 7-159 */
#define CXL_GAE_ID_MAX_PIDS_MASK        0x0fff
#define CXL_GAE_ID_VP_L0_SHIFT          12
#define CXL_GAE_ID_GIM_CONFIG           BIT(14)

/* VendPrefixL0 bits of Tables 7-170, 7-188 and 7-189 */
#define CXL_GAE_VP_L0_MASK              0x3

/* Proxy threads that the GAE has free, that are not In Progress */
static uint16_t cxl_gae_avail_threads(const CXLGAE *gae)
{
    uint16_t i, n = 0;

    for (i = 0; i < gae->num_threads; i++) {
        n += !gae->threads[i].active;
    }

    return n;
}

/*
 * The response to Identify GAE and Identify VCS GAE (CXL r4.0 Sections
 * 7.7.14.1 and 7.7.15.1) for @gae, with the vPPB Global Memory Support
 * Info of @num vPPBs from @start: vPPB 0, the upstream port, has the FAST,
 * and the downstream ports none, as their peer FASTs are not modeled. The
 * spec names no error for vPPBs that the VCS does not have: Invalid Input.
 * The list is cut to what fits the response, and Number of vPPBs says how
 * many it has.
 */
static CXLRetCode cxl_gae_identify(CXLGAE *gae, uint8_t start, uint8_t num,
                                   uint8_t *payload_out, size_t *len_out,
                                   size_t payload_max)
{
    CXLGAEIdentifyOut *out = (void *)payload_out;
    unsigned int n, i;

    if (start + num > gae->pbr->vcs[gae->vcs_id].num_vppbs) {
        return CXL_MBOX_INVALID_INPUT;
    }
    n = MIN(num, (payload_max - sizeof(*out)) / sizeof(out->vppb[0]));

    memset(out, 0, sizeof(*out) + n * sizeof(out->vppb[0]));
    /*
     * The VendPrefixL0 support "as configured by the FM for this host with
     * the Set VendPrefixL0 State command", and the GIM bit of the FAST
     * entries may be set
     */
    stw_le_p(&out->caps, (gae->max_pids & CXL_GAE_ID_MAX_PIDS_MASK) |
             gae->vp_l0_fm << CXL_GAE_ID_VP_L0_SHIFT | CXL_GAE_ID_GIM_CONFIG);
    stw_le_p(&out->total_threads, gae->num_threads);
    stw_le_p(&out->avail_threads, cxl_gae_avail_threads(gae));
    out->start_vppb = start;
    out->num_vppbs = n;
    for (i = 0; i < n; i++) {
        stw_le_p(&out->vppb[i].num_segs, start + i ? 0 : gae->fast_segs);
    }

    *len_out = sizeof(*out) + n * sizeof(out->vppb[0]);
    return CXL_MBOX_SUCCESS;
}

/*
 * The response to Get PID Interrupt Vector, Get PID Access Vectors and Get
 * VCS PID Access Vectors (CXL r4.0 Tables 7-162 and 7-165): @num bytes of
 * the vector @vec of @size bytes from @start, Invalid Input past its end,
 * cut to what fits the response. Number of Bytes says how many it has.
 */
static CXLRetCode cxl_gae_get_vector(const uint8_t *vec, size_t size,
                                     uint32_t start, uint32_t num,
                                     uint8_t *payload_out, size_t *len_out,
                                     size_t payload_max)
{
    uint32_t n;

    if ((uint64_t)start + num > size) {
        return CXL_MBOX_INVALID_INPUT;
    }
    n = MIN(num, payload_max - 4);

    stl_le_p(payload_out, n);
    memcpy(payload_out + 4, vec + start, n);

    *len_out = 4 + n;
    return CXL_MBOX_SUCCESS;
}

/*
 * CXL r4.0 Section 7.7.14.1: Identify GAE (Opcode 5800h), Table 7-158: on
 * a CCI of the upstream port of a VCS, about its GAE
 */
static CXLRetCode cmd_gae_identify_gae(const struct cxl_cmd *cmd,
                                       uint8_t *payload_in, size_t len_in,
                                       uint8_t *payload_out, size_t *len_out,
                                       CXLCCI *cci)
{
    CXLGAE *gae = cxl_gae_from_cci(cci);

    if (!gae) {
        return CXL_MBOX_UNSUPPORTED;
    }

    return cxl_gae_identify(gae, payload_in[0], payload_in[1], payload_out,
                            len_out, cci->payload_max);
}

/* CXL r4.0 Section 7.7.14.2, Table 7-161 */
typedef struct CXLGAEGetPIDIntVectorIn {
    uint32_t start;
    uint32_t num;
    uint8_t flags;
} QEMU_PACKED CXLGAEGetPIDIntVectorIn;
QEMU_BUILD_BUG_ON(sizeof(CXLGAEGetPIDIntVectorIn) != 0x09);

#define CXL_GAE_CLEAR_ON_READ BIT(0)

/*
 * CXL r4.0 Section 7.7.14.2: Get PID Interrupt Vector (Opcode 5801h)
 *
 * The spec names no error for a range past the end of the vector: Invalid
 * Input, as for Get PID Access Vectors. Clear on Read clears the whole
 * vector, as Table 7-161 says, "cleared to all 0s when this command
 * completes", not just the bytes returned. No GAM can arrive between the
 * read and the clear, which happen under the BQL.
 *
 * "A GAE must ensure that no interrupts are lost in between capturing the
 * current PID Interrupt Vector value for the response payload and
 * clearing the vector's contents": Clear on Read of more bytes than the
 * response can return, which a lower Response Message Limit makes
 * possible, would lose the rest of them, so it is Invalid Input, and
 * nothing is cleared.
 */
static CXLRetCode cmd_gae_get_pid_int_vector(const struct cxl_cmd *cmd,
                                             uint8_t *payload_in,
                                             size_t len_in,
                                             uint8_t *payload_out,
                                             size_t *len_out, CXLCCI *cci)
{
    CXLGAEGetPIDIntVectorIn *in = (void *)payload_in;
    CXLGAE *gae = cxl_gae_from_cci(cci);
    uint32_t num = ldl_le_p(&in->num);
    bool clear = in->flags & CXL_GAE_CLEAR_ON_READ;
    CXLRetCode ret;

    if (!gae) {
        return CXL_MBOX_UNSUPPORTED;
    }
    if (clear && num > cci->payload_max - 4) {
        return CXL_MBOX_INVALID_INPUT;
    }

    ret = cxl_gae_get_vector(gae->pid_int, sizeof(gae->pid_int),
                             ldl_le_p(&in->start), num,
                             payload_out, len_out, cci->payload_max);
    if (ret == CXL_MBOX_SUCCESS && clear) {
        memset(gae->pid_int, 0, sizeof(gae->pid_int));
    }

    return ret;
}

/*
 * CXL r4.0 Section 7.7.14.3, Table 7-164. The table puts Number of Bytes
 * at 1h, inside Start Byte: it is at 4h.
 */
typedef struct CXLGAEGetPIDAccessVectorsIn {
    uint32_t start;
    uint32_t num;
} QEMU_PACKED CXLGAEGetPIDAccessVectorsIn;
QEMU_BUILD_BUG_ON(sizeof(CXLGAEGetPIDAccessVectorsIn) != 0x08);

/*
 * CXL r4.0 Section 7.7.14.3: Get PID Access Vectors (Opcode 5802h): "will
 * return Invalid Input when the requested byte range exceeds the size of
 * the access vector buffer"
 */
static CXLRetCode cmd_gae_get_pid_access_vectors(const struct cxl_cmd *cmd,
                                                 uint8_t *payload_in,
                                                 size_t len_in,
                                                 uint8_t *payload_out,
                                                 size_t *len_out,
                                                 CXLCCI *cci)
{
    CXLGAEGetPIDAccessVectorsIn *in = (void *)payload_in;
    CXLGAE *gae = cxl_gae_from_cci(cci);

    if (!gae) {
        return CXL_MBOX_UNSUPPORTED;
    }

    return cxl_gae_get_vector(gae->access, sizeof(gae->access),
                              ldl_le_p(&in->start), ldl_le_p(&in->num),
                              payload_out, len_out, cci->payload_max);
}

/* CXL r4.0 Section 7.7.14.4, Table 7-168 */
typedef struct CXLGAEFASTIDTCapsOut {
    uint8_t vppb;
    uint16_t num_segs;
    uint8_t fsegsz;
    uint16_t num_idt;
    uint8_t num_pids;
    uint8_t vp_l0;
    uint8_t rsvd[2];
    uint64_t fabric_base;
    uint64_t fabric_limit;
    uint16_t pids[];
} QEMU_PACKED CXLGAEFASTIDTCapsOut;
QEMU_BUILD_BUG_ON(sizeof(CXLGAEFASTIDTCapsOut) != 0x1a);

/*
 * Add to @out the PIDs assigned to the target of type @type at physical
 * port @port of @s, or, for a Host Edge Port, of VCS @vcs_id, as
 * Configure PID Assignment assigned them (CXL r4.0 Section 7.7.13.5)
 */
static void cxl_gae_target_pids(CXLPBRSwitch *s, uint8_t type, uint8_t port,
                                uint8_t vcs_id, CXLGAEFASTIDTCapsOut *out)
{
    int i, j;

    for (i = 0; i < s->ntargets; i++) {
        const CXLPBRTarget *t = &s->targets[i];

        if (t->type != type ||
            (type == CXL_PBR_TARGET_HOST_EDGE_PORT ? t->vcs_id != vcs_id :
             t->phys_port != port)) {
            continue;
        }
        for (j = 0; j < t->ninst; j++) {
            if (t->pid[j] != CXL_PBR_PID_NONE) {
                stw_le_p(&out->pids[out->num_pids++], t->pid[j]);
            }
        }
    }
}

/*
 * CXL r4.0 Section 7.7.14.4: Get FAST/IDT Capabilities (Opcode 5803h)
 *
 * vPPB 0, the GAE in the request and the USP in the response, has the
 * FAST and the IDT, as the host configured them, and the PIDs of its Host
 * Edge Port. A downstream port has its PID as a DS Edge Port, but no FAST
 * or IDT, as peer FASTs are not modeled; a vDSP, no PID, as "Shall be 0
 * for vDSPs and vUSPs" (Table 7-168).
 */
static CXLRetCode cmd_gae_get_fast_idt_caps(const struct cxl_cmd *cmd,
                                            uint8_t *payload_in,
                                            size_t len_in,
                                            uint8_t *payload_out,
                                            size_t *len_out, CXLCCI *cci)
{
    CXLGAEFASTIDTCapsOut *out = (void *)payload_out;
    CXLGAE *gae = cxl_gae_from_cci(cci);
    uint8_t vppb = payload_in[0];
    CXLPBRSwitch *s;
    PCIDevice *dsp;

    if (!gae) {
        return CXL_MBOX_UNSUPPORTED;
    }
    s = gae->pbr;
    if (vppb >= s->vcs[gae->vcs_id].num_vppbs) {
        return CXL_MBOX_INVALID_INPUT;
    }

    memset(out, 0, sizeof(*out));
    out->vppb = vppb;
    if (!vppb) {
        stw_le_p(&out->num_segs, gae->fast_segs);
        out->fsegsz = gae->fsegsz;
        stw_le_p(&out->num_idt, gae->idt_entries);
        out->vp_l0 = gae->vp_l0_host;
        stq_le_p(&out->fabric_base, gae->fabric_base);
        stq_le_p(&out->fabric_limit, gae->fabric_limit);
        cxl_gae_target_pids(s, CXL_PBR_TARGET_HOST_EDGE_PORT, 0,
                            gae->vcs_id, out);
    } else {
        dsp = cxl_pbr_switch_vppb_dsp(s, gae->vcs_id, vppb);
        if (dsp && !cxl_pbr_switch_vdsp(s, gae->vcs_id, vppb)) {
            cxl_gae_target_pids(s, CXL_PBR_TARGET_DS_EDGE_PORT,
                                PCIE_PORT(dsp)->port, 0, out);
        }
    }

    *len_out = sizeof(*out) + out->num_pids * sizeof(out->pids[0]);
    return CXL_MBOX_SUCCESS;
}

/*
 * CXL r4.0 Section 7.7.14.5, Table 7-170. FabricBase is at 4h, after the
 * VendPrefixL0 byte, unlike that of Set LDST/IDT Configuration.
 */
typedef struct CXLGAESetFASTIDTConfigIn {
    uint8_t vppb;
    uint8_t fsegsz;
    uint8_t vp_l0;
    uint8_t rsvd;
    uint64_t fabric_base;
    uint64_t fabric_limit;
} QEMU_PACKED CXLGAESetFASTIDTConfigIn;
QEMU_BUILD_BUG_ON(sizeof(CXLGAESetFASTIDTConfigIn) != 0x14);

/*
 * CXL r4.0 Section 7.7.14.5: Set FAST/IDT Configuration (Opcode 5804h)
 *
 * Only vPPB 0 has a FAST. FabricBase and FabricLimit "shall be aligned to
 * the programmed FAST Segment Size", Limit "greater than FabricBase", and
 * either 0 disables the FAST. The FAST must have a segment for each
 * segment between them (cxl_gae_fast_window_valid()). The host may enable
 * VendPrefixL0 only as far as the FM supports it "for this host with the
 * Set VendPrefixL0 State command" (Table 7-159). Invalid Input otherwise.
 */
static CXLRetCode cmd_gae_set_fast_idt_config(const struct cxl_cmd *cmd,
                                              uint8_t *payload_in,
                                              size_t len_in,
                                              uint8_t *payload_out,
                                              size_t *len_out, CXLCCI *cci)
{
    CXLGAESetFASTIDTConfigIn *in = (void *)payload_in;
    CXLGAE *gae = cxl_gae_from_cci(cci);
    uint64_t base = ldq_le_p(&in->fabric_base);
    uint64_t limit = ldq_le_p(&in->fabric_limit);
    /* Bits[7:3] of FAST Segment Size and Bits[7:2] of byte 2 are reserved */
    uint8_t fsegsz = in->fsegsz & 0x7;
    uint8_t vp_l0 = in->vp_l0 & CXL_GAE_VP_L0_MASK;

    if (!gae) {
        return CXL_MBOX_UNSUPPORTED;
    }
    if (in->vppb || (vp_l0 & ~gae->vp_l0_fm) ||
        !cxl_gae_fast_window_valid(gae, fsegsz, base, limit)) {
        return CXL_MBOX_INVALID_INPUT;
    }
    gae->fsegsz = fsegsz;
    gae->vp_l0_host = vp_l0;
    gae->fabric_base = base;
    gae->fabric_limit = limit;

    *len_out = 0;
    return CXL_MBOX_SUCCESS;
}

/*
 * The request of Get FAST Segment Entries and Get IDT DPID Entries, CXL
 * r4.0 Tables 7-171 and 7-175, and the start of their responses, Tables
 * 7-172 and 7-176
 */
typedef struct CXLGAEGetEntriesIn {
    uint8_t vppb;
    uint8_t rsvd;
    uint16_t count;
    uint16_t start;
} QEMU_PACKED CXLGAEGetEntriesIn;
QEMU_BUILD_BUG_ON(sizeof(CXLGAEGetEntriesIn) != 0x06);

typedef struct CXLGAEGetEntriesOut {
    uint16_t count;
    uint16_t start;
    uint8_t entries[];
} QEMU_PACKED CXLGAEGetEntriesOut;
QEMU_BUILD_BUG_ON(sizeof(CXLGAEGetEntriesOut) != 0x04);

/*
 * The response to Get FAST Segment Entries or Get IDT DPID Entries for
 * @in, from the table @table of @size entries of @entry_size bytes of
 * vPPB 0: Count "should be >0", and "The starting index Plus the ... Count
 * value shall not be larger than the maximum ... entry number supported"
 * (Tables 7-171 and 7-175), Invalid Input otherwise, and for the vPPBs
 * that have no FAST or IDT. The entries are cut to what fits the
 * response, as "the Host shall be responsible for breaking up the
 * configuration operation into suitably sized requests", and Count says
 * how many it has.
 */
static CXLRetCode cxl_gae_get_entries(const CXLGAEGetEntriesIn *in,
                                      const uint8_t *table, uint16_t size,
                                      size_t entry_size, uint8_t *payload_out,
                                      size_t *len_out, size_t payload_max)
{
    CXLGAEGetEntriesOut *out = (void *)payload_out;
    uint16_t count = lduw_le_p(&in->count);
    uint16_t start = lduw_le_p(&in->start);
    uint16_t n;

    if (in->vppb || !count || !cxl_pbr_entries_valid(start, count, size)) {
        return CXL_MBOX_INVALID_INPUT;
    }
    n = MIN(count, (payload_max - sizeof(*out)) / entry_size);

    stw_le_p(&out->count, n);
    stw_le_p(&out->start, start);
    memcpy(out->entries, table + start * entry_size, n * entry_size);

    *len_out = sizeof(*out) + n * entry_size;
    return CXL_MBOX_SUCCESS;
}

/* CXL r4.0 Section 7.7.14.6: Get FAST Segment Entries (Opcode 5805h) */
static CXLRetCode cmd_gae_get_fast_entries(const struct cxl_cmd *cmd,
                                           uint8_t *payload_in,
                                           size_t len_in,
                                           uint8_t *payload_out,
                                           size_t *len_out, CXLCCI *cci)
{
    CXLGAE *gae = cxl_gae_from_cci(cci);

    if (!gae) {
        return CXL_MBOX_UNSUPPORTED;
    }

    return cxl_gae_get_entries((void *)payload_in, gae->fast, gae->fast_segs,
                               CXL_GAE_FAST_ENTRY_SIZE, payload_out, len_out,
                               cci->payload_max);
}

/* CXL r4.0 Section 7.7.14.7, Table 7-174, and Table 7-173 */
typedef struct CXLGAESetFASTEntriesIn {
    uint8_t vppb;
    uint8_t rsvd;
    uint16_t count;
    uint16_t start;
    uint8_t entries[][CXL_GAE_FAST_ENTRY_SIZE];
} QEMU_PACKED CXLGAESetFASTEntriesIn;
QEMU_BUILD_BUG_ON(sizeof(CXLGAESetFASTEntriesIn) != 0x06);

/* Bits of byte 0 of a FAST entry, Table 7-173 */
#define CXL_GAE_FAST_VALID              BIT(0)
#define CXL_GAE_FAST_GIM                BIT(1)

/*
 * CXL r4.0 Section 7.7.14.7: Set FAST Segment Entries (Opcode 5806h)
 *
 * Count and Starting Segment Index are checked as for Get FAST Segment
 * Entries. A valid entry has an Interleave Mode and a Granularity that
 * are not reserved (Tables 7-84 and 7-85). With no interleaving, its DPID
 * is that of a GFD, and must be enabled in the GMV, or in the VTV for a
 * GIM segment: "This command will complete with an Invalid Input status
 * if the requester is not authorized to access the specified ID, as
 * advertised by the GMV or VTV". Interleaved, it is the index of the IDT
 * entry of the first GFD of the interleave set, which must lie in the
 * IDT; Set IDT DPID Entries checks the DPIDs there. Every entry is
 * checked before any is set. Reserved fields are not kept, nor are the
 * fields of an entry that is not valid.
 */
static CXLRetCode cmd_gae_set_fast_entries(const struct cxl_cmd *cmd,
                                           uint8_t *payload_in,
                                           size_t len_in,
                                           uint8_t *payload_out,
                                           size_t *len_out, CXLCCI *cci)
{
    CXLGAESetFASTEntriesIn *in = (void *)payload_in;
    CXLGAE *gae = cxl_gae_from_cci(cci);
    g_autofree uint8_t *entries = NULL;
    uint16_t count, start;
    int i;

    if (!gae) {
        return CXL_MBOX_UNSUPPORTED;
    }
    if (len_in < sizeof(*in)) {
        return CXL_MBOX_INVALID_PAYLOAD_LENGTH;
    }
    count = lduw_le_p(&in->count);
    if (len_in != sizeof(*in) + count * sizeof(in->entries[0])) {
        return CXL_MBOX_INVALID_PAYLOAD_LENGTH;
    }
    start = lduw_le_p(&in->start);
    if (in->vppb || !count ||
        !cxl_pbr_entries_valid(start, count, gae->fast_segs)) {
        return CXL_MBOX_INVALID_INPUT;
    }

    entries = g_malloc0(count * CXL_GAE_FAST_ENTRY_SIZE);
    for (i = 0; i < count; i++) {
        const uint8_t *e = in->entries[i];
        uint8_t *f = entries + i * CXL_GAE_FAST_ENTRY_SIZE;
        uint16_t dpid = lduw_le_p(e + 4) & CXL_PBR_PID_MASK;

        if (!(e[0] & CXL_GAE_FAST_VALID)) {
            continue;
        }
        f[0] = e[0] & (CXL_GAE_FAST_VALID | CXL_GAE_FAST_GIM);
        f[1] = e[1] & 0xf;
        f[2] = e[2] & 0xf;
        stw_le_p(f + 4, dpid);
        if (!cxl_gae_fast_entry_valid(gae, f)) {
            return CXL_MBOX_INVALID_INPUT;
        }
        if (!f[1] && !cxl_gae_pid_enabled(gae, f[0] & CXL_GAE_FAST_GIM,
                                          dpid)) {
            return CXL_MBOX_INVALID_INPUT;
        }
    }
    memcpy(gae->fast + start * CXL_GAE_FAST_ENTRY_SIZE, entries,
           count * CXL_GAE_FAST_ENTRY_SIZE);

    *len_out = 0;
    return CXL_MBOX_SUCCESS;
}

/* CXL r4.0 Section 7.7.14.8: Get IDT DPID Entries (Opcode 5807h) */
static CXLRetCode cmd_gae_get_idt_entries(const struct cxl_cmd *cmd,
                                          uint8_t *payload_in,
                                          size_t len_in,
                                          uint8_t *payload_out,
                                          size_t *len_out, CXLCCI *cci)
{
    CXLGAE *gae = cxl_gae_from_cci(cci);

    if (!gae) {
        return CXL_MBOX_UNSUPPORTED;
    }

    return cxl_gae_get_entries((void *)payload_in, gae->idt,
                               gae->idt_entries, CXL_GAE_IDT_ENTRY_SIZE,
                               payload_out, len_out, cci->payload_max);
}

/*
 * CXL r4.0 Section 7.7.14.9, Table 7-177: the DPIDs are at 8h, after 2
 * reserved bytes, unlike the entries of Set FAST Segment Entries
 */
typedef struct CXLGAESetIDTEntriesIn {
    uint8_t vppb;
    uint8_t rsvd;
    uint16_t count;
    uint16_t start;
    uint8_t rsvd2[2];
    uint16_t dpids[];
} QEMU_PACKED CXLGAESetIDTEntriesIn;
QEMU_BUILD_BUG_ON(sizeof(CXLGAESetIDTEntriesIn) != 0x08);

/*
 * CXL r4.0 Section 7.7.14.9: Set IDT DPID Entries (Opcode 5808h)
 *
 * Count and Starting IDT Entry Index are checked as for Get IDT DPID
 * Entries. The spec does not say that the DPIDs must be enabled, as Set
 * FAST Segment Entries does for those of its entries, but the DPIDs of
 * interleaved segments are no less GFDs that the host accesses: each must
 * be enabled in the GMV or the VTV, as an IDT entry does not say whether
 * a GIM segment uses it, or Invalid Input. Every DPID is checked before
 * any is set.
 */
static CXLRetCode cmd_gae_set_idt_entries(const struct cxl_cmd *cmd,
                                          uint8_t *payload_in,
                                          size_t len_in,
                                          uint8_t *payload_out,
                                          size_t *len_out, CXLCCI *cci)
{
    CXLGAESetIDTEntriesIn *in = (void *)payload_in;
    CXLGAE *gae = cxl_gae_from_cci(cci);
    uint16_t count, start, dpid;
    int i;

    if (!gae) {
        return CXL_MBOX_UNSUPPORTED;
    }
    if (len_in < sizeof(*in)) {
        return CXL_MBOX_INVALID_PAYLOAD_LENGTH;
    }
    count = lduw_le_p(&in->count);
    if (len_in != sizeof(*in) + count * sizeof(in->dpids[0])) {
        return CXL_MBOX_INVALID_PAYLOAD_LENGTH;
    }
    start = lduw_le_p(&in->start);
    if (in->vppb || !count ||
        !cxl_pbr_entries_valid(start, count, gae->idt_entries)) {
        return CXL_MBOX_INVALID_INPUT;
    }

    for (i = 0; i < count; i++) {
        dpid = lduw_le_p(&in->dpids[i]) & CXL_PBR_PID_MASK;
        if (!cxl_gae_pid_enabled(gae, false, dpid) &&
            !cxl_gae_pid_enabled(gae, true, dpid)) {
            return CXL_MBOX_INVALID_INPUT;
        }
    }
    for (i = 0; i < count; i++) {
        /* Bits[15:12] are reserved */
        dpid = lduw_le_p(&in->dpids[i]) & CXL_PBR_PID_MASK;
        stw_le_p(gae->idt + (start + i) * CXL_GAE_IDT_ENTRY_SIZE, dpid);
    }

    *len_out = 0;
    return CXL_MBOX_SUCCESS;
}

/* CXL r4.0 Section 7.7.14.10, Table 7-178 */
typedef struct CXLGAEProxyIn {
    uint16_t pid;
    uint64_t req_addr;
    uint16_t req_size;
    uint64_t rsp_addr;
    uint16_t rsp_max;
} QEMU_PACKED CXLGAEProxyIn;
QEMU_BUILD_BUG_ON(sizeof(CXLGAEProxyIn) != 0x16);

/* CXL r4.0 Section 7.7.14.10, Table 7-179 */
typedef struct CXLGAEProxyOut {
    uint8_t csn;
    uint16_t avail_threads;
} QEMU_PACKED CXLGAEProxyOut;
QEMU_BUILD_BUG_ON(sizeof(CXLGAEProxyOut) != 0x3);

/* The Command Sequence Number is 3-bit, Tables 7-179 and 7-180 */
#define CXL_GAE_CSN_MASK                0x7
#define CXL_GAE_THREAD_CSN_SHIFT        12

/* The active proxy thread of @gae for PID @pid, NULL if none */
static CXLGAEThread *cxl_gae_thread(CXLGAE *gae, uint16_t pid)
{
    int i;

    for (i = 0; i < gae->num_threads; i++) {
        if (gae->threads[i].active && gae->threads[i].pid == pid) {
            return &gae->threads[i];
        }
    }
    return NULL;
}

/*
 * CXL r4.0 Section 7.7.14.10: Proxy GFD Management Command (Opcode 5809h)
 *
 * The GAE takes a proxy thread to forward the request in host memory to
 * the GFD with PID PBR-ID, and returns at once with its Command Sequence
 * Number, which, with the PID, the host follows the thread by with Get
 * Proxy Thread Status. That is the only reading under which the Command
 * Sequence Number, Number of Available Threads and Get Proxy Thread
 * Status mean anything, and "Each GAE has an array of active messages,
 * such that a host can communicate with multiple GFDs in parallel"
 * (Section 3.1.11.1). The request is forwarded, and the response written,
 * after x-gae-proxy-delay-ms, by cxl_gae_proxy_complete().
 *
 * The command is refused, in this order:
 * - "with an Invalid Input status if the requester is not authorized to
 *   access the specified ID, as advertised by the GMV";
 * - "A proxy request that targets a PID with an existing outstanding
 *   proxy request shall fail with Invalid Input";
 * - "with Resources Exhausted if there are no available proxy operation
 *   threads";
 * - with Invalid Input for a request that is no CCI message, shorter than
 *   its header, or larger than "any command of size up to 1024B"
 *   (Section 3.1.11.1), or a Maximum Response Size too small for the
 *   header of the response, which the spec leaves open;
 * - with Invalid Input if the Host Edge Port has no PID, which the
 *   request would come from (Section 3.1.11.1), which the spec does not
 *   say either.
 * "The GAE increments and tracks Command Sequence Number on a per-Target
 * PID basis": from 0 after reset, then by 1, modulo 8.
 */
static CXLRetCode cmd_gae_proxy_gfd_mgmt_cmd(const struct cxl_cmd *cmd,
                                             uint8_t *payload_in,
                                             size_t len_in,
                                             uint8_t *payload_out,
                                             size_t *len_out, CXLCCI *cci)
{
    CXLGAEProxyIn *in = (void *)payload_in;
    CXLGAEProxyOut *out = (void *)payload_out;
    CXLGAE *gae = cxl_gae_from_cci(cci);
    /* Bits[15:12] are reserved */
    uint16_t pid = lduw_le_p(&in->pid) & CXL_PBR_PID_MASK;
    uint16_t req_size = lduw_le_p(&in->req_size);
    uint16_t rsp_max = lduw_le_p(&in->rsp_max);
    CXLGAEThread *t = NULL;
    uint16_t spid;
    int i;

    if (!gae) {
        return CXL_MBOX_UNSUPPORTED;
    }
    if (!cxl_gae_pid_enabled(gae, false, pid) || cxl_gae_thread(gae, pid)) {
        return CXL_MBOX_INVALID_INPUT;
    }
    for (i = 0; i < gae->num_threads && !t; i++) {
        if (!gae->threads[i].active) {
            t = &gae->threads[i];
        }
    }
    if (!t) {
        return CXL_MBOX_RESOURCES_EXHAUSTED;
    }
    if (req_size < CXL_CCI_MSG_HDR_SIZE || req_size > CXL_GAE_PROXY_MSG_MAX ||
        rsp_max < CXL_CCI_MSG_HDR_SIZE) {
        return CXL_MBOX_INVALID_INPUT;
    }
    spid = cxl_pbr_switch_usp_pid(gae->pbr, gae->vcs_id);
    if (spid == CXL_PBR_PID_NONE) {
        return CXL_MBOX_INVALID_INPUT;
    }

    t->active = true;
    t->pending = true;
    t->pid = pid;
    t->csn = gae->csn_next[pid];
    gae->csn_next[pid] = (t->csn + 1) & CXL_GAE_CSN_MASK;
    t->spid = spid;
    t->req_addr = ldq_le_p(&in->req_addr);
    t->req_size = req_size;
    t->rsp_addr = ldq_le_p(&in->rsp_addr);
    t->rsp_max = rsp_max;
    t->deadline = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
        (int64_t)gae->proxy_delay_ms * SCALE_MS;
    timer_mod_ns(t->timer, t->deadline);
    trace_cxl_gae_proxy_start(gae->vcs_id, pid, t->csn, t->req_addr,
                              req_size, t->rsp_addr, rsp_max);

    out->csn = t->csn;
    stw_le_p(&out->avail_threads, cxl_gae_avail_threads(gae));
    *len_out = sizeof(*out);
    return CXL_MBOX_SUCCESS;
}

/* Why a proxied request is dropped, and its thread left In Progress */
static void cxl_gae_proxy_drop(CXLGAEThread *t, const char *why)
{
    trace_cxl_gae_proxy_drop(t->gae->vcs_id, t->pid, t->csn, why);
    qemu_log_mask(LOG_GUEST_ERROR, "GAE of VCS %u: request proxied to PID "
                  "0x%03x, CSN %u, dropped: %s\n", t->gae->vcs_id, t->pid,
                  t->csn, why);
}

/*
 * The response message @rsp that carries only the return code @rc for the
 * request message @req, its header, which has no payload (CXL r4.0
 * Table 7-16)
 */
static void cxl_cci_rsp_header(CXLCCIMessage *rsp, const CXLCCIMessage *req,
                               uint16_t rc)
{
    memset(rsp, 0, sizeof(*rsp));
    rsp->category = CXL_CCI_CAT_RSP;
    rsp->tag = req->tag;
    rsp->command = req->command;
    rsp->command_set = req->command_set;
    stw_le_p(&rsp->rc, rc);
}

/*
 * Complete the proxy thread @t, whose request is due: forward it to the
 * GFD, and write the response, as the exchange of VDMs of CXL r4.0
 * Section 3.1.11.1 would, all at once.
 *
 * "If at any point the GAE disables the GFD access vector, any incoming
 * UCRsp/UCRsp-Last VDMs from the disabled GFD shall be dropped, and any
 * UCPull shall be replied to with a DML-Fail VDM". So with the PID of the
 * GFD no longer enabled in the GMV, the GFD gets no request, and nothing
 * is written: the GMV is checked before the request is read, and again
 * before the response is written, as a GAE would at each VDM. In QEMU
 * nothing between the two can change it, so the second check never
 * drops a response: it is kept to follow the spec, should the request
 * ever be processed over time.
 *
 * The request is routed from the switch of the GAE with the DRT of its
 * Host Edge Port, as any PID-routed message (Section 7.7.6.3), and is
 * dropped if it does not end at the GFD with that PID: no UCPull ever
 * comes back.
 *
 * The spec does not say what becomes of the thread when the request or
 * the response is dropped: it stays In Progress, until the host cancels
 * it, as there is nothing to complete it with.
 *
 * The request is read with the GAE function, as "GAE converts CXL PBR VDM
 * 'UCPull' to one or more PCIe MRd TLPs", and the response written with
 * it ("a series of MWr"). The request a GFD could not pull, as reading it
 * failed, is not processed, as for DCReq-Fail, and the spec does not say
 * what the GAE writes then: nothing, and the thread ends.
 *
 * The request is checked as a tunnelled one, and processed on the Host
 * Interface of the GFD as sent by the Host Edge Port PID, the SPID of the
 * VDMs, and carried by one layer. The response carries its return code.
 * A response that does not fit Maximum Response Size, or the 1024 bytes
 * that the SeqLen of DCReq-Last bounds it to, is not written: the spec
 * does not say what happens then, and the GAE writes only the header of
 * a response, with Internal Error.
 *
 * No interrupt is raised: the GAE mailbox doorbell of Section 3.1.11.1
 * step 7 is for a command that completes with its response, which this
 * one does not, and the spec has no other notification.
 */
void cxl_gae_proxy_complete(CXLGAEThread *t)
{
    CXLGAE *gae = t->gae;
    CXLPBRSwitch *s = gae->pbr;
    PCIDevice *usp = s->vcs[gae->vcs_id].usp;
    g_autofree uint8_t *req = NULL;
    g_autofree uint8_t *rsp = NULL;
    size_t rsp_max, rsp_len;
    CXLPBRRoute r;
    MemTxResult res;
    CXLRetCode rc;

    if (!t->active || !t->pending) {
        return;
    }
    t->pending = false;

    if (!cxl_gae_pid_enabled(gae, false, t->pid)) {
        cxl_gae_proxy_drop(t, "PID disabled in the GMV, request not pulled");
        return;
    }
    cxl_pbr_route_pid(s, cxl_pbr_switch_port_drt(s, PCIE_PORT(usp)->port),
                      t->pid, &r);
    if (r.end != CXL_PBR_ROUTE_GFD) {
        cxl_gae_proxy_drop(t, r.why ? r.why : "a switch has the PID");
        return;
    }
    if (r.gfd->comp.pid != t->pid) {
        cxl_gae_proxy_drop(t, "the GFD does not have the PID");
        return;
    }

    req = g_malloc(t->req_size);
    res = pci_dma_read(gae->fn, t->req_addr, req, t->req_size);
    if (res != MEMTX_OK) {
        qemu_log_mask(LOG_GUEST_ERROR, "GAE of VCS %u: request proxied to "
                      "PID 0x%03x, CSN %u, not read at 0x%" PRIx64 "\n",
                      gae->vcs_id, t->pid, t->csn, t->req_addr);
        trace_cxl_gae_proxy_done(gae->vcs_id, t->pid, t->csn, 0);
        cxl_gae_thread_free(t);
        return;
    }

    /* No response is larger, whatever room the host gives it */
    rsp_max = MIN(t->rsp_max, CXL_GAE_PROXY_MSG_MAX);
    rsp = g_malloc0(rsp_max);
    rc = cxl_cci_tunnel_check(req, t->req_size);
    if (rc == CXL_MBOX_SUCCESS) {
        rc = cxl_cci_forward_exec(&r.gfd->host_cci, 1, t->spid, req,
                                  t->req_size, rsp, rsp_max, &rsp_len);
    }
    if (rc != CXL_MBOX_SUCCESS) {
        cxl_cci_rsp_header((void *)rsp, (void *)req, rc);
        rsp_len = CXL_CCI_MSG_HDR_SIZE;
    }

    /* Never true in QEMU, see above */
    if (!cxl_gae_pid_enabled(gae, false, t->pid)) {
        cxl_gae_proxy_drop(t, "PID disabled in the GMV, response dropped");
        return;
    }
    res = pci_dma_write(gae->fn, t->rsp_addr, rsp, rsp_len);
    if (res != MEMTX_OK) {
        qemu_log_mask(LOG_GUEST_ERROR, "GAE of VCS %u: response of PID "
                      "0x%03x, CSN %u, not written at 0x%" PRIx64 "\n",
                      gae->vcs_id, t->pid, t->csn, t->rsp_addr);
    }
    trace_cxl_gae_proxy_done(gae->vcs_id, t->pid, t->csn, rsp_len);
    cxl_gae_thread_free(t);
}

/* CXL r4.0 Tables 7-180 and 7-182: the Thread Handle */
static CXLGAEThread *cxl_gae_thread_of_handle(CXLGAE *gae,
                                              const uint8_t *payload_in)
{
    uint16_t handle = lduw_le_p(payload_in);
    CXLGAEThread *t = cxl_gae_thread(gae, handle & CXL_PBR_PID_MASK);

    /* Bit[15] is reserved */
    if (!t || t->csn != ((handle >> CXL_GAE_THREAD_CSN_SHIFT) &
                         CXL_GAE_CSN_MASK)) {
        return NULL;
    }
    return t;
}

/*
 * CXL r4.0 Section 7.7.14.11: Get Proxy Thread Status (Opcode 580Ah),
 * Table 7-181: whether the GAE "is tracking the specified Thread Handle",
 * the PID and Command Sequence Number of a proxy thread. One it does not
 * track, never issued, or completed, is not In Progress: the spec names
 * no error for it.
 */
static CXLRetCode cmd_gae_get_proxy_thread_status(const struct cxl_cmd *cmd,
                                                  uint8_t *payload_in,
                                                  size_t len_in,
                                                  uint8_t *payload_out,
                                                  size_t *len_out,
                                                  CXLCCI *cci)
{
    CXLGAE *gae = cxl_gae_from_cci(cci);

    if (!gae) {
        return CXL_MBOX_UNSUPPORTED;
    }

    payload_out[0] = !!cxl_gae_thread_of_handle(gae, payload_in);
    payload_out[1] = 0;
    stw_le_p(payload_out + 2, cxl_gae_avail_threads(gae));
    *len_out = 4;
    return CXL_MBOX_SUCCESS;
}

/*
 * CXL r4.0 Section 7.7.14.12: Cancel Proxy Thread (Opcode 580Bh), Table
 * 7-183: "The GAE shall discard any transactions associated with threads
 * that are not being tracked as 'In Progress'", so nothing is written for
 * a request cancelled before its response. The spec names no error for a
 * thread that the GAE does not track: there is nothing to cancel.
 */
static CXLRetCode cmd_gae_cancel_proxy_thread(const struct cxl_cmd *cmd,
                                              uint8_t *payload_in,
                                              size_t len_in,
                                              uint8_t *payload_out,
                                              size_t *len_out, CXLCCI *cci)
{
    CXLGAE *gae = cxl_gae_from_cci(cci);
    CXLGAEThread *t;

    if (!gae) {
        return CXL_MBOX_UNSUPPORTED;
    }

    t = cxl_gae_thread_of_handle(gae, payload_in);
    if (t) {
        trace_cxl_gae_proxy_cancel(gae->vcs_id, t->pid, t->csn);
        cxl_gae_thread_free(t);
    }
    stw_le_p(payload_out, cxl_gae_avail_threads(gae));
    *len_out = 2;
    return CXL_MBOX_SUCCESS;
}

/*
 * CXL r4.0 Section 8.2.10.2.11: Get GAM Buffer (Opcode 0109h), Table
 * 8-242: Valid, Buffer Overflow and the address of the GAM Buffer, and
 * the Head Index, where the GAE logs the next GFD Async Message
 */
static CXLRetCode cmd_gae_get_gam_buffer(const struct cxl_cmd *cmd,
                                         uint8_t *payload_in, size_t len_in,
                                         uint8_t *payload_out,
                                         size_t *len_out, CXLCCI *cci)
{
    CXLGAE *gae = cxl_gae_from_cci(cci);

    if (!gae) {
        return CXL_MBOX_UNSUPPORTED;
    }

    stq_le_p(payload_out, gae->gam_buf |
             (uint64_t)gae->gam_head << CXL_GAE_GAM_INDEX_SHIFT);
    *len_out = 8;
    return CXL_MBOX_SUCCESS;
}

/* Clear Overflow, Table 8-243 */
#define CXL_GAE_GAM_CLEAR_OVERFLOW BIT_ULL(1)

/*
 * CXL r4.0 Section 8.2.10.2.12: Set GAM Buffer (Opcode 010Ah), Table 8-243
 *
 * The spec gives the GAM Buffer no size (Section 7.7.2.7): it has
 * x-gae-gam-entries entries, 256 by default, all that the 8-bit Head and
 * Tail Index address, and a Tail Index past its end is Invalid Input.
 * Nor does it say what happens to Head when the buffer moves: a buffer
 * that becomes valid, or valid at another address, starts empty, with
 * Head at Tail. Otherwise Tail says how far the host has read, and
 * Valid 0 stops the GAE logging. Clear Overflow clears Buffer Overflow,
 * which nothing else does.
 */
static CXLRetCode cmd_gae_set_gam_buffer(const struct cxl_cmd *cmd,
                                         uint8_t *payload_in, size_t len_in,
                                         uint8_t *payload_out,
                                         size_t *len_out, CXLCCI *cci)
{
    CXLGAE *gae = cxl_gae_from_cci(cci);
    uint64_t in = ldq_le_p(payload_in);
    uint64_t addr = in & CXL_GAE_GAM_ADDR_MASK;
    uint8_t tail = in >> CXL_GAE_GAM_INDEX_SHIFT;
    uint64_t buf;

    if (!gae) {
        return CXL_MBOX_UNSUPPORTED;
    }
    if (tail >= gae->gam_entries) {
        return CXL_MBOX_INVALID_INPUT;
    }

    buf = gae->gam_buf;
    if (in & CXL_GAE_GAM_CLEAR_OVERFLOW) {
        buf &= ~CXL_GAE_GAM_OVERFLOW;
    }
    if ((in & CXL_GAE_GAM_VALID) &&
        (!(buf & CXL_GAE_GAM_VALID) ||
         (buf & CXL_GAE_GAM_ADDR_MASK) != addr)) {
        gae->gam_head = tail;
    }
    /* Bits[4:2] and Bits[55:52] are reserved */
    gae->gam_buf = (in & CXL_GAE_GAM_VALID) | addr |
        (buf & CXL_GAE_GAM_OVERFLOW);
    gae->gam_tail = tail;

    *len_out = 0;
    return CXL_MBOX_SUCCESS;
}

/* CXL r4.0 Section 7.7.15.1, Table 7-184 */
typedef struct CXLGAEIdentifyVCSIn {
    uint8_t vcs_id;
    uint8_t start_vppb;
    uint8_t num_vppbs;
} QEMU_PACKED CXLGAEIdentifyVCSIn;
QEMU_BUILD_BUG_ON(sizeof(CXLGAEIdentifyVCSIn) != 0x03);

/* CXL r4.0 Section 7.7.15.1: Identify VCS GAE (Opcode 5900h) */
static CXLRetCode cmd_gae_identify_vcs_gae(const struct cxl_cmd *cmd,
                                           uint8_t *payload_in,
                                           size_t len_in,
                                           uint8_t *payload_out,
                                           size_t *len_out, CXLCCI *cci)
{
    CXLGAEIdentifyVCSIn *in = (void *)payload_in;
    CXLGAE *gae = cxl_gae_of_vcs(cci, in->vcs_id);

    if (!gae) {
        return CXL_MBOX_INVALID_INPUT;
    }

    return cxl_gae_identify(gae, in->start_vppb, in->num_vppbs, payload_out,
                            len_out, cci->payload_max);
}

/* CXL r4.0 Section 7.7.15.2, Table 7-185 */
typedef struct CXLGAEGetVCSVectorsIn {
    uint8_t vcs_id;
    uint8_t rsvd[3];
    uint32_t start;
    uint32_t num;
} QEMU_PACKED CXLGAEGetVCSVectorsIn;
QEMU_BUILD_BUG_ON(sizeof(CXLGAEGetVCSVectorsIn) != 0x0c);

/*
 * CXL r4.0 Section 7.7.15.2: Get VCS PID Access Vectors (Opcode 5901h):
 * "Invalid Input ... The requested byte range exceeds the size of the
 * access vector buffer ... The specified VCS does not include a GAE"
 */
static CXLRetCode cmd_gae_get_vcs_access_vectors(const struct cxl_cmd *cmd,
                                                 uint8_t *payload_in,
                                                 size_t len_in,
                                                 uint8_t *payload_out,
                                                 size_t *len_out,
                                                 CXLCCI *cci)
{
    CXLGAEGetVCSVectorsIn *in = (void *)payload_in;
    CXLGAE *gae = cxl_gae_of_vcs(cci, in->vcs_id);

    if (!gae) {
        return CXL_MBOX_INVALID_INPUT;
    }

    return cxl_gae_get_vector(gae->access, sizeof(gae->access),
                              ldl_le_p(&in->start), ldl_le_p(&in->num),
                              payload_out, len_out, cci->payload_max);
}

/* CXL r4.0 Section 7.7.15.3, Table 7-186 */
typedef struct CXLGAEConfigurePIDAccessIn {
    uint8_t vcs_id;
    uint8_t rsvd;
    uint16_t pid_op;
    uint64_t lat_base;
    uint16_t lat;
    uint64_t bw_base;
    uint16_t bw;
} QEMU_PACKED CXLGAEConfigurePIDAccessIn;
QEMU_BUILD_BUG_ON(sizeof(CXLGAEConfigurePIDAccessIn) != 0x18);

/* Operation, bits 14:12 of the PID field of Table 7-186 */
enum {
    CXL_GAE_GMV_ENABLE = 0x0,
    CXL_GAE_GMV_DISABLE = 0x1,
    CXL_GAE_VTV_ENABLE = 0x2,
    CXL_GAE_VTV_DISABLE = 0x3,
    CXL_GAE_UPDATE_LAT_BW = 0x4,
};

/* The path to @pid, enabled in the GMV or the VTV, NULL if none */
static CXLGAEPath *cxl_gae_path(CXLGAE *gae, uint16_t pid)
{
    int i;

    for (i = 0; i < gae->max_pids; i++) {
        if (gae->paths[i].pid == pid) {
            return &gae->paths[i];
        }
    }

    return NULL;
}

/* Set the bit of @pid in the GMV, or in the VTV if @vtv, to @on */
static void cxl_gae_set_pid(CXLGAE *gae, bool vtv, uint16_t pid, bool on)
{
    uint8_t *vec = gae->access + (vtv ? CXL_GAE_VECTOR_BYTES : 0);

    if (on) {
        vec[pid / 8] |= BIT(pid % 8);
    } else {
        vec[pid / 8] &= ~BIT(pid % 8);
    }
}

/*
 * CXL r4.0 Section 7.7.15.3: Configure VCS PID Access (Opcode 5902h)
 *
 * Enabling a PID records the latency and bandwidth of the path to it,
 * which Update Latency/BW changes for a PID that is enabled. At most
 * Total Number of Supported Enabled PIDs (Table 7-159) may be enabled,
 * in the GMV or the VTV; the spec does not say what enabling more
 * returns: Invalid Input. PID FFFh is reserved (Section 7.7.6.5), and
 * Invalid Input. The GMV or VTV change notification that the GAE sends
 * the host (Section 7.7.12.6.2) is not defined, and not modeled.
 */
static CXLRetCode cmd_gae_configure_vcs_pid_access(const struct cxl_cmd *cmd,
                                                   uint8_t *payload_in,
                                                   size_t len_in,
                                                   uint8_t *payload_out,
                                                   size_t *len_out,
                                                   CXLCCI *cci)
{
    CXLGAEConfigurePIDAccessIn *in = (void *)payload_in;
    CXLGAE *gae = cxl_gae_of_vcs(cci, in->vcs_id);
    uint16_t pid_op = lduw_le_p(&in->pid_op);
    uint16_t pid = pid_op & CXL_PBR_PID_MASK;
    uint8_t op = (pid_op >> 12) & 0x7;
    CXLGAEPath *path;
    bool vtv;

    if (!gae || pid == CXL_PBR_PID_NONE) {
        return CXL_MBOX_INVALID_INPUT;
    }
    path = cxl_gae_path(gae, pid);

    switch (op) {
    case CXL_GAE_GMV_ENABLE:
    case CXL_GAE_VTV_ENABLE:
        if (!path) {
            path = cxl_gae_path(gae, CXL_PBR_PID_NONE);
            if (!path) {
                return CXL_MBOX_INVALID_INPUT;
            }
            path->pid = pid;
        }
        cxl_gae_set_pid(gae, op == CXL_GAE_VTV_ENABLE, pid, true);
        break;
    case CXL_GAE_GMV_DISABLE:
    case CXL_GAE_VTV_DISABLE:
        /* The HMAT fields are reserved */
        vtv = op == CXL_GAE_VTV_DISABLE;
        cxl_gae_set_pid(gae, vtv, pid, false);
        if (path && !cxl_gae_pid_enabled(gae, !vtv, pid)) {
            *path = (CXLGAEPath) { .pid = CXL_PBR_PID_NONE };
        }
        *len_out = 0;
        return CXL_MBOX_SUCCESS;
    case CXL_GAE_UPDATE_LAT_BW:
        if (!path) {
            return CXL_MBOX_INVALID_INPUT;
        }
        break;
    default:
        return CXL_MBOX_INVALID_INPUT;
    }

    path->lat_base = ldq_le_p(&in->lat_base);
    path->lat = lduw_le_p(&in->lat);
    path->bw_base = ldq_le_p(&in->bw_base);
    path->bw = lduw_le_p(&in->bw);

    *len_out = 0;
    return CXL_MBOX_SUCCESS;
}

/*
 * CXL r4.0 Section 7.7.15.4: Get VendPrefixL0 State (Opcode 5903h), of
 * the VCS of a GAE: VendPrefixL0 is configured per host (Table 7-159),
 * and a host has a VCS with a GAE (Section 7.7.2.6). No VendPrefixL0 TLP
 * prefix is modeled, but the setting is kept.
 */
static CXLRetCode cmd_gae_get_vendprefixl0_state(const struct cxl_cmd *cmd,
                                                 uint8_t *payload_in,
                                                 size_t len_in,
                                                 uint8_t *payload_out,
                                                 size_t *len_out,
                                                 CXLCCI *cci)
{
    CXLGAE *gae = cxl_gae_of_vcs(cci, payload_in[0]);

    if (!gae) {
        return CXL_MBOX_INVALID_INPUT;
    }

    payload_out[0] = gae->vp_l0_fm;
    *len_out = 1;
    return CXL_MBOX_SUCCESS;
}

/*
 * CXL r4.0 Section 7.7.15.5: Set VendPrefixL0 State (Opcode 5904h), Table
 * 7-189. The host may enable no more than the FM allows (Section
 * 7.7.14.5), so what the FM disables the host loses. Bits[7:2] are
 * reserved, and ignored as in Set FAST/IDT Configuration.
 */
static CXLRetCode cmd_gae_set_vendprefixl0_state(const struct cxl_cmd *cmd,
                                                 uint8_t *payload_in,
                                                 size_t len_in,
                                                 uint8_t *payload_out,
                                                 size_t *len_out,
                                                 CXLCCI *cci)
{
    CXLGAE *gae = cxl_gae_of_vcs(cci, payload_in[0]);
    uint8_t state = payload_in[2] & CXL_GAE_VP_L0_MASK;

    if (!gae) {
        return CXL_MBOX_INVALID_INPUT;
    }
    gae->vp_l0_fm = state;
    gae->vp_l0_host &= state;

    *len_out = 0;
    return CXL_MBOX_SUCCESS;
}

/* CXL r3.1 Section 8.2.9.9.1.1: Identify Memory Device (Opcode 4000h) */
static CXLRetCode cmd_identify_memory_device(const struct cxl_cmd *cmd,
                                             uint8_t *payload_in,
                                             size_t len_in,
                                             uint8_t *payload_out,
                                             size_t *len_out,
                                             CXLCCI *cci)
{
    struct {
        char fw_revision[0x10];
        uint64_t total_capacity;
        uint64_t volatile_capacity;
        uint64_t persistent_capacity;
        uint64_t partition_align;
        uint16_t info_event_log_size;
        uint16_t warning_event_log_size;
        uint16_t failure_event_log_size;
        uint16_t fatal_event_log_size;
        uint32_t lsa_size;
        uint8_t poison_list_max_mer[3];
        uint16_t inject_poison_limit;
        uint8_t poison_caps;
        uint8_t qos_telemetry_caps;
        uint16_t dc_event_log_size;
    } QEMU_PACKED *id;
    QEMU_BUILD_BUG_ON(sizeof(*id) != 0x45);
    CXLType3Dev *ct3d = CXL_TYPE3(cci->d);
    CXLType3Class *cvc = CXL_TYPE3_GET_CLASS(ct3d);
    CXLDeviceState *cxl_dstate = &ct3d->cxl_dstate;

    if ((!QEMU_IS_ALIGNED(cxl_dstate->vmem_size, CXL_CAPACITY_MULTIPLIER)) ||
        (!QEMU_IS_ALIGNED(cxl_dstate->pmem_size, CXL_CAPACITY_MULTIPLIER)) ||
        (!QEMU_IS_ALIGNED(ct3d->dc.total_capacity, CXL_CAPACITY_MULTIPLIER))) {
        return CXL_MBOX_INTERNAL_ERROR;
    }

    id = (void *)payload_out;

    snprintf(id->fw_revision, 0x10, "BWFW VERSION %02d", 0);

    stq_le_p(&id->total_capacity,
             cxl_dstate->static_mem_size / CXL_CAPACITY_MULTIPLIER);
    stq_le_p(&id->persistent_capacity,
             cxl_dstate->pmem_size / CXL_CAPACITY_MULTIPLIER);
    stq_le_p(&id->volatile_capacity,
             cxl_dstate->vmem_size / CXL_CAPACITY_MULTIPLIER);
    stl_le_p(&id->lsa_size, cvc->get_lsa_size(ct3d));
    /* 256 poison records */
    st24_le_p(id->poison_list_max_mer, 256);
    /* No limit - so limited by main poison record limit */
    stw_le_p(&id->inject_poison_limit, 0);
    stw_le_p(&id->dc_event_log_size, CXL_DC_EVENT_LOG_SIZE);

    *len_out = sizeof(*id);
    return CXL_MBOX_SUCCESS;
}

/* CXL r3.1 Section 8.2.9.9.2.1: Get Partition Info (Opcode 4100h) */
static CXLRetCode cmd_ccls_get_partition_info(const struct cxl_cmd *cmd,
                                              uint8_t *payload_in,
                                              size_t len_in,
                                              uint8_t *payload_out,
                                              size_t *len_out,
                                              CXLCCI *cci)
{
    CXLDeviceState *cxl_dstate = &CXL_TYPE3(cci->d)->cxl_dstate;
    struct {
        uint64_t active_vmem;
        uint64_t active_pmem;
        uint64_t next_vmem;
        uint64_t next_pmem;
    } QEMU_PACKED *part_info = (void *)payload_out;
    QEMU_BUILD_BUG_ON(sizeof(*part_info) != 0x20);
    CXLType3Dev *ct3d = container_of(cxl_dstate, CXLType3Dev, cxl_dstate);

    if ((!QEMU_IS_ALIGNED(cxl_dstate->vmem_size, CXL_CAPACITY_MULTIPLIER)) ||
        (!QEMU_IS_ALIGNED(cxl_dstate->pmem_size, CXL_CAPACITY_MULTIPLIER)) ||
        (!QEMU_IS_ALIGNED(ct3d->dc.total_capacity, CXL_CAPACITY_MULTIPLIER))) {
        return CXL_MBOX_INTERNAL_ERROR;
    }

    stq_le_p(&part_info->active_vmem,
             cxl_dstate->vmem_size / CXL_CAPACITY_MULTIPLIER);
    /*
     * When both next_vmem and next_pmem are 0, there is no pending change to
     * partitioning.
     */
    stq_le_p(&part_info->next_vmem, 0);
    stq_le_p(&part_info->active_pmem,
             cxl_dstate->pmem_size / CXL_CAPACITY_MULTIPLIER);
    stq_le_p(&part_info->next_pmem, 0);

    *len_out = sizeof(*part_info);
    return CXL_MBOX_SUCCESS;
}

/* CXL r3.1 Section 8.2.9.9.2.3: Get LSA (Opcode 4102h) */
static CXLRetCode cmd_ccls_get_lsa(const struct cxl_cmd *cmd,
                                   uint8_t *payload_in,
                                   size_t len_in,
                                   uint8_t *payload_out,
                                   size_t *len_out,
                                   CXLCCI *cci)
{
    struct {
        uint32_t offset;
        uint32_t length;
    } QEMU_PACKED *get_lsa;
    CXLType3Dev *ct3d = CXL_TYPE3(cci->d);
    CXLType3Class *cvc = CXL_TYPE3_GET_CLASS(ct3d);
    uint64_t offset, length;

    get_lsa = (void *)payload_in;
    offset = get_lsa->offset;
    length = get_lsa->length;

    if (offset + length > cvc->get_lsa_size(ct3d)) {
        *len_out = 0;
        return CXL_MBOX_INVALID_INPUT;
    }

    *len_out = cvc->get_lsa(ct3d, payload_out, length, offset);
    return CXL_MBOX_SUCCESS;
}

/* CXL r3.1 Section 8.2.9.9.2.4: Set LSA (Opcode 4103h) */
static CXLRetCode cmd_ccls_set_lsa(const struct cxl_cmd *cmd,
                                   uint8_t *payload_in,
                                   size_t len_in,
                                   uint8_t *payload_out,
                                   size_t *len_out,
                                   CXLCCI *cci)
{
    struct set_lsa_pl {
        uint32_t offset;
        uint32_t rsvd;
        uint8_t data[];
    } QEMU_PACKED;
    struct set_lsa_pl *set_lsa_payload = (void *)payload_in;
    CXLType3Dev *ct3d = CXL_TYPE3(cci->d);
    CXLType3Class *cvc = CXL_TYPE3_GET_CLASS(ct3d);
    const size_t hdr_len = offsetof(struct set_lsa_pl, data);

    *len_out = 0;
    if (len_in < hdr_len) {
        return CXL_MBOX_INVALID_PAYLOAD_LENGTH;
    }

    if (set_lsa_payload->offset + len_in > cvc->get_lsa_size(ct3d) + hdr_len) {
        return CXL_MBOX_INVALID_INPUT;
    }
    len_in -= hdr_len;

    cvc->set_lsa(ct3d, set_lsa_payload->data, len_in, set_lsa_payload->offset);
    return CXL_MBOX_SUCCESS;
}

/*
 * The alert configuration of the memory device that hosts @cci: a Type 3
 * device, or a GFD, whose FM Interface has the Health Information and
 * Alerts commands (CXL r4.0 Table 8-308)
 */
static CXLAlertConfig *cxl_cci_alert_config(CXLCCI *cci)
{
    if (object_dynamic_cast(OBJECT(cci->d), TYPE_CXL_GFD)) {
        return &CXL_GFD(cci->d)->alert_config;
    }

    return &CXL_TYPE3(cci->d)->alert_config;
}

/* CXL r3.2 Section 8.2.10.9.3.2 Get Alert Configuration (Opcode 4201h) */
static CXLRetCode cmd_get_alert_config(const struct cxl_cmd *cmd,
                                       uint8_t *payload_in,
                                       size_t len_in,
                                       uint8_t *payload_out,
                                       size_t *len_out,
                                       CXLCCI *cci)
{
    CXLAlertConfig *alert_config = cxl_cci_alert_config(cci);
    CXLAlertConfig *out = (CXLAlertConfig *)payload_out;

    memcpy(out, alert_config, sizeof(*alert_config));
    *len_out = sizeof(*alert_config);

    return CXL_MBOX_SUCCESS;
}

/* CXL r3.2 Section 8.2.10.9.3.3 Set Alert Configuration (Opcode 4202h) */
static CXLRetCode cmd_set_alert_config(const struct cxl_cmd *cmd,
                                       uint8_t *payload_in,
                                       size_t len_in,
                                       uint8_t *payload_out,
                                       size_t *len_out,
                                       CXLCCI *cci)
{
    CXLAlertConfig *alert_config = cxl_cci_alert_config(cci);
    struct {
        uint8_t valid_alert_actions;
        uint8_t enable_alert_actions;
        uint8_t life_used_warn_thresh;
        uint8_t rsvd;
        uint16_t over_temp_warn_thresh;
        uint16_t under_temp_warn_thresh;
        uint16_t cor_vmem_err_warn_thresh;
        uint16_t cor_pmem_err_warn_thresh;
    } QEMU_PACKED *in = (void *)payload_in;

    if (in->valid_alert_actions & CXL_ALERTS_LIFE_USED_WARN_THRESH) {
        /*
         * CXL r3.2 Table 8-149 The life used warning threshold shall be
         * less than the life used critical alert value.
         */
        if (in->life_used_warn_thresh >=
            alert_config->life_used_crit_alert_thresh) {
            return CXL_MBOX_INVALID_INPUT;
        }
        alert_config->life_used_warn_thresh = in->life_used_warn_thresh;
        alert_config->enable_alerts |= CXL_ALERTS_LIFE_USED_WARN_THRESH;
    }

    if (in->valid_alert_actions & CXL_ALERTS_OVER_TEMP_WARN_THRESH) {
        /*
         * CXL r3.2 Table 8-149 The Device Over-Temperature Warning Threshold
         * shall be less than the the Device Over-Temperature Critical
         * Alert Threshold.
         */
        if (in->over_temp_warn_thresh >=
            alert_config->over_temp_crit_alert_thresh) {
            return CXL_MBOX_INVALID_INPUT;
        }
        alert_config->over_temp_warn_thresh = in->over_temp_warn_thresh;
        alert_config->enable_alerts |= CXL_ALERTS_OVER_TEMP_WARN_THRESH;
    }

    if (in->valid_alert_actions & CXL_ALERTS_UNDER_TEMP_WARN_THRESH) {
        /*
         * CXL r3.2 Table 8-149 The Device Under-Temperature Warning Threshold
         * shall be higher than the the Device Under-Temperature Critical
         * Alert Threshold.
         */
        if (in->under_temp_warn_thresh <=
            alert_config->under_temp_crit_alert_thresh) {
            return CXL_MBOX_INVALID_INPUT;
        }
        alert_config->under_temp_warn_thresh = in->under_temp_warn_thresh;
        alert_config->enable_alerts |= CXL_ALERTS_UNDER_TEMP_WARN_THRESH;
    }

    if (in->valid_alert_actions & CXL_ALERTS_COR_VMEM_ERR_WARN_THRESH) {
        alert_config->cor_vmem_err_warn_thresh = in->cor_vmem_err_warn_thresh;
        alert_config->enable_alerts |= CXL_ALERTS_COR_VMEM_ERR_WARN_THRESH;
    }

    if (in->valid_alert_actions & CXL_ALERTS_COR_PMEM_ERR_WARN_THRESH) {
        alert_config->cor_pmem_err_warn_thresh = in->cor_pmem_err_warn_thresh;
        alert_config->enable_alerts |= CXL_ALERTS_COR_PMEM_ERR_WARN_THRESH;
    }
    return CXL_MBOX_SUCCESS;
}

/* Perform the actual device zeroing */
static void __do_sanitization(CXLType3Dev *ct3d)
{
    MemoryRegion *mr;

    if (ct3d->hostvmem) {
        mr = host_memory_backend_get_memory(ct3d->hostvmem);
        if (mr) {
            void *hostmem = memory_region_get_ram_ptr(mr);
            memset(hostmem, 0, memory_region_size(mr));
        }
    }

    if (ct3d->hostpmem) {
        mr = host_memory_backend_get_memory(ct3d->hostpmem);
        if (mr) {
            void *hostmem = memory_region_get_ram_ptr(mr);
            memset(hostmem, 0, memory_region_size(mr));
        }
    }
    if (ct3d->lsa) {
        mr = host_memory_backend_get_memory(ct3d->lsa);
        if (mr) {
            void *lsa = memory_region_get_ram_ptr(mr);
            memset(lsa, 0, memory_region_size(mr));
        }
    }
    cxl_discard_all_event_records(&ct3d->cxl_dstate);
}

static int get_sanitize_duration(uint64_t total_mem)
{
    int secs = 0;

    if (total_mem <= 512) {
        secs = 4;
    } else if (total_mem <= 1024) {
        secs = 8;
    } else if (total_mem <= 2 * 1024) {
        secs = 15;
    } else if (total_mem <= 4 * 1024) {
        secs = 30;
    } else if (total_mem <= 8 * 1024) {
        secs = 60;
    } else if (total_mem <= 16 * 1024) {
        secs = 2 * 60;
    } else if (total_mem <= 32 * 1024) {
        secs = 4 * 60;
    } else if (total_mem <= 64 * 1024) {
        secs = 8 * 60;
    } else if (total_mem <= 128 * 1024) {
        secs = 15 * 60;
    } else if (total_mem <= 256 * 1024) {
        secs = 30 * 60;
    } else if (total_mem <= 512 * 1024) {
        secs = 60 * 60;
    } else if (total_mem <= 1024 * 1024) {
        secs = 120 * 60;
    } else {
        secs = 240 * 60; /* max 4 hrs */
    }

    return secs;
}

/*
 * CXL r3.1 Section 8.2.9.9.5.1: Sanitize (Opcode 4400h)
 *
 * Once the Sanitize command has started successfully, the device shall be
 * placed in the media disabled state. If the command fails or is interrupted
 * by a reset or power failure, it shall remain in the media disabled state
 * until a successful Sanitize command has been completed. During this state:
 *
 * 1. Memory writes to the device will have no effect, and all memory reads
 * will return random values (no user data returned, even for locations that
 * the failed Sanitize operation didn’t sanitize yet).
 *
 * 2. Mailbox commands shall still be processed in the disabled state, except
 * that commands that access Sanitized areas shall fail with the Media Disabled
 * error code.
 */
static CXLRetCode cmd_sanitize_overwrite(const struct cxl_cmd *cmd,
                                         uint8_t *payload_in,
                                         size_t len_in,
                                         uint8_t *payload_out,
                                         size_t *len_out,
                                         CXLCCI *cci)
{
    CXLType3Dev *ct3d = CXL_TYPE3(cci->d);
    uint64_t total_mem; /* in Mb */
    int secs;

    total_mem = (ct3d->cxl_dstate.vmem_size + ct3d->cxl_dstate.pmem_size) >> 20;
    secs = get_sanitize_duration(total_mem);

    /* EBUSY other bg cmds as of now */
    cci->bg.runtime = secs * 1000UL;
    *len_out = 0;

    cxl_dev_disable_media(&ct3d->cxl_dstate);

    /* sanitize when done */
    return CXL_MBOX_BG_STARTED;
}

struct dpa_range_list_entry {
    uint64_t starting_dpa;
    uint64_t length;
} QEMU_PACKED;

struct CXLSanitizeInfo {
    uint32_t dpa_range_count;
    uint8_t fill_value;
    struct dpa_range_list_entry dpa_range_list[];
} QEMU_PACKED;

static uint64_t get_vmr_size(CXLType3Dev *ct3d, MemoryRegion **vmr)
{
    MemoryRegion *mr;
    if (ct3d->hostvmem) {
        mr = host_memory_backend_get_memory(ct3d->hostvmem);
        if (vmr) {
            *vmr = mr;
        }
        return memory_region_size(mr);
    }
    return 0;
}

static uint64_t get_pmr_size(CXLType3Dev *ct3d, MemoryRegion **pmr)
{
    MemoryRegion *mr;
    if (ct3d->hostpmem) {
        mr = host_memory_backend_get_memory(ct3d->hostpmem);
        if (pmr) {
            *pmr = mr;
        }
        return memory_region_size(mr);
    }
    return 0;
}

static uint64_t get_dc_size(CXLType3Dev *ct3d, MemoryRegion **dc_mr)
{
    MemoryRegion *mr;
    if (ct3d->dc.host_dc) {
        mr = host_memory_backend_get_memory(ct3d->dc.host_dc);
        if (dc_mr) {
            *dc_mr = mr;
        }
        return memory_region_size(mr);
    }
    return 0;
}

static int validate_dpa_addr(CXLType3Dev *ct3d, uint64_t dpa_addr,
                             size_t length)
{
    uint64_t vmr_size, pmr_size, dc_size, dpa_end;

    if ((dpa_addr % CXL_CACHE_LINE_SIZE) ||
        (length % CXL_CACHE_LINE_SIZE)  ||
        (length <= 0)) {
        return -EINVAL;
    }

    vmr_size = get_vmr_size(ct3d, NULL);
    pmr_size = get_pmr_size(ct3d, NULL);
    dc_size = get_dc_size(ct3d, NULL);

    /* sanitize 64 bit values coming from guest */
    if (uadd64_overflow(dpa_addr, length, &dpa_end)) {
        return -EINVAL;
    }

    if (dpa_end > vmr_size + pmr_size + dc_size) {
        return -EINVAL;
    }

    if (dpa_addr > vmr_size + pmr_size) {
        if (!ct3_test_region_block_backed(ct3d, dpa_addr, length)) {
            return -ENODEV;
        }
    }

    return 0;
}

static int sanitize_range(CXLType3Dev *ct3d, uint64_t dpa_addr, size_t length,
                          uint8_t fill_value)
{

    uint64_t vmr_size, pmr_size;
    AddressSpace *as = NULL;
    MemTxAttrs mem_attrs = {};

    vmr_size = get_vmr_size(ct3d, NULL);
    pmr_size = get_pmr_size(ct3d, NULL);

    if (dpa_addr < vmr_size) {
        as = &ct3d->hostvmem_as;
    } else if (dpa_addr < vmr_size + pmr_size) {
        as = &ct3d->hostpmem_as;
    } else {
        if (!ct3_test_region_block_backed(ct3d, dpa_addr, length)) {
            return -ENODEV;
        }
        as = &ct3d->dc.host_dc_as;
    }

    return address_space_set(as, dpa_addr, fill_value, length, mem_attrs);
}

static void cxl_discard_media_op_sanitize(CXLType3Dev *ct3d)
{
    g_free(ct3d->media_op_sanitize);
    ct3d->media_op_sanitize = NULL;
}

/* Perform the actual device zeroing */
static void __do_sanitize(CXLType3Dev *ct3d)
{
    struct CXLSanitizeInfo  *san_info = ct3d->media_op_sanitize;
    int dpa_range_count = san_info->dpa_range_count;
    int rc = 0;
    int i;

    for (i = 0; i < dpa_range_count; i++) {
        rc = sanitize_range(ct3d, san_info->dpa_range_list[i].starting_dpa,
                            san_info->dpa_range_list[i].length,
                            san_info->fill_value);
        if (rc) {
            goto exit;
        }
    }
exit:
    cxl_discard_media_op_sanitize(ct3d);
    return;
}

enum {
    MEDIA_OP_CLASS_GENERAL  = 0x0,
        #define MEDIA_OP_GEN_SUBC_DISCOVERY 0x0
    MEDIA_OP_CLASS_SANITIZE = 0x1,
        #define MEDIA_OP_SAN_SUBC_SANITIZE 0x0
        #define MEDIA_OP_SAN_SUBC_ZERO 0x1
};

struct media_op_supported_list_entry {
    uint8_t media_op_class;
    uint8_t media_op_subclass;
};

struct media_op_discovery_out_pl {
    uint64_t dpa_range_granularity;
    uint16_t total_supported_operations;
    uint16_t num_of_supported_operations;
    struct media_op_supported_list_entry entry[];
} QEMU_PACKED;

static const struct media_op_supported_list_entry media_op_matrix[] = {
    { MEDIA_OP_CLASS_GENERAL, MEDIA_OP_GEN_SUBC_DISCOVERY },
    { MEDIA_OP_CLASS_SANITIZE, MEDIA_OP_SAN_SUBC_SANITIZE },
    { MEDIA_OP_CLASS_SANITIZE, MEDIA_OP_SAN_SUBC_ZERO },
};

static CXLRetCode media_operations_discovery(uint8_t *payload_in,
                                             size_t len_in,
                                             uint8_t *payload_out,
                                             size_t *len_out)
{
    struct {
        uint8_t media_operation_class;
        uint8_t media_operation_subclass;
        uint8_t rsvd[2];
        uint32_t dpa_range_count;
        struct {
            uint16_t start_index;
            uint16_t num_ops;
        } discovery_osa;
    } QEMU_PACKED *media_op_in_disc_pl = (void *)payload_in;
    struct media_op_discovery_out_pl *media_out_pl =
        (struct media_op_discovery_out_pl *)payload_out;
    int total = ARRAY_SIZE(media_op_matrix) - 1; /* exclude Discovery */
    int num_ops, start_index, i;
    int count = 0;

    if (len_in < sizeof(*media_op_in_disc_pl)) {
        return CXL_MBOX_INVALID_PAYLOAD_LENGTH;
    }

    num_ops = media_op_in_disc_pl->discovery_osa.num_ops;
    start_index = media_op_in_disc_pl->discovery_osa.start_index;

    /*
     * As per spec CXL r3.2 8.2.10.9.5.3 dpa_range_count should be zero and
     * start index should not exceed the total number of entries for discovery
     * sub class command.
     */
    if (media_op_in_disc_pl->dpa_range_count ||
        start_index >= total) {
        return CXL_MBOX_INVALID_INPUT;
    }

    media_out_pl->dpa_range_granularity = CXL_CACHE_LINE_SIZE;
    media_out_pl->total_supported_operations = total;

    num_ops = MIN(num_ops, total - start_index);
    for (i = 0; i < num_ops; i++) {
        int idx = start_index + i + 1; /* skip Discovery (first entry) */

        media_out_pl->entry[count].media_op_class =
                media_op_matrix[idx].media_op_class;
        media_out_pl->entry[count].media_op_subclass =
                media_op_matrix[idx].media_op_subclass;
        count++;
    }

    media_out_pl->num_of_supported_operations = count;
    *len_out = sizeof(*media_out_pl) + count * sizeof(*media_out_pl->entry);
    return CXL_MBOX_SUCCESS;
}

static CXLRetCode media_operations_sanitize(CXLType3Dev *ct3d,
                                            uint8_t *payload_in,
                                            size_t len_in,
                                            uint8_t *payload_out,
                                            size_t *len_out,
                                            uint8_t fill_value,
                                            CXLCCI *cci)
{
    struct media_operations_sanitize {
        uint8_t media_operation_class;
        uint8_t media_operation_subclass;
        uint8_t rsvd[2];
        uint32_t dpa_range_count;
        struct dpa_range_list_entry dpa_range_list[];
    } QEMU_PACKED *media_op_in_sanitize_pl = (void *)payload_in;
    uint32_t dpa_range_count = media_op_in_sanitize_pl->dpa_range_count;
    uint64_t total_mem = 0;
    size_t dpa_range_list_size;
    int secs = 0, i;

    if (dpa_range_count == 0) {
        return CXL_MBOX_SUCCESS;
    }

    dpa_range_list_size = dpa_range_count * sizeof(struct dpa_range_list_entry);
    if (len_in < (sizeof(*media_op_in_sanitize_pl) + dpa_range_list_size)) {
        return CXL_MBOX_INVALID_PAYLOAD_LENGTH;
    }

    for (i = 0; i < dpa_range_count; i++) {
        uint64_t start_dpa =
            media_op_in_sanitize_pl->dpa_range_list[i].starting_dpa;
        uint64_t length = media_op_in_sanitize_pl->dpa_range_list[i].length;

        if (validate_dpa_addr(ct3d, start_dpa, length)) {
            return CXL_MBOX_INVALID_INPUT;
        }
        total_mem += length;
    }
    ct3d->media_op_sanitize = g_malloc0(sizeof(struct CXLSanitizeInfo) +
                                        dpa_range_list_size);

    ct3d->media_op_sanitize->dpa_range_count = dpa_range_count;
    ct3d->media_op_sanitize->fill_value = fill_value;
    memcpy(ct3d->media_op_sanitize->dpa_range_list,
           media_op_in_sanitize_pl->dpa_range_list,
           dpa_range_list_size);
    secs = get_sanitize_duration(total_mem >> 20);

    /* EBUSY other bg cmds as of now */
    cci->bg.runtime = secs * 1000UL;
    *len_out = 0;
    /*
     * media op sanitize is targeted so no need to disable media or
     * clear event logs
     */
    return CXL_MBOX_BG_STARTED;
}

static CXLRetCode cmd_media_operations(const struct cxl_cmd *cmd,
                                       uint8_t *payload_in,
                                       size_t len_in,
                                       uint8_t *payload_out,
                                       size_t *len_out,
                                       CXLCCI *cci)
{
    struct {
        uint8_t media_operation_class;
        uint8_t media_operation_subclass;
        uint8_t rsvd[2];
        uint32_t dpa_range_count;
    } QEMU_PACKED *media_op_in_common_pl = (void *)payload_in;
    CXLType3Dev *ct3d = CXL_TYPE3(cci->d);
    uint8_t media_op_cl = 0;
    uint8_t media_op_subclass = 0;

    if (len_in < sizeof(*media_op_in_common_pl)) {
        return CXL_MBOX_INVALID_PAYLOAD_LENGTH;
    }

    media_op_cl = media_op_in_common_pl->media_operation_class;
    media_op_subclass = media_op_in_common_pl->media_operation_subclass;

    switch (media_op_cl) {
    case MEDIA_OP_CLASS_GENERAL:
        if (media_op_subclass != MEDIA_OP_GEN_SUBC_DISCOVERY) {
            return CXL_MBOX_UNSUPPORTED;
        }

        return media_operations_discovery(payload_in, len_in, payload_out,
                                             len_out);
    case MEDIA_OP_CLASS_SANITIZE:
        switch (media_op_subclass) {
        case MEDIA_OP_SAN_SUBC_SANITIZE:
            return media_operations_sanitize(ct3d, payload_in, len_in,
                                             payload_out, len_out, 0xF,
                                             cci);
        case MEDIA_OP_SAN_SUBC_ZERO:
            return media_operations_sanitize(ct3d, payload_in, len_in,
                                             payload_out, len_out, 0,
                                             cci);
        default:
            return CXL_MBOX_UNSUPPORTED;
        }
    default:
        return CXL_MBOX_UNSUPPORTED;
    }
}

static CXLRetCode cmd_get_security_state(const struct cxl_cmd *cmd,
                                         uint8_t *payload_in,
                                         size_t len_in,
                                         uint8_t *payload_out,
                                         size_t *len_out,
                                         CXLCCI *cci)
{
    uint32_t *state = (uint32_t *)payload_out;

    *state = 0;
    *len_out = 4;
    return CXL_MBOX_SUCCESS;
}

/*
 * CXL r3.1 Section 8.2.9.9.4.1: Get Poison List (Opcode 4300h)
 *
 * This is very inefficient, but good enough for now!
 * Also the payload will always fit, so no need to handle the MORE flag and
 * make this stateful. We may want to allow longer poison lists to aid
 * testing that kernel functionality.
 */
static CXLRetCode cmd_media_get_poison_list(const struct cxl_cmd *cmd,
                                            uint8_t *payload_in,
                                            size_t len_in,
                                            uint8_t *payload_out,
                                            size_t *len_out,
                                            CXLCCI *cci)
{
    struct get_poison_list_pl {
        uint64_t pa;
        uint64_t length;
    } QEMU_PACKED;

    struct get_poison_list_out_pl {
        uint8_t flags;
        uint8_t rsvd1;
        uint64_t overflow_timestamp;
        uint16_t count;
        uint8_t rsvd2[0x14];
        struct {
            uint64_t addr;
            uint32_t length;
            uint32_t resv;
        } QEMU_PACKED records[];
    } QEMU_PACKED;

    struct get_poison_list_pl *in = (void *)payload_in;
    struct get_poison_list_out_pl *out = (void *)payload_out;
    CXLType3Dev *ct3d = CXL_TYPE3(cci->d);
    uint16_t record_count = 0, i = 0;
    uint64_t query_start, query_length;
    CXLPoisonList *poison_list = &ct3d->poison_list;
    CXLPoison *ent;
    uint16_t out_pl_len;

    query_start = ldq_le_p(&in->pa);
    /* 64 byte alignment required */
    if (query_start & 0x3f) {
        return CXL_MBOX_INVALID_INPUT;
    }
    query_length = ldq_le_p(&in->length) * CXL_CACHE_LINE_SIZE;

    QLIST_FOREACH(ent, poison_list, node) {
        /* Check for no overlap */
        if (!ranges_overlap(ent->start, ent->length,
                            query_start, query_length)) {
            continue;
        }
        record_count++;
    }
    out_pl_len = sizeof(*out) + record_count * sizeof(out->records[0]);
    assert(out_pl_len <= CXL_MAILBOX_MAX_PAYLOAD_SIZE);

    QLIST_FOREACH(ent, poison_list, node) {
        uint64_t start, stop;

        /* Check for no overlap */
        if (!ranges_overlap(ent->start, ent->length,
                            query_start, query_length)) {
            continue;
        }

        /* Deal with overlap */
        start = MAX(ROUND_DOWN(ent->start, 64ull), query_start);
        stop = MIN(ROUND_DOWN(ent->start, 64ull) + ent->length,
                   query_start + query_length);
        stq_le_p(&out->records[i].addr, start | (ent->type & 0x7));
        stl_le_p(&out->records[i].length, (stop - start) / CXL_CACHE_LINE_SIZE);
        i++;
    }
    if (ct3d->poison_list_overflowed) {
        out->flags = (1 << 1);
        stq_le_p(&out->overflow_timestamp, ct3d->poison_list_overflow_ts);
    }
    if (scan_media_running(cci)) {
        out->flags |= (1 << 2);
    }

    stw_le_p(&out->count, record_count);
    *len_out = out_pl_len;
    return CXL_MBOX_SUCCESS;
}

/* CXL r3.1 Section 8.2.9.9.4.2: Inject Poison (Opcode 4301h) */
static CXLRetCode cmd_media_inject_poison(const struct cxl_cmd *cmd,
                                          uint8_t *payload_in,
                                          size_t len_in,
                                          uint8_t *payload_out,
                                          size_t *len_out,
                                          CXLCCI *cci)
{
    CXLType3Dev *ct3d = CXL_TYPE3(cci->d);
    CXLPoisonList *poison_list = &ct3d->poison_list;
    CXLPoison *ent;
    struct inject_poison_pl {
        uint64_t dpa;
    };
    struct inject_poison_pl *in = (void *)payload_in;
    uint64_t dpa = ldq_le_p(&in->dpa);
    CXLPoison *p;

    QLIST_FOREACH(ent, poison_list, node) {
        if (dpa >= ent->start &&
            dpa + CXL_CACHE_LINE_SIZE <= ent->start + ent->length) {
            return CXL_MBOX_SUCCESS;
        }
    }
    /*
     * Freeze the list if there is an on-going scan media operation.
     */
    if (scan_media_running(cci)) {
        /*
         * XXX: Spec is ambiguous - is this case considered
         * a successful return despite not adding to the list?
         */
        goto success;
    }

    if (ct3d->poison_list_cnt == CXL_POISON_LIST_LIMIT) {
        return CXL_MBOX_INJECT_POISON_LIMIT;
    }
    p = g_new0(CXLPoison, 1);

    p->length = CXL_CACHE_LINE_SIZE;
    p->start = dpa;
    p->type = CXL_POISON_TYPE_INJECTED;

    /*
     * Possible todo: Merge with existing entry if next to it and if same type
     */
    QLIST_INSERT_HEAD(poison_list, p, node);
    ct3d->poison_list_cnt++;
success:
    *len_out = 0;

    return CXL_MBOX_SUCCESS;
}

/* CXL r3.1 Section 8.2.9.9.4.3: Clear Poison (Opcode 4302h */
static CXLRetCode cmd_media_clear_poison(const struct cxl_cmd *cmd,
                                         uint8_t *payload_in,
                                         size_t len_in,
                                         uint8_t *payload_out,
                                         size_t *len_out,
                                         CXLCCI *cci)
{
    CXLType3Dev *ct3d = CXL_TYPE3(cci->d);
    CXLDeviceState *cxl_dstate = &ct3d->cxl_dstate;
    CXLPoisonList *poison_list = &ct3d->poison_list;
    CXLType3Class *cvc = CXL_TYPE3_GET_CLASS(ct3d);
    struct clear_poison_pl {
        uint64_t dpa;
        uint8_t data[64];
    };
    CXLPoison *ent;
    uint64_t dpa;

    struct clear_poison_pl *in = (void *)payload_in;

    dpa = ldq_le_p(&in->dpa);
    if (dpa + CXL_CACHE_LINE_SIZE > cxl_dstate->static_mem_size +
        ct3d->dc.total_capacity) {
        return CXL_MBOX_INVALID_PA;
    }

    /* Clearing a region with no poison is not an error so always do so */
    if (cvc->set_cacheline) {
        if (!cvc->set_cacheline(ct3d, dpa, in->data)) {
            return CXL_MBOX_INTERNAL_ERROR;
        }
    }

    /*
     * Freeze the list if there is an on-going scan media operation.
     */
    if (scan_media_running(cci)) {
        /*
         * XXX: Spec is ambiguous - is this case considered
         * a successful return despite not removing from the list?
         */
        goto success;
    }

    QLIST_FOREACH(ent, poison_list, node) {
        /*
         * Test for contained in entry. Simpler than general case
         * as clearing 64 bytes and entries 64 byte aligned
         */
        if ((dpa >= ent->start) && (dpa < ent->start + ent->length)) {
            break;
        }
    }
    if (!ent) {
        goto success;
    }

    QLIST_REMOVE(ent, node);
    ct3d->poison_list_cnt--;

    if (dpa > ent->start) {
        CXLPoison *frag;
        /* Cannot overflow as replacing existing entry */

        frag = g_new0(CXLPoison, 1);

        frag->start = ent->start;
        frag->length = dpa - ent->start;
        frag->type = ent->type;

        QLIST_INSERT_HEAD(poison_list, frag, node);
        ct3d->poison_list_cnt++;
    }

    if (dpa + CXL_CACHE_LINE_SIZE < ent->start + ent->length) {
        CXLPoison *frag;

        if (ct3d->poison_list_cnt == CXL_POISON_LIST_LIMIT) {
            cxl_set_poison_list_overflowed(ct3d);
        } else {
            frag = g_new0(CXLPoison, 1);

            frag->start = dpa + CXL_CACHE_LINE_SIZE;
            frag->length = ent->start + ent->length - frag->start;
            frag->type = ent->type;
            QLIST_INSERT_HEAD(poison_list, frag, node);
            ct3d->poison_list_cnt++;
        }
    }
    /* Any fragments have been added, free original entry */
    g_free(ent);
success:
    *len_out = 0;

    return CXL_MBOX_SUCCESS;
}

/*
 * CXL r3.1 section 8.2.9.9.4.4: Get Scan Media Capabilities
 */
static CXLRetCode
cmd_media_get_scan_media_capabilities(const struct cxl_cmd *cmd,
                                      uint8_t *payload_in,
                                      size_t len_in,
                                      uint8_t *payload_out,
                                      size_t *len_out,
                                      CXLCCI *cci)
{
    struct get_scan_media_capabilities_pl {
        uint64_t pa;
        uint64_t length;
    } QEMU_PACKED;

    struct get_scan_media_capabilities_out_pl {
        uint32_t estimated_runtime_ms;
    };

    CXLType3Dev *ct3d = CXL_TYPE3(cci->d);
    CXLDeviceState *cxl_dstate = &ct3d->cxl_dstate;
    struct get_scan_media_capabilities_pl *in = (void *)payload_in;
    struct get_scan_media_capabilities_out_pl *out = (void *)payload_out;
    uint64_t query_start;
    uint64_t query_length;

    query_start = ldq_le_p(&in->pa);
    /* 64 byte alignment required */
    if (query_start & 0x3f) {
        return CXL_MBOX_INVALID_INPUT;
    }
    query_length = ldq_le_p(&in->length) * CXL_CACHE_LINE_SIZE;

    if (query_start + query_length > cxl_dstate->static_mem_size) {
        return CXL_MBOX_INVALID_PA;
    }

    /*
     * Just use 400 nanosecond access/read latency + 100 ns for
     * the cost of updating the poison list. For small enough
     * chunks return at least 1 ms.
     */
    stl_le_p(&out->estimated_runtime_ms,
             MAX(1, query_length * (0.0005L / 64)));

    *len_out = sizeof(*out);
    return CXL_MBOX_SUCCESS;
}

static void __do_scan_media(CXLType3Dev *ct3d)
{
    CXLPoison *ent;
    unsigned int results_cnt = 0;

    QLIST_FOREACH(ent, &ct3d->scan_media_results, node) {
        results_cnt++;
    }

    /* only scan media may clear the overflow */
    if (ct3d->poison_list_overflowed &&
        ct3d->poison_list_cnt == results_cnt) {
        cxl_clear_poison_list_overflowed(ct3d);
    }
    /* scan media has run since last conventional reset */
    ct3d->scan_media_hasrun = true;
}

/*
 * CXL r3.1 section 8.2.9.9.4.5: Scan Media
 */
static CXLRetCode cmd_media_scan_media(const struct cxl_cmd *cmd,
                                       uint8_t *payload_in,
                                       size_t len_in,
                                       uint8_t *payload_out,
                                       size_t *len_out,
                                       CXLCCI *cci)
{
    struct scan_media_pl {
        uint64_t pa;
        uint64_t length;
        uint8_t flags;
    } QEMU_PACKED;

    struct scan_media_pl *in = (void *)payload_in;
    CXLType3Dev *ct3d = CXL_TYPE3(cci->d);
    CXLDeviceState *cxl_dstate = &ct3d->cxl_dstate;
    uint64_t query_start;
    uint64_t query_length;
    CXLPoison *ent, *next;

    query_start = ldq_le_p(&in->pa);
    /* 64 byte alignment required */
    if (query_start & 0x3f) {
        return CXL_MBOX_INVALID_INPUT;
    }
    query_length = ldq_le_p(&in->length) * CXL_CACHE_LINE_SIZE;

    if (query_start + query_length > cxl_dstate->static_mem_size) {
        return CXL_MBOX_INVALID_PA;
    }
    if (ct3d->dc.num_regions && query_start + query_length >=
            cxl_dstate->static_mem_size + ct3d->dc.total_capacity) {
        return CXL_MBOX_INVALID_PA;
    }

    if (in->flags == 0) { /* TODO */
        qemu_log_mask(LOG_UNIMP,
                      "Scan Media Event Log is unsupported\n");
    }

    /* any previous results are discarded upon a new Scan Media */
    QLIST_FOREACH_SAFE(ent, &ct3d->scan_media_results, node, next) {
        QLIST_REMOVE(ent, node);
        g_free(ent);
    }

    /* kill the poison list - it will be recreated */
    if (ct3d->poison_list_overflowed) {
        QLIST_FOREACH_SAFE(ent, &ct3d->poison_list, node, next) {
            QLIST_REMOVE(ent, node);
            g_free(ent);
            ct3d->poison_list_cnt--;
        }
    }

    /*
     * Scan the backup list and move corresponding entries
     * into the results list, updating the poison list
     * when possible.
     */
    QLIST_FOREACH_SAFE(ent, &ct3d->poison_list_bkp, node, next) {
        CXLPoison *res;

        if (ent->start >= query_start + query_length ||
            ent->start + ent->length <= query_start) {
            continue;
        }

        /*
         * If a Get Poison List cmd comes in while this
         * scan is being done, it will see the new complete
         * list, while setting the respective flag.
         */
        if (ct3d->poison_list_cnt < CXL_POISON_LIST_LIMIT) {
            CXLPoison *p = g_new0(CXLPoison, 1);

            p->start = ent->start;
            p->length = ent->length;
            p->type = ent->type;
            QLIST_INSERT_HEAD(&ct3d->poison_list, p, node);
            ct3d->poison_list_cnt++;
        }

        res = g_new0(CXLPoison, 1);
        res->start = ent->start;
        res->length = ent->length;
        res->type = ent->type;
        QLIST_INSERT_HEAD(&ct3d->scan_media_results, res, node);

        QLIST_REMOVE(ent, node);
        g_free(ent);
    }

    cci->bg.runtime = MAX(1, query_length * (0.0005L / 64));
    *len_out = 0;

    return CXL_MBOX_BG_STARTED;
}

/*
 * CXL r3.1 section 8.2.9.9.4.6: Get Scan Media Results
 */
static CXLRetCode cmd_media_get_scan_media_results(const struct cxl_cmd *cmd,
                                                   uint8_t *payload_in,
                                                   size_t len_in,
                                                   uint8_t *payload_out,
                                                   size_t *len_out,
                                                   CXLCCI *cci)
{
    struct get_scan_media_results_out_pl {
        uint64_t dpa_restart;
        uint64_t length;
        uint8_t flags;
        uint8_t rsvd1;
        uint16_t count;
        uint8_t rsvd2[0xc];
        struct {
            uint64_t addr;
            uint32_t length;
            uint32_t resv;
        } QEMU_PACKED records[];
    } QEMU_PACKED;

    struct get_scan_media_results_out_pl *out = (void *)payload_out;
    CXLType3Dev *ct3d = CXL_TYPE3(cci->d);
    CXLPoisonList *scan_media_results = &ct3d->scan_media_results;
    CXLPoison *ent, *next;
    uint16_t total_count = 0, record_count = 0, i = 0;
    uint16_t out_pl_len;

    if (!ct3d->scan_media_hasrun) {
        return CXL_MBOX_UNSUPPORTED;
    }

    /*
     * Calculate limits, all entries are within the same address range of the
     * last scan media call.
     */
    QLIST_FOREACH(ent, scan_media_results, node) {
        size_t rec_size = record_count * sizeof(out->records[0]);

        if (sizeof(*out) + rec_size < CXL_MAILBOX_MAX_PAYLOAD_SIZE) {
            record_count++;
        }
        total_count++;
    }

    out_pl_len = sizeof(*out) + record_count * sizeof(out->records[0]);
    assert(out_pl_len <= CXL_MAILBOX_MAX_PAYLOAD_SIZE);

    memset(out, 0, out_pl_len);
    QLIST_FOREACH_SAFE(ent, scan_media_results, node, next) {
        uint64_t start, stop;

        if (i == record_count) {
            break;
        }

        start = ROUND_DOWN(ent->start, 64ull);
        stop = ROUND_DOWN(ent->start, 64ull) + ent->length;
        stq_le_p(&out->records[i].addr, start);
        stl_le_p(&out->records[i].length, (stop - start) / CXL_CACHE_LINE_SIZE);
        i++;

        /* consume the returning entry */
        QLIST_REMOVE(ent, node);
        g_free(ent);
    }

    stw_le_p(&out->count, record_count);
    if (total_count > record_count) {
        out->flags = (1 << 0); /* More Media Error Records */
    }

    *len_out = out_pl_len;
    return CXL_MBOX_SUCCESS;
}

/*
 * CXL r3.1 section 8.2.9.9.9.1: Get Dynamic Capacity Configuration
 * (Opcode: 4800h)
 */
static CXLRetCode cmd_dcd_get_dyn_cap_config(const struct cxl_cmd *cmd,
                                             uint8_t *payload_in,
                                             size_t len_in,
                                             uint8_t *payload_out,
                                             size_t *len_out,
                                             CXLCCI *cci)
{
    CXLType3Dev *ct3d = CXL_TYPE3(cci->d);
    struct {
        uint8_t region_cnt;
        uint8_t start_rid;
    } QEMU_PACKED *in = (void *)payload_in;
    struct {
        uint8_t num_regions;
        uint8_t regions_returned;
        uint8_t rsvd1[6];
        struct {
            uint64_t base;
            uint64_t decode_len;
            uint64_t region_len;
            uint64_t block_size;
            uint32_t dsmadhandle;
            uint8_t flags;
            uint8_t rsvd2[3];
        } QEMU_PACKED records[];
    } QEMU_PACKED *out = (void *)payload_out;
    struct {
        uint32_t num_extents_supported;
        uint32_t num_extents_available;
        uint32_t num_tags_supported;
        uint32_t num_tags_available;
    } QEMU_PACKED *extra_out;
    uint16_t record_count;
    uint16_t i;
    uint16_t out_pl_len;
    uint8_t start_rid;

    start_rid = in->start_rid;
    if (start_rid >= ct3d->dc.num_regions) {
        return CXL_MBOX_INVALID_INPUT;
    }

    record_count = MIN(ct3d->dc.num_regions - in->start_rid, in->region_cnt);

    out_pl_len = sizeof(*out) + record_count * sizeof(out->records[0]);
    extra_out = (void *)(payload_out + out_pl_len);
    out_pl_len += sizeof(*extra_out);
    assert(out_pl_len <= CXL_MAILBOX_MAX_PAYLOAD_SIZE);

    out->num_regions = ct3d->dc.num_regions;
    out->regions_returned = record_count;
    for (i = 0; i < record_count; i++) {
        stq_le_p(&out->records[i].base,
                 ct3d->dc.regions[start_rid + i].base);
        stq_le_p(&out->records[i].decode_len,
                 ct3d->dc.regions[start_rid + i].decode_len /
                 CXL_CAPACITY_MULTIPLIER);
        stq_le_p(&out->records[i].region_len,
                 ct3d->dc.regions[start_rid + i].len);
        stq_le_p(&out->records[i].block_size,
                 ct3d->dc.regions[start_rid + i].block_size);
        stl_le_p(&out->records[i].dsmadhandle,
                 ct3d->dc.regions[start_rid + i].dsmadhandle);
        out->records[i].flags = ct3d->dc.regions[start_rid + i].flags;
    }
    /*
     * TODO: Assign values once extents and tags are introduced
     * to use.
     */
    stl_le_p(&extra_out->num_extents_supported, CXL_NUM_EXTENTS_SUPPORTED);
    stl_le_p(&extra_out->num_extents_available, CXL_NUM_EXTENTS_SUPPORTED -
             ct3d->dc.total_extent_count);
    stl_le_p(&extra_out->num_tags_supported, CXL_NUM_TAGS_SUPPORTED);
    stl_le_p(&extra_out->num_tags_available, CXL_NUM_TAGS_SUPPORTED);

    *len_out = out_pl_len;
    return CXL_MBOX_SUCCESS;
}

/*
 * CXL r3.1 section 8.2.9.9.9.2:
 * Get Dynamic Capacity Extent List (Opcode 4801h)
 */
static CXLRetCode cmd_dcd_get_dyn_cap_ext_list(const struct cxl_cmd *cmd,
                                               uint8_t *payload_in,
                                               size_t len_in,
                                               uint8_t *payload_out,
                                               size_t *len_out,
                                               CXLCCI *cci)
{
    CXLType3Dev *ct3d = CXL_TYPE3(cci->d);
    struct {
        uint32_t extent_cnt;
        uint32_t start_extent_id;
    } QEMU_PACKED *in = (void *)payload_in;
    struct {
        uint32_t count;
        uint32_t total_extents;
        uint32_t generation_num;
        uint8_t rsvd[4];
        CXLDCExtentRaw records[];
    } QEMU_PACKED *out = (void *)payload_out;
    uint32_t start_extent_id = in->start_extent_id;
    CXLDCExtentList *extent_list = &ct3d->dc.extents;
    uint16_t record_count = 0, i = 0, record_done = 0;
    uint16_t out_pl_len, size;
    CXLDCExtent *ent;

    if (start_extent_id > ct3d->dc.nr_extents_accepted) {
        return CXL_MBOX_INVALID_INPUT;
    }

    record_count = MIN(in->extent_cnt,
                       ct3d->dc.total_extent_count - start_extent_id);
    size = CXL_MAILBOX_MAX_PAYLOAD_SIZE - sizeof(*out);
    record_count = MIN(record_count, size / sizeof(out->records[0]));
    out_pl_len = sizeof(*out) + record_count * sizeof(out->records[0]);

    stl_le_p(&out->count, record_count);
    stl_le_p(&out->total_extents, ct3d->dc.nr_extents_accepted);
    stl_le_p(&out->generation_num, ct3d->dc.ext_list_gen_seq);

    if (record_count > 0) {
        CXLDCExtentRaw *out_rec = &out->records[record_done];

        QTAILQ_FOREACH(ent, extent_list, node) {
            if (i++ < start_extent_id) {
                continue;
            }
            stq_le_p(&out_rec->start_dpa, ent->start_dpa);
            stq_le_p(&out_rec->len, ent->len);
            memcpy(&out_rec->tag, ent->tag, 0x10);
            stw_le_p(&out_rec->shared_seq, ent->shared_seq);

            record_done++;
            out_rec++;
            if (record_done == record_count) {
                break;
            }
        }
    }

    *len_out = out_pl_len;
    return CXL_MBOX_SUCCESS;
}

/*
 * Check whether any bit between addr[nr, nr+size) is set,
 * return true if any bit is set, otherwise return false
 */
bool test_any_bits_set(const unsigned long *addr, unsigned long nr,
                              unsigned long size)
{
    unsigned long res = find_next_bit(addr, size + nr, nr);

    return res < nr + size;
}

CXLDCRegion *cxl_find_dc_region(CXLType3Dev *ct3d, uint64_t dpa, uint64_t len)
{
    int i;
    CXLDCRegion *region = &ct3d->dc.regions[0];

    if (dpa < region->base ||
        dpa >= region->base + ct3d->dc.total_capacity) {
        return NULL;
    }

    /*
     * CXL r3.1 section 9.13.3: Dynamic Capacity Device (DCD)
     *
     * Regions are used in increasing-DPA order, with Region 0 being used for
     * the lowest DPA of Dynamic Capacity and Region 7 for the highest DPA.
     * So check from the last region to find where the dpa belongs. Extents that
     * cross multiple regions are not allowed.
     */
    for (i = ct3d->dc.num_regions - 1; i >= 0; i--) {
        region = &ct3d->dc.regions[i];
        if (dpa >= region->base) {
            if (dpa + len > region->base + region->len) {
                return NULL;
            }
            return region;
        }
    }

    return NULL;
}

void cxl_insert_extent_to_extent_list(CXLDCExtentList *list,
                                             uint64_t dpa,
                                             uint64_t len,
                                             uint8_t *tag,
                                             uint16_t shared_seq)
{
    CXLDCExtent *extent;

    extent = g_new0(CXLDCExtent, 1);
    extent->start_dpa = dpa;
    extent->len = len;
    if (tag) {
        memcpy(extent->tag, tag, 0x10);
    }
    extent->shared_seq = shared_seq;

    QTAILQ_INSERT_TAIL(list, extent, node);
}

void cxl_remove_extent_from_extent_list(CXLDCExtentList *list,
                                        CXLDCExtent *extent)
{
    QTAILQ_REMOVE(list, extent, node);
    g_free(extent);
}

/*
 * Add a new extent to the extent "group" if group exists;
 * otherwise, create a new group
 * Return value: the extent group where the extent is inserted.
 */
CXLDCExtentGroup *cxl_insert_extent_to_extent_group(CXLDCExtentGroup *group,
                                                    uint64_t dpa,
                                                    uint64_t len,
                                                    uint8_t *tag,
                                                    uint16_t shared_seq)
{
    if (!group) {
        group = g_new0(CXLDCExtentGroup, 1);
        QTAILQ_INIT(&group->list);
    }
    cxl_insert_extent_to_extent_list(&group->list, dpa, len,
                                     tag, shared_seq);
    return group;
}

void cxl_extent_group_list_insert_tail(CXLDCExtentGroupList *list,
                                       CXLDCExtentGroup *group)
{
    QTAILQ_INSERT_TAIL(list, group, node);
}

uint32_t cxl_extent_group_list_delete_front(CXLDCExtentGroupList *list)
{
    CXLDCExtent *ent, *ent_next;
    CXLDCExtentGroup *group = QTAILQ_FIRST(list);
    uint32_t extents_deleted = 0;

    QTAILQ_REMOVE(list, group, node);
    QTAILQ_FOREACH_SAFE(ent, &group->list, node, ent_next) {
        cxl_remove_extent_from_extent_list(&group->list, ent);
        extents_deleted++;
    }
    g_free(group);

    return extents_deleted;
}

/*
 * CXL r3.1 Table 8-168: Add Dynamic Capacity Response Input Payload
 * CXL r3.1 Table 8-170: Release Dynamic Capacity Input Payload
 */
typedef struct CXLUpdateDCExtentListInPl {
    uint32_t num_entries_updated;
    uint8_t flags;
    uint8_t rsvd[3];
    /* CXL r3.1 Table 8-169: Updated Extent */
    struct {
        uint64_t start_dpa;
        uint64_t len;
        uint8_t rsvd[8];
    } QEMU_PACKED updated_entries[];
} QEMU_PACKED CXLUpdateDCExtentListInPl;

/*
 * For the extents in the extent list to operate, check whether they are valid
 * 1. The extent should be in the range of a valid DC region;
 * 2. The extent should not cross multiple regions;
 * 3. The start DPA and the length of the extent should align with the block
 * size of the region;
 * 4. The address range of multiple extents in the list should not overlap.
 */
static CXLRetCode cxl_detect_malformed_extent_list(CXLType3Dev *ct3d,
        const CXLUpdateDCExtentListInPl *in)
{
    uint64_t min_block_size = UINT64_MAX;
    CXLDCRegion *region;
    CXLDCRegion *lastregion = &ct3d->dc.regions[ct3d->dc.num_regions - 1];
    g_autofree unsigned long *blk_bitmap = NULL;
    uint64_t dpa, len;
    uint32_t i;

    for (i = 0; i < ct3d->dc.num_regions; i++) {
        region = &ct3d->dc.regions[i];
        min_block_size = MIN(min_block_size, region->block_size);
    }

    blk_bitmap = bitmap_new((lastregion->base + lastregion->len -
                             ct3d->dc.regions[0].base) / min_block_size);

    for (i = 0; i < in->num_entries_updated; i++) {
        dpa = in->updated_entries[i].start_dpa;
        len = in->updated_entries[i].len;

        region = cxl_find_dc_region(ct3d, dpa, len);
        if (!region) {
            return CXL_MBOX_INVALID_PA;
        }

        dpa -= ct3d->dc.regions[0].base;
        if (dpa % region->block_size || len % region->block_size) {
            return CXL_MBOX_INVALID_EXTENT_LIST;
        }
        /* the dpa range already covered by some other extents in the list */
        if (test_any_bits_set(blk_bitmap, dpa / min_block_size,
            len / min_block_size)) {
            return CXL_MBOX_INVALID_EXTENT_LIST;
        }
        bitmap_set(blk_bitmap, dpa / min_block_size, len / min_block_size);
   }

    return CXL_MBOX_SUCCESS;
}

static CXLRetCode cxl_dcd_add_dyn_cap_rsp_dry_run(CXLType3Dev *ct3d,
        const CXLUpdateDCExtentListInPl *in)
{
    uint32_t i;
    CXLDCExtent *ent;
    CXLDCExtentGroup *ext_group;
    uint64_t dpa, len;
    Range range1, range2;

    for (i = 0; i < in->num_entries_updated; i++) {
        dpa = in->updated_entries[i].start_dpa;
        len = in->updated_entries[i].len;

        range_init_nofail(&range1, dpa, len);

        /*
         * The host-accepted DPA range must be contained by the first extent
         * group in the pending list
         */
        ext_group = QTAILQ_FIRST(&ct3d->dc.extents_pending);
        if (!cxl_extents_contains_dpa_range(&ext_group->list, dpa, len)) {
            return CXL_MBOX_INVALID_PA;
        }

        /* to-be-added range should not overlap with range already accepted */
        QTAILQ_FOREACH(ent, &ct3d->dc.extents, node) {
            range_init_nofail(&range2, ent->start_dpa, ent->len);
            if (range_overlaps_range(&range1, &range2)) {
                return CXL_MBOX_INVALID_PA;
            }
        }
    }
    return CXL_MBOX_SUCCESS;
}

/*
 * CXL r3.1 section 8.2.9.9.9.3: Add Dynamic Capacity Response (Opcode 4802h)
 * An extent is added to the extent list and becomes usable only after the
 * response is processed successfully.
 */
static CXLRetCode cmd_dcd_add_dyn_cap_rsp(const struct cxl_cmd *cmd,
                                          uint8_t *payload_in,
                                          size_t len_in,
                                          uint8_t *payload_out,
                                          size_t *len_out,
                                          CXLCCI *cci)
{
    CXLUpdateDCExtentListInPl *in = (void *)payload_in;
    CXLType3Dev *ct3d = CXL_TYPE3(cci->d);
    CXLDCExtentList *extent_list = &ct3d->dc.extents;
    uint32_t i, num;
    uint64_t dpa, len;
    CXLRetCode ret;

    if (len_in < sizeof(*in)) {
        return CXL_MBOX_INVALID_PAYLOAD_LENGTH;
    }

    if (in->num_entries_updated == 0) {
        num = cxl_extent_group_list_delete_front(&ct3d->dc.extents_pending);
        ct3d->dc.total_extent_count -= num;
        return CXL_MBOX_SUCCESS;
    }

    if (len_in <
        sizeof(*in) + sizeof(*in->updated_entries) * in->num_entries_updated) {
        return CXL_MBOX_INVALID_PAYLOAD_LENGTH;
    }

    /* Adding extents causes exceeding device's extent tracking ability. */
    if (in->num_entries_updated + ct3d->dc.total_extent_count >
        CXL_NUM_EXTENTS_SUPPORTED) {
        return CXL_MBOX_RESOURCES_EXHAUSTED;
    }

    ret = cxl_detect_malformed_extent_list(ct3d, in);
    if (ret != CXL_MBOX_SUCCESS) {
        return ret;
    }

    ret = cxl_dcd_add_dyn_cap_rsp_dry_run(ct3d, in);
    if (ret != CXL_MBOX_SUCCESS) {
        return ret;
    }

    for (i = 0; i < in->num_entries_updated; i++) {
        dpa = in->updated_entries[i].start_dpa;
        len = in->updated_entries[i].len;

        cxl_insert_extent_to_extent_list(extent_list, dpa, len, NULL, 0);
        ct3d->dc.total_extent_count += 1;
        ct3d->dc.nr_extents_accepted += 1;
        ct3_set_region_block_backed(ct3d, dpa, len);
    }
    /* Remove the first extent group in the pending list */
    num = cxl_extent_group_list_delete_front(&ct3d->dc.extents_pending);
    ct3d->dc.total_extent_count -= num;

    return CXL_MBOX_SUCCESS;
}

/*
 * Copy extent list from src to dst
 * Return value: number of extents copied
 */
static uint32_t copy_extent_list(CXLDCExtentList *dst,
                                 const CXLDCExtentList *src)
{
    uint32_t cnt = 0;
    CXLDCExtent *ent;

    if (!dst || !src) {
        return 0;
    }

    QTAILQ_FOREACH(ent, src, node) {
        cxl_insert_extent_to_extent_list(dst, ent->start_dpa, ent->len,
                                         ent->tag, ent->shared_seq);
        cnt++;
    }
    return cnt;
}

static CXLRetCode cxl_dc_extent_release_dry_run(CXLType3Dev *ct3d,
        const CXLUpdateDCExtentListInPl *in, CXLDCExtentList *updated_list,
        uint32_t *updated_list_size)
{
    CXLDCExtent *ent, *ent_next;
    uint64_t dpa, len;
    uint32_t i;
    int cnt_delta = 0;
    CXLRetCode ret = CXL_MBOX_SUCCESS;

    QTAILQ_INIT(updated_list);
    copy_extent_list(updated_list, &ct3d->dc.extents);

    for (i = 0; i < in->num_entries_updated; i++) {
        Range range;

        dpa = in->updated_entries[i].start_dpa;
        len = in->updated_entries[i].len;

        /* Check if the DPA range is not fully backed with valid extents */
        if (!ct3_test_region_block_backed(ct3d, dpa, len)) {
            ret = CXL_MBOX_INVALID_PA;
            goto free_and_exit;
        }

        /* After this point, extent overflow is the only error can happen */
        while (len > 0) {
            QTAILQ_FOREACH(ent, updated_list, node) {
                range_init_nofail(&range, ent->start_dpa, ent->len);

                if (range_contains(&range, dpa)) {
                    uint64_t len1, len2 = 0, len_done = 0;
                    uint64_t ent_start_dpa = ent->start_dpa;
                    uint64_t ent_len = ent->len;

                    len1 = dpa - ent->start_dpa;
                    /* Found the extent or the subset of an existing extent */
                    if (range_contains(&range, dpa + len - 1)) {
                        len2 = ent_start_dpa + ent_len - dpa - len;
                    } else {
                        dpa = ent_start_dpa + ent_len;
                    }
                    len_done = ent_len - len1 - len2;

                    cxl_remove_extent_from_extent_list(updated_list, ent);
                    cnt_delta--;

                    if (len1) {
                        cxl_insert_extent_to_extent_list(updated_list,
                                                         ent_start_dpa,
                                                         len1, NULL, 0);
                        cnt_delta++;
                    }
                    if (len2) {
                        cxl_insert_extent_to_extent_list(updated_list,
                                                         dpa + len,
                                                         len2, NULL, 0);
                        cnt_delta++;
                    }

                    if (cnt_delta + ct3d->dc.total_extent_count >
                            CXL_NUM_EXTENTS_SUPPORTED) {
                        ret = CXL_MBOX_RESOURCES_EXHAUSTED;
                        goto free_and_exit;
                    }

                    len -= len_done;
                    break;
                }
            }
        }
    }
free_and_exit:
    if (ret != CXL_MBOX_SUCCESS) {
        QTAILQ_FOREACH_SAFE(ent, updated_list, node, ent_next) {
            cxl_remove_extent_from_extent_list(updated_list, ent);
        }
        *updated_list_size = 0;
    } else {
        *updated_list_size = ct3d->dc.nr_extents_accepted + cnt_delta;
    }

    return ret;
}

/*
 * CXL r3.1 section 8.2.9.9.9.4: Release Dynamic Capacity (Opcode 4803h)
 */
static CXLRetCode cmd_dcd_release_dyn_cap(const struct cxl_cmd *cmd,
                                          uint8_t *payload_in,
                                          size_t len_in,
                                          uint8_t *payload_out,
                                          size_t *len_out,
                                          CXLCCI *cci)
{
    CXLUpdateDCExtentListInPl *in = (void *)payload_in;
    CXLType3Dev *ct3d = CXL_TYPE3(cci->d);
    CXLDCExtentList updated_list;
    CXLDCExtent *ent, *ent_next;
    uint32_t updated_list_size;
    CXLRetCode ret;

    if (len_in < sizeof(*in)) {
        return CXL_MBOX_INVALID_PAYLOAD_LENGTH;
    }

    if (in->num_entries_updated == 0) {
        return CXL_MBOX_INVALID_INPUT;
    }

    if (len_in <
        sizeof(*in) + sizeof(*in->updated_entries) * in->num_entries_updated) {
        return CXL_MBOX_INVALID_PAYLOAD_LENGTH;
    }

    ret = cxl_detect_malformed_extent_list(ct3d, in);
    if (ret != CXL_MBOX_SUCCESS) {
        return ret;
    }

    ret = cxl_dc_extent_release_dry_run(ct3d, in, &updated_list,
                                        &updated_list_size);
    if (ret != CXL_MBOX_SUCCESS) {
        return ret;
    }

    /*
     * If the dry run release passes, the returned updated_list will
     * be the updated extent list and we just need to clear the extents
     * in the accepted list and copy extents in the updated_list to accepted
     * list and update the extent count;
     */
    QTAILQ_FOREACH_SAFE(ent, &ct3d->dc.extents, node, ent_next) {
        ct3_clear_region_block_backed(ct3d, ent->start_dpa, ent->len);
        cxl_remove_extent_from_extent_list(&ct3d->dc.extents, ent);
    }
    copy_extent_list(&ct3d->dc.extents, &updated_list);
    QTAILQ_FOREACH_SAFE(ent, &updated_list, node, ent_next) {
        ct3_set_region_block_backed(ct3d, ent->start_dpa, ent->len);
        cxl_remove_extent_from_extent_list(&updated_list, ent);
    }
    ct3d->dc.total_extent_count += (updated_list_size -
                                    ct3d->dc.nr_extents_accepted);

    ct3d->dc.nr_extents_accepted = updated_list_size;

    return CXL_MBOX_SUCCESS;
}

/* CXL r3.2 section 7.6.7.6.1: Get DCD Info (Opcode 5600h) */
static CXLRetCode cmd_fm_get_dcd_info(const struct cxl_cmd *cmd,
                                      uint8_t *payload_in,
                                      size_t len_in,
                                      uint8_t *payload_out,
                                      size_t *len_out,
                                      CXLCCI *cci)
{
    struct {
        uint8_t num_hosts;
        uint8_t num_regions_supported;
        uint8_t rsvd1[2];
        uint16_t supported_add_sel_policy_bitmask;
        uint8_t rsvd2[2];
        uint16_t supported_removal_policy_bitmask;
        uint8_t sanitize_on_release_bitmask;
        uint8_t rsvd3;
        uint64_t total_dynamic_capacity;
        uint64_t region_blk_size_bitmasks[8];
    } QEMU_PACKED *out = (void *)payload_out;
    CXLType3Dev *ct3d = CXL_TYPE3(cci->d);
    CXLDCRegion *region;
    int i;

    out->num_hosts = 1;
    out->num_regions_supported = ct3d->dc.num_regions;
    stw_le_p(&out->supported_add_sel_policy_bitmask,
             BIT(CXL_EXTENT_SELECTION_POLICY_PRESCRIPTIVE));
    stw_le_p(&out->supported_removal_policy_bitmask,
             BIT(CXL_EXTENT_REMOVAL_POLICY_PRESCRIPTIVE));
    out->sanitize_on_release_bitmask = 0;

    stq_le_p(&out->total_dynamic_capacity,
             ct3d->dc.total_capacity / CXL_CAPACITY_MULTIPLIER);

    for (i = 0; i < ct3d->dc.num_regions; i++) {
        region = &ct3d->dc.regions[i];
        memcpy(&out->region_blk_size_bitmasks[i],
               &region->supported_blk_size_bitmask,
               sizeof(out->region_blk_size_bitmasks[i]));
    }

    *len_out = sizeof(*out);
    return CXL_MBOX_SUCCESS;
}

static void build_dsmas_flags(uint8_t *flags, CXLDCRegion *region)
{
    *flags = 0;

    if (region->nonvolatile) {
        *flags |= BIT(CXL_DSMAS_FLAGS_NONVOLATILE);
    }
    if (region->sharable) {
        *flags |= BIT(CXL_DSMAS_FLAGS_SHARABLE);
    }
    if (region->hw_managed_coherency) {
        *flags |= BIT(CXL_DSMAS_FLAGS_HW_MANAGED_COHERENCY);
    }
    if (region->ic_specific_dc_management) {
        *flags |= BIT(CXL_DSMAS_FLAGS_IC_SPECIFIC_DC_MANAGEMENT);
    }
    if (region->rdonly) {
        *flags |= BIT(CXL_DSMAS_FLAGS_RDONLY);
    }
}

/*
 * CXL r3.2 section 7.6.7.6.2:
 * Get Host DC Region Configuration (Opcode 5601h)
 */
static CXLRetCode cmd_fm_get_host_dc_region_config(const struct cxl_cmd *cmd,
                                                   uint8_t *payload_in,
                                                   size_t len_in,
                                                   uint8_t *payload_out,
                                                   size_t *len_out,
                                                   CXLCCI *cci)
{
    struct {
        uint16_t host_id;
        uint8_t region_cnt;
        uint8_t start_rid;
    } QEMU_PACKED *in = (void *)payload_in;
    struct {
        uint16_t host_id;
        uint8_t num_regions;
        uint8_t regions_returned;
        struct {
            uint64_t base;
            uint64_t decode_len;
            uint64_t region_len;
            uint64_t block_size;
            uint8_t flags;
            uint8_t rsvd1[3];
            uint8_t sanitize;
            uint8_t rsvd2[3];
        } QEMU_PACKED records[];
    } QEMU_PACKED *out = (void *)payload_out;
    struct {
        uint32_t num_extents_supported;
        uint32_t num_extents_available;
        uint32_t num_tags_supported;
        uint32_t num_tags_available;
    } QEMU_PACKED *extra_out;
    CXLType3Dev *ct3d = CXL_TYPE3(cci->d);
    uint16_t record_count, out_pl_len, i;

    if (in->start_rid >= ct3d->dc.num_regions) {
        return CXL_MBOX_INVALID_INPUT;
    }
    record_count = MIN(ct3d->dc.num_regions - in->start_rid, in->region_cnt);

    out_pl_len = sizeof(*out) + record_count * sizeof(out->records[0]);
    extra_out = (void *)out + out_pl_len;
    out_pl_len += sizeof(*extra_out);

    assert(out_pl_len <= CXL_MAILBOX_MAX_PAYLOAD_SIZE);

    stw_le_p(&out->host_id, 0);
    out->num_regions = ct3d->dc.num_regions;
    out->regions_returned = record_count;

    for (i = 0; i < record_count; i++) {
        stq_le_p(&out->records[i].base,
                 ct3d->dc.regions[in->start_rid + i].base);
        stq_le_p(&out->records[i].decode_len,
                 ct3d->dc.regions[in->start_rid + i].decode_len /
                 CXL_CAPACITY_MULTIPLIER);
        stq_le_p(&out->records[i].region_len,
                 ct3d->dc.regions[in->start_rid + i].len);
        stq_le_p(&out->records[i].block_size,
                 ct3d->dc.regions[in->start_rid + i].block_size);
        build_dsmas_flags(&out->records[i].flags,
                          &ct3d->dc.regions[in->start_rid + i]);
        /* Sanitize is bit 0 of flags. */
        out->records[i].sanitize =
            ct3d->dc.regions[in->start_rid + i].flags & BIT(0);
    }

    stl_le_p(&extra_out->num_extents_supported, CXL_NUM_EXTENTS_SUPPORTED);
    stl_le_p(&extra_out->num_extents_available, CXL_NUM_EXTENTS_SUPPORTED -
             ct3d->dc.total_extent_count);
    stl_le_p(&extra_out->num_tags_supported, CXL_NUM_TAGS_SUPPORTED);
    stl_le_p(&extra_out->num_tags_available, CXL_NUM_TAGS_SUPPORTED);

    *len_out = out_pl_len;
    return CXL_MBOX_SUCCESS;
}

/* CXL r3.2 section 7.6.7.6.3: Set Host DC Region Configuration (Opcode 5602) */
static CXLRetCode cmd_fm_set_dc_region_config(const struct cxl_cmd *cmd,
                                              uint8_t *payload_in,
                                              size_t len_in,
                                              uint8_t *payload_out,
                                              size_t *len_out,
                                              CXLCCI *cci)
{
    struct {
        uint8_t reg_id;
        uint8_t rsvd[3];
        uint64_t block_sz;
        uint8_t flags;
        uint8_t rsvd2[3];
    } QEMU_PACKED *in = (void *)payload_in, *out = (void *)payload_out;
    CXLType3Dev *ct3d = CXL_TYPE3(cci->d);
    CXLEventDynamicCapacity dcEvent = {};
    CXLDCRegion *region = &ct3d->dc.regions[in->reg_id];
    uint8_t reg_id;

    /*
     * CXL r3.2 7.6.7.6.3: Set DC Region Configuration
     * This command shall fail with Unsupported when the Sanitize on Release
     * field does not match the region’s configuration... and the device
     * does not support reconfiguration of the Sanitize on Release setting.
     *
     * Currently not reconfigurable, so always fail if sanitize bit (bit 0)
     * doesn't match.
     */
    if ((in->flags & 0x1) != (region->flags & 0x1)) {
        return CXL_MBOX_UNSUPPORTED;
    }

    if (in->reg_id >= DCD_MAX_NUM_REGION) {
        return CXL_MBOX_UNSUPPORTED;
    }

    /* Check that no extents are in the region being reconfigured */
    if (!bitmap_empty(region->blk_bitmap, region->len / region->block_size)) {
        return CXL_MBOX_UNSUPPORTED;
    }

    /* Check that new block size is supported */
    if (!is_power_of_2(in->block_sz) ||
        !(in->block_sz & region->supported_blk_size_bitmask)) {
        return CXL_MBOX_INVALID_INPUT;
    }

    /* Return success if new block size == current block size */
    if (in->block_sz == region->block_size) {
        goto out;
    }

    /* Free bitmap and create new one for new block size. */
    qemu_mutex_lock(&region->bitmap_lock);
    g_free(region->blk_bitmap);
    region->blk_bitmap = bitmap_new(region->len / in->block_sz);
    qemu_mutex_unlock(&region->bitmap_lock);
    region->block_size = in->block_sz;

    /* Create event record and insert into event log */
    cxl_assign_event_header(&dcEvent.hdr,
                            &dynamic_capacity_uuid,
                            (1 << CXL_EVENT_TYPE_INFO),
                            sizeof(dcEvent),
                            cxl_device_get_timestamp(&ct3d->cxl_dstate),
                            0, 0, 0, 0, 0, 0, 0, 0);
    dcEvent.type = DC_EVENT_REGION_CONFIG_UPDATED;
    dcEvent.validity_flags = 1;
    dcEvent.host_id = 0;
    dcEvent.updated_region_id = in->reg_id;

    if (cxl_event_insert(&ct3d->cxl_dstate,
                         CXL_EVENT_TYPE_DYNAMIC_CAP,
                         (CXLEventRecordRaw *)&dcEvent)) {
        cxl_event_irq_assert(ct3d);
    }

out:
    /*
     * CXL r4.0 Table 7-69 is the Request and Response Payload: the
     * response is the region's configuration as set.
     */
    reg_id = in->reg_id;    /* in and out may be one buffer */
    memset(out, 0, sizeof(*out));
    out->reg_id = reg_id;
    stq_le_p(&out->block_sz, region->block_size);
    out->flags = region->flags & 0x1;
    *len_out = sizeof(*out);
    return CXL_MBOX_SUCCESS;
}

/* CXL r3.2 section 7.6.7.6.4: Get DC Region Extent Lists (Opcode 5603h) */
static CXLRetCode cmd_fm_get_dc_region_extent_list(const struct cxl_cmd *cmd,
                                                   uint8_t *payload_in,
                                                   size_t len_in,
                                                   uint8_t *payload_out,
                                                   size_t *len_out,
                                                   CXLCCI *cci)
{
    struct {
        uint16_t host_id;
        uint8_t rsvd[2];
        uint32_t extent_cnt;
        uint32_t start_extent_id;
    } QEMU_PACKED *in = (void *)payload_in;
    struct {
        uint16_t host_id;
        uint8_t rsvd[2];
        uint32_t start_extent_id;
        uint32_t extents_returned;
        uint32_t total_extents;
        uint32_t list_generation_num;
        uint8_t rsvd2[4];
        CXLDCExtentRaw records[];
    } QEMU_PACKED *out = (void *)payload_out;
    QEMU_BUILD_BUG_ON(sizeof(*in) != 0xc);
    CXLType3Dev *ct3d = CXL_TYPE3(cci->d);
    CXLDCExtent *ent;
    CXLDCExtentRaw *out_rec;
    uint16_t record_count = 0, record_done = 0, i = 0;
    uint16_t out_pl_len, max_size;

    if (in->host_id != 0) {
        return CXL_MBOX_INVALID_INPUT;
    }

    if (in->start_extent_id > ct3d->dc.nr_extents_accepted) {
        return CXL_MBOX_INVALID_INPUT;
    }

    record_count = MIN(in->extent_cnt,
                       ct3d->dc.nr_extents_accepted - in->start_extent_id);
    max_size = CXL_MAILBOX_MAX_PAYLOAD_SIZE - sizeof(*out);
    record_count = MIN(record_count, max_size / sizeof(out->records[0]));
    out_pl_len = sizeof(*out) + record_count * sizeof(out->records[0]);

    stw_le_p(&out->host_id, in->host_id);
    stl_le_p(&out->start_extent_id, in->start_extent_id);
    stl_le_p(&out->extents_returned, record_count);
    stl_le_p(&out->total_extents, ct3d->dc.nr_extents_accepted);
    stl_le_p(&out->list_generation_num, ct3d->dc.ext_list_gen_seq);

    if (record_count > 0) {
        QTAILQ_FOREACH(ent, &ct3d->dc.extents, node) {
            if (i++ < in->start_extent_id) {
                continue;
            }
            out_rec = &out->records[record_done];
            stq_le_p(&out_rec->start_dpa, ent->start_dpa);
            stq_le_p(&out_rec->len, ent->len);
            memcpy(&out_rec->tag, ent->tag, 0x10);
            stw_le_p(&out_rec->shared_seq, ent->shared_seq);

            record_done++;
            if (record_done == record_count) {
                break;
            }
        }
    }

    *len_out = out_pl_len;
    return CXL_MBOX_SUCCESS;
}

/*
 * Helper function to convert CXLDCExtentRaw to CXLUpdateDCExtentListInPl
 * in order to reuse cxl_detect_malformed_extent_list() function which accepts
 * CXLUpdateDCExtentListInPl as a parameter.
 */
static void convert_raw_extents(CXLDCExtentRaw raw_extents[],
                                CXLUpdateDCExtentListInPl *extent_list,
                                int count)
{
    int i;

    extent_list->num_entries_updated = count;

    for (i = 0; i < count; i++) {
        extent_list->updated_entries[i].start_dpa = raw_extents[i].start_dpa;
        extent_list->updated_entries[i].len = raw_extents[i].len;
    }
}

/* CXL r3.2 Section 7.6.7.6.5: Initiate Dynamic Capacity Add (Opcode 5604h) */
static CXLRetCode cmd_fm_initiate_dc_add(const struct cxl_cmd *cmd,
                                         uint8_t *payload_in,
                                         size_t len_in,
                                         uint8_t *payload_out,
                                         size_t *len_out,
                                         CXLCCI *cci)
{
    struct {
        uint16_t host_id;
        uint8_t selection_policy;
        uint8_t reg_num;
        uint64_t length;
        uint8_t tag[0x10];
        uint32_t ext_count;
        CXLDCExtentRaw extents[];
    } QEMU_PACKED *in = (void *)payload_in;
    CXLType3Dev *ct3d = CXL_TYPE3(cci->d);
    int i, rc;

    switch (in->selection_policy) {
        case CXL_EXTENT_SELECTION_POLICY_PRESCRIPTIVE: {
            /* Adding extents exceeds device's extent tracking ability. */
            if (in->ext_count + ct3d->dc.total_extent_count >
                CXL_NUM_EXTENTS_SUPPORTED) {
                return CXL_MBOX_RESOURCES_EXHAUSTED;
            }

            g_autofree CXLUpdateDCExtentListInPl *list =
                g_malloc0(sizeof(*list) +
                    in->ext_count * sizeof(*list->updated_entries));

            convert_raw_extents(in->extents, list, in->ext_count);
            rc = cxl_detect_malformed_extent_list(ct3d, list);

            for (i = 0; i < in->ext_count; i++) {
                CXLDCExtentRaw *ext = &in->extents[i];

                /* Check requested extents do not overlap with pending ones. */
                if (cxl_extent_groups_overlaps_dpa_range(&ct3d->dc.extents_pending,
                                                         ext->start_dpa,
                                                         ext->len)) {
                    return CXL_MBOX_INVALID_EXTENT_LIST;
                }
                /* Check requested extents do not overlap with existing ones. */
                if (cxl_extents_overlaps_dpa_range(&ct3d->dc.extents,
                                                   ext->start_dpa,
                                                   ext->len)) {
                    return CXL_MBOX_INVALID_EXTENT_LIST;
                }
            }

            if (rc) {
                return rc;
            }

            CXLDCExtentGroup *group = NULL;
            for (i = 0; i < in->ext_count; i++) {
                CXLDCExtentRaw *ext = &in->extents[i];

                group = cxl_insert_extent_to_extent_group(group, ext->start_dpa,
                                                          ext->len, ext->tag,
                                                          ext->shared_seq);
            }

            cxl_extent_group_list_insert_tail(&ct3d->dc.extents_pending, group);
            ct3d->dc.total_extent_count += in->ext_count;
            cxl_create_dc_event_records_for_extents(ct3d,
                                                    DC_EVENT_ADD_CAPACITY,
                                                    in->extents,
                                                    in->ext_count);

            return CXL_MBOX_SUCCESS;
        }
        default: {
            qemu_log_mask(LOG_UNIMP,
                          "CXL extent selection policy not supported.\n");
            return CXL_MBOX_INVALID_INPUT;
        }
    }
}

#define CXL_EXTENT_REMOVAL_POLICY_MASK 0x0F
#define CXL_FORCED_REMOVAL_MASK (1 << 4)
/*
 * CXL r3.2 Section 7.6.7.6.6:
 * Initiate Dynamic Capacity Release (Opcode 5605h)
 */
static CXLRetCode cmd_fm_initiate_dc_release(const struct cxl_cmd *cmd,
                                             uint8_t *payload_in,
                                             size_t len_in,
                                             uint8_t *payload_out,
                                             size_t *len_out,
                                             CXLCCI *cci)
{
    struct {
        uint16_t host_id;
        uint8_t flags;
        uint8_t reg_num;
        uint64_t length;
        uint8_t tag[0x10];
        uint32_t ext_count;
        CXLDCExtentRaw extents[];
    } QEMU_PACKED *in = (void *)payload_in;
    CXLType3Dev *ct3d = CXL_TYPE3(cci->d);
    int i, rc;

    switch (in->flags & CXL_EXTENT_REMOVAL_POLICY_MASK) {
        case CXL_EXTENT_REMOVAL_POLICY_PRESCRIPTIVE: {
            CXLDCExtentList updated_list;
            uint32_t updated_list_size;
            g_autofree CXLUpdateDCExtentListInPl *list =
                g_malloc0(sizeof(*list) +
                    in->ext_count * sizeof(*list->updated_entries));

            convert_raw_extents(in->extents, list, in->ext_count);
            rc = cxl_detect_malformed_extent_list(ct3d, list);
            if (rc) {
                return rc;
            }

            /*
             * Fail with Invalid PA if an extent is pending and Forced Removal
             * flag not set.
             */
            if (!(in->flags & CXL_FORCED_REMOVAL_MASK)) {
                for (i = 0; i < in->ext_count; i++) {
                    CXLDCExtentRaw ext = in->extents[i];
                    /*
                     * Check requested extents don't overlap with pending
                     * extents.
                     */
                    if (cxl_extent_groups_overlaps_dpa_range(
                            &ct3d->dc.extents_pending,
                            ext.start_dpa,
                            ext.len)) {
                        return CXL_MBOX_INVALID_PA;
                    }
                }
            }

            rc = cxl_dc_extent_release_dry_run(ct3d,
                                               list,
                                               &updated_list,
                                               &updated_list_size);
            if (rc) {
                return rc;
            }
            cxl_create_dc_event_records_for_extents(ct3d,
                                                    DC_EVENT_RELEASE_CAPACITY,
                                                    in->extents,
                                                    in->ext_count);
            return CXL_MBOX_SUCCESS;
        }
        default: {
            qemu_log_mask(LOG_UNIMP,
                "CXL extent removal policy not supported.\n");
            return CXL_MBOX_INVALID_INPUT;
        }
    }
}

/*
 * The event logs of a GFD (CXL r4.0 Table 8-231): Informational, Warning,
 * Failure, Fatal and Dynamic Capacity, as Identify Memory Device reports
 * them
 */
#define CXL_GFD_EVENT_LOGS      (CXL_EVENT_TYPE_DYNAMIC_CAP + 1)

/*
 * CXL r4.0 Section 8.2.10.2.2: Get Event Records (Opcode 0100h) on a GFD.
 * Nothing that QEMU models of a GFD is an event that it would log, so its
 * logs are always empty.
 */
static CXLRetCode cmd_gfd_get_event_records(const struct cxl_cmd *cmd,
                                            uint8_t *payload_in,
                                            size_t len_in,
                                            uint8_t *payload_out,
                                            size_t *len_out, CXLCCI *cci)
{
    if (payload_in[0] >= CXL_GFD_EVENT_LOGS) {
        return CXL_MBOX_INVALID_INPUT;
    }

    /* No flags, no record */
    memset(payload_out, 0, CXL_EVENT_PAYLOAD_HDR_SIZE);
    *len_out = CXL_EVENT_PAYLOAD_HDR_SIZE;
    return CXL_MBOX_SUCCESS;
}

/*
 * CXL r4.0 Section 8.2.10.2.3: Clear Event Records (Opcode 0101h) on a GFD,
 * whose event logs are empty (see cmd_gfd_get_event_records()): every
 * handle is an Invalid Handle, and Clear All Events, "only allowed when
 * the Event Log has overflowed", Invalid Input.
 */
static CXLRetCode cmd_gfd_clear_event_records(const struct cxl_cmd *cmd,
                                              uint8_t *payload_in,
                                              size_t len_in,
                                              uint8_t *payload_out,
                                              size_t *len_out, CXLCCI *cci)
{
    CXLClearEventPayload *in = (void *)payload_in;
    /* Clear Event Flags, Table 8-233 */
    const uint8_t clear_all_events = BIT(0);

    if (len_in < sizeof(*in) ||
        len_in != sizeof(*in) + sizeof(in->handle[0]) * in->nr_recs) {
        return CXL_MBOX_INVALID_PAYLOAD_LENGTH;
    }
    if (in->event_log >= CXL_GFD_EVENT_LOGS ||
        in->clear_flags & clear_all_events) {
        return CXL_MBOX_INVALID_INPUT;
    }
    if (in->nr_recs) {
        return CXL_MBOX_INVALID_HANDLE;
    }

    *len_out = 0;
    return CXL_MBOX_SUCCESS;
}

/*
 * MCTP Event Interrupt Settings, CXL r4.0 Table 8-236: a bit for each event
 * log, and one for Background Operation completion
 */
#define CXL_MCTP_EVENT_INT_LOGS     MAKE_64BIT_MASK(0, CXL_GFD_EVENT_LOGS)
#define CXL_MCTP_EVENT_INT_BG_OP    BIT(15)

/*
 * CXL r4.0 Section 8.2.10.2.6: Get MCTP Event Interrupt Policy (Opcode
 * 0104h) on a GFD. The policy is kept, but a GFD sends no Event
 * Notification: its logs are always empty, and it has no background
 * operation.
 */
static CXLRetCode cmd_gfd_get_mctp_event_int_policy(const struct cxl_cmd *cmd,
                                                    uint8_t *payload_in,
                                                    size_t len_in,
                                                    uint8_t *payload_out,
                                                    size_t *len_out,
                                                    CXLCCI *cci)
{
    stw_le_p(payload_out, CXL_GFD(cci->d)->mctp_event_int_policy);
    *len_out = 2;
    return CXL_MBOX_SUCCESS;
}

/*
 * CXL r4.0 Section 8.2.10.2.7: Set MCTP Event Interrupt Policy (Opcode
 * 0105h) on a GFD. Reserved bits 14:5 are ignored, so that software can
 * tell from the resulting settings, which the response has (Table 8-236),
 * that a bit defined later is not supported (Section 8.2.10).
 */
static CXLRetCode cmd_gfd_set_mctp_event_int_policy(const struct cxl_cmd *cmd,
                                                    uint8_t *payload_in,
                                                    size_t len_in,
                                                    uint8_t *payload_out,
                                                    size_t *len_out,
                                                    CXLCCI *cci)
{
    CXLGFD *gfd = CXL_GFD(cci->d);
    uint16_t settings = lduw_le_p(payload_in) &
                        (CXL_MCTP_EVENT_INT_LOGS | CXL_MCTP_EVENT_INT_BG_OP);

    gfd->mctp_event_int_policy = settings;
    stw_le_p(payload_out, settings);
    *len_out = 2;
    return CXL_MBOX_SUCCESS;
}

/*
 * CXL r4.0 Section 8.2.10.9.1.1: Identify Memory Device (Opcode 4000h) on
 * a GFD, which "has no legacy static capacity" (Section 7.7.2.3), so no
 * capacity is reported here, nor partitions, nor an LSA. The poison
 * commands are not provided. Its event logs hold one record each.
 */
static CXLRetCode cmd_gfd_identify_memory_device(const struct cxl_cmd *cmd,
                                                 uint8_t *payload_in,
                                                 size_t len_in,
                                                 uint8_t *payload_out,
                                                 size_t *len_out,
                                                 CXLCCI *cci)
{
    struct {
        char fw_revision[0x10];
        uint64_t total_capacity;
        uint64_t volatile_capacity;
        uint64_t persistent_capacity;
        uint64_t partition_align;
        uint16_t info_event_log_size;
        uint16_t warning_event_log_size;
        uint16_t failure_event_log_size;
        uint16_t fatal_event_log_size;
        uint32_t lsa_size;
        uint8_t poison_list_max_mer[3];
        uint16_t inject_poison_limit;
        uint8_t poison_caps;
        uint8_t qos_telemetry_caps;
        uint16_t dc_event_log_size;
    } QEMU_PACKED *id = (void *)payload_out;
    QEMU_BUILD_BUG_ON(sizeof(*id) != 0x45);

    memset(id, 0, sizeof(*id));
    snprintf(id->fw_revision, 0x10, "BWFW VERSION %02d", 0);
    stw_le_p(&id->info_event_log_size, CXL_GFD_EVENT_LOG_SIZE);
    stw_le_p(&id->warning_event_log_size, CXL_GFD_EVENT_LOG_SIZE);
    stw_le_p(&id->failure_event_log_size, CXL_GFD_EVENT_LOG_SIZE);
    stw_le_p(&id->fatal_event_log_size, CXL_GFD_EVENT_LOG_SIZE);
    stw_le_p(&id->dc_event_log_size, CXL_GFD_EVENT_LOG_SIZE);

    *len_out = sizeof(*id);
    return CXL_MBOX_SUCCESS;
}

/*
 * CXL r4.0 Section 8.2.10.9.3.1: Get Health Info (Opcode 4200h) on a GFD,
 * which is healthy: normal health and media status, 3% of its life used,
 * at 25 degrees Celsius, and no shutdown was dirty, nor error corrected
 */
static CXLRetCode cmd_gfd_get_health_info(const struct cxl_cmd *cmd,
                                          uint8_t *payload_in,
                                          size_t len_in,
                                          uint8_t *payload_out,
                                          size_t *len_out,
                                          CXLCCI *cci)
{
    struct {
        uint8_t health_status;
        uint8_t media_status;
        uint8_t additional_status;
        uint8_t life_used;
        uint16_t device_temperature;
        uint32_t dirty_shutdown_count;
        uint32_t corrected_volatile_error_count;
        uint32_t corrected_persistent_error_count;
    } QEMU_PACKED *out = (void *)payload_out;
    QEMU_BUILD_BUG_ON(sizeof(*out) != 0x12);

    memset(out, 0, sizeof(*out));
    out->life_used = 3;
    stw_le_p(&out->device_temperature, 25);

    *len_out = sizeof(*out);
    return CXL_MBOX_SUCCESS;
}

/*
 * GFD Component Management Command Set (CXL r4.0 Section 8.2.10.9.10), on
 * the FM Interface of a GFD
 */

/* CXL r4.0 Section 8.2.10.9.10.1: Identify GFD (Opcode 4900h) */
static CXLRetCode cmd_gfd_identify(const struct cxl_cmd *cmd,
                                   uint8_t *payload_in, size_t len_in,
                                   uint8_t *payload_out, size_t *len_out,
                                   CXLCCI *cci)
{
    struct {
        uint8_t num_dmps;
        uint8_t num_regions;
        uint16_t num_grpids;
        uint16_t add_policies;
        uint8_t qos_caps;
        uint8_t rsvd1;
        uint16_t release_policies;
        uint8_t sanitize_cfg_mask;
        uint8_t rsvd2;
        uint64_t total_dc;
        uint64_t region_blk_mask[CXL_GFD_MAX_REGIONS];
        uint64_t dmp_blk_mask[CXL_GFD_MAX_DMPS];
        uint64_t volatile_only;
        /* CXL r4.0 Table 8-353 has no field at 7Ch to 8Bh */
        uint8_t rsvd3[0x10];
        uint64_t persistent_only;
    } QEMU_PACKED *out = (void *)payload_out;
    QEMU_BUILD_BUG_ON(sizeof(*out) != 0x94);
    CXLGFD *gfd = CXL_GFD(cci->d);
    uint64_t vmem = 0, pmem = 0;
    int i;

    memset(out, 0, sizeof(*out));
    out->num_dmps = gfd->num_dmps;
    out->num_regions = gfd->num_regions;
    /*
     * Egress Port Congestion, which makes Get GFD QoS Status mandatory, and
     * Temporary Throughput Reduction: their controls are kept, and do
     * nothing
     */
    out->qos_caps = BIT(0) | BIT(1);
    stw_le_p(&out->num_grpids, gfd->num_grpids);
    /*
     * Free, Contiguous and Prescriptive. Enable Shared Access has no bit:
     * bit 3 "Must be 0" (Table 8-353).
     */
    stw_le_p(&out->add_policies, BIT(0) | BIT(1) | BIT(2));
    /* Tag-based and Prescriptive */
    stw_le_p(&out->release_policies, BIT(0) | BIT(1));
    /* Sanitize on Release may be configured on every region */
    out->sanitize_cfg_mask = MAKE_64BIT_MASK(0, gfd->num_regions);

    /*
     * The capacities are "in multiples of 256 MB": a count of 256 MB, as
     * the capacities of Identify Memory Device (Table 8-309) are
     */
    for (i = 0; i < gfd->num_dmps; i++) {
        if (cxl_gfd_dmp_flags(gfd, i) & BIT(CXL_DSMAS_FLAGS_NONVOLATILE)) {
            pmem += gfd->dmp_size;
        } else {
            vmem += gfd->dmp_size;
        }
        stq_le_p(&out->dmp_blk_mask[i], gfd->dmp_blk_mask);
    }
    /* A region has the block size of the DMP it lies in */
    for (i = 0; i < gfd->num_regions; i++) {
        stq_le_p(&out->region_blk_mask[i], gfd->dmp_blk_mask);
    }
    stq_le_p(&out->total_dc, (vmem + pmem) / CXL_GFD_CAPACITY_UNIT);
    stq_le_p(&out->volatile_only, vmem / CXL_GFD_CAPACITY_UNIT);
    stq_le_p(&out->persistent_only, pmem / CXL_GFD_CAPACITY_UNIT);

    *len_out = sizeof(*out);
    return CXL_MBOX_SUCCESS;
}

/*
 * CXL r4.0 Section 8.2.10.9.10.2: Get GFD Status (Opcode 4901h). The media
 * of a GFD is always ready. Its link, a GFD link, has no PCIe registers:
 * it is reported as the DSP above the GFD reports it (see
 * cxl_port_state_gfd_dsp()), up, in PBR mode, x16 at 64 GT/s, in L0.
 */
static CXLRetCode cmd_gfd_get_status(const struct cxl_cmd *cmd,
                                     uint8_t *payload_in, size_t len_in,
                                     uint8_t *payload_out, size_t *len_out,
                                     CXLCCI *cci)
{
    struct {
        uint8_t status;
        uint8_t link_mode;
        uint8_t max_link_width;
        uint8_t negotiated_link_width;
        uint8_t supported_link_speeds_vector;
        uint8_t max_link_speed;
        uint8_t current_link_speed;
        uint8_t ltssm_state;
        uint8_t first_lane_num;
        uint16_t link_state;
    } QEMU_PACKED *out = (void *)payload_out;
    QEMU_BUILD_BUG_ON(sizeof(*out) != 0xb);
    /* Table 8-354 */
    const uint8_t media_ready = 0x1 << 2;
    const uint8_t link_mode_pbr = 0x5;

    memset(out, 0, sizeof(*out));
    out->status = media_ready;
    out->link_mode = link_mode_pbr;
    out->max_link_width = QEMU_PCI_EXP_LNK_X16;
    out->negotiated_link_width = QEMU_PCI_EXP_LNK_X16;
    out->supported_link_speeds_vector = (1 << QEMU_PCI_EXP_LNK_64GT) - 1;
    out->max_link_speed = QEMU_PCI_EXP_LNK_64GT;
    out->current_link_speed = QEMU_PCI_EXP_LNK_64GT;
    out->ltssm_state = CXL_PORT_LTSSM_L0;

    *len_out = sizeof(*out);
    return CXL_MBOX_SUCCESS;
}

/*
 * The configuration of a DC Region or of a DMP of a GFD (CXL r4.0 Tables
 * 8-357 and 8-363), its decode length in units of 256 MB, as Decode
 * Lengths are given (Table 8-347)
 */
typedef struct CXLGFDConfigRaw {
    uint64_t base;
    uint64_t decode_len;
    uint64_t len;
    uint64_t blk_size;
    uint8_t flags;
    uint8_t dmp_index;      /* Reserved for a region */
    uint8_t rsvd1[2];
    uint8_t sanitize;
    uint8_t rsvd2[3];
} QEMU_PACKED CXLGFDConfigRaw;
QEMU_BUILD_BUG_ON(sizeof(CXLGFDConfigRaw) != 0x28);

/*
 * The length in bytes of the Decode Length @units, in units of 256 MB, or
 * 0 if it does not fit
 */
static uint64_t cxl_gfd_decode_len(uint64_t units)
{
    if (units > UINT64_MAX / CXL_GFD_CAPACITY_UNIT) {
        return 0;
    }

    return units * CXL_GFD_CAPACITY_UNIT;
}

/* Whether DPA ranges [@b1, @b1 + @l1) and [@b2, @b2 + @l2) overlap */
static bool cxl_gfd_ranges_overlap(uint64_t b1, uint64_t l1, uint64_t b2,
                                   uint64_t l2)
{
    return l1 && l2 && b1 < b2 + l2 && b2 < b1 + l1;
}

/* Whether capacity is assigned in the DPA range [@base, @base + @len) */
static bool cxl_gfd_range_in_use(const CXLGFD *gfd, uint64_t base,
                                 uint64_t len)
{
    uint32_t i;

    for (i = 0; i < gfd->nr_extents; i++) {
        if (cxl_gfd_ranges_overlap(base, len, gfd->ext[i].dpa,
                                   gfd->ext[i].len)) {
            return true;
        }
    }

    return false;
}

/* The tags of @gfd: those of its allocations that have one */
static uint32_t cxl_gfd_num_tags(const CXLGFD *gfd)
{
    static const uint8_t no_tag[0x10];
    uint32_t i, n = 0;

    for (i = 0; i < gfd->max_extents; i++) {
        if (gfd->alloc[i].valid &&
            memcmp(gfd->alloc[i].tag, no_tag, sizeof(no_tag))) {
            n++;
        }
    }

    return n;
}

/* Whether capacity is assigned in region @region of @gfd */
static bool cxl_gfd_region_in_use(const CXLGFD *gfd, int region)
{
    uint32_t i;

    for (i = 0; i < gfd->max_extents; i++) {
        if (gfd->alloc[i].valid && gfd->alloc[i].region == region) {
            return true;
        }
    }

    return false;
}

/*
 * CXL r4.0 Section 8.2.10.9.10.3: Get GFD DC Region Configuration (Opcode
 * 4902h). Region Count is the "Maximum number of region configurations to
 * return": as many are returned as there are from Starting Region Index
 * on, and fit the response, none for a count of 0, but the extent and tag
 * counts that follow the list. Decode Length is in units of 256 MB (see
 * cmd_gfd_get_dmp_config()).
 */
static CXLRetCode cmd_gfd_get_dc_region_config(const struct cxl_cmd *cmd,
                                               uint8_t *payload_in,
                                               size_t len_in,
                                               uint8_t *payload_out,
                                               size_t *len_out, CXLCCI *cci)
{
    struct {
        uint8_t rsvd[2];
        uint8_t count;
        uint8_t start;
    } QEMU_PACKED *in = (void *)payload_in;
    struct {
        uint8_t rsvd[2];
        uint8_t num_regions;
        uint8_t returned;
        CXLGFDConfigRaw regions[];
    } QEMU_PACKED *out = (void *)payload_out;
    struct {
        uint32_t extents_supported;
        uint32_t extents_available;
        uint32_t tags_supported;
        uint32_t tags_available;
    } QEMU_PACKED *counts;
    CXLGFD *gfd = CXL_GFD(cci->d);
    uint32_t tags = cxl_gfd_num_tags(gfd);
    int i, n;

    if (in->start >= gfd->num_regions) {
        return CXL_MBOX_INVALID_INPUT;
    }
    n = MIN(in->count, gfd->num_regions - in->start);
    /* As many as fit the response, with the counts */
    n = MIN(n, (cci->payload_max - sizeof(*out) - sizeof(*counts)) /
               sizeof(out->regions[0]));

    memset(out, 0, sizeof(*out) + n * sizeof(out->regions[0]));
    /* As Get Dynamic Capacity Configuration reports it (Table 8-346) */
    out->num_regions = gfd->num_regions;
    out->returned = n;
    for (i = 0; i < n; i++) {
        const CXLGFDRegion *r = &gfd->region[in->start + i];
        CXLGFDConfigRaw *e = &out->regions[i];

        stq_le_p(&e->base, r->base);
        stq_le_p(&e->decode_len, r->decode_len / CXL_GFD_CAPACITY_UNIT);
        stq_le_p(&e->len, r->len);
        stq_le_p(&e->blk_size, r->blk_size);
        e->flags = cxl_gfd_region_flags(gfd, in->start + i);
        e->sanitize = r->sanitize_on_release;
    }

    counts = (void *)&out->regions[n];
    stl_le_p(&counts->extents_supported, gfd->max_extents);
    stl_le_p(&counts->extents_available, gfd->max_extents - gfd->nr_extents);
    stl_le_p(&counts->tags_supported, gfd->max_tags);
    stl_le_p(&counts->tags_available, gfd->max_tags - MIN(tags, gfd->max_tags));

    *len_out = sizeof(*out) + n * sizeof(out->regions[0]) + sizeof(*counts);
    return CXL_MBOX_SUCCESS;
}

/*
 * CXL r4.0 Section 8.2.10.9.10.4: Set GFD DC Region Configuration (Opcode
 * 4903h)
 *
 * A region lies in one DMP: "A GFD decoder must not straddle DMP
 * boundaries", and "The DC Region's block size is determined by the
 * associated DMP's block size" (Section 7.7.2.3). Its base and decode
 * length are multiples of 256 MB, its length a multiple of its block size,
 * no more than its decode length (Table 8-347). Regions do not overlap. A
 * decode length and a length of 0 make the region unavailable.
 *
 * Every region may have its Sanitize on Release changed, as Identify GFD
 * reports. QEMU refuses to change a region with capacity assigned in it,
 * as Invalid Input.
 */
static CXLRetCode cmd_gfd_set_dc_region_config(const struct cxl_cmd *cmd,
                                               uint8_t *payload_in,
                                               size_t len_in,
                                               uint8_t *payload_out,
                                               size_t *len_out, CXLCCI *cci)
{
    struct {
        uint8_t region;
        uint8_t rsvd1[3];
        uint64_t blk_size;
        uint8_t sanitize;
        uint8_t rsvd2[3];
        uint64_t base;
        uint64_t decode_len;
        uint64_t len;
    } QEMU_PACKED *in = (void *)payload_in;
    QEMU_BUILD_BUG_ON(sizeof(*in) != 0x28);
    CXLGFD *gfd = CXL_GFD(cci->d);
    CXLGFDRegion r = {
        .base = ldq_le_p(&in->base),
        .decode_len = cxl_gfd_decode_len(ldq_le_p(&in->decode_len)),
        .len = ldq_le_p(&in->len),
        .blk_size = ldq_le_p(&in->blk_size),
        .sanitize_on_release = in->sanitize & BIT(0),
    };
    CXLGFDRegion old;
    int i, dmp;

    if (in->region >= gfd->num_regions ||
        cxl_gfd_region_in_use(gfd, in->region)) {
        return CXL_MBOX_INVALID_INPUT;
    }

    if (!ldq_le_p(&in->decode_len) && !r.len) {
        /* Unavailable for Dynamic Capacity */
        r.base = 0;
        r.blk_size = 0;
        gfd->region[in->region] = r;
        *len_out = 0;
        return CXL_MBOX_SUCCESS;
    }

    if (!r.decode_len || !r.len || r.len > r.decode_len ||
        r.base + r.decode_len < r.base ||
        !QEMU_IS_ALIGNED(r.base, CXL_GFD_CAPACITY_UNIT) ||
        !is_power_of_2(r.blk_size) ||
        !QEMU_IS_ALIGNED(r.base, r.blk_size) ||
        !QEMU_IS_ALIGNED(r.len, r.blk_size)) {
        return CXL_MBOX_INVALID_INPUT;
    }
    for (i = 0; i < gfd->num_regions; i++) {
        if (i != in->region &&
            cxl_gfd_ranges_overlap(r.base, r.decode_len,
                                   gfd->region[i].base,
                                   gfd->region[i].decode_len)) {
            return CXL_MBOX_INVALID_INPUT;
        }
    }

    old = gfd->region[in->region];
    gfd->region[in->region] = r;
    dmp = cxl_gfd_region_dmp(gfd, in->region);
    if (dmp < 0 || r.blk_size != gfd->dmp[dmp].blk_size) {
        gfd->region[in->region] = old;
        return CXL_MBOX_INVALID_INPUT;
    }

    *len_out = 0;
    return CXL_MBOX_SUCCESS;
}

/*
 * CXL r4.0 Section 8.2.10.9.10.6: Get GFD DMP Configuration (Opcode 4905h).
 * DMP Count is the "Maximum number of DMP configurations to return": as
 * many are returned as there are from Starting DMP Index on. It "should
 * be >0".
 */
static CXLRetCode cmd_gfd_get_dmp_config(const struct cxl_cmd *cmd,
                                         uint8_t *payload_in, size_t len_in,
                                         uint8_t *payload_out,
                                         size_t *len_out, CXLCCI *cci)
{
    struct {
        uint8_t rsvd[2];
        uint8_t count;
        uint8_t start;
    } QEMU_PACKED *in = (void *)payload_in;
    struct {
        uint8_t rsvd[2];
        uint8_t num_dmps;
        uint8_t returned;
        CXLGFDConfigRaw dmps[];
    } QEMU_PACKED *out = (void *)payload_out;
    CXLGFD *gfd = CXL_GFD(cci->d);
    int i, n;

    if (!in->count || in->start >= gfd->num_dmps) {
        return CXL_MBOX_INVALID_INPUT;
    }
    n = MIN(in->count, gfd->num_dmps - in->start);

    memset(out, 0, sizeof(*out) + n * sizeof(out->dmps[0]));
    /* "Number of Available DMPs", as Identify GFD reports it */
    out->num_dmps = gfd->num_dmps;
    out->returned = n;
    for (i = 0; i < n; i++) {
        const CXLGFDDMP *d = &gfd->dmp[in->start + i];
        CXLGFDConfigRaw *e = &out->dmps[i];

        stq_le_p(&e->base, d->base);
        stq_le_p(&e->decode_len, d->decode_len / CXL_GFD_CAPACITY_UNIT);
        stq_le_p(&e->len, d->len);
        stq_le_p(&e->blk_size, d->blk_size);
        e->flags = cxl_gfd_dmp_flags(gfd, in->start + i);
        e->dmp_index = in->start + i;
    }

    *len_out = sizeof(*out) + n * sizeof(out->dmps[0]);
    return CXL_MBOX_SUCCESS;
}

/*
 * Make the regions of @gfd that no longer lie in a DMP, with the block size
 * of that DMP (CXL r4.0 Section 7.7.2.3), unavailable
 */
static void cxl_gfd_drop_stray_regions(CXLGFD *gfd)
{
    int i, dmp;

    for (i = 0; i < gfd->num_regions; i++) {
        CXLGFDRegion *r = &gfd->region[i];

        dmp = cxl_gfd_region_dmp(gfd, i);
        if (dmp < 0 || r->blk_size != gfd->dmp[dmp].blk_size) {
            r->base = 0;
            r->decode_len = 0;
            r->len = 0;
            r->blk_size = 0;
        }
    }
}

/*
 * CXL r4.0 Section 8.2.10.9.10.7: Set GFD DMP Configuration (Opcode 4906h)
 *
 * Each DMP is checked against Section 7.7.2.3: its base and length are
 * multiples of 256 MB, and of its block size, which it supports. Its
 * length is that of its decode length, as Table 8-363 expects, and no
 * more than its media. DMPs do not overlap. The command "does not set the
 * media attributes", nor does QEMU let it set Sanitize on Release, which
 * is a property of regions. Each entry has a DMP Index, which must be that
 * of its place in the list, from Starting DMP Index on: the spec does not
 * say which wins if they differ.
 *
 * It "shall fail with Invalid Input when the device has any defined Memory
 * Groups active in the DMP's decoded DPA range": capacity assigned in the
 * range of the DMP, or in the range it would have. Regions that no longer
 * lie in a DMP with their block size become unavailable. The CDAT, which
 * describes the DMPs, is built again.
 */
static CXLRetCode cmd_gfd_set_dmp_config(const struct cxl_cmd *cmd,
                                         uint8_t *payload_in, size_t len_in,
                                         uint8_t *payload_out,
                                         size_t *len_out, CXLCCI *cci)
{
    struct {
        uint8_t rsvd[2];
        uint8_t count;
        uint8_t start;
        CXLGFDConfigRaw dmps[];
    } QEMU_PACKED *in = (void *)payload_in;
    CXLGFD *gfd = CXL_GFD(cci->d);
    CXLGFDDMP dmp[CXL_GFD_MAX_DMPS];
    int i, j;

    if (len_in < sizeof(*in)) {
        return CXL_MBOX_INVALID_PAYLOAD_LENGTH;
    }
    if (!in->count || in->start >= gfd->num_dmps ||
        in->count > gfd->num_dmps - in->start) {
        return CXL_MBOX_INVALID_INPUT;
    }
    if (len_in != sizeof(*in) + in->count * sizeof(in->dmps[0])) {
        return CXL_MBOX_INVALID_PAYLOAD_LENGTH;
    }

    memcpy(dmp, gfd->dmp, sizeof(dmp));
    for (i = 0; i < in->count; i++) {
        const CXLGFDConfigRaw *e = &in->dmps[i];
        CXLGFDDMP *d = &dmp[in->start + i];

        if (e->dmp_index != in->start + i) {
            return CXL_MBOX_INVALID_INPUT;
        }
        d->base = ldq_le_p(&e->base);
        d->decode_len = cxl_gfd_decode_len(ldq_le_p(&e->decode_len));
        d->len = ldq_le_p(&e->len);
        d->blk_size = ldq_le_p(&e->blk_size);
        if (!d->decode_len || d->len != d->decode_len ||
            d->len > gfd->dmp_size ||
            !is_power_of_2(d->blk_size) ||
            !(d->blk_size & gfd->dmp_blk_mask) ||
            !QEMU_IS_ALIGNED(d->base, CXL_GFD_CAPACITY_UNIT) ||
            !QEMU_IS_ALIGNED(d->base, d->blk_size) ||
            !QEMU_IS_ALIGNED(d->len, d->blk_size) ||
            d->base + d->len < d->base) {
            return CXL_MBOX_INVALID_INPUT;
        }
    }
    for (i = 0; i < gfd->num_dmps; i++) {
        for (j = i + 1; j < gfd->num_dmps; j++) {
            if (cxl_gfd_ranges_overlap(dmp[i].base, dmp[i].decode_len,
                                       dmp[j].base, dmp[j].decode_len)) {
                return CXL_MBOX_INVALID_INPUT;
            }
        }
    }
    for (i = in->start; i < in->start + in->count; i++) {
        if (memcmp(&dmp[i], &gfd->dmp[i], sizeof(dmp[i])) &&
            (cxl_gfd_range_in_use(gfd, gfd->dmp[i].base,
                                  gfd->dmp[i].decode_len) ||
             cxl_gfd_range_in_use(gfd, dmp[i].base, dmp[i].decode_len))) {
            return CXL_MBOX_INVALID_INPUT;
        }
    }

    if (memcmp(dmp, gfd->dmp, sizeof(dmp))) {
        memcpy(gfd->dmp, dmp, sizeof(dmp));
        cxl_gfd_drop_stray_regions(gfd);
        cxl_gfd_update_cdat(gfd);
    }

    *len_out = 0;
    return CXL_MBOX_SUCCESS;
}

/*
 * The response of Get GFD DC Region Extent Lists, GFD Dynamic Capacity Add
 * and GFD Dynamic Capacity Release (CXL r4.0 Tables 8-360, 8-366 and
 * 8-368): the extents of a Memory Group
 */
typedef struct CXLGFDExtentListRsp {
    uint16_t grpid;
    uint8_t rsvd1[2];
    uint32_t start;
    uint32_t returned;
    uint32_t total;
    uint32_t generation;
    uint8_t rsvd2[4];
    CXLDCExtentRaw extents[];
} QEMU_PACKED CXLGFDExtentListRsp;
QEMU_BUILD_BUG_ON(sizeof(CXLGFDExtentListRsp) != 0x18);

/*
 * The request of GFD Dynamic Capacity Add and GFD Dynamic Capacity Release
 * (CXL r4.0 Tables 8-365 and 8-367): its Extent Count is at 1Ch, whatever
 * the policy, as Max Response Extent List Size follows at 20h
 */
typedef struct CXLGFDDCChangeReq {
    uint16_t grpid;
    uint8_t policy;         /* Release: its Flags */
    uint8_t region;         /* Reserved for Release */
    uint64_t len;
    uint8_t tag[0x10];
    uint32_t extent_count;
    uint32_t max_rsp_extents;
    CXLDCExtentRaw extents[];
} QEMU_PACKED CXLGFDDCChangeReq;
QEMU_BUILD_BUG_ON(sizeof(CXLGFDDCChangeReq) != 0x24);

static const uint8_t cxl_gfd_no_tag[0x10];

/* The allocation of @gfd with tag @tag, if it is no tag of 0s, or -1 */
static int cxl_gfd_find_tag(const CXLGFD *gfd, const uint8_t *tag)
{
    uint32_t i;

    if (!memcmp(tag, cxl_gfd_no_tag, sizeof(cxl_gfd_no_tag))) {
        return -1;
    }
    for (i = 0; i < gfd->max_extents; i++) {
        if (gfd->alloc[i].valid &&
            !memcmp(gfd->alloc[i].tag, tag, sizeof(gfd->alloc[i].tag))) {
            return i;
        }
    }

    return -1;
}

/* Whether region @region of @gfd is Sharable */
static bool cxl_gfd_region_sharable(const CXLGFD *gfd, int region)
{
    return cxl_gfd_region_flags(gfd, region) & BIT(CXL_DSMAS_FLAGS_SHARABLE);
}

/*
 * The Shared Extent Sequence of extent @e of @gfd (CXL r4.0 Table 8-230):
 * "For extents that describe non-shareable regions, this field shall be
 * 0". In a Sharable region, it is the place of the extent, in DPA order,
 * among those of its allocation, the capacity that hosts share with its
 * tag, so that "the same offsets reach the same data accessed by all
 * hosts".
 */
static uint16_t cxl_gfd_shared_seq(const CXLGFD *gfd, uint32_t e)
{
    uint32_t i, seq = 0;

    if (!cxl_gfd_region_sharable(gfd, gfd->alloc[gfd->ext[e].alloc].region)) {
        return 0;
    }
    for (i = 0; i < e; i++) {
        if (gfd->ext[i].alloc == gfd->ext[e].alloc) {
            seq++;
        }
    }

    return seq;
}

/* Whether extent @e of @gfd is in Memory Group @grpid */
static bool cxl_gfd_extent_in_group(const CXLGFD *gfd, uint32_t e,
                                    uint16_t grpid)
{
    return gfd->alloc[gfd->ext[e].alloc].groups & BIT(grpid);
}

/*
 * Put the extents of Memory Group @grpid of @gfd in @out, from @start on,
 * no more than @max of them, nor more than fit the response of @cci
 */
static void cxl_gfd_extent_list(CXLGFD *gfd, CXLCCI *cci, uint16_t grpid,
                                uint32_t start, uint32_t max,
                                CXLGFDExtentListRsp *out, size_t *len_out)
{
    uint32_t i, n = 0, total = 0;

    max = MIN(max, (cci->payload_max - sizeof(*out)) /
                   sizeof(out->extents[0]));
    memset(out, 0, sizeof(*out));
    for (i = 0; i < gfd->nr_extents; i++) {
        CXLDCExtentRaw *raw = &out->extents[n];

        if (!cxl_gfd_extent_in_group(gfd, i, grpid)) {
            continue;
        }
        if (total++ < start || n == max) {
            continue;
        }
        memset(raw, 0, sizeof(*raw));
        stq_le_p(&raw->start_dpa, gfd->ext[i].dpa);
        stq_le_p(&raw->len, gfd->ext[i].len);
        memcpy(raw->tag, gfd->alloc[gfd->ext[i].alloc].tag, sizeof(raw->tag));
        stw_le_p(&raw->shared_seq, cxl_gfd_shared_seq(gfd, i));
        n++;
    }

    stw_le_p(&out->grpid, grpid);
    stl_le_p(&out->start, start);
    stl_le_p(&out->returned, n);
    stl_le_p(&out->total, total);
    stl_le_p(&out->generation, gfd->grp_gen[grpid]);
    *len_out = sizeof(*out) + n * sizeof(out->extents[0]);
}

/* The extents in Memory Group @grpid of @gfd */
static uint32_t cxl_gfd_group_extents(const CXLGFD *gfd, uint16_t grpid)
{
    uint32_t i, n = 0;

    for (i = 0; i < gfd->nr_extents; i++) {
        n += cxl_gfd_extent_in_group(gfd, i, grpid);
    }

    return n;
}

/*
 * CXL r4.0 Section 8.2.10.9.10.5: Get GFD DC Region Extent Lists (Opcode
 * 4904h): the extents of a Memory Group, from Starting Extent Index on, up
 * to Extent Count, 0 for the counts only, and to what fits the response
 */
static CXLRetCode cmd_gfd_get_dc_region_ext_lists(const struct cxl_cmd *cmd,
                                                  uint8_t *payload_in,
                                                  size_t len_in,
                                                  uint8_t *payload_out,
                                                  size_t *len_out,
                                                  CXLCCI *cci)
{
    struct {
        uint16_t grpid;
        uint8_t rsvd[2];
        uint32_t count;
        uint32_t start;
    } QEMU_PACKED *in = (void *)payload_in;
    QEMU_BUILD_BUG_ON(sizeof(*in) != 0xc);
    CXLGFD *gfd = CXL_GFD(cci->d);
    uint16_t grpid = lduw_le_p(&in->grpid);
    uint32_t start = ldl_le_p(&in->start);

    if (grpid >= gfd->num_grpids ||
        start > cxl_gfd_group_extents(gfd, grpid)) {
        return CXL_MBOX_INVALID_INPUT;
    }
    /*
     * "This command shall fail with Invalid Input if proxied from a host
     * with no access rights to the specified Memory Group": one whose SAT
     * entry, that of the PID it comes from, does not give it access
     */
    if (cci->pbr_host_interface &&
        !(gfd->sat[cxl_pbr_cci_requester(cci) & CXL_PBR_PID_MASK] &
          BIT(grpid))) {
        return CXL_MBOX_INVALID_INPUT;
    }

    cxl_gfd_extent_list(gfd, cci, grpid, start, ldl_le_p(&in->count),
                        (void *)payload_out, len_out);
    return CXL_MBOX_SUCCESS;
}

/*
 * Extents of a GFD being changed by GFD Dynamic Capacity Add or Release, a
 * copy of those of the GFD, which they replace if the command succeeds, so
 * that the GFD is left unchanged if it fails, as "These requests are 'All
 * or Nothing' in nature" (CXL r4.0 Section 8.2.10.9.10.8)
 */
typedef struct CXLGFDExtents {
    CXLGFDExtent *ext;
    uint32_t nr;
    uint32_t max;
} CXLGFDExtents;

static void cxl_gfd_extents_get(const CXLGFD *gfd, CXLGFDExtents *e)
{
    e->ext = g_memdup2(gfd->ext, gfd->max_extents * sizeof(*gfd->ext));
    e->nr = gfd->nr_extents;
    e->max = gfd->max_extents;
}

static void cxl_gfd_extents_commit(CXLGFD *gfd, CXLGFDExtents *e)
{
    memcpy(gfd->ext, e->ext, gfd->max_extents * sizeof(*gfd->ext));
    gfd->nr_extents = e->nr;
}

/*
 * Add the extent [@dpa, @dpa + @len) of allocation @alloc to @e, in DPA
 * order. False if @e is full: the GFD would "exceed its extent tracking
 * ability".
 */
static bool cxl_gfd_extents_add(CXLGFDExtents *e, uint64_t dpa, uint64_t len,
                                uint32_t alloc)
{
    uint32_t i;

    if (e->nr == e->max) {
        return false;
    }
    for (i = e->nr; i > 0 && e->ext[i - 1].dpa > dpa; i--) {
        e->ext[i] = e->ext[i - 1];
    }
    e->ext[i] = (CXLGFDExtent) { .dpa = dpa, .len = len, .alloc = alloc };
    e->nr++;

    return true;
}

/*
 * The first free DPA range of @e at or after @dpa, and before @end: its
 * base, returned, and its length in *@len, 0 if there is none
 */
static uint64_t cxl_gfd_extents_free(const CXLGFDExtents *e, uint64_t dpa,
                                     uint64_t end, uint64_t *len)
{
    uint32_t i;

    for (i = 0; i < e->nr && dpa < end; i++) {
        const CXLGFDExtent *x = &e->ext[i];

        if (x->dpa + x->len <= dpa) {
            continue;
        }
        if (x->dpa > dpa) {
            break;
        }
        dpa = x->dpa + x->len;
    }
    if (dpa >= end) {
        *len = 0;
        return end;
    }
    *len = (i < e->nr ? MIN(e->ext[i].dpa, end) : end) - dpa;

    return dpa;
}

/* The capacity of @e in the DPA range [@base, @base + @len) */
static uint64_t cxl_gfd_extents_capacity(const CXLGFDExtents *e,
                                         uint64_t base, uint64_t len)
{
    uint64_t sum = 0;
    uint32_t i;

    for (i = 0; i < e->nr; i++) {
        if (e->ext[i].dpa >= base && e->ext[i].dpa < base + len) {
            sum += e->ext[i].len;
        }
    }

    return sum;
}

/* The region of @gfd that the DPA range [@dpa, @dpa + @len) lies in, or -1 */
static int cxl_gfd_dpa_region(const CXLGFD *gfd, uint64_t dpa, uint64_t len)
{
    int i;

    for (i = 0; i < gfd->num_regions; i++) {
        const CXLGFDRegion *r = &gfd->region[i];

        if (r->len && dpa >= r->base && len <= r->len &&
            dpa - r->base <= r->len - len) {
            return i;
        }
    }

    return -1;
}

/*
 * A free allocation of @gfd. There is one if an extent is free, as an
 * allocation has extents. Otherwise max_extents, which no extent will be
 * added with.
 */
static uint32_t cxl_gfd_new_alloc(const CXLGFD *gfd)
{
    uint32_t i;

    for (i = 0; i < gfd->max_extents; i++) {
        if (!gfd->alloc[i].valid) {
            break;
        }
    }

    return i;
}

/*
 * Select the capacity of a Free or Contiguous GFD Dynamic Capacity Add of
 * @len bytes in region @region, which is that many blocks, in @e, as
 * extents of allocation @alloc: the first free blocks of the region, or
 * the first free range of blocks of the region long enough
 */
static CXLRetCode cxl_gfd_select(const CXLGFD *gfd, CXLGFDExtents *e,
                                 int region, uint64_t len, bool contiguous,
                                 uint32_t alloc)
{
    const CXLGFDRegion *r = &gfd->region[region];
    uint64_t dpa = r->base, end = r->base + r->len, free_len;

    while (len) {
        dpa = cxl_gfd_extents_free(e, dpa, end, &free_len);
        if (!free_len) {
            return CXL_MBOX_RESOURCES_EXHAUSTED;
        }
        if (contiguous && free_len < len) {
            dpa += free_len;
            continue;
        }
        free_len = MIN(free_len, len);
        if (!cxl_gfd_extents_add(e, dpa, free_len, alloc)) {
            return CXL_MBOX_RESOURCES_EXHAUSTED;
        }
        dpa += free_len;
        len -= free_len;
    }

    return CXL_MBOX_SUCCESS;
}

/*
 * Check the extents of a Prescriptive GFD Dynamic Capacity Add, and add
 * them to @e, as extents of allocation @alloc. They must all lie in one
 * region, whose number is returned in *@region, and be blocks of it, free,
 * with the same tag, the tag of the capacity added, returned in *@tag.
 * Invalid Extent List otherwise.
 */
static CXLRetCode cxl_gfd_prescribe(const CXLGFD *gfd, CXLGFDExtents *e,
                                    const CXLGFDDCChangeReq *in, uint32_t n,
                                    uint32_t alloc, int *region,
                                    const uint8_t **tag)
{
    const CXLGFDRegion *r;
    uint32_t i;

    *region = -1;
    for (i = 0; i < n; i++) {
        const CXLDCExtentRaw *x = &in->extents[i];
        uint64_t dpa = ldq_le_p(&x->start_dpa);
        uint64_t len = ldq_le_p(&x->len);
        uint64_t free_len;

        if (!i) {
            *region = cxl_gfd_dpa_region(gfd, dpa, len);
            *tag = x->tag;
            if (*region < 0) {
                return CXL_MBOX_INVALID_EXTENT_LIST;
            }
        }
        r = &gfd->region[*region];
        if (!len || cxl_gfd_dpa_region(gfd, dpa, len) != *region ||
            !QEMU_IS_ALIGNED(dpa, r->blk_size) ||
            !QEMU_IS_ALIGNED(len, r->blk_size) ||
            memcmp(x->tag, *tag, sizeof(x->tag))) {
            return CXL_MBOX_INVALID_EXTENT_LIST;
        }
        /* Free, with the extents before it */
        if (cxl_gfd_extents_free(e, dpa, dpa + len, &free_len) != dpa ||
            free_len != len) {
            return CXL_MBOX_INVALID_EXTENT_LIST;
        }
        if (!cxl_gfd_extents_add(e, dpa, len, alloc)) {
            return CXL_MBOX_RESOURCES_EXHAUSTED;
        }
    }

    return CXL_MBOX_SUCCESS;
}

/* GFD Dynamic Capacity Add Selection Policies, CXL r4.0 Table 8-365 */
#define CXL_GFD_ADD_FREE            0x0
#define CXL_GFD_ADD_CONTIGUOUS      0x1
#define CXL_GFD_ADD_PRESCRIPTIVE    0x2
#define CXL_GFD_ADD_SHARED_ACCESS   0x3
#define CXL_GFD_ADD_POLICY_MASK     0xf

/*
 * Enable Shared Access, for GFD Dynamic Capacity Add: let Memory Group
 * @grpid of @gfd access the capacity with tag @tag, through region
 * @region, which must be Sharable. The capacity must be in a Sharable
 * region, and not accessed by the group yet (CXL r4.0 Section
 * 8.2.10.9.10.8). The DPAs of the capacity do not change: it is shared, in
 * the region it is in, which may not be @region, as when capacity written
 * in a Sharable region is shared through another, in the example of that
 * section. There, the other region is read-only; no region is in QEMU, as
 * a region has the attributes of its DMP (Section 8.2.10.9.10.6).
 */
static CXLRetCode cxl_gfd_enable_shared_access(CXLGFD *gfd, uint16_t grpid,
                                               int region,
                                               const uint8_t *tag)
{
    int a = cxl_gfd_find_tag(gfd, tag);

    if (region >= gfd->num_regions || !gfd->region[region].len ||
        !cxl_gfd_region_sharable(gfd, region) || a < 0 ||
        !cxl_gfd_region_sharable(gfd, gfd->alloc[a].region) ||
        gfd->alloc[a].groups & BIT(grpid)) {
        return CXL_MBOX_INVALID_INPUT;
    }

    gfd->alloc[a].groups |= BIT(grpid);
    gfd->grp_gen[grpid]++;

    return CXL_MBOX_SUCCESS;
}

/*
 * CXL r4.0 Section 8.2.10.9.10.8: GFD Dynamic Capacity Add (Opcode 4907h)
 *
 * The capacity is added as a new allocation, in one region, accessed by
 * the Memory Group, whatever the policy:
 * - Free: the first free blocks of the region, as several extents if
 *   need be;
 * - Contiguous: the first free range of blocks of the region long enough,
 *   as one extent;
 * - Prescriptive: the extents of the request, in one region, whose Region
 *   Number, Length and Tag are reserved for this policy. The capacity has
 *   the tag of its extents, which must all have the same: the spec does
 *   not say which, if any, it has;
 * - Enable Shared Access, for which Length is reserved: the group accesses
 *   the capacity with the tag of the request too (see
 *   cxl_gfd_enable_shared_access()).
 * The fields that a policy reserves are ignored. A tag of 0s is no tag:
 * capacity without one cannot be named by its tag. "Within sharable
 * regions ... this field is required" (Table 8-230), so capacity added to
 * a Sharable region without a tag is Invalid Input, or an Invalid Extent
 * List if prescribed. A tag names one allocation, so a tag in use is
 * Invalid Input.
 *
 * The response lists the extents of the group, up to Max Response Extent
 * List Size and to what fits the response.
 */
static CXLRetCode cmd_gfd_dc_add(const struct cxl_cmd *cmd,
                                 uint8_t *payload_in, size_t len_in,
                                 uint8_t *payload_out, size_t *len_out,
                                 CXLCCI *cci)
{
    CXLGFDDCChangeReq *in = (void *)payload_in;
    CXLGFD *gfd = CXL_GFD(cci->d);
    g_autofree CXLGFDExtent *ext = NULL;
    const uint8_t *tag;
    CXLGFDExtents e;
    CXLGFDAlloc *a;
    CXLRetCode ret;
    uint16_t grpid;
    uint8_t policy;
    uint32_t alloc;
    uint64_t len;
    uint32_t n;
    int region;

    /* Of variable length: no shorter than the request before its list */
    if (len_in < sizeof(*in)) {
        return CXL_MBOX_INVALID_PAYLOAD_LENGTH;
    }
    grpid = lduw_le_p(&in->grpid);
    policy = in->policy & CXL_GFD_ADD_POLICY_MASK;
    len = ldq_le_p(&in->len);
    n = ldl_le_p(&in->extent_count);
    tag = in->tag;
    if (grpid >= gfd->num_grpids) {
        return CXL_MBOX_INVALID_INPUT;
    }

    alloc = cxl_gfd_new_alloc(gfd);
    cxl_gfd_extents_get(gfd, &e);
    ext = e.ext;

    switch (policy) {
    case CXL_GFD_ADD_FREE:
    case CXL_GFD_ADD_CONTIGUOUS:
        if (len_in != sizeof(*in)) {
            return CXL_MBOX_INVALID_PAYLOAD_LENGTH;
        }
        region = in->region;
        if (region >= gfd->num_regions || !gfd->region[region].len ||
            !len || !QEMU_IS_ALIGNED(len, gfd->region[region].blk_size)) {
            return CXL_MBOX_INVALID_INPUT;
        }
        if (cxl_gfd_find_tag(gfd, tag) >= 0 ||
            (cxl_gfd_region_sharable(gfd, region) &&
             !memcmp(tag, cxl_gfd_no_tag, sizeof(cxl_gfd_no_tag)))) {
            return CXL_MBOX_INVALID_INPUT;
        }
        if (len > gfd->region[region].decode_len -
            cxl_gfd_extents_capacity(&e, gfd->region[region].base,
                                     gfd->region[region].decode_len)) {
            return CXL_MBOX_RESOURCES_EXHAUSTED;
        }
        ret = cxl_gfd_select(gfd, &e, region, len,
                             policy == CXL_GFD_ADD_CONTIGUOUS, alloc);
        break;
    case CXL_GFD_ADD_PRESCRIPTIVE:
        if (!n || n > gfd->max_extents ||
            len_in != sizeof(*in) + n * sizeof(in->extents[0])) {
            return CXL_MBOX_INVALID_EXTENT_LIST;
        }
        ret = cxl_gfd_prescribe(gfd, &e, in, n, alloc, &region, &tag);
        if (ret == CXL_MBOX_SUCCESS &&
            (cxl_gfd_find_tag(gfd, tag) >= 0 ||
             (cxl_gfd_region_sharable(gfd, region) &&
              !memcmp(tag, cxl_gfd_no_tag, sizeof(cxl_gfd_no_tag))))) {
            ret = CXL_MBOX_INVALID_EXTENT_LIST;
        }
        /* No more than the decode length of the region */
        if (ret == CXL_MBOX_SUCCESS &&
            cxl_gfd_extents_capacity(&e, gfd->region[region].base,
                                     gfd->region[region].decode_len) >
            gfd->region[region].decode_len) {
            ret = CXL_MBOX_RESOURCES_EXHAUSTED;
        }
        break;
    case CXL_GFD_ADD_SHARED_ACCESS:
        if (len_in != sizeof(*in)) {
            return CXL_MBOX_INVALID_PAYLOAD_LENGTH;
        }
        ret = cxl_gfd_enable_shared_access(gfd, grpid, in->region, tag);
        if (ret != CXL_MBOX_SUCCESS) {
            return ret;
        }
        cxl_gfd_extent_list(gfd, cci, grpid, 0,
                            ldl_le_p(&in->max_rsp_extents),
                            (void *)payload_out, len_out);
        return CXL_MBOX_SUCCESS;
    default:
        return CXL_MBOX_INVALID_INPUT;
    }
    if (ret != CXL_MBOX_SUCCESS) {
        return ret;
    }
    /* No allocation is free if all the extents are used */
    if (alloc == gfd->max_extents ||
        (memcmp(tag, cxl_gfd_no_tag, sizeof(cxl_gfd_no_tag)) &&
         cxl_gfd_num_tags(gfd) >= gfd->max_tags)) {
        return CXL_MBOX_RESOURCES_EXHAUSTED;
    }

    a = &gfd->alloc[alloc];
    *a = (CXLGFDAlloc) {
        .valid = true,
        .region = region,
        .groups = BIT(grpid),
    };
    memcpy(a->tag, tag, sizeof(a->tag));
    cxl_gfd_extents_commit(gfd, &e);
    gfd->grp_gen[grpid]++;
    if (memcmp(tag, cxl_gfd_no_tag, sizeof(cxl_gfd_no_tag))) {
        gfd->tags_gen++;
    }

    cxl_gfd_extent_list(gfd, cci, grpid, 0, ldl_le_p(&in->max_rsp_extents),
                        (void *)payload_out, len_out);
    return CXL_MBOX_SUCCESS;
}

/*
 * Remove the DPA range [@dpa, @dpa + @len) from the extents of @e, which
 * may split one of them in two. False if @e is full then.
 */
static bool cxl_gfd_extents_remove(CXLGFDExtents *e, uint64_t dpa,
                                   uint64_t len)
{
    uint64_t end = dpa + len;
    uint32_t i = 0;

    while (i < e->nr) {
        CXLGFDExtent x = e->ext[i];
        uint64_t x_end = x.dpa + x.len;

        if (x_end <= dpa || x.dpa >= end) {
            i++;
            continue;
        }
        /* Remove it, and add back what is outside the range */
        memmove(&e->ext[i], &e->ext[i + 1], (e->nr - i - 1) * sizeof(x));
        e->nr--;
        if (x.dpa < dpa && !cxl_gfd_extents_add(e, x.dpa, dpa - x.dpa,
                                                x.alloc)) {
            return false;
        }
        if (x_end > end && !cxl_gfd_extents_add(e, end, x_end - end,
                                                x.alloc)) {
            return false;
        }
    }

    return true;
}

/* Remove the extents of allocation @alloc from @e */
static void cxl_gfd_extents_remove_alloc(CXLGFDExtents *e, uint32_t alloc)
{
    uint32_t i, n = 0;

    for (i = 0; i < e->nr; i++) {
        if (e->ext[i].alloc != alloc) {
            e->ext[n++] = e->ext[i];
        }
    }
    e->nr = n;
}

/* The capacity of allocation @alloc in @e */
static uint64_t cxl_gfd_extents_alloc_size(const CXLGFDExtents *e,
                                           uint32_t alloc)
{
    uint64_t sum = 0;
    uint32_t i;

    for (i = 0; i < e->nr; i++) {
        if (e->ext[i].alloc == alloc) {
            sum += e->ext[i].len;
        }
    }

    return sum;
}

/*
 * Free the allocations of @gfd that no Memory Group accesses and the FM
 * holds no reference on, and those left with no extent in @e, before @e
 * is committed: "the tagged capacity will be sanitized (if appropriate)
 * and freed, at which point the tag no longer exists and the capacity is
 * available for future use" (CXL r4.0 Section 8.2.10.9.10.8). A GFD has
 * no data to sanitize.
 */
static void cxl_gfd_free_allocs(CXLGFD *gfd, CXLGFDExtents *e)
{
    uint32_t i;

    for (i = 0; i < gfd->max_extents; i++) {
        CXLGFDAlloc *a = &gfd->alloc[i];

        if (!a->valid ||
            ((a->groups || a->fm_ref) && cxl_gfd_extents_alloc_size(e, i))) {
            continue;
        }
        cxl_gfd_extents_remove_alloc(e, i);
        if (memcmp(a->tag, cxl_gfd_no_tag, sizeof(a->tag))) {
            gfd->tags_gen++;
        }
        memset(a, 0, sizeof(*a));
    }
}

/*
 * Whether Memory Group @grpid of @gfd is in use: "If the Memory Group has
 * no remaining capacity, and no enabled RPIDs, the associated GrpID is
 * automatically reclaimed to the 'unused' list by the GFD" (CXL r4.0
 * Section 8.2.10.9.10.9)
 */
static bool cxl_gfd_group_in_use(const CXLGFD *gfd, uint16_t grpid)
{
    int i;

    if (cxl_gfd_group_extents(gfd, grpid)) {
        return true;
    }
    for (i = 0; i < CXL_GFD_SAT_ENTRIES; i++) {
        if (gfd->sat[i] & BIT(grpid)) {
            return true;
        }
    }

    return false;
}

/* Reclaim Memory Group @grpid of @gfd if it is unused: it is new again */
static void cxl_gfd_reclaim_group(CXLGFD *gfd, uint16_t grpid)
{
    if (!cxl_gfd_group_in_use(gfd, grpid)) {
        gfd->grp_gen[grpid] = 0;
    }
}

/*
 * Release, for GFD Dynamic Capacity Release with the Tag-based policy,
 * @len bytes of the capacity with tag @tag from Memory Group @grpid of
 * @gfd, in @e. The spec does not say what Length means for tagged capacity
 * that "should be reclaimed all at once": the length of the capacity
 * removes it from the group; less removes as much of it, its last blocks
 * in DPA order, if no other group accesses it; more is Resources
 * Exhausted, "the length of the removed capacity exceeds the total
 * assigned capacity ... for the specified tag".
 */
static CXLRetCode cxl_gfd_release_tag(CXLGFD *gfd, CXLGFDExtents *e,
                                      uint16_t grpid, const uint8_t *tag,
                                      uint64_t len)
{
    int a = cxl_gfd_find_tag(gfd, tag);
    uint64_t size;
    uint32_t i;

    if (a < 0 || !(gfd->alloc[a].groups & BIT(grpid)) || !len ||
        !QEMU_IS_ALIGNED(len,
                         gfd->region[gfd->alloc[a].region].blk_size)) {
        return CXL_MBOX_INVALID_INPUT;
    }
    size = cxl_gfd_extents_alloc_size(e, a);
    if (len > size) {
        return CXL_MBOX_RESOURCES_EXHAUSTED;
    }
    if (len == size) {
        gfd->alloc[a].groups &= ~BIT(grpid);
        return CXL_MBOX_SUCCESS;
    }
    if (gfd->alloc[a].groups != BIT(grpid)) {
        return CXL_MBOX_INVALID_INPUT;
    }

    for (i = e->nr; i-- > 0 && len;) {
        CXLGFDExtent *x = &e->ext[i];

        if (x->alloc != a) {
            continue;
        }
        if (x->len > len) {
            x->len -= len;
            break;
        }
        len -= x->len;
        memmove(x, x + 1, (e->nr - i - 1) * sizeof(*x));
        e->nr--;
    }

    return CXL_MBOX_SUCCESS;
}

/*
 * Release, for GFD Dynamic Capacity Release with the Prescriptive policy,
 * the extents of the request @in, @n of them, from Memory Group @grpid of
 * @gfd, in @e. Each must be blocks of a region, all accessed by the group,
 * none of "sharable, tagged capacity", or the request has an Invalid
 * Extent List.
 */
static CXLRetCode cxl_gfd_release_extents(CXLGFD *gfd, CXLGFDExtents *e,
                                          uint16_t grpid,
                                          const CXLGFDDCChangeReq *in,
                                          uint32_t n)
{
    uint32_t i, j;

    for (i = 0; i < n; i++) {
        uint64_t dpa = ldq_le_p(&in->extents[i].start_dpa);
        uint64_t len = ldq_le_p(&in->extents[i].len);
        uint64_t covered = dpa;
        int region = cxl_gfd_dpa_region(gfd, dpa, len);

        if (!len || region < 0 ||
            !QEMU_IS_ALIGNED(dpa, gfd->region[region].blk_size) ||
            !QEMU_IS_ALIGNED(len, gfd->region[region].blk_size)) {
            return CXL_MBOX_INVALID_EXTENT_LIST;
        }
        /* The extents of the group cover the range, in DPA order */
        for (j = 0; j < e->nr && covered < dpa + len; j++) {
            const CXLGFDExtent *x = &e->ext[j];
            const CXLGFDAlloc *a = &gfd->alloc[x->alloc];

            if (x->dpa + x->len <= covered) {
                continue;
            }
            if (x->dpa > covered || !(a->groups & BIT(grpid))) {
                break;
            }
            if (cxl_gfd_region_sharable(gfd, a->region) &&
                memcmp(a->tag, cxl_gfd_no_tag, sizeof(a->tag))) {
                return CXL_MBOX_INVALID_EXTENT_LIST;
            }
            covered = x->dpa + x->len;
        }
        if (covered < dpa + len) {
            return CXL_MBOX_INVALID_EXTENT_LIST;
        }
        if (!cxl_gfd_extents_remove(e, dpa, len)) {
            return CXL_MBOX_RESOURCES_EXHAUSTED;
        }
    }

    return CXL_MBOX_SUCCESS;
}

/* GFD Dynamic Capacity Release Removal Policies, CXL r4.0 Table 8-367 */
#define CXL_GFD_RELEASE_TAG             0x0
#define CXL_GFD_RELEASE_PRESCRIPTIVE    0x1
#define CXL_GFD_RELEASE_POLICY_MASK     0xf

/*
 * CXL r4.0 Section 8.2.10.9.10.9: GFD Dynamic Capacity Release (Opcode
 * 4908h)
 *
 * - Tag-based: the capacity with the tag of the request is released from
 *   the Memory Group (see cxl_gfd_release_tag());
 * - Prescriptive: the extents of the request, whose Length and Tag are
 *   reserved for this policy, and ignored.
 * Capacity that no group accesses any more, and that the FM holds no
 * reference on, is freed. Sanitize on Release is supported, and has
 * nothing to do: a GFD has no data. The response lists the extents left
 * in the group, up to Max Response Extent List Size and to what fits the
 * response. A group with no capacity left and no RPID given access to it
 * is reclaimed: its Extent List Generation Number is 0 again.
 */
static CXLRetCode cmd_gfd_dc_release(const struct cxl_cmd *cmd,
                                     uint8_t *payload_in, size_t len_in,
                                     uint8_t *payload_out, size_t *len_out,
                                     CXLCCI *cci)
{
    CXLGFDDCChangeReq *in = (void *)payload_in;
    CXLGFD *gfd = CXL_GFD(cci->d);
    g_autofree CXLGFDExtent *ext = NULL;
    g_autofree CXLGFDAlloc *alloc = NULL;
    CXLGFDExtents e;
    CXLRetCode ret;
    uint16_t grpid;
    uint32_t n;

    /* Of variable length: no shorter than the request before its list */
    if (len_in < sizeof(*in)) {
        return CXL_MBOX_INVALID_PAYLOAD_LENGTH;
    }
    grpid = lduw_le_p(&in->grpid);
    n = ldl_le_p(&in->extent_count);
    if (grpid >= gfd->num_grpids) {
        return CXL_MBOX_INVALID_INPUT;
    }

    /* The allocations are changed too, and restored if it fails */
    alloc = g_memdup2(gfd->alloc, gfd->max_extents * sizeof(*gfd->alloc));
    cxl_gfd_extents_get(gfd, &e);
    ext = e.ext;

    switch (in->policy & CXL_GFD_RELEASE_POLICY_MASK) {
    case CXL_GFD_RELEASE_TAG:
        if (len_in != sizeof(*in)) {
            return CXL_MBOX_INVALID_PAYLOAD_LENGTH;
        }
        ret = cxl_gfd_release_tag(gfd, &e, grpid, in->tag,
                                  ldq_le_p(&in->len));
        break;
    case CXL_GFD_RELEASE_PRESCRIPTIVE:
        if (!n || n > gfd->max_extents ||
            len_in != sizeof(*in) + n * sizeof(in->extents[0])) {
            return CXL_MBOX_INVALID_EXTENT_LIST;
        }
        ret = cxl_gfd_release_extents(gfd, &e, grpid, in, n);
        break;
    default:
        return CXL_MBOX_INVALID_INPUT;
    }
    if (ret != CXL_MBOX_SUCCESS) {
        memcpy(gfd->alloc, alloc, gfd->max_extents * sizeof(*gfd->alloc));
        return ret;
    }

    cxl_gfd_free_allocs(gfd, &e);
    cxl_gfd_extents_commit(gfd, &e);
    gfd->grp_gen[grpid]++;

    cxl_gfd_extent_list(gfd, cci, grpid, 0, ldl_le_p(&in->max_rsp_extents),
                        (void *)payload_out, len_out);
    cxl_gfd_reclaim_group(gfd, grpid);
    return CXL_MBOX_SUCCESS;
}

/*
 * The allocation of @gfd with tag @tag, if it is "an existing sharable
 * tag": in a Sharable region. Otherwise -1.
 */
static int cxl_gfd_find_sharable_tag(const CXLGFD *gfd, const uint8_t *tag)
{
    int a = cxl_gfd_find_tag(gfd, tag);

    if (a < 0 || !cxl_gfd_region_sharable(gfd, gfd->alloc[a].region)) {
        return -1;
    }

    return a;
}

/*
 * CXL r4.0 Section 8.2.10.9.10.10: GFD Dynamic Capacity Add Reference
 * (Opcode 4909h): the capacity is not freed while the FM holds it, even
 * if no Memory Group accesses it
 */
static CXLRetCode cmd_gfd_dc_add_reference(const struct cxl_cmd *cmd,
                                           uint8_t *payload_in,
                                           size_t len_in,
                                           uint8_t *payload_out,
                                           size_t *len_out, CXLCCI *cci)
{
    CXLGFD *gfd = CXL_GFD(cci->d);
    int a = cxl_gfd_find_sharable_tag(gfd, payload_in);

    if (a < 0) {
        return CXL_MBOX_INVALID_INPUT;
    }
    /* "no effect ... if the FM has already added a reference" */
    if (!gfd->alloc[a].fm_ref) {
        gfd->alloc[a].fm_ref = true;
        gfd->tags_gen++;
    }

    *len_out = 0;
    return CXL_MBOX_SUCCESS;
}

/*
 * CXL r4.0 Section 8.2.10.9.10.11: GFD Dynamic Capacity Remove Reference
 * (Opcode 490Ah): the capacity is freed if no Memory Group accesses it.
 * The spec does not say what removing a reference that the FM does not
 * hold does: nothing.
 */
static CXLRetCode cmd_gfd_dc_remove_reference(const struct cxl_cmd *cmd,
                                              uint8_t *payload_in,
                                              size_t len_in,
                                              uint8_t *payload_out,
                                              size_t *len_out, CXLCCI *cci)
{
    CXLGFD *gfd = CXL_GFD(cci->d);
    int a = cxl_gfd_find_sharable_tag(gfd, payload_in);
    g_autofree CXLGFDExtent *ext = NULL;
    CXLGFDExtents e;

    if (a < 0) {
        return CXL_MBOX_INVALID_INPUT;
    }
    if (gfd->alloc[a].fm_ref) {
        gfd->alloc[a].fm_ref = false;
        gfd->tags_gen++;
        cxl_gfd_extents_get(gfd, &e);
        ext = e.ext;
        cxl_gfd_free_allocs(gfd, &e);
        cxl_gfd_extents_commit(gfd, &e);
    }

    *len_out = 0;
    return CXL_MBOX_SUCCESS;
}

/*
 * CXL r4.0 Section 8.2.10.9.10.12: GFD Dynamic Capacity List Tags (Opcode
 * 490Bh): the tags, from Starting Index on, up to Max Tags, 0 for the
 * counts only, and to what fits the response. The response has no count
 * of the tags returned: its length tells it.
 */
static CXLRetCode cmd_gfd_dc_list_tags(const struct cxl_cmd *cmd,
                                       uint8_t *payload_in, size_t len_in,
                                       uint8_t *payload_out,
                                       size_t *len_out, CXLCCI *cci)
{
    struct {
        uint32_t start;
        uint32_t max;
    } QEMU_PACKED *in = (void *)payload_in;
    struct {
        uint32_t generation;
        uint32_t total;
        uint8_t rsvd[4];
        struct {
            uint8_t tag[0x10];
            uint8_t flags;
            uint8_t rsvd[3];
        } QEMU_PACKED tags[];
    } QEMU_PACKED *out = (void *)payload_out;
    QEMU_BUILD_BUG_ON(sizeof(*out) != 0xc || sizeof(out->tags[0]) != 0x14);
    /* Table 8-373 */
    const uint8_t fm_holds_reference = BIT(0);
    CXLGFD *gfd = CXL_GFD(cci->d);
    uint32_t start = ldl_le_p(&in->start);
    uint32_t total = cxl_gfd_num_tags(gfd);
    uint32_t max, i, t = 0, n = 0;

    if (start > total) {
        return CXL_MBOX_INVALID_INPUT;
    }
    max = MIN(ldl_le_p(&in->max), (cci->payload_max - sizeof(*out)) /
                                  sizeof(out->tags[0]));

    memset(out, 0, sizeof(*out));
    for (i = 0; i < gfd->max_extents && n < max; i++) {
        const CXLGFDAlloc *a = &gfd->alloc[i];

        if (!a->valid || !memcmp(a->tag, cxl_gfd_no_tag, sizeof(a->tag)) ||
            t++ < start) {
            continue;
        }
        memset(&out->tags[n], 0, sizeof(out->tags[n]));
        memcpy(out->tags[n].tag, a->tag, sizeof(a->tag));
        out->tags[n].flags = a->fm_ref ? fm_holds_reference : 0;
        n++;
    }
    stl_le_p(&out->generation, gfd->tags_gen);
    stl_le_p(&out->total, total);

    *len_out = sizeof(*out) + n * sizeof(out->tags[0]);
    return CXL_MBOX_SUCCESS;
}

/*
 * CXL r4.0 Section 8.2.10.9.10.13: Get GFD SAT Entry (Opcode 490Ch): the
 * SAT entries from Starting RPID Index on, SAT Entry Count of them, "Value
 * should be >0 and not greater than 4096", but no more than fit the
 * response. The list is at 6h, after Starting RPID Index: Table 8-375 has
 * it at 5h, which overlaps that field.
 */
static CXLRetCode cmd_gfd_get_sat_entry(const struct cxl_cmd *cmd,
                                        uint8_t *payload_in, size_t len_in,
                                        uint8_t *payload_out,
                                        size_t *len_out, CXLCCI *cci)
{
    struct {
        uint8_t rsvd[2];
        uint16_t count;
        uint16_t start;
    } QEMU_PACKED *in = (void *)payload_in;
    struct {
        uint8_t rsvd[2];
        uint16_t returned;
        uint16_t start;
        uint32_t entries[];
    } QEMU_PACKED *out = (void *)payload_out;
    QEMU_BUILD_BUG_ON(sizeof(*out) != 6);
    CXLGFD *gfd = CXL_GFD(cci->d);
    uint16_t count = lduw_le_p(&in->count);
    uint16_t start = lduw_le_p(&in->start);
    int i, n;

    if (!count || count > CXL_GFD_SAT_ENTRIES ||
        start >= CXL_GFD_SAT_ENTRIES ||
        count > CXL_GFD_SAT_ENTRIES - start) {
        return CXL_MBOX_INVALID_INPUT;
    }
    n = MIN(count, (cci->payload_max - sizeof(*out)) /
                   sizeof(out->entries[0]));

    memset(out, 0, sizeof(*out));
    stw_le_p(&out->returned, n);
    stw_le_p(&out->start, start);
    for (i = 0; i < n; i++) {
        stl_le_p(&out->entries[i], gfd->sat[start + i]);
    }

    *len_out = sizeof(*out) + n * sizeof(out->entries[0]);
    return CXL_MBOX_SUCCESS;
}

/*
 * The payload of a GFD Async Message (GAM) VDM, CXL r4.0 Table 3-10, that
 * of GFD to GAE Enhanced Event Notification, Table 8-241
 */
typedef struct CXLGFDAsyncMessage {
    uint16_t pid;
    uint8_t notification;
    uint8_t mem_req_opcode;
    uint16_t flags;
    uint16_t rpid;
    uint64_t dpa;
    uint64_t hpa;
    uint64_t timestamp;
} QEMU_PACKED CXLGFDAsyncMessage;
QEMU_BUILD_BUG_ON(sizeof(CXLGFDAsyncMessage) != CXL_GAE_GAM_SIZE);

/* GFD Extent List Change, CXL r4.0 Table 8-239 */
#define CXL_GFD_NOTIFY_EXTENT_LIST_CHANGE   0x0a
/* Bit[1] of Flags is "Hardwire to 1", Table 8-241 */
#define CXL_GFD_GAM_FLAGS                   BIT(1)

/* Why the GAM of @gfd to @rpid is dropped */
static void cxl_gfd_gam_drop(CXLGFD *gfd, uint16_t rpid, const char *why)
{
    const char *name = object_get_canonical_path_component(OBJECT(gfd));

    trace_cxl_gfd_gam_drop(name, rpid, why);
    qemu_log_mask(LOG_GUEST_ERROR, "%s: GFD Async Message to RPID 0x%03x "
                  "dropped: %s\n", name, rpid, why);
}

/*
 * Send a GFD Async Message (GAM) from @gfd to @rpid, the PID of the Host
 * Edge Port of a host, to tell it that its access to the capacity of the
 * GFD changed, as Set GFD SAT Entry with Notify RPID asks (CXL r4.0
 * Section 8.2.10.9.10.14). The spec does not say which notification that
 * is: GFD Extent List Change, "Dynamic Capacity associated with this host
 * may have changed. Host must reread the Extent List of this GFD" (Table
 * 8-239), the only one about it. The payload is that of Table 3-10, from
 * the GFD's PID, with no DPA, HPA nor opcode, and Timestamp 0: the GFD
 * keeps no time.
 *
 * "For event notifications sent to a host, the GAM VDM's DPID is the PID
 * of the host's GAE" (Section 7.7.2.7), the Host Edge Port PID (Section
 * 3.1.11.6), and it is routed as any PID-routed VDM, from the DRT of the
 * GFD's DSP (Section 7.7.6.3). It is delivered to the GAE of the Host Edge
 * Port it is routed out of, if the port has the PID. "GAM VDMs are not
 * forwarded to peer devices and are instead silently dropped by the
 * peer's edge switch", and anything that reaches no GAE is dropped. Set
 * GFD SAT Entry succeeds either way: the message is posted.
 */
static void cxl_gfd_send_gam(CXLGFD *gfd, uint16_t rpid)
{
    CXLGFDAsyncMessage gam = { 0 };
    CXLPBRSwitch *sw;
    CXLPBRRoute r;
    int vcs;

    if (gfd->comp.pid == CXL_PBR_PID_NONE) {
        cxl_gfd_gam_drop(gfd, rpid, "the GFD has no PID");
        return;
    }
    stw_le_p(&gam.pid, gfd->comp.pid);
    gam.notification = CXL_GFD_NOTIFY_EXTENT_LIST_CHANGE;
    stw_le_p(&gam.flags, CXL_GFD_GAM_FLAGS);
    stw_le_p(&gam.rpid, rpid);

    cxl_pbr_route_pid(gfd->pbr, cxl_pbr_switch_port_drt(gfd->pbr,
                                                        gfd->pbr_port),
                      rpid, &r);
    switch (r.end) {
    case CXL_PBR_ROUTE_EDGE:
        sw = r.sw;
        if (sw->port_role[r.port] != CXL_PBR_PORT_HOST_EDGE) {
            cxl_gfd_gam_drop(gfd, rpid, "routed to a peer device, not a "
                             "host");
            return;
        }
        vcs = sw->port_vcs[r.port];
        if (!cxl_pbr_switch_usp_has_pid(sw, vcs, rpid)) {
            cxl_gfd_gam_drop(gfd, rpid, "the Host Edge Port does not have "
                             "the PID");
            return;
        }
        if (!sw->vcs[vcs].gae) {
            cxl_gfd_gam_drop(gfd, rpid, "the VCS of the Host Edge Port has "
                             "no GAE");
            return;
        }
        trace_cxl_gfd_gam_sent(
            object_get_canonical_path_component(OBJECT(gfd)), rpid,
            object_get_canonical_path_component(OBJECT(sw)), vcs);
        cxl_gae_log_gam(sw->vcs[vcs].gae, (const uint8_t *)&gam);
        return;
    case CXL_PBR_ROUTE_GFD:
        cxl_gfd_gam_drop(gfd, rpid, "routed to a GFD");
        return;
    case CXL_PBR_ROUTE_SWITCH:
        cxl_gfd_gam_drop(gfd, rpid, "a switch has the PID");
        return;
    case CXL_PBR_ROUTE_DROP:
    default:
        cxl_gfd_gam_drop(gfd, rpid, r.why);
        return;
    }
}

/* Set GFD SAT Entry: GFD SAT Update Format, CXL r4.0 Table 8-378 */
#define CXL_GFD_SAT_RPID_MASK       0xfff
#define CXL_GFD_SAT_NOTIFY_RPID     BIT(31)

/*
 * CXL r4.0 Section 8.2.10.9.10.14: Set GFD SAT Entry (Opcode 490Dh)
 *
 * Giving access to a group that "cannot exist", beyond the groups of the
 * GFD, is Invalid Input. The spec lets each SAT entry be updated or not
 * when the command fails: QEMU checks them all first, and updates none
 * then. A group that an RPID no longer has access to is reclaimed if it
 * has no capacity and no RPID has access to it.
 *
 * Notify RPID asks the GFD to send a GFD Async Message to the RPID once
 * its entry is updated, so that the host, whose Host Edge Port has the
 * RPID, learns of its new access: the GFD sends it once every entry is.
 */
static CXLRetCode cmd_gfd_set_sat_entry(const struct cxl_cmd *cmd,
                                        uint8_t *payload_in, size_t len_in,
                                        uint8_t *payload_out,
                                        size_t *len_out, CXLCCI *cci)
{
    struct {
        uint16_t count;
        struct {
            uint16_t rpid;
            uint32_t vec;
        } QEMU_PACKED updates[];
    } QEMU_PACKED *in = (void *)payload_in;
    QEMU_BUILD_BUG_ON(sizeof(in->updates[0]) != 6);
    CXLGFD *gfd = CXL_GFD(cci->d);
    uint32_t groups = MAKE_64BIT_MASK(0, gfd->num_grpids);
    uint32_t cleared = 0;
    uint16_t count;
    int i;

    if (len_in < sizeof(*in)) {
        return CXL_MBOX_INVALID_PAYLOAD_LENGTH;
    }
    count = lduw_le_p(&in->count);
    if (!count || count > CXL_GFD_SAT_ENTRIES) {
        return CXL_MBOX_INVALID_INPUT;
    }
    if (len_in != sizeof(*in) + count * sizeof(in->updates[0])) {
        return CXL_MBOX_INVALID_PAYLOAD_LENGTH;
    }
    for (i = 0; i < count; i++) {
        uint32_t vec = ldl_le_p(&in->updates[i].vec);

        if (vec & ~(groups | CXL_GFD_SAT_NOTIFY_RPID)) {
            return CXL_MBOX_INVALID_INPUT;
        }
    }

    for (i = 0; i < count; i++) {
        uint16_t rpid = lduw_le_p(&in->updates[i].rpid) &
                        CXL_GFD_SAT_RPID_MASK;
        uint32_t vec = ldl_le_p(&in->updates[i].vec);

        cleared |= gfd->sat[rpid] & ~vec;
        gfd->sat[rpid] = vec & groups;
    }
    for (i = 0; i < gfd->num_grpids; i++) {
        if (cleared & BIT(i)) {
            cxl_gfd_reclaim_group(gfd, i);
        }
    }
    for (i = 0; i < count; i++) {
        if (ldl_le_p(&in->updates[i].vec) & CXL_GFD_SAT_NOTIFY_RPID) {
            cxl_gfd_send_gam(gfd, lduw_le_p(&in->updates[i].rpid) &
                             CXL_GFD_SAT_RPID_MASK);
        }
    }

    *len_out = 0;
    return CXL_MBOX_SUCCESS;
}

/*
 * CXL r4.0 Section 8.2.10.9.10.15: Get GFD QoS Control (Opcode 490Eh). The
 * controls of the QoS Telemetry of a GFD (Section 3.3.4) are kept, but no
 * traffic is modeled for them to act on.
 */
static CXLRetCode cmd_gfd_get_qos_control(const struct cxl_cmd *cmd,
                                          uint8_t *payload_in,
                                          size_t len_in,
                                          uint8_t *payload_out,
                                          size_t *len_out, CXLCCI *cci)
{
    CXLGFD *gfd = CXL_GFD(cci->d);

    memcpy(payload_out, &gfd->qos_ctl, sizeof(gfd->qos_ctl));
    *len_out = sizeof(gfd->qos_ctl);
    return CXL_MBOX_SUCCESS;
}

/*
 * CXL r4.0 Section 8.2.10.9.10.16: Set GFD QoS Control (Opcode 490Fh),
 * Table 8-379: a parameter "outside their valid range" is Invalid Input.
 * The response has the resulting parameters.
 */
static CXLRetCode cmd_gfd_set_qos_control(const struct cxl_cmd *cmd,
                                          uint8_t *payload_in,
                                          size_t len_in,
                                          uint8_t *payload_out,
                                          size_t *len_out, CXLCCI *cci)
{
    CXLGFDQoSControl *in = (void *)payload_in;
    CXLGFD *gfd = CXL_GFD(cci->d);

    if (in->egress_moderate_pct < 1 || in->egress_moderate_pct > 100 ||
        in->egress_severe_pct < 1 || in->egress_severe_pct > 100 ||
        in->sample_interval > 15) {
        return CXL_MBOX_INVALID_INPUT;
    }

    gfd->qos_ctl = *in;
    /* Bits 7:2 of QoS Telemetry Control are reserved */
    gfd->qos_ctl.telemetry_ctl &= BIT(0) | BIT(1);
    memcpy(payload_out, &gfd->qos_ctl, sizeof(gfd->qos_ctl));
    *len_out = sizeof(gfd->qos_ctl);
    return CXL_MBOX_SUCCESS;
}

/*
 * CXL r4.0 Section 8.2.10.9.10.17: Get GFD QoS Status (Opcode 4910h): no
 * traffic, so no congestion
 */
static CXLRetCode cmd_gfd_get_qos_status(const struct cxl_cmd *cmd,
                                         uint8_t *payload_in, size_t len_in,
                                         uint8_t *payload_out,
                                         size_t *len_out, CXLCCI *cci)
{
    /* Backpressure Average Percentage */
    payload_out[0] = 0;
    *len_out = 1;
    return CXL_MBOX_SUCCESS;
}

/*
 * The QoS BW Limit payload of CXL r4.0 Tables 8-382 and 8-383: the QoS
 * Limit Fraction of Number of RPIDs RPIDs, from Start RPID on
 */
typedef struct CXLGFDQoSBWLimit {
    uint16_t num_rpids;
    uint16_t start_rpid;
    uint8_t limit[];
} QEMU_PACKED CXLGFDQoSBWLimit;

/* Bits 11:0 of Start RPID (Tables 8-381 to 8-383) */
#define CXL_GFD_QOS_RPID_MASK       0xfff

/*
 * Check the RPIDs that the QoS BW Limit request @in names: at least one
 * ("This field shall have a minimum value of 1"), all of them RPIDs.
 * Returns the first in *@start, and how many there are in *@n.
 */
static CXLRetCode cxl_gfd_qos_rpids(const CXLGFDQoSBWLimit *in,
                                    uint16_t *start, uint16_t *n)
{
    *start = lduw_le_p(&in->start_rpid) & CXL_GFD_QOS_RPID_MASK;
    *n = lduw_le_p(&in->num_rpids);
    if (!*n || *n > CXL_GFD_SAT_ENTRIES - *start) {
        return CXL_MBOX_INVALID_INPUT;
    }

    return CXL_MBOX_SUCCESS;
}

/*
 * CXL r4.0 Section 8.2.10.9.10.18: Get GFD QoS BW Limit (Opcode 4911h).
 * The response has as many RPIDs as fit it, and says how many.
 */
static CXLRetCode cmd_gfd_get_qos_bw_limit(const struct cxl_cmd *cmd,
                                           uint8_t *payload_in,
                                           size_t len_in,
                                           uint8_t *payload_out,
                                           size_t *len_out, CXLCCI *cci)
{
    CXLGFDQoSBWLimit *in = (void *)payload_in;
    CXLGFDQoSBWLimit *out = (void *)payload_out;
    CXLGFD *gfd = CXL_GFD(cci->d);
    uint16_t start, n;
    CXLRetCode ret;

    ret = cxl_gfd_qos_rpids(in, &start, &n);
    if (ret != CXL_MBOX_SUCCESS) {
        return ret;
    }
    n = MIN(n, cci->payload_max - sizeof(*out));

    stw_le_p(&out->num_rpids, n);
    stw_le_p(&out->start_rpid, start);
    memcpy(out->limit, &gfd->qos_limit[start], n);
    *len_out = sizeof(*out) + n;
    return CXL_MBOX_SUCCESS;
}

/*
 * CXL r4.0 Section 8.2.10.9.10.19: Set GFD QoS BW Limit (Opcode 4912h).
 * Every QoS Limit Fraction is valid, 0 to 255, so the limits are set for
 * all the RPIDs, or none. The response has the resulting limits.
 */
static CXLRetCode cmd_gfd_set_qos_bw_limit(const struct cxl_cmd *cmd,
                                           uint8_t *payload_in,
                                           size_t len_in,
                                           uint8_t *payload_out,
                                           size_t *len_out, CXLCCI *cci)
{
    CXLGFDQoSBWLimit *in = (void *)payload_in;
    CXLGFDQoSBWLimit *out = (void *)payload_out;
    CXLGFD *gfd = CXL_GFD(cci->d);
    uint16_t start, n;
    CXLRetCode ret;

    if (len_in < sizeof(*in)) {
        return CXL_MBOX_INVALID_PAYLOAD_LENGTH;
    }
    ret = cxl_gfd_qos_rpids(in, &start, &n);
    if (ret != CXL_MBOX_SUCCESS) {
        return ret;
    }
    if (len_in != sizeof(*in) + n) {
        return CXL_MBOX_INVALID_PAYLOAD_LENGTH;
    }

    memcpy(&gfd->qos_limit[start], in->limit, n);
    /* The request is no longer than the response may be */
    memmove(out->limit, &gfd->qos_limit[start], n);
    stw_le_p(&out->num_rpids, n);
    stw_le_p(&out->start_rpid, start);
    *len_out = sizeof(*out) + n;
    return CXL_MBOX_SUCCESS;
}

static const struct cxl_cmd cxl_cmd_set[256][256] = {
    [INFOSTAT][BACKGROUND_OPERATION_ABORT] = { "BACKGROUND_OPERATION_ABORT",
        cmd_infostat_bg_op_abort, 0, 0 },
    [EVENTS][GET_RECORDS] = { "EVENTS_GET_RECORDS",
        cmd_events_get_records, 1, 0 },
    [EVENTS][CLEAR_RECORDS] = { "EVENTS_CLEAR_RECORDS",
        cmd_events_clear_records, ~0, CXL_MBOX_IMMEDIATE_LOG_CHANGE },
    [EVENTS][GET_INTERRUPT_POLICY] = { "EVENTS_GET_INTERRUPT_POLICY",
                                      cmd_events_get_interrupt_policy, 0, 0 },
    [EVENTS][SET_INTERRUPT_POLICY] = { "EVENTS_SET_INTERRUPT_POLICY",
                                      cmd_events_set_interrupt_policy,
                                      ~0, CXL_MBOX_IMMEDIATE_CONFIG_CHANGE },
    [FIRMWARE_UPDATE][GET_INFO] = { "FIRMWARE_UPDATE_GET_INFO",
        cmd_firmware_update_get_info, 0, 0 },
    [FIRMWARE_UPDATE][TRANSFER] = { "FIRMWARE_UPDATE_TRANSFER",
        cmd_firmware_update_transfer, ~0,
        CXL_MBOX_BACKGROUND_OPERATION | CXL_MBOX_BACKGROUND_OPERATION_ABORT },
    [FIRMWARE_UPDATE][ACTIVATE] = { "FIRMWARE_UPDATE_ACTIVATE",
        cmd_firmware_update_activate, 2,
        CXL_MBOX_BACKGROUND_OPERATION | CXL_MBOX_BACKGROUND_OPERATION_ABORT },
    [TIMESTAMP][GET] = { "TIMESTAMP_GET", cmd_timestamp_get, 0, 0 },
    [TIMESTAMP][SET] = { "TIMESTAMP_SET", cmd_timestamp_set,
                         8, CXL_MBOX_IMMEDIATE_POLICY_CHANGE },
    [LOGS][GET_SUPPORTED] = { "LOGS_GET_SUPPORTED", cmd_logs_get_supported,
                              0, 0 },
    [LOGS][GET_LOG] = { "LOGS_GET_LOG", cmd_logs_get_log, 0x18, 0 },
    [FEATURES][GET_SUPPORTED] = { "FEATURES_GET_SUPPORTED",
                                  cmd_features_get_supported, 0x8, 0 },
    [FEATURES][GET_FEATURE] = { "FEATURES_GET_FEATURE",
                                cmd_features_get_feature, 0x15, 0 },
    [FEATURES][SET_FEATURE] = { "FEATURES_SET_FEATURE",
                                cmd_features_set_feature,
                                ~0,
                                (CXL_MBOX_IMMEDIATE_CONFIG_CHANGE |
                                 CXL_MBOX_IMMEDIATE_DATA_CHANGE |
                                 CXL_MBOX_IMMEDIATE_POLICY_CHANGE |
                                 CXL_MBOX_IMMEDIATE_LOG_CHANGE |
                                 CXL_MBOX_SECURITY_STATE_CHANGE)},
    [MAINTENANCE][PERFORM] = { "MAINTENANCE_PERFORM",
                               cmd_media_perform_maintenance, ~0,
                               CXL_MBOX_IMMEDIATE_CONFIG_CHANGE |
                               CXL_MBOX_IMMEDIATE_DATA_CHANGE |
                               CXL_MBOX_IMMEDIATE_LOG_CHANGE |
                               CXL_MBOX_BACKGROUND_OPERATION },
    [PBR_COMPONENT][IDENTIFY_PBR_COMPONENT] = {
        "PBR_COMPONENT_IDENTIFY_PBR_COMPONENT", cmd_pbr_identify_component,
        0, 0 },
    [PBR_COMPONENT][READ_CDAT] = { "PBR_COMPONENT_READ_CDAT",
                                   cmd_pbr_read_cdat, 0x14, 0 },
    [IDENTIFY][MEMORY_DEVICE] = { "IDENTIFY_MEMORY_DEVICE",
        cmd_identify_memory_device, 0, 0 },
    [CCLS][GET_PARTITION_INFO] = { "CCLS_GET_PARTITION_INFO",
        cmd_ccls_get_partition_info, 0, 0 },
    [CCLS][GET_LSA] = { "CCLS_GET_LSA", cmd_ccls_get_lsa, 8, 0 },
    [CCLS][SET_LSA] = { "CCLS_SET_LSA", cmd_ccls_set_lsa,
        ~0, CXL_MBOX_IMMEDIATE_CONFIG_CHANGE | CXL_MBOX_IMMEDIATE_DATA_CHANGE },
    [HEALTH_INFO_ALERTS][GET_ALERT_CONFIG] = {
        "HEALTH_INFO_ALERTS_GET_ALERT_CONFIG",
        cmd_get_alert_config, 0, 0 },
    [HEALTH_INFO_ALERTS][SET_ALERT_CONFIG] = {
        "HEALTH_INFO_ALERTS_SET_ALERT_CONFIG",
        cmd_set_alert_config, 12, CXL_MBOX_IMMEDIATE_POLICY_CHANGE },
    [SANITIZE][OVERWRITE] = { "SANITIZE_OVERWRITE", cmd_sanitize_overwrite, 0,
        (CXL_MBOX_IMMEDIATE_DATA_CHANGE |
         CXL_MBOX_SECURITY_STATE_CHANGE |
         CXL_MBOX_BACKGROUND_OPERATION |
         CXL_MBOX_BACKGROUND_OPERATION_ABORT)},
    [SANITIZE][MEDIA_OPERATIONS] = { "MEDIA_OPERATIONS", cmd_media_operations,
        ~0,
        (CXL_MBOX_IMMEDIATE_DATA_CHANGE |
         CXL_MBOX_BACKGROUND_OPERATION)},
    [PERSISTENT_MEM][GET_SECURITY_STATE] = { "GET_SECURITY_STATE",
        cmd_get_security_state, 0, 0 },
    [MEDIA_AND_POISON][GET_POISON_LIST] = { "MEDIA_AND_POISON_GET_POISON_LIST",
        cmd_media_get_poison_list, 16, 0 },
    [MEDIA_AND_POISON][INJECT_POISON] = { "MEDIA_AND_POISON_INJECT_POISON",
        cmd_media_inject_poison, 8, 0 },
    [MEDIA_AND_POISON][CLEAR_POISON] = { "MEDIA_AND_POISON_CLEAR_POISON",
        cmd_media_clear_poison, 72, 0 },
    [MEDIA_AND_POISON][GET_SCAN_MEDIA_CAPABILITIES] = {
        "MEDIA_AND_POISON_GET_SCAN_MEDIA_CAPABILITIES",
        cmd_media_get_scan_media_capabilities, 16, 0 },
    [MEDIA_AND_POISON][SCAN_MEDIA] = { "MEDIA_AND_POISON_SCAN_MEDIA",
        cmd_media_scan_media, 17,
        (CXL_MBOX_BACKGROUND_OPERATION | CXL_MBOX_BACKGROUND_OPERATION_ABORT)},
    [MEDIA_AND_POISON][GET_SCAN_MEDIA_RESULTS] = {
        "MEDIA_AND_POISON_GET_SCAN_MEDIA_RESULTS",
        cmd_media_get_scan_media_results, 0, 0 },
};

static const struct cxl_cmd cxl_cmd_set_dcd[256][256] = {
    [DCD_CONFIG][GET_DC_CONFIG] = { "DCD_GET_DC_CONFIG",
        cmd_dcd_get_dyn_cap_config, 2, 0 },
    [DCD_CONFIG][GET_DYN_CAP_EXT_LIST] = {
        "DCD_GET_DYNAMIC_CAPACITY_EXTENT_LIST", cmd_dcd_get_dyn_cap_ext_list,
        8, 0 },
    [DCD_CONFIG][ADD_DYN_CAP_RSP] = {
        "DCD_ADD_DYNAMIC_CAPACITY_RESPONSE", cmd_dcd_add_dyn_cap_rsp,
        ~0, CXL_MBOX_IMMEDIATE_DATA_CHANGE },
    [DCD_CONFIG][RELEASE_DYN_CAP] = {
        "DCD_RELEASE_DYNAMIC_CAPACITY", cmd_dcd_release_dyn_cap,
        ~0, CXL_MBOX_IMMEDIATE_DATA_CHANGE },
};

static const struct cxl_cmd cxl_cmd_set_sw[256][256] = {
    [INFOSTAT][IS_IDENTIFY] = { "IDENTIFY", cmd_infostat_identify, 0, 0 },
    [INFOSTAT][BACKGROUND_OPERATION_STATUS] = { "BACKGROUND_OPERATION_STATUS",
        cmd_infostat_bg_op_sts, 0, 0 },
    [INFOSTAT][BACKGROUND_OPERATION_ABORT] = { "BACKGROUND_OPERATION_ABORT",
        cmd_infostat_bg_op_abort, 0, 0 },
    [TIMESTAMP][GET] = { "TIMESTAMP_GET", cmd_timestamp_get, 0, 0 },
    [TIMESTAMP][SET] = { "TIMESTAMP_SET", cmd_timestamp_set, 8,
                         CXL_MBOX_IMMEDIATE_POLICY_CHANGE },
    [LOGS][GET_SUPPORTED] = { "LOGS_GET_SUPPORTED", cmd_logs_get_supported, 0,
                              0 },
    [LOGS][GET_LOG] = { "LOGS_GET_LOG", cmd_logs_get_log, 0x18, 0 },
    [PHYSICAL_SWITCH][IDENTIFY_SWITCH_DEVICE] = { "IDENTIFY_SWITCH_DEVICE",
        cmd_identify_switch_device, 0, 0 },
    [PHYSICAL_SWITCH][GET_PHYSICAL_PORT_STATE] = { "SWITCH_PHYSICAL_PORT_STATS",
        cmd_get_physical_port_state, ~0, 0 },
    [PHYSICAL_SWITCH][PHYSICAL_PORT_CONTROL] = { "SWITCH_PHYSICAL_PORT_CONTROL",
        cmd_physical_port_control, 2, 0 },
    [TUNNEL][MANAGEMENT_COMMAND] = { "TUNNEL_MANAGEMENT_COMMAND",
                                     cmd_tunnel_management_cmd, ~0, 0 },
};

/*
 * PBR Component Command Set, required for PBR switches (CXL r4.0 Section
 * 8.2.10.8, Table 8-215).
 */
static const struct cxl_cmd cxl_cmd_set_pbr_component[256][256] = {
    [PBR_COMPONENT][IDENTIFY_PBR_COMPONENT] = {
        "PBR_COMPONENT_IDENTIFY_PBR_COMPONENT", cmd_pbr_identify_component,
        0, 0 },
    [PBR_COMPONENT][CLAIM_OWNERSHIP] = { "PBR_COMPONENT_CLAIM_OWNERSHIP",
                                         cmd_pbr_claim_ownership, 0x15, 0 },
    [PBR_COMPONENT][READ_CDAT] = { "PBR_COMPONENT_READ_CDAT",
                                   cmd_pbr_read_cdat, 0x14, 0 },
};

/*
 * PBR Switch Command Set, required for PBR switches on their MCTP-based
 * CCIs and prohibited on a Switch Host Mailbox (CXL r4.0 Section 7.7.13,
 * Table 8-397). QEMU has no such CCI yet: it is put on the Switch Mailbox
 * CCI with x-mailbox-fmapi, for testing.
 */
static const struct cxl_cmd cxl_cmd_set_pbr_switch[256][256] = {
    [PBR_SWITCH][IDENTIFY_PBR_SWITCH] = { "PBR_SWITCH_IDENTIFY_PBR_SWITCH",
                                          cmd_pbr_identify_switch, 0, 0 },
    [PBR_SWITCH][FABRIC_CRAWL_OUT] = { "PBR_SWITCH_FABRIC_CRAWL_OUT",
                                       cmd_pbr_fabric_crawl_out, ~0, 0 },
    [PBR_SWITCH][GET_PBR_LINK_PARTNER_INFO] = {
        "PBR_SWITCH_GET_PBR_LINK_PARTNER_INFO",
        cmd_pbr_get_link_partner_info, ~0, 0 },
    [PBR_SWITCH][GET_PID_TARGET_LIST] = { "PBR_SWITCH_GET_PID_TARGET_LIST",
                                          cmd_pbr_get_pid_target_list, 4, 0 },
    [PBR_SWITCH][CONFIGURE_PID_ASSIGNMENT] = {
        "PBR_SWITCH_CONFIGURE_PID_ASSIGNMENT",
        cmd_pbr_configure_pid_assignment, ~0, 0 },
    [PBR_SWITCH][GET_PID_BINDING] = { "PBR_SWITCH_GET_PID_BINDING",
        cmd_pbr_get_pid_binding, 2, CXL_MBOX_BACKGROUND_OPERATION },
    [PBR_SWITCH][CONFIGURE_PID_BINDING] = {
        "PBR_SWITCH_CONFIGURE_PID_BINDING", cmd_pbr_configure_pid_binding,
        0x1c, CXL_MBOX_BACKGROUND_OPERATION },
    [PBR_SWITCH][GET_TABLE_DESCRIPTORS] = {
        "PBR_SWITCH_GET_TABLE_DESCRIPTORS",
        cmd_pbr_get_table_descriptors, 4, 0 },
    [PBR_SWITCH][GET_DRT] = { "PBR_SWITCH_GET_DRT", cmd_pbr_get_drt, 6, 0 },
    [PBR_SWITCH][SET_DRT] = { "PBR_SWITCH_SET_DRT", cmd_pbr_set_drt, ~0, 0 },
};

/*
 * The commands of the PBR Switch Command Set on the RGTs, for a PBR
 * switch that has RGTs. They are optional (CXL r4.0 Table 8-397).
 */
static const struct cxl_cmd cxl_cmd_set_pbr_switch_rgt[256][256] = {
    [PBR_SWITCH][GET_RGT] = { "PBR_SWITCH_GET_RGT", cmd_pbr_get_rgt, 6, 0 },
    [PBR_SWITCH][SET_RGT] = { "PBR_SWITCH_SET_RGT", cmd_pbr_set_rgt, ~0, 0 },
};

/*
 * The commands of a GAE (CXL r4.0 Section 7.7.2.6), on a CCI of the
 * upstream port of its VCS: Get and Set GAM Buffer, mandatory for a GAE
 * on a switch (Table 8-215), and the GAE Command Set, mandatory for a GAE
 * on a Switch Host Mailbox (Section 7.7.14, Table 8-397).
 */
static const struct cxl_cmd cxl_cmd_set_gae[256][256] = {
    [EVENTS][GET_GAM_BUFFER] = { "EVENTS_GET_GAM_BUFFER",
                                 cmd_gae_get_gam_buffer, 0, 0 },
    [EVENTS][SET_GAM_BUFFER] = { "EVENTS_SET_GAM_BUFFER",
                                 cmd_gae_set_gam_buffer, 8, 0 },
    [GAE][IDENTIFY_GAE] = { "GAE_IDENTIFY_GAE", cmd_gae_identify_gae, 2, 0 },
    [GAE][GET_PID_INTERRUPT_VECTOR] = { "GAE_GET_PID_INTERRUPT_VECTOR",
        cmd_gae_get_pid_int_vector, 9, 0 },
    [GAE][GET_PID_ACCESS_VECTORS] = { "GAE_GET_PID_ACCESS_VECTORS",
        cmd_gae_get_pid_access_vectors, 8, 0 },
    [GAE][GET_FAST_IDT_CAPABILITIES] = { "GAE_GET_FAST_IDT_CAPABILITIES",
        cmd_gae_get_fast_idt_caps, 4, 0 },
    [GAE][SET_FAST_IDT_CONFIG] = { "GAE_SET_FAST_IDT_CONFIGURATION",
        cmd_gae_set_fast_idt_config, 0x14, CXL_MBOX_IMMEDIATE_CONFIG_CHANGE },
    [GAE][GET_FAST_SEGMENT_ENTRIES] = { "GAE_GET_FAST_SEGMENT_ENTRIES",
        cmd_gae_get_fast_entries, 6, 0 },
    [GAE][SET_FAST_SEGMENT_ENTRIES] = { "GAE_SET_FAST_SEGMENT_ENTRIES",
        cmd_gae_set_fast_entries, ~0, CXL_MBOX_IMMEDIATE_CONFIG_CHANGE },
    [GAE][GET_IDT_DPID_ENTRIES] = { "GAE_GET_IDT_DPID_ENTRIES",
        cmd_gae_get_idt_entries, 6, 0 },
    [GAE][SET_IDT_DPID_ENTRIES] = { "GAE_SET_IDT_DPID_ENTRIES",
        cmd_gae_set_idt_entries, ~0, CXL_MBOX_IMMEDIATE_CONFIG_CHANGE },
    [GAE][PROXY_GFD_MGMT_CMD] = { "GAE_PROXY_GFD_MANAGEMENT_COMMAND",
        cmd_gae_proxy_gfd_mgmt_cmd, 0x16, 0 },
    [GAE][GET_PROXY_THREAD_STATUS] = { "GAE_GET_PROXY_THREAD_STATUS",
        cmd_gae_get_proxy_thread_status, 2, 0 },
    [GAE][CANCEL_PROXY_THREAD] = { "GAE_CANCEL_PROXY_THREAD",
        cmd_gae_cancel_proxy_thread, 2, 0 },
};

/*
 * GAE Management Command Set, mandatory (5900h to 5902h) or optional
 * (5903h, 5904h) on the MCTP-based CCI of a PBR switch with GAEs, and
 * prohibited on a Switch Host Mailbox (CXL r4.0 Section 7.7.15, Table
 * 8-397). The spec lists no command effects for any of them.
 */
static const struct cxl_cmd cxl_cmd_set_gae_mgmt[256][256] = {
    [GAE_MGMT][IDENTIFY_VCS_GAE] = { "GAE_MGMT_IDENTIFY_VCS_GAE",
                                     cmd_gae_identify_vcs_gae, 3, 0 },
    [GAE_MGMT][GET_VCS_PID_ACCESS_VECTORS] = {
        "GAE_MGMT_GET_VCS_PID_ACCESS_VECTORS",
        cmd_gae_get_vcs_access_vectors, 0xc, 0 },
    [GAE_MGMT][CONFIGURE_VCS_PID_ACCESS] = {
        "GAE_MGMT_CONFIGURE_VCS_PID_ACCESS",
        cmd_gae_configure_vcs_pid_access, 0x18, 0 },
    [GAE_MGMT][GET_VENDPREFIXL0_STATE] = { "GAE_MGMT_GET_VENDPREFIXL0_STATE",
        cmd_gae_get_vendprefixl0_state, 1, 0 },
    [GAE_MGMT][SET_VENDPREFIXL0_STATE] = { "GAE_MGMT_SET_VENDPREFIXL0_STATE",
        cmd_gae_set_vendprefixl0_state, 3, 0 },
};

/*
 * The Generic Component and Physical Switch commands of the MCTP-based CCI
 * of a PBR switch, the Switch MCTP column of CXL r4.0 Tables 8-215 and
 * 8-397, but for those of the PBR Component and PBR Switch Command Sets:
 * those mandatory on a switch that supports the FM API MCTP message type
 * (0001h to 0004h, 5100h, 5101h), and Get Supported Logs and Get Log, which
 * an FM that is not the primary FM may send (Section 7.7.12.2). Physical
 * Port Control is optional there, and not provided.
 */
static const struct cxl_cmd cxl_cmd_set_pbr_switch_fm[256][256] = {
    [INFOSTAT][IS_IDENTIFY] = { "IDENTIFY", cmd_infostat_identify, 0, 0 },
    [INFOSTAT][BACKGROUND_OPERATION_STATUS] = { "BACKGROUND_OPERATION_STATUS",
        cmd_infostat_bg_op_sts, 0, 0 },
    [INFOSTAT][GET_RESPONSE_MSG_LIMIT] = { "GET_RESPONSE_MSG_LIMIT",
                                           cmd_get_response_msg_limit, 0, 0 },
    [INFOSTAT][SET_RESPONSE_MSG_LIMIT] = { "SET_RESPONSE_MSG_LIMIT",
                                           cmd_set_response_msg_limit, 1, 0 },
    [LOGS][GET_SUPPORTED] = { "LOGS_GET_SUPPORTED", cmd_logs_get_supported, 0,
                              0 },
    [LOGS][GET_LOG] = { "LOGS_GET_LOG", cmd_logs_get_log, 0x18, 0 },
    [PHYSICAL_SWITCH][IDENTIFY_SWITCH_DEVICE] = { "IDENTIFY_SWITCH_DEVICE",
        cmd_identify_switch_device, 0, 0 },
    [PHYSICAL_SWITCH][GET_PHYSICAL_PORT_STATE] = { "SWITCH_PHYSICAL_PORT_STATS",
        cmd_get_physical_port_state, ~0, 0 },
};

/*
 * The Virtual Switch Command Set of the MCTP-based CCI of a PBR switch:
 * Get Virtual CXL Switch Info, required of a switch with more than one VCS
 * (CXL r4.0 Section 7.6.7.2), optional on a Switch MCTP CCI and
 * prohibited on a Switch Host Mailbox (Table 8-397), so not on the Switch
 * Mailbox CCI, x-mailbox-fmapi or not.
 */
static const struct cxl_cmd cxl_cmd_set_pbr_switch_vcs[256][256] = {
    [VIRTUAL_SWITCH][GET_VIRTUAL_CXL_SWITCH_INFO] = {
        "VIRTUAL_SWITCH_GET_VIRTUAL_CXL_SWITCH_INFO",
        cmd_virtual_switch_get_info, ~0, 0 },
};

/* CXL r4.0 Section 8.2.10.9.10.20, Table 8-384 */
typedef struct CXLGFDGetGDTIn {
    uint16_t rpid;
    uint8_t rsvd[2];
    uint8_t count;
    uint8_t start;
} QEMU_PACKED CXLGFDGetGDTIn;
QEMU_BUILD_BUG_ON(sizeof(CXLGFDGetGDTIn) != 0x6);

/* CXL r4.0 Section 8.2.10.9.10.20, Table 8-385 */
typedef struct CXLGFDGetGDTOut {
    uint16_t rpid;
    uint8_t rsvd[2];
    uint8_t start;
    uint8_t returned;
    uint8_t total;
    uint8_t rsvd2;
    uint8_t entries[];
} QEMU_PACKED CXLGFDGetGDTOut;
QEMU_BUILD_BUG_ON(sizeof(CXLGFDGetGDTOut) != 0x8);

/* CXL r4.0 Section 8.2.10.9.10.21, Table 8-387 */
typedef struct CXLGFDSetGDTIn {
    uint16_t rpid;
    uint8_t rsvd[2];
    uint8_t count;
    uint8_t start;
    uint8_t entries[];
} QEMU_PACKED CXLGFDSetGDTIn;
QEMU_BUILD_BUG_ON(sizeof(CXLGFDSetGDTIn) != 0x6);

/* GDT Count "Shall not be greater than 8" (Tables 8-384 and 8-387) */
#define CXL_GFD_GDT_MAX_COUNT   8

/* The GDT slot of @rpid in @gfd, NULL if it holds no decoders */
static CXLGFDGDTSlot *cxl_gfd_gdt_slot(CXLGFD *gfd, uint16_t rpid)
{
    int i;

    for (i = 0; i < gfd->gdt_rpids; i++) {
        if (gfd->gdt[i].rpid == rpid) {
            return &gfd->gdt[i];
        }
    }
    return NULL;
}

/*
 * Whether the host that a request on the Host Interface @cci of a GFD
 * comes from may name RPID @rpid. "The Host ID included in the CCI
 * request and response is the PBR_ID for the SPID that an actual memory
 * request will contain" (CXL r4.0 Section 8.2.10.9.10.20), but the spec
 * does not say whether a host may name another RPID than its own, such
 * as that of one of its devices: QEMU, which models no such device, lets
 * a host configure only the GDT decoders of the PID its requests come
 * from, the Host Edge Port PID of its GAE, so that one host does not see
 * or change the decoders of another.
 */
static bool cxl_gfd_gdt_rpid_allowed(CXLCCI *cci, uint16_t rpid)
{
    uint16_t spid = cxl_pbr_cci_requester(cci);

    return spid != CXL_PBR_PID_NONE && rpid == spid;
}

/*
 * CXL r4.0 Section 8.2.10.9.10.20: Get GDT Configuration (Opcode 4913h),
 * on the Host Interface only: the GDT entries of RPID from Starting GDT
 * Index on, GDT Count of them, no more than the RPID may have, all
 * invalid if it holds no decoders. GDT Count 0 returns Total GDT Count
 * only. A Starting GDT Index past the end of the entries is Invalid
 * Input, unless none are asked for.
 */
static CXLRetCode cmd_gfd_get_gdt_config(const struct cxl_cmd *cmd,
                                         uint8_t *payload_in, size_t len_in,
                                         uint8_t *payload_out,
                                         size_t *len_out, CXLCCI *cci)
{
    CXLGFDGetGDTIn *in = (void *)payload_in;
    CXLGFDGetGDTOut *out = (void *)payload_out;
    CXLGFD *gfd = CXL_GFD(cci->d);
    /* Bits[15:12] are reserved */
    uint16_t rpid = lduw_le_p(&in->rpid) & CXL_PBR_PID_MASK;
    uint8_t total = gfd->gdt_per_rpid;
    CXLGFDGDTSlot *slot;
    int i, n;

    if (!cxl_gfd_gdt_rpid_allowed(cci, rpid) ||
        in->count > CXL_GFD_GDT_MAX_COUNT ||
        (in->count && in->start >= total)) {
        return CXL_MBOX_INVALID_INPUT;
    }
    n = in->count ? MIN(in->count, total - in->start) : 0;
    slot = cxl_gfd_gdt_slot(gfd, rpid);

    memset(out, 0, sizeof(*out) + n * CXL_GFD_GDT_ENTRY_SIZE);
    stw_le_p(&out->rpid, rpid);
    out->start = in->start;
    out->returned = n;
    out->total = total;
    for (i = 0; i < n; i++) {
        uint8_t *e = out->entries + i * CXL_GFD_GDT_ENTRY_SIZE;

        if (slot) {
            memcpy(e, slot->entries + (in->start + i) * CXL_GFD_GDT_ENTRY_SIZE,
                   CXL_GFD_GDT_ENTRY_SIZE);
        } else {
            e[0] = in->start + i;
        }
    }

    *len_out = sizeof(*out) + n * CXL_GFD_GDT_ENTRY_SIZE;
    return CXL_MBOX_SUCCESS;
}

/*
 * Put in @dst the GDT entry @src (CXL r4.0 Table 8-386) as the GFD keeps
 * it: its reserved bits 0, and, if it is invalid, all of it 0 but its GDT
 * Index, as its "Configuration Data in entry is invalid"
 */
static void cxl_gfd_gdt_entry_store(uint8_t *dst, const uint8_t *src)
{
    memset(dst, 0, CXL_GFD_GDT_ENTRY_SIZE);
    dst[0x00] = src[0x00];
    if (!(src[0x01] & 1)) {
        return;
    }
    dst[0x01] = 1;
    dst[0x02] = src[0x02] & 1;
    /* Bits[5:0] of HPABase, DPABase and DPALen are reserved */
    stq_le_p(dst + 0x04, ldq_le_p(src + 0x04) & ~0x3fULL);
    stq_le_p(dst + 0x0c, ldq_le_p(src + 0x0c) & ~0x3fULL);
    stq_le_p(dst + 0x14, ldq_le_p(src + 0x14) & ~0x3fULL);
    dst[0x1c] = src[0x1c] & 0xf;
    dst[0x1d] = src[0x1d] & 0xf;
    dst[0x1e] = src[0x1e];
}

/*
 * The DC Region of @gfd that the valid GDT entry @e claims: the one whose
 * usable DPA range, of Region Length bytes, holds that of @e, and whose
 * block size HPABase, DPABase and DPALen are multiples of ("The HPA base
 * must be aligned with the block size of the DC Region being claimed by
 * this decoder entry", Table 8-386, which is the "GDT Block Size" of
 * Section 8.2.10.9.10.21), or -1 if there is none
 */
static int cxl_gfd_gdt_entry_region(const CXLGFD *gfd, const uint8_t *e)
{
    uint64_t hpa = ldq_le_p(e + 0x04), dpa = ldq_le_p(e + 0x0c);
    uint64_t len = ldq_le_p(e + 0x14);
    int i;

    for (i = 0; i < gfd->num_regions; i++) {
        const CXLGFDRegion *r = &gfd->region[i];

        if (!r->len || dpa < r->base || dpa - r->base >= r->len ||
            len > r->len - (dpa - r->base)) {
            continue;
        }
        if (hpa % r->blk_size || dpa % r->blk_size || len % r->blk_size) {
            return -1;
        }
        return i;
    }

    return -1;
}

/*
 * CXL r4.0 Section 8.2.10.9.10.21: Set GDT Configuration (Opcode 4914h),
 * on the Host Interface only: the GDT entries of RPID from Starting GDT
 * Index on, GDT Count of them, "greater than 0" and not more than 8, else
 * Invalid Input, as is a Starting GDT Index past the entries of the RPID.
 * The list is at 6h.
 *
 * The spec does not say how an entry's GDT Index relates to Starting GDT
 * Index: each entry must have its own index, Starting GDT Index + i.
 * Every entry is checked before any is set, and an invalid one is
 * Invalid Input, as are, for a valid entry:
 * - a reserved Intlv or Gran (Tables 7-84 and 7-85), or a Way past the
 *   interleave set;
 * - a DPA range that is empty, that no DC Region holds, or whose HPABase,
 *   DPABase or DPALen is not a multiple of the block size of the region,
 *   the GDT Block Size;
 * - a DPA range that overlaps that of another valid entry of the RPID.
 * "The device shall report Unsupported if the Coh (hardware coherency
 * enable) bit is set for a decoder range that is not mapped to a DC
 * Region that supports hardware coherency", and Resources Exhausted if
 * the entries "exceed the number of GDT decoders that are available to
 * this host": those past the gdt-per-rpid decoders of the RPID, or the
 * decoders of an RPID once gdt-rpids RPIDs hold them; an RPID that has
 * none valid frees its slot.
 */
static CXLRetCode cmd_gfd_set_gdt_config(const struct cxl_cmd *cmd,
                                         uint8_t *payload_in, size_t len_in,
                                         uint8_t *payload_out,
                                         size_t *len_out, CXLCCI *cci)
{
    CXLGFDSetGDTIn *in = (void *)payload_in;
    CXLGFD *gfd = CXL_GFD(cci->d);
    uint8_t gdt[CXL_GFD_GDT_MAX_PER_RPID * CXL_GFD_GDT_ENTRY_SIZE];
    CXLGFDGDTSlot *slot;
    bool coh = false, valid = false;
    uint16_t rpid;
    int i, j;

    if (len_in < sizeof(*in)) {
        return CXL_MBOX_INVALID_PAYLOAD_LENGTH;
    }
    if (!in->count || in->count > CXL_GFD_GDT_MAX_COUNT) {
        return CXL_MBOX_INVALID_INPUT;
    }
    if (len_in != sizeof(*in) + in->count * CXL_GFD_GDT_ENTRY_SIZE) {
        return CXL_MBOX_INVALID_PAYLOAD_LENGTH;
    }
    /* Bits[15:12] are reserved */
    rpid = lduw_le_p(&in->rpid) & CXL_PBR_PID_MASK;
    if (!cxl_gfd_gdt_rpid_allowed(cci, rpid) ||
        in->start >= gfd->gdt_per_rpid) {
        return CXL_MBOX_INVALID_INPUT;
    }
    /* Entries past the decoders that the RPID may have */
    if (in->count > gfd->gdt_per_rpid - in->start) {
        return CXL_MBOX_RESOURCES_EXHAUSTED;
    }

    /* The GDT entries of the RPID as they would be */
    slot = cxl_gfd_gdt_slot(gfd, rpid);
    if (slot) {
        memcpy(gdt, slot->entries, sizeof(gdt));
    } else {
        memset(gdt, 0, sizeof(gdt));
        for (i = 0; i < gfd->gdt_per_rpid; i++) {
            gdt[i * CXL_GFD_GDT_ENTRY_SIZE] = i;
        }
    }
    for (i = 0; i < in->count; i++) {
        const uint8_t *src = in->entries + i * CXL_GFD_GDT_ENTRY_SIZE;
        uint8_t *e = gdt + (in->start + i) * CXL_GFD_GDT_ENTRY_SIZE;

        if (src[0x00] != in->start + i) {
            return CXL_MBOX_INVALID_INPUT;
        }
        cxl_gfd_gdt_entry_store(e, src);
        if (!(e[0x01] & 1)) {
            continue;
        }
        if (!cxl_gfd_gdt_entry_valid(e) ||
            cxl_gfd_gdt_entry_region(gfd, e) < 0) {
            return CXL_MBOX_INVALID_INPUT;
        }
    }
    for (i = 0; i < gfd->gdt_per_rpid; i++) {
        const uint8_t *a = gdt + i * CXL_GFD_GDT_ENTRY_SIZE;
        uint64_t a_dpa = ldq_le_p(a + 0x0c), a_len = ldq_le_p(a + 0x14);

        if (!(a[0x01] & 1)) {
            continue;
        }
        valid = true;
        for (j = 0; j < i; j++) {
            const uint8_t *b = gdt + j * CXL_GFD_GDT_ENTRY_SIZE;
            uint64_t b_dpa = ldq_le_p(b + 0x0c), b_len = ldq_le_p(b + 0x14);

            if ((b[0x01] & 1) && a_dpa < b_dpa + b_len &&
                b_dpa < a_dpa + a_len) {
                return CXL_MBOX_INVALID_INPUT;
            }
        }
    }
    /* None of the DC Regions of a QEMU GFD supports hardware coherency */
    for (i = 0; i < in->count; i++) {
        const uint8_t *e = gdt + (in->start + i) * CXL_GFD_GDT_ENTRY_SIZE;
        int region;

        /* Coh is 0 in an invalid entry, as it is kept */
        if (!(e[0x02] & 1)) {
            continue;
        }
        region = cxl_gfd_gdt_entry_region(gfd, e);
        if (region < 0 ||
            !(cxl_gfd_region_flags(gfd, region) &
              BIT(CXL_DSMAS_FLAGS_HW_MANAGED_COHERENCY))) {
            coh = true;
        }
    }
    if (coh) {
        return CXL_MBOX_UNSUPPORTED;
    }

    if (!slot && valid) {
        slot = cxl_gfd_gdt_slot(gfd, CXL_PBR_PID_NONE);
        if (!slot) {
            return CXL_MBOX_RESOURCES_EXHAUSTED;
        }
    }
    if (slot) {
        if (valid) {
            slot->rpid = rpid;
            memcpy(slot->entries, gdt, sizeof(gdt));
        } else {
            slot->rpid = CXL_PBR_PID_NONE;
            memset(slot->entries, 0, sizeof(slot->entries));
        }
    }

    *len_out = 0;
    return CXL_MBOX_SUCCESS;
}

/*
 * The Host Interface of a GFD, the CCI that hosts reach with Proxy GFD
 * Management: the commands that CXL r4.0 Tables 8-215 and 8-308 make
 * mandatory there. Those that are optional there are not provided: the
 * spec does not say which host would own the references that one takes,
 * nor whether one host may see the SAT entries and QoS limits of others.
 */
static const struct cxl_cmd cxl_cmd_set_gfd_host[256][256] = {
    [INFOSTAT][IS_IDENTIFY] = { "IDENTIFY", cmd_infostat_identify, 0, 0 },
    [INFOSTAT][BACKGROUND_OPERATION_STATUS] = { "BACKGROUND_OPERATION_STATUS",
        cmd_infostat_bg_op_sts, 0, 0 },
    [LOGS][GET_SUPPORTED] = { "LOGS_GET_SUPPORTED", cmd_logs_get_supported, 0,
                              0 },
    [LOGS][GET_LOG] = { "LOGS_GET_LOG", cmd_logs_get_log, 0x18, 0 },
    [PBR_COMPONENT][READ_CDAT] = { "PBR_COMPONENT_READ_CDAT",
                                   cmd_pbr_read_cdat, 0x14, 0 },
    [IDENTIFY][MEMORY_DEVICE] = { "IDENTIFY_MEMORY_DEVICE",
        cmd_gfd_identify_memory_device, 0, 0 },
    [GFD_COMPONENT_MGMT][IDENTIFY_GFD] = { "GFD_IDENTIFY_GFD",
                                           cmd_gfd_identify, 0, 0 },
    [GFD_COMPONENT_MGMT][GET_GFD_STATUS] = { "GFD_GET_GFD_STATUS",
                                             cmd_gfd_get_status, 0, 0 },
    [GFD_COMPONENT_MGMT][GET_GFD_DC_REGION_CONFIG] = {
        "GFD_GET_GFD_DC_REGION_CONFIG", cmd_gfd_get_dc_region_config, 4, 0 },
    [GFD_COMPONENT_MGMT][GET_GFD_DC_REGION_EXT_LISTS] = {
        "GFD_GET_GFD_DC_REGION_EXT_LISTS", cmd_gfd_get_dc_region_ext_lists,
        0xc, 0 },
    [GFD_COMPONENT_MGMT][GET_GDT_CONFIG] = { "GFD_GET_GDT_CONFIG",
                                             cmd_gfd_get_gdt_config, 6, 0 },
    [GFD_COMPONENT_MGMT][SET_GDT_CONFIG] = { "GFD_SET_GDT_CONFIG",
        cmd_gfd_set_gdt_config, ~0, CXL_MBOX_IMMEDIATE_CONFIG_CHANGE },
};

/*
 * The FM Interface of a GFD, the CCI that FMs reach over its PBR link with
 * Fabric Crawl Out: the Generic Component commands that CXL r4.0 Table
 * 8-215 makes mandatory there (MGFD), but for those that a GFD sends, and
 * the memory device commands
 * that Table 8-308 makes mandatory there: Identify Memory Device, those of
 * the Health Information and Alerts Command Set, and the GFD Component
 * Management commands. Timestamp is optional there, and not provided.
 */
static const struct cxl_cmd cxl_cmd_set_gfd_fm[256][256] = {
    [INFOSTAT][IS_IDENTIFY] = { "IDENTIFY", cmd_infostat_identify, 0, 0 },
    [INFOSTAT][BACKGROUND_OPERATION_STATUS] = { "BACKGROUND_OPERATION_STATUS",
        cmd_infostat_bg_op_sts, 0, 0 },
    [INFOSTAT][GET_RESPONSE_MSG_LIMIT] = { "GET_RESPONSE_MSG_LIMIT",
                                           cmd_get_response_msg_limit, 0, 0 },
    [INFOSTAT][SET_RESPONSE_MSG_LIMIT] = { "SET_RESPONSE_MSG_LIMIT",
                                           cmd_set_response_msg_limit, 1, 0 },
    [EVENTS][GET_RECORDS] = { "EVENTS_GET_RECORDS",
                              cmd_gfd_get_event_records, 1, 0 },
    [EVENTS][CLEAR_RECORDS] = { "EVENTS_CLEAR_RECORDS",
                                cmd_gfd_clear_event_records, ~0,
                                CXL_MBOX_IMMEDIATE_LOG_CHANGE },
    [EVENTS][GET_MCTP_EVENT_INTERRUPT_POLICY] = {
        "EVENTS_GET_MCTP_EVENT_INTERRUPT_POLICY",
        cmd_gfd_get_mctp_event_int_policy, 0, 0 },
    [EVENTS][SET_MCTP_EVENT_INTERRUPT_POLICY] = {
        "EVENTS_SET_MCTP_EVENT_INTERRUPT_POLICY",
        cmd_gfd_set_mctp_event_int_policy, 2,
        CXL_MBOX_IMMEDIATE_POLICY_CHANGE },
    [LOGS][GET_SUPPORTED] = { "LOGS_GET_SUPPORTED", cmd_logs_get_supported, 0,
                              0 },
    [LOGS][GET_LOG] = { "LOGS_GET_LOG", cmd_logs_get_log, 0x18, 0 },
    [PBR_COMPONENT][IDENTIFY_PBR_COMPONENT] = {
        "PBR_COMPONENT_IDENTIFY_PBR_COMPONENT", cmd_pbr_identify_component,
        0, 0 },
    [PBR_COMPONENT][CLAIM_OWNERSHIP] = { "PBR_COMPONENT_CLAIM_OWNERSHIP",
                                         cmd_pbr_claim_ownership, 0x15, 0 },
    [PBR_COMPONENT][READ_CDAT] = { "PBR_COMPONENT_READ_CDAT",
                                   cmd_pbr_read_cdat, 0x14, 0 },
    [IDENTIFY][MEMORY_DEVICE] = { "IDENTIFY_MEMORY_DEVICE",
        cmd_gfd_identify_memory_device, 0, 0 },
    [HEALTH_INFO_ALERTS][GET_HEALTH_INFO] = {
        "HEALTH_INFO_ALERTS_GET_HEALTH_INFO", cmd_gfd_get_health_info, 0, 0 },
    [HEALTH_INFO_ALERTS][GET_ALERT_CONFIG] = {
        "HEALTH_INFO_ALERTS_GET_ALERT_CONFIG",
        cmd_get_alert_config, 0, 0 },
    [HEALTH_INFO_ALERTS][SET_ALERT_CONFIG] = {
        "HEALTH_INFO_ALERTS_SET_ALERT_CONFIG",
        cmd_set_alert_config, 12, CXL_MBOX_IMMEDIATE_POLICY_CHANGE },
    [GFD_COMPONENT_MGMT][IDENTIFY_GFD] = { "GFD_IDENTIFY_GFD",
                                           cmd_gfd_identify, 0, 0 },
    [GFD_COMPONENT_MGMT][GET_GFD_STATUS] = { "GFD_GET_GFD_STATUS",
                                             cmd_gfd_get_status, 0, 0 },
    [GFD_COMPONENT_MGMT][GET_GFD_DC_REGION_CONFIG] = {
        "GFD_GET_GFD_DC_REGION_CONFIG", cmd_gfd_get_dc_region_config, 4, 0 },
    [GFD_COMPONENT_MGMT][SET_GFD_DC_REGION_CONFIG] = {
        "GFD_SET_GFD_DC_REGION_CONFIG", cmd_gfd_set_dc_region_config, 0x28,
        CXL_MBOX_CONFIG_CHANGE_COLD_RESET | CXL_MBOX_IMMEDIATE_CONFIG_CHANGE |
        CXL_MBOX_IMMEDIATE_DATA_CHANGE },
    [GFD_COMPONENT_MGMT][GET_GFD_DC_REGION_EXT_LISTS] = {
        "GFD_GET_GFD_DC_REGION_EXT_LISTS", cmd_gfd_get_dc_region_ext_lists,
        0xc, 0 },
    [GFD_COMPONENT_MGMT][GET_GFD_DMP_CONFIG] = { "GFD_GET_GFD_DMP_CONFIG",
                                                 cmd_gfd_get_dmp_config, 4,
                                                 0 },
    [GFD_COMPONENT_MGMT][SET_GFD_DMP_CONFIG] = { "GFD_SET_GFD_DMP_CONFIG",
        cmd_gfd_set_dmp_config, ~0, CXL_MBOX_IMMEDIATE_CONFIG_CHANGE },
    [GFD_COMPONENT_MGMT][GFD_DC_ADD] = { "GFD_DC_ADD", cmd_gfd_dc_add, ~0,
                                         CXL_MBOX_IMMEDIATE_CONFIG_CHANGE },
    [GFD_COMPONENT_MGMT][GFD_DC_RELEASE] = { "GFD_DC_RELEASE",
        cmd_gfd_dc_release, ~0,
        CXL_MBOX_CONFIG_CHANGE_COLD_RESET | CXL_MBOX_IMMEDIATE_CONFIG_CHANGE |
        CXL_MBOX_IMMEDIATE_DATA_CHANGE },
    [GFD_COMPONENT_MGMT][GFD_DC_ADD_REFERENCE] = { "GFD_DC_ADD_REFERENCE",
        cmd_gfd_dc_add_reference, 0x10,
        CXL_MBOX_CONFIG_CHANGE_COLD_RESET | CXL_MBOX_CONFIG_CHANGE_CONV_RESET |
        CXL_MBOX_CONFIG_CHANGE_CXL_RESET | CXL_MBOX_IMMEDIATE_CONFIG_CHANGE },
    [GFD_COMPONENT_MGMT][GFD_DC_REMOVE_REFERENCE] = {
        "GFD_DC_REMOVE_REFERENCE", cmd_gfd_dc_remove_reference, 0x10,
        CXL_MBOX_CONFIG_CHANGE_COLD_RESET | CXL_MBOX_CONFIG_CHANGE_CONV_RESET |
        CXL_MBOX_CONFIG_CHANGE_CXL_RESET | CXL_MBOX_IMMEDIATE_CONFIG_CHANGE },
    [GFD_COMPONENT_MGMT][GFD_DC_LIST_TAGS] = { "GFD_DC_LIST_TAGS",
                                               cmd_gfd_dc_list_tags, 8, 0 },
    [GFD_COMPONENT_MGMT][GET_GFD_SAT_ENTRY] = { "GFD_GET_GFD_SAT_ENTRY",
                                                cmd_gfd_get_sat_entry, 6, 0 },
    [GFD_COMPONENT_MGMT][SET_GFD_SAT_ENTRY] = { "GFD_SET_GFD_SAT_ENTRY",
        cmd_gfd_set_sat_entry, ~0, CXL_MBOX_IMMEDIATE_CONFIG_CHANGE },
    [GFD_COMPONENT_MGMT][GET_GFD_QOS_CONTROL] = { "GFD_GET_GFD_QOS_CONTROL",
                                                  cmd_gfd_get_qos_control, 0,
                                                  0 },
    [GFD_COMPONENT_MGMT][SET_GFD_QOS_CONTROL] = { "GFD_SET_GFD_QOS_CONTROL",
        cmd_gfd_set_qos_control, 7, CXL_MBOX_IMMEDIATE_POLICY_CHANGE },
    [GFD_COMPONENT_MGMT][GET_GFD_QOS_STATUS] = { "GFD_GET_GFD_QOS_STATUS",
                                                 cmd_gfd_get_qos_status, 0,
                                                 0 },
    [GFD_COMPONENT_MGMT][GET_GFD_QOS_BW_LIMIT] = {
        "GFD_GET_GFD_QOS_BW_LIMIT", cmd_gfd_get_qos_bw_limit, 4, 0 },
    [GFD_COMPONENT_MGMT][SET_GFD_QOS_BW_LIMIT] = {
        "GFD_SET_GFD_QOS_BW_LIMIT", cmd_gfd_set_qos_bw_limit, ~0,
        CXL_MBOX_CONFIG_CHANGE_COLD_RESET | CXL_MBOX_IMMEDIATE_CONFIG_CHANGE |
        CXL_MBOX_IMMEDIATE_DATA_CHANGE },
};

static const struct cxl_cmd cxl_cmd_set_fm_dcd[256][256] = {
    [FMAPI_DCD_MGMT][GET_DCD_INFO] = { "GET_DCD_INFO",
        cmd_fm_get_dcd_info, 0, 0 },
    [FMAPI_DCD_MGMT][GET_HOST_DC_REGION_CONFIG] = { "GET_HOST_DC_REGION_CONFIG",
        cmd_fm_get_host_dc_region_config, 4, 0 },
    [FMAPI_DCD_MGMT][SET_DC_REGION_CONFIG] = { "SET_DC_REGION_CONFIG",
        cmd_fm_set_dc_region_config, 16,
        (CXL_MBOX_CONFIG_CHANGE_COLD_RESET |
         CXL_MBOX_CONFIG_CHANGE_CONV_RESET |
         CXL_MBOX_CONFIG_CHANGE_CXL_RESET |
         CXL_MBOX_IMMEDIATE_CONFIG_CHANGE |
         CXL_MBOX_IMMEDIATE_DATA_CHANGE) },
    [FMAPI_DCD_MGMT][GET_DC_REGION_EXTENT_LIST] = { "GET_DC_REGION_EXTENT_LIST",
        cmd_fm_get_dc_region_extent_list, 12, 0 },
    [FMAPI_DCD_MGMT][INITIATE_DC_ADD] = { "INIT_DC_ADD",
        cmd_fm_initiate_dc_add, ~0,
        (CXL_MBOX_CONFIG_CHANGE_COLD_RESET |
        CXL_MBOX_CONFIG_CHANGE_CONV_RESET |
        CXL_MBOX_CONFIG_CHANGE_CXL_RESET |
        CXL_MBOX_IMMEDIATE_CONFIG_CHANGE |
        CXL_MBOX_IMMEDIATE_DATA_CHANGE) },
    [FMAPI_DCD_MGMT][INITIATE_DC_RELEASE] = { "INIT_DC_RELEASE",
        cmd_fm_initiate_dc_release, ~0,
        (CXL_MBOX_CONFIG_CHANGE_COLD_RESET |
         CXL_MBOX_CONFIG_CHANGE_CONV_RESET |
         CXL_MBOX_CONFIG_CHANGE_CXL_RESET |
         CXL_MBOX_IMMEDIATE_CONFIG_CHANGE |
         CXL_MBOX_IMMEDIATE_DATA_CHANGE) },
};

/*
 * While the command is executing in the background, the device should
 * update the percentage complete in the Background Command Status Register
 * at least once per second.
 */

#define CXL_MBOX_BG_UPDATE_FREQ 1000UL

int cxl_process_cci_message(CXLCCI *cci, uint8_t set, uint8_t cmd,
                            size_t len_in, uint8_t *pl_in, size_t *len_out,
                            uint8_t *pl_out, bool *bg_started)
{
    int ret;
    const struct cxl_cmd *cxl_cmd;
    opcode_handler h;
    CXLDeviceState *cxl_dstate;

    *len_out = 0;
    cxl_cmd = &cci->cxl_cmd_set[set][cmd];
    h = cxl_cmd->handler;
    if (!h) {
        qemu_log_mask(LOG_UNIMP, "Command %04xh not implemented\n",
                      set << 8 | cmd);
        return CXL_MBOX_UNSUPPORTED;
    }

    /*
     * Management of a PBR component requires that a primary FM is
     * registered: it accepts only a few commands from any other FM (CXL
     * r4.0 Section 7.7.12.2), and those that a host sends to its GAE. The
     * others "shall fail with Unsupported Request", here the Unsupported
     * return code (Table 8-208). Refuse them before any other check, so
     * that they fail the same way whatever their payload.
     */
    if (cxl_pbr_cci_restricted(cci) &&
        !cxl_pbr_cmd_allowed_restricted(cci, set, cmd)) {
        return CXL_MBOX_UNSUPPORTED;
    }

    if (len_in != cxl_cmd->in && cxl_cmd->in != ~0) {
        return CXL_MBOX_INVALID_PAYLOAD_LENGTH;
    }

    /* Only one bg command at a time */
    if ((cxl_cmd->effect & CXL_MBOX_BACKGROUND_OPERATION) &&
        cci->bg.runtime > 0) {
        return CXL_MBOX_BUSY;
    }

    /* forbid any selected commands while the media is disabled */
    if (object_dynamic_cast(OBJECT(cci->d), TYPE_CXL_TYPE3)) {
        cxl_dstate = &CXL_TYPE3(cci->d)->cxl_dstate;

        if (cxl_dev_media_disabled(cxl_dstate)) {
            if (h == cmd_events_get_records ||
                h == cmd_ccls_get_partition_info ||
                h == cmd_ccls_set_lsa ||
                h == cmd_ccls_get_lsa ||
                h == cmd_logs_get_log ||
                h == cmd_media_get_poison_list ||
                h == cmd_media_inject_poison ||
                h == cmd_media_clear_poison ||
                h == cmd_sanitize_overwrite ||
                h == cmd_firmware_update_transfer ||
                h == cmd_firmware_update_activate) {
                return CXL_MBOX_MEDIA_DISABLED;
            }
        }
    }

    ret = (*h)(cxl_cmd, pl_in, len_in, pl_out, len_out, cci);
    if ((cxl_cmd->effect & CXL_MBOX_BACKGROUND_OPERATION) &&
        ret == CXL_MBOX_BG_STARTED) {
        *bg_started = true;
    } else {
        *bg_started = false;
    }

    /* Set bg and the return code */
    if (*bg_started) {
        uint64_t now;

        cci->bg.opcode = (set << 8) | cmd;

        cci->bg.complete_pct = 0;
        cci->bg.aborted = false;
        cci->bg.ret_code = 0;

        now = qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL);
        cci->bg.starttime = now;
        timer_mod(cci->bg.timer, now + CXL_MBOX_BG_UPDATE_FREQ);
    }

    return ret;
}

static void bg_timercb(void *opaque)
{
    CXLCCI *cci = opaque;
    uint64_t now, total_time;

    qemu_mutex_lock(&cci->bg.lock);

    now = qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL);
    total_time = cci->bg.starttime + cci->bg.runtime;

    if (now >= total_time) { /* we are done */
        uint16_t ret = CXL_MBOX_SUCCESS;

        cci->bg.complete_pct = 100;
        cci->bg.ret_code = ret;
        switch (cci->bg.opcode) {
        case 0x0201: /* fw transfer */
            __do_firmware_xfer(cci);
            break;
        case 0x4400: /* sanitize */
        {
            CXLType3Dev *ct3d = CXL_TYPE3(cci->d);

            __do_sanitization(ct3d);
            cxl_dev_enable_media(&ct3d->cxl_dstate);
        }
        break;
        case 0x4402: /* Media Operations sanitize */
        {
            CXLType3Dev *ct3d = CXL_TYPE3(cci->d);
            __do_sanitize(ct3d);
        }
        break;
        case 0x4304: /* scan media */
        {
            CXLType3Dev *ct3d = CXL_TYPE3(cci->d);

            __do_scan_media(ct3d);
            break;
        }
        default:
            __builtin_unreachable();
            break;
        }
    } else {
        /* estimate only */
        cci->bg.complete_pct =
            100 * (now - cci->bg.starttime) / cci->bg.runtime;
        timer_mod(cci->bg.timer, now + CXL_MBOX_BG_UPDATE_FREQ);
    }

    if (cci->bg.complete_pct == 100) {
        /* TODO: generalize to switch CCI */
        CXLType3Dev *ct3d = CXL_TYPE3(cci->d);
        CXLDeviceState *cxl_dstate = &ct3d->cxl_dstate;
        PCIDevice *pdev = PCI_DEVICE(cci->d);

        cci->bg.starttime = 0;
        /* registers are updated, allow new bg-capable cmds */
        cci->bg.runtime = 0;

        if (msix_enabled(pdev)) {
            msix_notify(pdev, cxl_dstate->mbox_msi_n);
        } else if (msi_enabled(pdev)) {
            msi_notify(pdev, cxl_dstate->mbox_msi_n);
        }
    }

    qemu_mutex_unlock(&cci->bg.lock);
}

static void cxl_rebuild_cel(CXLCCI *cci)
{
    cci->cel_size = 0; /* Reset for a fresh build */
    for (int set = 0; set < 256; set++) {
        for (int cmd = 0; cmd < 256; cmd++) {
            if (cci->cxl_cmd_set[set][cmd].handler) {
                const struct cxl_cmd *c = &cci->cxl_cmd_set[set][cmd];
                struct cel_log *log =
                    &cci->cel_log[cci->cel_size];

                log->opcode = (set << 8) | cmd;
                log->effect = c->effect;
                cci->cel_size++;
            }
        }
    }
}

void cxl_init_physical_port_control(CXLPhyPortPerst *perst)
{
    qemu_mutex_init(&perst->lock);
    perst->issued_assert_perst = false;
    /*
     * Assert PERST involves physical port to be in
     * hold reset phase for minimum 100ms. No other
     * physical port control requests are entertained
     * until Deassert PERST command.
     */
    perst->asrt_time = ASSERT_WAIT_TIME_MS;
}

void cxl_init_cci(CXLCCI *cci, size_t payload_max)
{
    cci->payload_max = payload_max;
    cxl_rebuild_cel(cci);

    cci->bg.complete_pct = 0;
    cci->bg.starttime = 0;
    cci->bg.runtime = 0;
    cci->bg.aborted = false;
    cci->bg.timer = timer_new_ms(QEMU_CLOCK_VIRTUAL,
                                 bg_timercb, cci);
    qemu_mutex_init(&cci->bg.lock);

    memset(&cci->fw, 0, sizeof(cci->fw));
    cci->fw.active_slot = 1;
    cci->fw.slot[cci->fw.active_slot - 1] = true;
    cci->initialized = true;
}

void cxl_destroy_cci(CXLCCI *cci)
{
    qemu_mutex_destroy(&cci->bg.lock);
    timer_free(cci->bg.timer);
    cci->bg.timer = NULL;
    cci->initialized = false;
}

static void cxl_copy_cci_commands(CXLCCI *cci, const struct cxl_cmd (*cxl_cmds)[256])
{
    for (int set = 0; set < 256; set++) {
        for (int cmd = 0; cmd < 256; cmd++) {
            if (cxl_cmds[set][cmd].handler) {
                cci->cxl_cmd_set[set][cmd] = cxl_cmds[set][cmd];
            }
        }
    }
}

void cxl_add_cci_commands(CXLCCI *cci, const struct cxl_cmd (*cxl_cmd_set)[256],
                                 size_t payload_max)
{
    cci->payload_max = MAX(payload_max, cci->payload_max);
    cxl_copy_cci_commands(cci, cxl_cmd_set);
    cxl_rebuild_cel(cci);
}

void cxl_initialize_mailbox_swcci(CXLCCI *cci, DeviceState *intf,
                                  DeviceState *d, size_t payload_max)
{
    CXLPBRSwitch *pbr;

    cxl_copy_cci_commands(cci, cxl_cmd_set_sw);
    cci->d = d;
    cci->intf = intf;
    if (cxl_pbr_state_from_cci(cci)) {
        cxl_copy_cci_commands(cci, cxl_cmd_set_pbr_component);
    }
    if (cxl_gae_from_cci(cci)) {
        cxl_copy_cci_commands(cci, cxl_cmd_set_gae);
    }
    pbr = cxl_pbr_switch_from_cci(cci);
    if (pbr && pbr->x_mailbox_fmapi) {
        cxl_copy_cci_commands(cci, cxl_cmd_set_pbr_switch);
        if (pbr->num_rgts) {
            cxl_copy_cci_commands(cci, cxl_cmd_set_pbr_switch_rgt);
        }
        if (pbr->gaes) {
            cxl_copy_cci_commands(cci, cxl_cmd_set_gae_mgmt);
        }
    }
    cxl_init_cci(cci, payload_max);
}

/*
 * The MCTP-based CCI of the PBR switch @d, hosted by the switch: the
 * Generic Component, Physical Switch, PBR Component and PBR Switch
 * Command Sets, as CXL r4.0 Tables 8-215 and 8-397 require on the Switch
 * MCTP CCI of a PBR switch, the GAE Management Command Set, if the switch
 * supports GAEs, and the Virtual Switch Command Set, which Section
 * 7.6.7.2 requires of a switch with more than one VCS.
 */
void cxl_initialize_pbr_switch_fm_cci(CXLCCI *cci, DeviceState *d,
                                      size_t payload_max)
{
    CXLPBRSwitch *pbr = CXL_PBR_SWITCH(d);

    cxl_copy_cci_commands(cci, cxl_cmd_set_pbr_switch_fm);
    cxl_copy_cci_commands(cci, cxl_cmd_set_pbr_component);
    cxl_copy_cci_commands(cci, cxl_cmd_set_pbr_switch);
    cxl_copy_cci_commands(cci, cxl_cmd_set_pbr_switch_vcs);
    if (pbr->num_rgts) {
        cxl_copy_cci_commands(cci, cxl_cmd_set_pbr_switch_rgt);
    }
    if (pbr->gaes) {
        cxl_copy_cci_commands(cci, cxl_cmd_set_gae_mgmt);
    }
    cci->d = d;
    cci->intf = d;
    cxl_init_cci(cci, payload_max);
}

/*
 * The FM Interface of the GFD @d, the CCI that FMs reach over its PBR link
 * (CXL r4.0 Section 7.7.11.6), hosted by the GFD
 */
void cxl_initialize_gfd_fm_cci(CXLCCI *cci, DeviceState *d,
                               size_t payload_max)
{
    cxl_copy_cci_commands(cci, cxl_cmd_set_gfd_fm);
    cci->d = d;
    cci->intf = d;
    cxl_init_cci(cci, payload_max);
}

/*
 * The Host Interface of the GFD @d, the CCI that hosts reach with Proxy
 * GFD Management through their GAE (CXL r4.0 Section 7.7.14.10), hosted by
 * the GFD. Its requests come from the Host Edge Port PIDs of the GAEs.
 */
void cxl_initialize_gfd_host_cci(CXLCCI *cci, DeviceState *d,
                                 size_t payload_max)
{
    cxl_copy_cci_commands(cci, cxl_cmd_set_gfd_host);
    cci->d = d;
    cci->intf = d;
    cci->pbr_host_interface = true;
    cxl_init_cci(cci, payload_max);
}

void cxl_initialize_mailbox_t3(CXLCCI *cci, DeviceState *d, size_t payload_max)
{
    CXLType3Dev *ct3d = CXL_TYPE3(d);

    cxl_copy_cci_commands(cci, cxl_cmd_set);
    if (ct3d->dc.num_regions) {
        cxl_copy_cci_commands(cci, cxl_cmd_set_dcd);
    }
    cci->d = d;

    /* No separation for PCI MB as protocol handled in PCI device */
    cci->intf = d;
    cxl_init_cci(cci, payload_max);
}

void cxl_destroy_mailbox_t3(CXLType3Dev *ct3d)
{
    if (ct3d->cci.initialized) {
        cxl_destroy_cci(&ct3d->cci);
    }
    /*
     * An in-flight Media Operations sanitize is only advanced by this CCI's
     * background timer; with the CCI gone the operation can never complete,
     * so its state would otherwise be leaked (CXL r4.0 Section 8.2.9.4).
     */
    cxl_discard_media_op_sanitize(ct3d);
}

static const struct cxl_cmd cxl_cmd_set_t3_ld[256][256] = {
    [INFOSTAT][IS_IDENTIFY] = { "IDENTIFY", cmd_infostat_identify, 0, 0 },
    [LOGS][GET_SUPPORTED] = { "LOGS_GET_SUPPORTED", cmd_logs_get_supported, 0,
                              0 },
    [LOGS][GET_LOG] = { "LOGS_GET_LOG", cmd_logs_get_log, 0x18, 0 },
};

void cxl_initialize_t3_ld_cci(CXLCCI *cci, DeviceState *d, DeviceState *intf,
                               size_t payload_max)
{
    cxl_copy_cci_commands(cci, cxl_cmd_set_t3_ld);
    cci->d = d;
    cci->intf = intf;
    cxl_init_cci(cci, payload_max);
}

static const struct cxl_cmd cxl_cmd_set_t3_fm_owned_ld_mctp[256][256] = {
    [INFOSTAT][IS_IDENTIFY] = { "IDENTIFY", cmd_infostat_identify, 0,  0},
    [INFOSTAT][GET_RESPONSE_MSG_LIMIT] = { "GET_RESPONSE_MSG_LIMIT",
                                           cmd_get_response_msg_limit, 0, 0 },
    [INFOSTAT][SET_RESPONSE_MSG_LIMIT] = { "SET_RESPONSE_MSG_LIMIT",
                                           cmd_set_response_msg_limit, 1, 0 },
    [LOGS][GET_SUPPORTED] = { "LOGS_GET_SUPPORTED", cmd_logs_get_supported, 0,
                              0 },
    [LOGS][GET_LOG] = { "LOGS_GET_LOG", cmd_logs_get_log, 0x18, 0 },
    [TIMESTAMP][GET] = { "TIMESTAMP_GET", cmd_timestamp_get, 0, 0 },
    [PBR_COMPONENT][IDENTIFY_PBR_COMPONENT] = {
        "PBR_COMPONENT_IDENTIFY_PBR_COMPONENT", cmd_pbr_identify_component,
        0, 0 },
    [PBR_COMPONENT][READ_CDAT] = { "PBR_COMPONENT_READ_CDAT",
                                   cmd_pbr_read_cdat, 0x14, 0 },
    [TUNNEL][MANAGEMENT_COMMAND] = { "TUNNEL_MANAGEMENT_COMMAND",
                                     cmd_tunnel_management_cmd, ~0, 0 },
};

void cxl_initialize_t3_fm_owned_ld_mctpcci(CXLCCI *cci, DeviceState *d,
                                           DeviceState *intf,
                                           size_t payload_max)
{
    CXLType3Dev *ct3d = CXL_TYPE3(d);

    cxl_copy_cci_commands(cci, cxl_cmd_set_t3_fm_owned_ld_mctp);
    if (ct3d->dc.num_regions) {
        cxl_copy_cci_commands(cci, cxl_cmd_set_fm_dcd);
    }
    cci->d = d;
    cci->intf = intf;
    cxl_init_cci(cci, payload_max);
}

static const struct cxl_cmd cxl_cmd_set_usp_mctp[256][256] = {
    [INFOSTAT][IS_IDENTIFY] = { "IDENTIFY", cmd_infostat_identify, 0, 0 },
    [INFOSTAT][GET_RESPONSE_MSG_LIMIT] = { "GET_RESPONSE_MSG_LIMIT",
                                           cmd_get_response_msg_limit, 0, 0 },
    [INFOSTAT][SET_RESPONSE_MSG_LIMIT] = { "SET_RESPONSE_MSG_LIMIT",
                                           cmd_set_response_msg_limit, 1, 0 },
    [LOGS][GET_SUPPORTED] = { "LOGS_GET_SUPPORTED", cmd_logs_get_supported,
                              0, 0 },
    [LOGS][GET_LOG] = { "LOGS_GET_LOG", cmd_logs_get_log, 0x18, 0 },
    [PHYSICAL_SWITCH][IDENTIFY_SWITCH_DEVICE] = { "IDENTIFY_SWITCH_DEVICE",
        cmd_identify_switch_device, 0, 0 },
    [PHYSICAL_SWITCH][GET_PHYSICAL_PORT_STATE] = { "SWITCH_PHYSICAL_PORT_STATS",
        cmd_get_physical_port_state, ~0, 0 },
    [TUNNEL][MANAGEMENT_COMMAND] = { "TUNNEL_MANAGEMENT_COMMAND",
                                     cmd_tunnel_management_cmd, ~0, 0 },
};

/*
 * With @gae, test-only, the CCI also operates as the GAE of the VCS of
 * upstream port @d, as "A Mailbox CCI configured for FM use is permitted
 * to" do, with the GAE commands that "may optionally be supported" then
 * (CXL r4.0 Table 8-397 footnote 4, Switch MCTP column of 5800h-580Bh).
 * The GAE stays that of the Switch Mailbox CCI with gae=on, which must be
 * realized first: its function does the DMA of the GAE.
 */
bool cxl_initialize_usp_mctpcci(CXLCCI *cci, DeviceState *d, DeviceState *intf,
                                size_t payload_max, bool gae, Error **errp)
{
    CXLPBRSwitch *pbr;

    cci->d = d;
    cci->intf = intf;
    if (gae && !cxl_gae_from_cci(cci)) {
        error_setg(errp, "x-gae needs the upstream port of a PBR switch "
                   "whose VCS has a GAE, a cxl-switch-mailbox-cci with "
                   "gae=on realized before");
        cci->d = NULL;
        cci->intf = NULL;
        return false;
    }
    cxl_copy_cci_commands(cci, cxl_cmd_set_usp_mctp);
    if (cxl_pbr_state_from_cci(cci)) {
        cxl_copy_cci_commands(cci, cxl_cmd_set_pbr_component);
    }
    if (gae) {
        cxl_copy_cci_commands(cci, cxl_cmd_set_gae);
    }
    /*
     * The PBR Switch Command Set is required on the MCTP-based CCIs of a
     * PBR switch (CXL r4.0 Section 7.7.13).
     */
    pbr = cxl_pbr_switch_from_cci(cci);
    if (pbr) {
        cxl_copy_cci_commands(cci, cxl_cmd_set_pbr_switch);
        if (pbr->num_rgts) {
            cxl_copy_cci_commands(cci, cxl_cmd_set_pbr_switch_rgt);
        }
    }
    cxl_init_cci(cci, payload_max);

    return true;
}
