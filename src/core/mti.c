/* Copyright (c) 2026 Camiel Vanderhoeven
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
/* Module purpose: Systech MTI Multibus terminal interface model.
 * Structure: mti_access() handles register transactions, mti_execute()
 * processes requests, and mti_clock() advances the timer using emulated
 * cycles. mti_interrupt() exposes pending IRQs. There is no physical serial
 * port.
 */
#include "mti.h"
#include <stdint.h>
#include <string.h>

/* Boot-level Systech MTI serial controller; no host serial connection. */
enum { MTI_READY=1, MTI_RA=2, MTI_ERR=4, MTI_TIMER=0x10, MTI_VD=0x80 };
static struct {
    uint8_t fifo[8], length, response[2], remaining, enable, status, error;
    uint8_t usart[16];
    unsigned period, elapsed;
} mti;
void mti_clock(unsigned cycles) {
    if (!mti.period) return;
    mti.elapsed+=cycles;
    if (mti.elapsed>=mti.period) {
        mti.elapsed%=mti.period;
        mti.status|=MTI_TIMER;
    }
}
static void mti_reply(uint8_t command,uint8_t result) {
    if (mti.remaining) { mti.status|=MTI_ERR; mti.error=0xff; return; }
    mti.response[0]=command; mti.response[1]=result;
    mti.remaining=2;
    mti.status|=MTI_RA|MTI_VD;
}
static void mti_execute(void) {
    /* Systech MTI-850/1650A technical manual, section 3.4. */
    static const unsigned periods_us[]={
        530000,353000,241000,197000,177000,88300,44200,22100,
        14720,13220,11040,7360,5520,3680,2760,1340,
    };
    static const uint8_t config_sizes[]={5,8,0,0,3,5,3,3,5,2};
    const uint8_t op=mti.fifo[0], param=mti.fifo[1];
    const unsigned line=op&15, config=param>>4;
    unsigned len=mti.length, expected=0;
    switch (op>>4) {
    case 0: case 1: case 2: case 6: expected=1; break;
    case 5: expected=2; break;
    case 7: if (config<sizeof config_sizes) expected=config_sizes[config]; break;
    }
    if (expected && len==expected) switch (op>>4) {
    case 1: mti_reply(op,1); break; /* TX ready; no carrier, DSR, or RX data. */
    case 2: mti.status&=(uint8_t)~MTI_ERR; mti_reply(op,mti.error); mti.error=0; break;
    case 5: mti.usart[line]=param; break;
    case 7:
        if (config<=1) mti.usart[line]=mti.fifo[4];
        if (config==9) {
            /* IOP runs at nominal 10 MHz; the MTI oscillator is approximate. */
            mti.period=10*periods_us[line]; mti.elapsed=0; mti.status&=(uint8_t)~MTI_TIMER;
        }
        break;
    default: break; /* Arm/disarm RX, never supply unsolicited serial data. */
    } else {
        mti.error=!expected?1:len<expected?3:0xff;
        mti.status|=MTI_ERR;
    }
    mti.length=0;
    mti.status|=MTI_READY;
}
void mti_access(unsigned port,bool write,unsigned *data) {
    if (write) {
        const uint8_t v=(uint8_t)*data;
        switch (port) {
        case 0:
            if (mti.length<sizeof mti.fifo) mti.fifo[mti.length++]=v;
            else { mti.status|=MTI_ERR; mti.error=0xff; }
            mti.status&=(uint8_t)~MTI_READY;
            break;
        case 1: mti.enable=v&(MTI_RA|MTI_ERR|MTI_TIMER|MTI_READY); break;
        case 2: mti_execute(); break;
        case 3: memset(&mti,0,sizeof mti); mti.status=MTI_READY; break;
        }
    } else {
        *data=0;
        switch (port) {
        case 0:
            if (mti.remaining) *data=mti.response[2-mti.remaining--];
            if (!mti.remaining) mti.status&=(uint8_t)~MTI_VD;
            break;
        case 1: *data=mti.status|(!mti.length?MTI_READY:0); break;
        case 2: mti.status&=(uint8_t)~MTI_RA; break;
        case 3: mti.status&=(uint8_t)~MTI_TIMER; break;
        }
    }
}

bool mti_interrupt(void) { return (mti.status&mti.enable)!=0; }
