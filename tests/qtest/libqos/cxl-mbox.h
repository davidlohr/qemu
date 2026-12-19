/*
 * libqos driver for the CXL mailbox of a PCI function
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef LIBQOS_CXL_MBOX_H
#define LIBQOS_CXL_MBOX_H

#include "pci.h"

/* CXL r4.0 Table 8-208: CXL-defined Command Return Codes */
#define CXL_MBOX_RC_SUCCESS             0x0000
#define CXL_MBOX_RC_INVALID_INPUT       0x0002
#define CXL_MBOX_RC_UNSUPPORTED         0x0003
#define CXL_MBOX_RC_INTERNAL_ERROR      0x0004
#define CXL_MBOX_RC_INVALID_PAYLOAD_LEN 0x0016
#define CXL_MBOX_RC_INVALID_LOG         0x0017

/* CXL r4.0 Table 7-16: CCI Message Format */
#define CXL_CCI_MSG_HDR_LEN             12

/*
 * A CXL mailbox (CXL r4.0 Section 8.2.9.4) found through the CXL Device
 * Capabilities Array of BAR @bar of a PCI function.
 */
typedef struct QCXLMbox {
    QPCIDevice *dev;
    QPCIBar bar;
    uint64_t off;           /* Mailbox registers, from the start of the BAR */
    size_t payload_max;     /* Payload Size from the Mailbox Capabilities */
} QCXLMbox;

/*
 * Find the PCI function @vendor_id:@device_id on @bus, enable it, map
 * BAR @barno and locate the Primary Mailbox in its CXL Device Capabilities
 * Array. Asserts if the function or its mailbox is not there.
 */
void cxl_mbox_init(QCXLMbox *mb, QPCIBus *bus, int vendor_id, int device_id,
                   int barno);
/* As cxl_mbox_init(), for the PCI function at @devfn on @bus */
void cxl_mbox_init_at(QCXLMbox *mb, QPCIBus *bus, int devfn, int barno);
void cxl_mbox_uninit(QCXLMbox *mb);

/*
 * Send @opcode with the @inlen bytes of @in and wait for its completion.
 * Up to *@outlen bytes of the output payload are copied to @out, and
 * *@outlen is set to the length the device reported; @out and @outlen may
 * be NULL if no output is wanted.
 *
 * Returns the command return code (CXL r4.0 Table 8-208).
 */
uint16_t cxl_mbox_cmd(QCXLMbox *mb, uint16_t opcode,
                      const void *in, size_t inlen,
                      void *out, size_t *outlen);

/*
 * Tunnel Management Command (Opcode 5300h, CXL r4.0 Section 7.6.7.3.1):
 * send @opcode with @in to the FM-owned LD of the device below switch
 * port @port. On success of the 5300h itself, *@inner_rc is the return
 * code of the tunnelled command and @out/@outlen receive its output
 * payload as cxl_mbox_cmd() does.
 *
 * Returns the return code of the 5300h.
 */
uint16_t cxl_mbox_tunnel(QCXLMbox *mb, uint8_t port, uint16_t opcode,
                         const void *in, size_t inlen,
                         void *out, size_t *outlen, uint16_t *inner_rc);

/*
 * A tunnelling command that carries a request to another CCI: the Tunnel
 * Management Command (Opcode 5300h, CXL r4.0 Section 7.6.7.3.1) or Fabric
 * Crawl Out (Opcode 5701h, Section 7.7.13.2).
 */
typedef struct QCXLTunnel {
    uint16_t opcode;
    /* Target Type: Tables 7-39 and 7-115 */
    uint8_t target_type;
    /* Port or LD ID for 5300h; Target, a port or a PID, for 5701h */
    uint16_t target;
} QCXLTunnel;

/*
 * Send @opcode with the @inlen bytes of @in through the @n tunnelling
 * commands @via, outermost first, each carrying the next.
 *
 * Returns the return code of the first of these commands, or of @opcode,
 * that did not succeed, or that of @opcode, and sets *@level to its
 * depth: 0 for the outermost tunnelling command, @n for @opcode. Its
 * output payload is copied to @out as cxl_mbox_cmd() does.
 */
uint16_t cxl_mbox_tunnel_via(QCXLMbox *mb, const QCXLTunnel *via, int n,
                             uint16_t opcode, const void *in, size_t inlen,
                             void *out, size_t *outlen, int *level);

#endif
