/* Copyright (c) 2026 Camiel Vanderhoeven
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
/* Module purpose: EXOS device interface.
 * Structure: exos_access() exposes the selected Multibus port transaction, and
 * exos_interrupt() reports pending IRQ state. Native-only exos_tick()
 * polls pending receive/completion requests; queues remain private to
 * exos.c.
 */
#ifndef C1_EXOS_H
#define C1_EXOS_H
#include <stdbool.h>

/* EXOS firmware/queue interface used by the IOP Multibus channel. */
void exos_access(unsigned port,bool write,unsigned *data);
bool exos_interrupt(void);
#ifdef C1_NATIVE_ETHERNET
void exos_tick(unsigned cycles);
#endif
#endif
