/* Copyright (c) 2026 Camiel Vanderhoeven
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
/* Module purpose: COP serial device state.
 * Structure: cop_put() advances the serial input state; cop_get() returns the
 * latched output. The state structure holds configuration words, shift
 * registers and command/latch state.
 */
#ifndef C1_COP_H
#define C1_COP_H
#include <stdbool.h>
#include <stdint.h>
/* Persistent-in-instance contents and serial shift/latch state of the
 * 16-word COP device. The host seed is never written back by this model. */
struct cop {
    uint16_t words[16];
    uint8_t port, cmd, count, program_bits;
    uint16_t program_data;
    int data_bit;
    bool started, reading, dout, write_enabled;
};
bool cop_put(struct cop *, uint8_t);
uint8_t cop_get(const struct cop *);
#endif
