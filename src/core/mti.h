/* Copyright (c) 2026 Camiel Vanderhoeven
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
/* Module purpose: MTI controller interface.
 * Structure: mti_access() handles a selected port, mti_clock() advances device
 * timing, and mti_interrupt() provides interrupt status. Register and command
 * state is private to mti.c.
 */
#ifndef C1_MTI_H
#define C1_MTI_H
#include <stdbool.h>

/* MTI-850/1650A port and timer interface. */
void mti_clock(unsigned cycles);
void mti_access(unsigned port,bool write,unsigned *data);
bool mti_interrupt(void);
#endif
