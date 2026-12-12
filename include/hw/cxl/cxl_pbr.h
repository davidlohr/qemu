/*
 * CXL Port-Based Routing (PBR) components
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef CXL_PBR_H
#define CXL_PBR_H

/*
 * PID field value for no PID assigned, or no FM registered.
 * CXL r4.0 Section 8.2.10.8.1, Table 8-303.
 */
#define CXL_PBR_PID_NONE 0xfff

/* The state of a PBR component, a PBR switch or a GFD */
typedef struct CXLPBRComponentState CXLPBRComponentState;

#endif /* CXL_PBR_H */
