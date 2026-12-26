/* Copyright (c) 2026 Camiel Vanderhoeven
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
/* Module purpose: IOP DMA interface for Multibus devices.
 * Structure: iop_dma_channel() translates and transfers a byte range via the
 * selected IOP PMAP channel. The IOP owns local/processor bus memory; each
 * device receives a common transfer result.
 */
#ifndef C1_IOP_BUS_H
#define C1_IOP_BUS_H
#include <stdbool.h>
#include <stdint.h>

/* Multibus DMA through the IOP PMAP and its local or processor bus memory.
 * Return false when the selected channel cannot access the full range. */
bool iop_dma_channel(unsigned channel,unsigned addr,uint8_t *bytes,unsigned count,bool store);
#endif
