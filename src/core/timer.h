/* Copyright (c) 2026 Camiel Vanderhoeven
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
/* Module purpose: Am9513 counter state and timing interface.
 * Structure: stc_command(), stc_write(), stc_read() and stc_status() expose
 * register access; stc_f1_advance() and stc_gate5_edges() expose simulated
 * clock and gate events for the five counters.
 */
#ifndef C1_STC_H
#define C1_STC_H
#include <stdbool.h>
#include <stdint.h>
/* Register state for the five-counter 9513. Clock/gate helpers model
 * the specific SPU wiring and observed modes; no free-running host timer. */
struct stc9513 {
    uint16_t mode[5], load[5], hold[5], counter[5], alarm[2], master;
    uint8_t pointer, armed, outputs;
    uint8_t f1_pulse; /* TC pulse status, cleared on the next F1 edge */
    uint16_t f1_phase; /* fractional F1 phase, in units of 1/1125 edge */
    bool selected, high_byte;
};
bool stc_command(struct stc9513 *, uint8_t);
bool stc_write(struct stc9513 *,uint16_t);
bool stc_read(struct stc9513 *,uint16_t *);
/* Internal crystal, only for the ungated binary F1 modes. Pass newly
 * elapsed SPU cycles, not an absolute clock. The diagnostic extender
 * (MCR[1:0] = 3) halves the nominal SPU clock. */
void stc_f1_advance(struct stc9513 *, uint64_t cycles,unsigned margin);
void stc_gate5_edges(struct stc9513 *, unsigned);
bool stc_src5_rise(struct stc9513 *);
uint16_t stc_status(const struct stc9513 *);
void stc_master_clock_gate(struct stc9513 *, unsigned margin);
void stc_adc_sample(struct stc9513 *, unsigned channel, unsigned margin);
#endif
