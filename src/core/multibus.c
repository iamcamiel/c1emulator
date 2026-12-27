/* Copyright (c) 2026 Camiel Vanderhoeven
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
/* Module purpose: IOP Multibus access and interrupt dispatch.
 * Structure: multibus_access() decodes channel registers and selected device
 * ports. multibus_vector() arbitrates and acknowledges IRQs;
 * multibus_release_device_irq() preserves IRQ re-arm ordering and
 * multibus_tick() advances controller timing.
 */
#include "multibus.h"
#include "xylogics.h"
#include "mti.h"
#include "exos.h"
#include <stdint.h>
#include <stdio.h>

/* The archived machine populated Multibus channels 0 and 1. Each
 * has its own MBCU registers; channels 2 and 3 time out on probing. */
static struct { uint8_t ier,fir,misc,ilr,delivered; } mbcu[2];
static unsigned iop_mb_irqs;
enum { MTI_IRQ=1u<<7, EX_IRQ=1u<<1 };
static unsigned multibus_device_irqs(unsigned ch) {
    return ch==0 ? ((xy_interrupt()?XY_IRQ:0)|
                    (mti_interrupt()?MTI_IRQ:0)) :
                   (exos_interrupt()?EX_IRQ:0);
}
int multibus_vector(bool ack) {
    for (unsigned ch=0;ch<2;++ch) {
        const unsigned irq=mbcu[ch].fir|multibus_device_irqs(ch);
        const unsigned pending=mbcu[ch].ier&irq&~mbcu[ch].delivered;
        for (unsigned line=0;line<8;++line) {
            if (!(pending&(1u<<line))) continue;
            const int vector=0x78-8*(int)ch+(int)line;
            if (ack) {
                mbcu[ch].delivered|=(uint8_t)(1u<<line);
                ++iop_mb_irqs;
                fprintf(stderr,"IOP MBCU%u IRQ%u vector=%02x\n",ch,line,vector);
            }
            return vector;
        }
    }
    return -1;
}
/* A device deassertion re-arms delivery only if the channel FIR is not
 * forcing that same line. A controller can deassert and raise an IRQ in the
 * same register write, so re-arm at the original deassertion point. */
void multibus_release_device_irq(unsigned ch,unsigned mask) {
    if(ch<2) mbcu[ch].delivered&=(uint8_t)~(mask&~mbcu[ch].fir);
}
void multibus_tick(unsigned cycles) {
    mti_clock(cycles);
#ifdef C1_NATIVE_ETHERNET
    exos_tick(cycles);
#endif
}

enum multibus_result multibus_access(unsigned a,unsigned n,bool write,unsigned *data) {
    if (a<0xffc000 || (n!=1 && n!=2)) return MB_NOT_SELECTED;
    const unsigned channel=(a-0xffc000)>>12, port=a&0xfffu;
    /* Unpopulated channels and peripheral addresses with no selected
     * board get a native Multibus timeout, not a successful empty read. */
    if (channel>=2) return MB_TIMEOUT;
    if (channel==0 && n==1 && port>=0x3f0 && port<=0x3f5)
        return xy_access(port-0x3f0,write,data)?MB_OK:MB_NOT_SELECTED;
    if (n==1 && channel==0 && !write && port==0xd0) {
        /* Native MBTC presence read. No mounted tape and no tape DMA. */
        *data=0;
        return MB_OK;
    }
    if (n==1 && channel==0 && port>=0x3c0 && port<=0x3c3) {
        mti_access(port-0x3c0,write,data);
        mbcu[0].delivered&=(uint8_t)(mbcu[0].fir|multibus_device_irqs(0));
        return MB_OK;
    }
    if (n==1 && channel==1 && port>=0x4c0 && port<=0x4c1) {
        exos_access(port-0x4c0,write,data);
        mbcu[1].delivered&=(uint8_t)(mbcu[1].fir|multibus_device_irqs(1));
        return MB_OK;
    }
    uint8_t *reg;
    switch (port) {
    case 0xff0: reg=&mbcu[channel].ier; break;
    case 0xff1:
        if (!write) *data=mbcu[channel].fir|multibus_device_irqs(channel);
        return MB_OK;
    case 0xff2: reg=&mbcu[channel].ilr; break;
    case 0xff3: reg=&mbcu[channel].fir; break;
    case 0xff4: reg=&mbcu[channel].misc; break;
    case 0xff7: /* Error log is idle; writes clear it, not store data. */
        if (!write) *data=0;
        return MB_OK;
    default: return MB_TIMEOUT;
    }
    if (write) {
        *reg=(uint8_t)*data;
        if (port==0xff3) mbcu[channel].delivered&=(uint8_t)(*reg|multibus_device_irqs(channel));
        fprintf(stderr,"IOP MBCU%u port %03x=%02x\n",channel,port,(unsigned)*reg);
    } else *data=*reg;
    return MB_OK;
}

