/* Copyright (c) 2026 Camiel Vanderhoeven
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
/* Module purpose: SPU board address decoding.
 * Structure: spu_decode_loc0() decodes the local I/O selects. The spu_usart_*
 * functions maintain USART register, receive and transmit state; the SPU bus
 * calls these helpers for device side effects.
 */
#include "board.h"

/* C1 SPU drawing 410-000131-300, sheets CPU.2 and CPU.9.
 * PUC=1, LOWC=0: IO page A23..16=0xff. The exact local
 * comparator base is a parameter until its enable polarity is corroborated.
 * LOC0SEL requires A6..4=0 relative to the 128-byte local window. */
enum spu_loc0 spu_decode_loc0(unsigned address, unsigned local_base,
                             bool io_enable, bool interrupt_ack) {
    if (!io_enable || interrupt_ack) return NO_LOC0;
    address &= 0xffffff;
    if ((local_base & 0xff007fu) != SPU_IO_PAGE ||
        (address & 0xfffff0u) != local_base) return NO_LOC0;
    static const enum spu_loc0 chip[] = {CONSOLE, REMOTE, TIMER, SASI};
    return chip[(address>>2)&3];
}

/* Register subset of the 8251A. No character clock, modem signals, IRQ,
 * parity/framing, or synchronous transfer. Sync bytes are counted only
 * so that the usual write-zero / internal-reset sequence is usable. */
void spu_usart_control(struct spu_usart *u, uint8_t value) {
    if (!u->configured) {
        u->mode = value;
        u->configured = true;
        if (!(value&3)) u->sync_left = value&0x80 ? 1 : 2;
    } else if (u->sync_left) {
        --u->sync_left;
    } else if (value&0x40) {
        *u = (struct spu_usart){0};
    } else {
        u->command = value;
        if (value&0x10) u->overrun = false;
    }
}
/* 8251A status bits exposed here: TXRDY/TXEMPTY (0/2), RXRDY (1),
 * and sticky overrun (4). Actual IRQ assertion and character pacing are
 * supplied by the emulator wiring rather than this register model. */
uint8_t spu_usart_status(const struct spu_usart *u) {
    return (u->tx_pending ? 0 : 5) | (u->rx_ready ? 2 : 0) | (u->overrun ? 16 : 0);
}
uint8_t spu_usart_data_in(struct spu_usart *u) {
    u->rx_ready = false;
    return u->rx;
}
/* One-byte receive holding register. An arrival before the previous byte
 * has been read records an overrun; internal USART reset/error-reset clears
 * the condition via the command-register state machine. */
void spu_usart_receive(struct spu_usart *u, uint8_t value) {
    if (!u->configured || !(u->mode&3) || !(u->command&4)) return;
    if (u->rx_ready) u->overrun = true;
    u->rx_ready = true;
    u->rx = value;
}
void spu_usart_data_out(struct spu_usart *u, uint8_t value) {
    if (!u->configured || !(u->mode&3) || u->tx_pending) return;
    u->tx_pending = true;
    u->tx = value;
}
bool spu_usart_transmit(struct spu_usart *u, uint8_t *value) {
    if (!u->tx_pending || !(u->command&1)) return false;
    *value = u->tx;
    u->tx_pending = false;
    return true;
}
