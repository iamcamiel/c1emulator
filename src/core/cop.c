/* Copyright (c) 2026 Camiel Vanderhoeven
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
/* Module purpose: Serial configuration-memory device.
 * Structure: cop_put() and cop_get() model serial chip-select, clock and data.
 * takes_data() and program() decode command classes and update the
 * configuration words; the host seed is never written back.
 */
#include "cop.h"

enum { COP_CS=8, COP_SK=4, COP_DI=2 };

static bool takes_data(unsigned cmd) {
    return (cmd&0xc0)==0x40 || (cmd&0xf0)==0x10;
}

/* EEPROM cells erase to one and programming can only clear bits. The
 * write-enable latch and complete command/data length gate mutations;
 * partial commands and power-up-disabled writes leave the seed unchanged. */
static void program(struct cop *c) {
    unsigned cmd=c->cmd;
    if (!c->write_enabled || c->count!=8) return;
    if ((cmd&0xc0)==0xc0) {
        c->words[cmd&15]=0xffff;
    } else if ((cmd&0xc0)==0x40 && c->program_bits==16) {
        c->words[cmd&15]&=c->program_data;
    } else if ((cmd&0xf0)==0x20) {
        for (unsigned i=0;i<16;++i) c->words[i]=0xffff;
    } else if ((cmd&0xf0)==0x10 && c->program_bits==16) {
        for (unsigned i=0;i<16;++i) c->words[i]&=c->program_data;
    }
}

/* NMC9306 / COP494: start bit, four opcode and four address bits.
 * Input and output edges are rising SK. Programming completes on CS
 * fall in this model; real hardware needs the programming interval
 * with CS low. No seed file or host storage is modified. */
bool cop_put(struct cop *c, uint8_t v) {
    unsigned previous=c->port;
    c->port=v&14;
    if (!(v&COP_CS) && (previous&COP_CS)) program(c);
    if (!(v&COP_CS) || !(previous&COP_CS)) {
        c->started=false;
        c->reading=false;
        c->cmd=c->count=c->program_bits=0;
        c->program_data=0;
        c->data_bit=-1;
        c->dout=false;
    }
    if (!(v&COP_CS) || !(v&COP_SK) || (previous&COP_SK)) return true;
    if (c->reading) {
        c->dout=c->data_bit>=0 && (c->words[c->cmd&15]>>c->data_bit & 1);
        if (c->data_bit>=0) --c->data_bit;
        return true;
    }
    unsigned di=(v&COP_DI)!=0;
    if (!c->started) {
        c->started=di!=0;
        return true;
    }
    if (c->count==8) {
        if (takes_data(c->cmd) && c->program_bits<16) {
            c->program_data=(uint16_t)((c->program_data<<1)|di);
            ++c->program_bits;
        }
        return true;
    }
    c->cmd=(c->cmd<<1)|di;
    if (++c->count==8) {
        if ((c->cmd&0xc0)==0x80) {
            c->reading=true;
            c->data_bit=15;
            c->dout=false; /* dummy 0 before bit D15 */
        } else if ((c->cmd&0xf0)==0x30) {
            c->write_enabled=true;
        } else if ((c->cmd&0xf0)==0) {
            c->write_enabled=false;
        }
    }
    return true;
}
uint8_t cop_get(const struct cop *c) {
    return c->port | (c->dout ? 1 : 0);
}
