/* Copyright (c) 2026 Camiel Vanderhoeven
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
/* Module purpose: Xylogics disk controller interface.
 * Structure: xy_media_open() attaches a logical image, xy_access() handles
 * controller port access, xy_interrupt() exposes completion IRQ, and
 * xy_shutdown() releases device streams.
 */
#ifndef C1_XYLOGICS_H
#define C1_XYLOGICS_H
#include <stdbool.h>

/* Xylogics 451-family controller, attached SMD media and Multibus IRQ. */
enum { XY_IRQ=1u<<2 };
bool xy_media_open(unsigned unit,const char *path);
bool xy_interrupt(void);
bool xy_access(unsigned port,bool write,unsigned *data);
bool xy_shutdown(const char *patch);
#endif
