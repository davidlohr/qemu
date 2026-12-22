/*
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Copyright Huawei 2026
 *
 * Author: Jonathan Cameron <jonathan.cameron@huawei.com>
 *
 * CXL MCTP device
 *
 * TODO:
 * - More complete sanity checking of command flags etc.
 */

#include "qemu/osdep.h"
#include "qapi/error.h"
#include "qemu/log.h"

#include "hw/pci/pci_device.h"
#include "hw/core/qdev-properties.h"
#include "hw/cxl/cxl.h"
#include "hw/pci-bridge/cxl_upstream_port.h"
#include "hw/pci/pcie.h"
#include "hw/pci/pcie_port.h"
#include "hw/usb/usb.h"
#include "hw/usb/desc.h"
#include "net/mctp.h"
#include "hw/cxl/cxl_mailbox.h"

/* TODO: Move to header */

/* DMTF DSP0234 CXL Fabric Manager API over MCTP Binding Specification */
#define MCTP_MT_CXL_FMAPI 0x7
/*
 * DMTF DSP0281 CXL Type 3 Device Component Command Interface over MCTP
 * Binding Specification
 */
#define MCTP_MT_CXL_TYPE3 0x8
typedef struct CXLMCTPMessage {
    /*
     * DSP0236 (MCTP Base) Integrity Check + Message Type
     * DSP0234/DSP0281 (CXL bindings) state no Integrity Check
     * so just the message type.
     */
    uint8_t message_type;
    /* Remaining fields from CXL r3.0 Table 7-14 CCI Message Format */
    uint8_t category;
    uint8_t tag;
    uint8_t rsvd;
    /*
     * CXL r3.0 - Table 8-36 Generic Component Command Opcodes:
     * Command opcode is split into two sub fields
     */
    uint8_t command;
    uint8_t command_set;
    /* Only bits 4:0 of pl_length[2] are part of the length */
    uint8_t pl_length[3];
    uint16_t rc;
    uint16_t vendor_status;
    uint8_t payload[];
} QEMU_PACKED CXLMCTPMessage;

/* DSP0283 1.0.0 Figure 5 */
typedef struct MCTPUSBPacket {
    uint16_t dmtf_id;
    uint8_t resv;
    uint8_t length;
    /* Do we see the header? */
    MCTPPacket mctp;
} MCTPUSBPacket;

#define MCTP_CXL_MAILBOX_BYTES 128

#define MCTP_USB_DMTF_ID 0x1AB4
/*
 * The Length of the DSP0283 1.0 transport header is 8 bits and counts the
 * transport header too, so a packet is at most 255 bytes. A bulk transfer
 * carries one or more whole packets.
 */
#define MCTP_USB_PKT_MAX 255
/*
 * DSP0236 baseline transmission unit, the packet payload every MCTP
 * endpoint accepts: responses are sent in packets of at most this payload,
 * as the device does not know the MTU of the host.
 */
#define MCTP_USB_BTU 64
/* A response packet, framed for USB, in the queue of packets to send */
#define MCTP_USB_TX_SLOT (sizeof(MCTPUSBPacket) + MCTP_USB_BTU)
/*
 * CXL r4.0 Table 8-216 (Identify, Maximum Supported Message Size): a
 * component supports a Message Payload of at most 1024 bytes, discards any
 * received message larger than the size it advertises "in a manner that
 * prevents any internal receiver hardware errors", and returns Invalid
 * Payload Length for it. A request is reassembled up to its message type,
 * the CCI message header (Table 7-16) and 1024 bytes of Message Payload;
 * MCTP control requests are much smaller.
 */
#define MCTP_CXL_MAX_PAYLOAD 1024
#define MCTP_USB_RX_MAX (sizeof(CXLMCTPMessage) + MCTP_CXL_MAX_PAYLOAD)

enum cxl_dev_type {
    cxl_type3,
    cxl_switch,
};

typedef struct USBCXLMCTPState {
    USBDevice dev;
    DeviceState *target;
    CXLCCI *cci;
    enum cxl_dev_type type;
    uint8_t my_eid;
    bool x_gae;
    /* The request message being reassembled, from SOM to EOM */
    bool building_input;
    bool rx_too_big;
    uint8_t rx_seq; /* Pkt Seq # of the last packet */
    size_t rx_len; /* Bytes of message in pack->mctp.payload */
/* Space for building a response message */
#define MCTPUSBCXL_MAX_SIZE (1024 * 1024)
    MCTPUSBPacket *pack; /* Header of the SOM packet, then the message */
    /*
     * Response packets waiting for IN transfers, one per transfer, each in
     * a slot of MCTP_USB_TX_SLOT bytes; those before tx_off are sent.
     */
#define MCTP_USB_TX_MAX (2 * MCTPUSBCXL_MAX_SIZE)
    GByteArray *tx;
    size_t tx_off;
} USBCLXMCTState;

#include "hw/cxl/cxl_pbr.h"
#define TYPE_USB_CXL_MCTP "usb-cxl-mctp"

/* Command sets, private to cxl-mailbox-utils.c upstream */
#define PHYSICAL_SWITCH 0x51
#define GLOBAL_MEM_ACCESS_EP 0x58
#define GLOBAL_MEM_ACCESS_EP_MGMT 0x59
OBJECT_DECLARE_SIMPLE_TYPE(USBCXLMCTPState, USB_CXL_MCTP)

enum {
    STR_MANUFACTURER = 1,
    STR_PRODUCT,
    STR_SERIALNUMBER,
    STR_MCTP,
    STR_CONFIG_FULL,
    STR_CONFIG_HIGH,
    STR_CONFIG_SUPER,
};

static const USBDescStrings desc_strings = {
    [STR_MANUFACTURER] = "QEMU",
    [STR_PRODUCT] = "QEMU CXL MCTP",
    [STR_SERIALNUMBER] = "34618",
    [STR_MCTP] = "MCTP",
    [STR_CONFIG_FULL] = "Full speed config (usb 1.1)",
    [STR_CONFIG_HIGH] = "High speed config (usb 2.0)",
    [STR_CONFIG_SUPER] = "Super speed config (usb 3.0)",
};

static const USBDescIface desc_iface_full = {
    .bInterfaceNumber = 0,
    .bNumEndpoints = 2,
    .bInterfaceClass = USB_CLASS_MCTP,
    .bInterfaceSubClass = 0x0,
    .bInterfaceProtocol = 0x1,
    .iInterface = STR_MCTP,
    .eps = (USBDescEndpoint[]) {
        {
             /* DSP0283 6.1.4.2.1 Out Bulk endpoint descriptor */
            .bEndpointAddress = USB_DIR_OUT | 0x1,
            .bmAttributes = USB_ENDPOINT_XFER_BULK,
            .wMaxPacketSize = 512,
            .bInterval = 0x1,
        }, {
            /* DSP0283 6.1.4.2.2 In Bulk endpoint descriptor */
            .bEndpointAddress = USB_DIR_IN | 0x1,
            .bmAttributes = USB_ENDPOINT_XFER_BULK,
            .wMaxPacketSize = 512,
            .bInterval = 0x1,
        },
    },
};

static const USBDescDevice desc_device_full = {
    .bcdUSB = 0x200,
    .bMaxPacketSize0 = 8,
    .bNumConfigurations = 1,
    .confs = (USBDescConfig[]) {
        {
            .bNumInterfaces = 1,
            .bConfigurationValue = 1,
            .iConfiguration = STR_CONFIG_FULL,
            .bmAttributes = USB_CFG_ATT_ONE | USB_CFG_ATT_WAKEUP,
            .bMaxPower = 2,
            .nif = 1,
            .ifs = &desc_iface_full,
        },
    },
};

static const USBDescMSOS desc_msos = {
    .CompatibleID = "MCTP",
    .SelectiveSuspendEnabled = true,
};

static const USBDesc desc = {
    .id = {
        .idVendor = 0x46f4, /* CRC16() of "QEMU" */
        .idProduct = 0x0006,
        .bcdDevice = 0,
        .iManufacturer = STR_MANUFACTURER,
        .iSerialNumber = STR_SERIALNUMBER,
    },
    .full = &desc_device_full,
    .high = &desc_device_full,
    .str = desc_strings,
    .msos = &desc_msos,
};

static void usb_cxl_mctp_rx_reset(USBCXLMCTPState *s)
{
    s->building_input = false;
    s->rx_too_big = false;
    s->rx_len = 0;
}

static void usb_cxl_mctp_handle_reset(USBDevice *dev)
{
    USBCXLMCTPState *s = USB_CXL_MCTP(dev);

    usb_cxl_mctp_rx_reset(s);
    g_byte_array_set_size(s->tx, 0);
    s->tx_off = 0;
    s->my_eid = 0;
}

static void usb_cxl_mctp_handle_control(USBDevice *dev, USBPacket *p,
                                        int request, int value, int index,
                                        int length, uint8_t *data)
{
    usb_desc_handle_control(dev, p, request, value, index, length, data);
}

/* A lot of fields are the same for all control responses */
static void usb_mctp_fill_common(MCTPUSBPacket *o_usb_pkt,
                                 MCTPUSBPacket *i_usb_pkt,
                                 uint8_t usb_pkt_len)
{
    MCTPPacket *o_mctp_pkt = &o_usb_pkt->mctp;
    uint8_t tag, flags;

    o_usb_pkt->dmtf_id = cpu_to_be16(MCTP_USB_DMTF_ID);
    o_usb_pkt->length = usb_pkt_len;

    o_mctp_pkt->hdr.version = 1;
    o_mctp_pkt->hdr.eid.dest =  i_usb_pkt->mctp.hdr.eid.source;
    o_mctp_pkt->hdr.eid.source = i_usb_pkt->mctp.hdr.eid.dest;

    tag = FIELD_EX8(i_usb_pkt->mctp.hdr.flags, MCTP_H_FLAGS, TAG);

    flags = FIELD_DP8(0, MCTP_H_FLAGS, PKTSEQ, 0);
    flags = FIELD_DP8(flags, MCTP_H_FLAGS, TAG, tag);
    flags = FIELD_DP8(flags, MCTP_H_FLAGS, SOM, 1);
    flags = FIELD_DP8(flags, MCTP_H_FLAGS, EOM, 1);
    o_mctp_pkt->hdr.flags = flags;
}

static MCTPUSBPacket *usb_mctp_handle_control(USBCXLMCTPState *s,
                                              MCTPControlMessage *ctrlmsg)
{
    switch (ctrlmsg->command_code) {
    case MCTP_CONTROL_SET_EID: {
        MCTPControlSetEIDReq *req = (MCTPControlSetEIDReq *)(ctrlmsg->data);
        uint8_t usb_pkt_len = sizeof(MCTPUSBPacket) +
            sizeof(MCTPControlMessage) +
            sizeof(MCTPControlSetEIDRsp);
        MCTPUSBPacket *o_usb_pkt = g_malloc0(usb_pkt_len);
        MCTPPacket *o_mctp_pkt = &o_usb_pkt->mctp;
        MCTPControlMessage *o_mctp_ctrl =
            (MCTPControlMessage *)(o_mctp_pkt->payload);
        MCTPControlSetEIDRsp *rsp = (MCTPControlSetEIDRsp *)o_mctp_ctrl->data;

        /* Todo - check flags in request */
        s->my_eid = req->eid;

        o_mctp_ctrl->type = 0;
        o_mctp_ctrl->command_code = ctrlmsg->command_code;
        o_mctp_ctrl->flags = ctrlmsg->flags &
            ~(MCTP_CONTROL_FLAGS_RQ | MCTP_CONTROL_FLAGS_D);
        *rsp = (MCTPControlSetEIDRsp) {
            .completion_code = MCTP_CONTROL_CC_SUCCESS,
            .operation_result = 0,
            .eid_setting = s->my_eid,
            .eid_pool_size = 0,
        };

        usb_mctp_fill_common(o_usb_pkt, s->pack, usb_pkt_len);

        return o_usb_pkt;
    }
    case MCTP_CONTROL_GET_EID: {
        uint8_t usb_pkt_len = sizeof(MCTPUSBPacket) +
            sizeof(MCTPControlMessage) +
            sizeof(MCTPControlGetEIDRsp);
        MCTPUSBPacket *o_usb_pkt = g_malloc0(usb_pkt_len);
        MCTPPacket *o_mctp_pkt = &o_usb_pkt->mctp;
        MCTPControlMessage *o_mctp_ctrl =
            (MCTPControlMessage *)(o_mctp_pkt->payload);
        MCTPControlGetEIDRsp *rsp = (MCTPControlGetEIDRsp *)o_mctp_ctrl->data;

        o_mctp_ctrl->type = 0;
        o_mctp_ctrl->command_code = ctrlmsg->command_code;
        o_mctp_ctrl->flags = ctrlmsg->flags &
            ~(MCTP_CONTROL_FLAGS_RQ | MCTP_CONTROL_FLAGS_D);
        *rsp = (MCTPControlGetEIDRsp) {
            .completion_code = MCTP_CONTROL_CC_SUCCESS,
            .endpoint_id = s->my_eid,
            .endpoint_type = 0,
            .medium_specific_info = 0,
        };
        usb_mctp_fill_common(o_usb_pkt, s->pack, usb_pkt_len);

        return o_usb_pkt;
    }
    case MCTP_CONTROL_GET_UUID: {
        uint8_t usb_pkt_len = sizeof(MCTPUSBPacket) +
            sizeof(MCTPControlMessage) +
            sizeof(MCTPControlGetUUIDRsp);
        MCTPUSBPacket *o_usb_pkt = g_malloc0(usb_pkt_len);
        MCTPPacket *o_mctp_pkt = &o_usb_pkt->mctp;
        MCTPControlMessage *o_mctp_ctrl =
            (MCTPControlMessage *)(o_mctp_pkt->payload);
        MCTPControlGetUUIDRsp *rsp = (MCTPControlGetUUIDRsp *)o_mctp_ctrl->data;

        o_mctp_ctrl->type = 0;
        o_mctp_ctrl->command_code = ctrlmsg->command_code;
        o_mctp_ctrl->flags = ctrlmsg->flags &
            ~(MCTP_CONTROL_FLAGS_RQ | MCTP_CONTROL_FLAGS_D);
        *rsp = (MCTPControlGetUUIDRsp) {
            .completion_code = MCTP_CONTROL_CC_SUCCESS,
            /* TODO: Fill in uuid */
        };
        usb_mctp_fill_common(o_usb_pkt, s->pack, usb_pkt_len);

        return o_usb_pkt;
    }
    case MCTP_CONTROL_GET_MESSAGE_TYPE_SUPPORT: {
        const uint8_t types[] = { MCTP_MT_CXL_FMAPI, MCTP_MT_CXL_TYPE3, };
        uint8_t usb_pkt_len = sizeof(MCTPUSBPacket) +
            sizeof(MCTPControlMessage) +
            sizeof(MCTPControlGetMessageTypeRsp) +
            sizeof(types);
        MCTPUSBPacket *o_usb_pkt = g_malloc0(usb_pkt_len);
        MCTPPacket *o_mctp_pkt = &o_usb_pkt->mctp;
        MCTPControlMessage *o_mctp_ctrl =
            (MCTPControlMessage *)(o_mctp_pkt->payload);
        MCTPControlGetMessageTypeRsp *rsp =
            (MCTPControlGetMessageTypeRsp *)o_mctp_ctrl->data;

        o_mctp_ctrl->type = 0;
        o_mctp_ctrl->command_code = ctrlmsg->command_code;
        o_mctp_ctrl->flags = ctrlmsg->flags &
            ~(MCTP_CONTROL_FLAGS_RQ | MCTP_CONTROL_FLAGS_D);
        *rsp = (MCTPControlGetMessageTypeRsp) {
            .completion_code = MCTP_CONTROL_CC_SUCCESS,
            .message_type_count = sizeof(types),
        };
        memcpy(rsp->types, types, sizeof(types));

        usb_mctp_fill_common(o_usb_pkt, s->pack, usb_pkt_len);

        return o_usb_pkt;
    }
    default: {
        uint8_t usb_pkt_len = sizeof(MCTPUSBPacket) +
            sizeof(MCTPControlMessage) +
            sizeof(MCTPControlErrRsp);
        MCTPUSBPacket *o_usb_pkt = g_malloc0(usb_pkt_len);
        MCTPPacket *o_mctp_pkt = &o_usb_pkt->mctp;
        MCTPControlMessage *o_mctp_ctrl =
            (MCTPControlMessage *)(o_mctp_pkt->payload);
        MCTPControlErrRsp *rsp = (MCTPControlErrRsp *)o_mctp_ctrl->data;

        o_mctp_ctrl->type = 0;
        o_mctp_ctrl->command_code = ctrlmsg->command_code;
        o_mctp_ctrl->flags = ctrlmsg->flags &
            ~(MCTP_CONTROL_FLAGS_RQ | MCTP_CONTROL_FLAGS_D);
        *rsp = (MCTPControlErrRsp) {
            .completion_code = MCTP_CONTROL_CC_ERROR_UNSUP_COMMAND,
        };
        usb_mctp_fill_common(o_usb_pkt, s->pack, usb_pkt_len);
        return o_usb_pkt;
    }
    }
}

/*
 * Queue the response message @msg of @len bytes, starting with its message
 * type, to the requester of the message in s->pack: packets of at most the
 * baseline transmission unit, each sent in an IN transfer of its own, Pkt
 * Seq # counting from 0 and the tag of the request with Tag Owner clear.
 */
static void usb_cxl_mctp_queue_response(USBCXLMCTPState *s,
                                        const uint8_t *msg, size_t len)
{
    MCTPPacketHeader *req = &s->pack->mctp.hdr;
    size_t pkts = DIV_ROUND_UP(len, MCTP_USB_BTU);
    size_t off = 0;
    uint8_t seq = 0;

    /*
     * The host does not read the responses: drop this one rather than
     * queue without bound. One response is always queued.
     */
    if (s->tx_off < s->tx->len &&
        s->tx->len - s->tx_off + pkts * MCTP_USB_TX_SLOT > MCTP_USB_TX_MAX) {
        qemu_log_mask(LOG_GUEST_ERROR,
                      "usb-cxl-mctp: responses not read, dropping one\n");
        return;
    }
    /* Drop the packets already sent */
    g_byte_array_remove_range(s->tx, 0, s->tx_off);
    s->tx_off = 0;

    while (off < len) {
        size_t chunk = MIN(len - off, MCTP_USB_BTU);
        size_t at = s->tx->len;
        MCTPUSBPacket *pkt;
        uint8_t flags;

        g_byte_array_set_size(s->tx, at + MCTP_USB_TX_SLOT);
        pkt = (MCTPUSBPacket *)(s->tx->data + at);
        pkt->dmtf_id = cpu_to_be16(MCTP_USB_DMTF_ID);
        pkt->resv = 0;
        pkt->length = sizeof(*pkt) + chunk;
        pkt->mctp.hdr.version = 1;
        pkt->mctp.hdr.eid.dest = req->eid.source;
        pkt->mctp.hdr.eid.source = req->eid.dest;
        flags = FIELD_DP8(0, MCTP_H_FLAGS, TAG,
                          FIELD_EX8(req->flags, MCTP_H_FLAGS, TAG));
        flags = FIELD_DP8(flags, MCTP_H_FLAGS, PKTSEQ, seq);
        flags = FIELD_DP8(flags, MCTP_H_FLAGS, SOM, off == 0);
        flags = FIELD_DP8(flags, MCTP_H_FLAGS, EOM, off + chunk == len);
        pkt->mctp.hdr.flags = flags;
        memcpy(pkt->mctp.payload, msg + off, chunk);

        seq = (seq + 1) & 0x3;
        off += chunk;
    }
}

/* A whole request message is in s->pack: handle it */
static void usb_cxl_mctp_handle_message(USBCXLMCTPState *s)
{
    uint8_t message_type;

    /* DSP0236 1.3.3 section 8.7 Dropped packets, bad header version */
    if (s->pack->mctp.hdr.version != 1) {
        return;
    }

    /* DSP0236 1.3.3 section 8.7 Dropped packets, unknown eid */
    if ((s->pack->mctp.hdr.eid.dest != s->my_eid) &&
        (s->pack->mctp.hdr.eid.dest != 0)) {
        return;
    }

    if (!s->rx_len) {
        return;
    }
    message_type = s->pack->mctp.payload[0];
    switch (message_type) {
    case MCTP_MESSAGE_TYPE_CONTROL: {
        MCTPUSBPacket *o_usb_pkt;
        MCTPControlMessage *ctrlmsg =
            (MCTPControlMessage *)(s->pack->mctp.payload);

        /* DSP0236 1.3.3 section 8.7 Dropped packets, physical layer errors */
        if (s->rx_too_big || s->rx_len < sizeof(*ctrlmsg)) {
            return;
        }

        o_usb_pkt = usb_mctp_handle_control(s, ctrlmsg);
        usb_cxl_mctp_queue_response(s, o_usb_pkt->mctp.payload,
                                    o_usb_pkt->length - sizeof(*o_usb_pkt));
        g_free(o_usb_pkt);
        break;
    }
    case MCTP_MT_CXL_TYPE3:
    case MCTP_MT_CXL_FMAPI: {
        g_autofree uint8_t *o_msg = g_malloc0(MCTPUSBCXL_MAX_SIZE);
        CXLMCTPMessage *rsp = (CXLMCTPMessage *)o_msg;
        CXLMCTPMessage *req = (CXLMCTPMessage *)(s->pack->mctp.payload);
        bool bg_started;
        size_t len_out = 0;
        size_t len_in;
        int rc;

        /* Too short for the CCI message header (Table 7-16): no tag to use */
        if (s->rx_len < sizeof(*req)) {
            return;
        }

        *rsp = (CXLMCTPMessage) {
            .message_type = req->message_type,
            .category = 1,
            .tag = req->tag,
            .command = req->command,
            .command_set = req->command_set,
        };

        /*
         * CXL r4.0 Table 7-16: Message Payload Length is bits [20:0], the
         * bits [4:0] of byte 7 above bits [15:0]. Return Code 0016h
         * (Table 8-208), Invalid Payload Length, if it is not the length
         * of the payload received, or the message was too big to keep
         * (Table 8-216).
         */
        len_in = (req->pl_length[2] & 0x1f) << 16 | req->pl_length[1] << 8 |
            req->pl_length[0];

        /*
         * As it was not immediately obvious from the various specifications,
         * clarification was sort for which binding applies for which command
         * set. The outcome was:
         *
         * Any command forming part of the CXL FM-API command set
         * e.g. Present in CXL r3.0 Table 8-132: CXL FM API Command Opcodes
         * (and equivalent in later CXL specifications) is valid only with
         * the CXL Fabric Manager API over MCTP binding (DSP0234).
         *
         * Any other CXL command currently should be sent using the
         * CXL Type 3 Device Component Command interface over MCTP binding,
         * even if it is being sent to a switch.
         *
         * If tunneling is used, the component creating the PCIe VDMs must
         * use the appropriate binding for sending the tunnel contents
         * onwards.
         *
         * The FM API command sets run from 51h to 59h (CXL r4.0 Table
         * 8-397), the last two being the Global Memory Access Endpoint
         * (58h) and Global Memory Access Endpoint Management (59h) sets.
         */
        if (!(req->message_type == MCTP_MT_CXL_TYPE3 &&
              req->command_set < PHYSICAL_SWITCH) &&
            !(req->message_type == MCTP_MT_CXL_FMAPI &&
              req->command_set >= PHYSICAL_SWITCH &&
              req->command_set <= GLOBAL_MEM_ACCESS_EP_MGMT)) {
            rc = CXL_MBOX_UNSUPPORTED;
        } else if (s->rx_too_big || len_in != s->rx_len - sizeof(*req)) {
            rc = CXL_MBOX_INVALID_PAYLOAD_LENGTH;
        } else {
            rc = cxl_process_cci_message(s->cci, req->command_set,
                                         req->command,
                                         len_in, req->payload,
                                         &len_out,
                                         (uint8_t *)(rsp + 1),
                                         &bg_started);
        }
        stw_le_p(&rsp->rc, rc);
        st24_le_p(rsp->pl_length, len_out);
        usb_cxl_mctp_queue_response(s, o_msg, sizeof(*rsp) + len_out);
        break;
    }
    default:
        /*
         * 8.9 Dropped messages - message type unsuported.
         * Dropping after assembly
         */
        return;
    }
}

/* One packet of a request message: reassemble the message */
static void usb_cxl_mctp_rx_packet(USBCXLMCTPState *s, MCTPUSBPacket *pkt)
{
    MCTPPacketHeader *hdr = &pkt->mctp.hdr;
    size_t len = pkt->length - sizeof(*pkt);
    uint8_t seq = FIELD_EX8(hdr->flags, MCTP_H_FLAGS, PKTSEQ);
    bool som = FIELD_EX8(hdr->flags, MCTP_H_FLAGS, SOM);
    bool eom = FIELD_EX8(hdr->flags, MCTP_H_FLAGS, EOM);
    const uint8_t tag_mask = R_MCTP_H_FLAGS_TAG_MASK | R_MCTP_H_FLAGS_TO_MASK;

    if (som) {
        /* Note repeated SOM without EOM is not an error */
        usb_cxl_mctp_rx_reset(s);
        s->building_input = true;
        s->pack->mctp.hdr = *hdr;
    } else if (!s->building_input) {
        /*
         * DSP0236 1.3.3 section 8.7 Dropped packets, unexpected middle or
         * end
         */
        return;
    } else if (hdr->eid.source != s->pack->mctp.hdr.eid.source ||
               (hdr->flags & tag_mask) !=
               (s->pack->mctp.hdr.flags & tag_mask) ||
               seq != ((s->rx_seq + 1) & 0x3)) {
        /*
         * DSP0236 1.3.3 section 8.7 Dropped packets: not the next packet of
         * the message being assembled, which is dropped too.
         */
        usb_cxl_mctp_rx_reset(s);
        return;
    }
    s->rx_seq = seq;

    if (s->rx_too_big || len > MCTP_USB_RX_MAX - s->rx_len) {
        /* Keep the start, with the CCI message header, but no more */
        s->rx_too_big = true;
    } else {
        memcpy(s->pack->mctp.payload + s->rx_len, pkt->mctp.payload, len);
        s->rx_len += len;
    }

    if (eom) {
        s->building_input = false;
        usb_cxl_mctp_handle_message(s);
    }
}

/*
 * From the host: the packets of the transfer, whole. A request is handled
 * when its last packet arrives, and the transfer completes at once.
 */
static void usb_cxl_mctp_handle_out(USBCXLMCTPState *s, USBPacket *p)
{
    uint8_t buf[MCTP_USB_PKT_MAX] QEMU_ALIGNED(8);
    MCTPUSBPacket *pkt = (MCTPUSBPacket *)buf;
    size_t size = usb_packet_size(p);

    while (p->actual_length < size) {
        size_t left = size - p->actual_length;

        /* DSP0236 1.3.3 section 8.7 Dropped packets, physical layer errors */
        if (left < sizeof(*pkt)) {
            break;
        }
        usb_packet_copy(p, pkt, sizeof(*pkt));
        if (be16_to_cpu(pkt->dmtf_id) != MCTP_USB_DMTF_ID ||
            pkt->length < sizeof(*pkt) || pkt->length > left) {
            /* The rest cannot be split into packets */
            break;
        }
        usb_packet_copy(p, pkt->mctp.payload, pkt->length - sizeof(*pkt));
        usb_cxl_mctp_rx_packet(s, pkt);
    }
    usb_packet_skip(p, size - p->actual_length);
    p->status = USB_RET_SUCCESS;

    if (s->tx_off < s->tx->len) {
        usb_wakeup(usb_ep_get(&s->dev, USB_TOKEN_IN, 1), 0);
    }
}

/*
 * To the host: the next response packet, if any. With none, NAK: the host
 * controller tries again, at the latest when a response is queued and
 * usb_wakeup() is called. No packet is ever held by the device.
 */
static void usb_cxl_mctp_handle_in(USBCXLMCTPState *s, USBPacket *p)
{
    MCTPUSBPacket *pkt;

    if (s->tx_off == s->tx->len) {
        p->status = USB_RET_NAK;
        return;
    }

    pkt = (MCTPUSBPacket *)(s->tx->data + s->tx_off);
    if (usb_packet_size(p) < pkt->length) {
        /* No room for the packet: what a device sending it would cause */
        p->status = USB_RET_BABBLE;
    } else {
        usb_packet_copy(p, pkt, pkt->length);
        p->status = USB_RET_SUCCESS;
    }
    s->tx_off += MCTP_USB_TX_SLOT;
    if (s->tx_off == s->tx->len) {
        g_byte_array_set_size(s->tx, 0);
        s->tx_off = 0;
    }
}

static void usb_cxl_mctp_handle_data(USBDevice *dev, USBPacket *p)
{
    USBCXLMCTPState *s = USB_CXL_MCTP(dev);

    /*
     * In and out on EP 0x1: anything else is bug.
     * Not sure what right answer is.
     */
    if (p->ep->nr != 1) {
        p->status = USB_RET_STALL;
        return;
    }

    if (p->pid == USB_TOKEN_IN) { /* Direction from point of view of host */
        usb_cxl_mctp_handle_in(s, p);
    } else {
        usb_cxl_mctp_handle_out(s, p);
    }
}

static void usb_cxl_mctp_realize(USBDevice *dev, Error **errp)
{
    USBCXLMCTPState *s = USB_CXL_MCTP(dev);

    if (s->x_gae && !object_dynamic_cast(OBJECT(s->target), TYPE_CXL_USP)) {
        error_setg(errp, "x-gae needs a cxl-upstream target");
        return;
    }

    s->pack = g_malloc0(sizeof(*s->pack) + MCTP_USB_RX_MAX);
    s->tx = g_byte_array_new();
    usb_desc_create_serial(dev);
    usb_desc_init(dev);

    /* Check this is a type we support */
    if (object_dynamic_cast(OBJECT(s->target), TYPE_CXL_PBR_SWITCH)) {
        /*
         * The MCTP-based CCI of the PBR switch itself, an ingress of the
         * switch since it was realized (PBR design, sections 7.2 and 10.5)
         */
        s->type = cxl_switch;
        s->cci = cxl_pbr_get_fm_cci(OBJECT(s->target));
        if (!s->cci) {
            error_setg(errp, "PBR switch has no MCTP-based CCI");
        }
        return;
    }

    if (object_dynamic_cast(OBJECT(s->target), TYPE_CXL_USP)) {
        CXLUpstreamPort *usp = CXL_USP(s->target);

        s->type = cxl_switch;
        s->cci = &usp->mctpcci;

        /*
         * As the GAE of its VCS, the CCI takes the 1024 bytes of Message
         * Payload the transport reassembles (CXL r4.0 Table 8-216), so
         * that the vectors and tables of the GAE commands fit in one call.
         */
        if (!cxl_initialize_usp_mctpcci(s->cci, s->target, DEVICE(dev),
                                        s->x_gae ? MCTP_CXL_MAX_PAYLOAD :
                                        MCTP_CXL_MAILBOX_BYTES,
                                        s->x_gae, errp)) {
            g_clear_pointer(&s->tx, g_byte_array_unref);
            g_clear_pointer(&s->pack, g_free);
            return;
        }
        if (usp->pbr &&
            !cxl_pbr_ingress_add(cxl_pbr_get_state(OBJECT(usp->pbr)), s->cci,
                                 CXL_PBR_PID_NONE, errp)) {
            return;
        }

        return;
    }

    if (object_dynamic_cast(OBJECT(s->target), TYPE_CXL_TYPE3)) {
        CXLType3Dev *ct3d = CXL_TYPE3(s->target);

        s->type = cxl_type3;
        s->cci = &ct3d->oob_mctp_cci;

        cxl_initialize_t3_fm_owned_ld_mctpcci(s->cci, s->target,
                                              DEVICE(dev),
                                              MCTP_CXL_MAILBOX_BYTES);
        return;
    }

    error_setg(errp, "Unhandled target type for CXL MCTP EP");
}

static void usb_cxl_mctp_unrealize(USBDevice *dev)
{
    USBCXLMCTPState *s = USB_CXL_MCTP(dev);

    g_byte_array_unref(s->tx);
    g_free(s->pack);
}

static const Property usb_cxl_mctp_properties[] = {
    DEFINE_PROP_LINK("target", USBCXLMCTPState, target, TYPE_DEVICE,
                     DeviceState *),
    /* Test-only: the MCTP CCI of the upstream port operates as its GAE */
    DEFINE_PROP_BOOL("x-gae", USBCXLMCTPState, x_gae, false),
};

static void usb_cxl_mctp_class_initfn(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    USBDeviceClass *uc = USB_DEVICE_CLASS(klass);

    uc->realize = usb_cxl_mctp_realize;
    uc->unrealize = usb_cxl_mctp_unrealize;
    uc->product_desc = "QEMU USB CXL MCTP";
    uc->usb_desc = &desc;
    uc->handle_attach = usb_desc_attach;
    uc->handle_reset = usb_cxl_mctp_handle_reset;
    uc->handle_control = usb_cxl_mctp_handle_control;
    uc->handle_data = usb_cxl_mctp_handle_data;
    dc->desc = "USB CXL MCTP device";
    dc->fw_name = "mctp";
    device_class_set_props(dc, usb_cxl_mctp_properties);
}

static const TypeInfo usb_cxl_mctp_info = {
    .name = TYPE_USB_CXL_MCTP,
    .parent = TYPE_USB_DEVICE,
    .instance_size = sizeof(USBCXLMCTPState),
    .class_init = usb_cxl_mctp_class_initfn,
};

static void usb_cxl_mctp_register_types(void)
{
    type_register_static(&usb_cxl_mctp_info);
}
type_init(usb_cxl_mctp_register_types)
