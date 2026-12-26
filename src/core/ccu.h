/* Copyright (c) 2026 Camiel Vanderhoeven
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
/* Module purpose: CCU state and command interfaces.
 * Structure: struct ccu_boot holds the fallback IOP load area and
 * accepted-byte map. ccu_step() processes shared-memory bootstrap requests
 * using a bus callback and invokes a ccu_launch callback for execution.
 */
#ifndef C1_CCU_H
#define C1_CCU_H
#include "jp.h"

enum { CCU_RAM_SIZE=0x80000 };
enum ccu_result { CCU_IDLE, CCU_RESET, CCU_LOAD, CCU_START, CCU_BLOCKED, CCU_ERROR };
typedef bool (*ccu_launch)(void *,uint32_t);

/* Fallback private IOP load area, plus one bit per byte identifying data
 * written by accepted bootstrap packets. Not the shared SPU queue memory. */
struct ccu_boot {
    uint8_t ram[CCU_RAM_SIZE];
    uint8_t loaded[CCU_RAM_SIZE/8];
    unsigned blocks, bytes;
    uint32_t command, address, count, checksum;
};

/* Process at most one packet in the original SPU boot queue. The RAM
 * callback addresses shared C1 memory, not the IOP's private RAM. */
enum ccu_result ccu_step(struct ccu_boot *,jp_bus,void *,ccu_launch);
#endif
