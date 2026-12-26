/* Copyright (c) 2026 Camiel Vanderhoeven
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
/* Module purpose: Multibus interconnect API.
 * Structure: multibus_access() reports selected access or timeout;
 * multibus_vector() arbitrates pending interrupts. multibus_tick() advances
 * time and multibus_release_device_irq() re-arms a device line.
 */
#ifndef C1_MULTIBUS_H
#define C1_MULTIBUS_H
#include <stdbool.h>

/* MBCU register banks, populated-device selection and IRQ arbitration.
 * The IOP raises its bus-error frame when MB_TIMEOUT is returned. */
enum multibus_result { MB_NOT_SELECTED, MB_OK, MB_TIMEOUT };
enum multibus_result multibus_access(unsigned addr,unsigned width,bool write,unsigned *data);
int multibus_vector(bool ack);
void multibus_release_device_irq(unsigned channel,unsigned mask);
void multibus_tick(unsigned cycles);
#endif
