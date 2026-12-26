/* Copyright (c) 2026 Camiel Vanderhoeven
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
/* Module purpose: SASI target protocol and media state.
 * Structure: The sasi_phase enumeration defines protocol phases.
 * sasi_control(), sasi_lines(), sasi_out() and sasi_in() expose the target
 * state through the SPU disk register interface.
 */
#ifndef SPU_SASI_H
#define SPU_SASI_H
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
enum sasi_phase { SASI_IDLE,SASI_CMD,SASI_DATA,SASI_DATA_OUT,SASI_INQ,SASI_SENSE,SASI_STATUS,SASI_MSG };
/* One bit per possible 21-bit LBA. The staging buffer covers a full
 * 256-block command; the backing disk is read-only and writes use a
 * separately supplied disposable overlay. */
struct sasi {
 FILE *disk, *overlay;
 uint8_t changed[1u<<18];
 uint8_t pending[256u*512u];
 enum sasi_phase phase;
 uint8_t cdb[6], count, latch, control, status;
 uint32_t lba, blocks, pos, disk_base, selections, reply_length;
 const char *why;
};
uint8_t sasi_lines(const struct sasi *);
void sasi_control(struct sasi *, uint8_t);
bool sasi_out(struct sasi *, uint8_t);
bool sasi_in(struct sasi *, uint8_t *);
#endif

