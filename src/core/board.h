/* Copyright (c) 2026 Camiel Vanderhoeven
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
/* Module purpose: SPU address decoder interface.
 * Structure: spu_decode_loc0() exposes the decoded local I/O selection.
 * spu_usart_control(), spu_usart_status() and the receive/transmit helpers
 * expose the serial interface and its state.
 */
#ifndef C1_SPU_BOARD_H
#define C1_SPU_BOARD_H
#include <stdbool.h>
#include <stdint.h>

enum { SPU_IO_PAGE = 0xff0000 };
enum spu_loc0 { NO_LOC0, CONSOLE, REMOTE, TIMER, SASI };
enum spu_loc0 spu_decode_loc0(unsigned address, unsigned local_base, bool io_enable, bool interrupt_ack);

/* Holding registers and command/mode state for one USART. The SPU supplies
 * serial edges/interrupt wires externally; no host terminal lives here. */
struct spu_usart {
    uint8_t mode, command, sync_left, rx, tx;
    bool configured, rx_ready, tx_pending, overrun;
};
void spu_usart_control(struct spu_usart *u, uint8_t value);
uint8_t spu_usart_status(const struct spu_usart *u);
uint8_t spu_usart_data_in(struct spu_usart *u);
void spu_usart_receive(struct spu_usart *u, uint8_t value);
void spu_usart_data_out(struct spu_usart *u, uint8_t value);
bool spu_usart_transmit(struct spu_usart *u, uint8_t *value);
#endif
