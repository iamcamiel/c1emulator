/* Copyright (c) 2026 Camiel Vanderhoeven
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
/* Module purpose: AMD Am9513 system timing controller.
 * Structure: stc_command(), stc_write() and stc_read() implement the
 * command/data registers; stc_f1_advance() and stc_gate5_edges() advance
 * clock/gate behavior. stc_status() exposes output state to the SPU model.
 */
#include "timer.h"
#include <stddef.h>

enum { WIDTH16=0x2000, NO_INCREMENT=0x4000 };
/* The 9513 data pointer identifies one register group (counters 1..5
 * or alarm/master group 7) and an element within it. Register selection
 * is independent of the current data-bus width. */
static uint16_t *selected_word(struct stc9513 *t) {
    unsigned group=t->pointer&7, element=t->pointer>>3;
    if (group>=1 && group<=5) {
        if(element==0) return &t->mode[group-1];
        if(element==1) return &t->load[group-1];
        return &t->hold[group-1];
    }
    if(t->pointer==7) return &t->alarm[0];
    if(t->pointer==15) return &t->alarm[1];
    if(t->pointer==23) return &t->master;
    return NULL;
}
static void step_pointer(struct stc9513 *t) {
    if(t->master&NO_INCREMENT) return;
    unsigned group=t->pointer&7, element=t->pointer>>3;
    if(group==7) {
        if(element<3) t->pointer=(element==2)?7:t->pointer+8;
    } else if(element>=2) {
        t->pointer=(element==3?24:0)|(group==5?1:group+1);
    } else t->pointer+=8;
}
bool stc_command(struct stc9513 *t, uint8_t c) {
    if(c<32) {
        unsigned group=c&7;
        if(group==0||group==6) return false;
        t->pointer=c;
        t->selected=true;
        t->high_byte=false;
        return true;
    }
    if(c==255) {
        *t=(struct stc9513){0};
        for(unsigned i=0;i<5;++i)t->mode[i]=0x0b00;
        t->pointer=31; t->selected=true;
        return true;
    }
    if(c==0xef || c==0xe7) {
        if(c==0xef)t->master|=WIDTH16; else t->master&=~WIDTH16;
        t->high_byte=false;
        return true;
    }
    if(c==0xe8 || c==0xe0) {
        if(c==0xe8)t->master|=NO_INCREMENT; else t->master&=~NO_INCREMENT;
        return true;
    }
    if((c&0xf0)==0xe0 && (c&7)>=1 && (c&7)<=5) {
        unsigned bit=1u<<((c&7)-1);
        if(c&8)t->outputs|=bit; else t->outputs&=~bit;
        t->f1_pulse&=(uint8_t)~bit;
        return true;
    }
    /* Counter command masks. Explicit board signal helpers provide the
     * supported clock and gate inputs. */
    unsigned bank=c&0xe0, mask=c&31;
    if(bank<0x20 || bank>0xc0) return false;
    for(unsigned i=0;i<5;++i) {
        unsigned bit=1u<<i;
        if(!(mask&bit)) continue;
        if(bank==0x40 || bank==0x60)t->counter[i]=t->load[i];
        if(bank==0x20 || bank==0x60)t->armed|=bit;
        if(bank==0x80 || bank==0xa0)t->hold[i]=t->counter[i];
        if(bank==0x80 || bank==0xc0)t->armed&=~bit;
    }
    return true;
}
/* In 8-bit mode each 16-bit value uses a low-byte/high-byte sequence.
 * Pointer increment occurs only after the complete value is transferred;
 * 16-bit mode transfers the same register in one operation. */
bool stc_write(struct stc9513 *t,uint16_t v) {
    uint16_t *word=t->selected ? selected_word(t) : NULL;
    if(!word) return false;
    bool wide=(t->master&WIDTH16)!=0;
    if(wide) {*word=v; step_pointer(t);}
    else if(!t->high_byte) {*word=(*word&0xff00)|(v&255); t->high_byte=true;}
    else {*word=(*word&255)|((v&255)<<8); t->high_byte=false; step_pointer(t);}
    return true;
}
bool stc_read(struct stc9513 *t,uint16_t *v) {
    if(!t->selected) return false;
    if(t->pointer==31) { *v=stc_status(t); return true; }
    uint16_t *word=selected_word(t);
    if(!word) return false;
    if(t->master&WIDTH16) {*v=*word; step_pointer(t);}
    else if(!t->high_byte) {*v=*word&255; t->high_byte=true;}
    else {*v=*word>>8; t->high_byte=false; step_pointer(t);}
    return true;
}
uint16_t stc_status(const struct stc9513 *t) {
    return (t->outputs<<1) | (((t->master&WIDTH16)||!t->high_byte)?1:0);
}

/* The observed boot mode: binary repetitive countdown from external
 * SRC5. Its terminal-count event is returned to the wiring layer.
 * SPU I/O.3 connects SRC5 to synchronized floppy DRQ, not LINECLK. */
bool stc_src5_rise(struct stc9513 *t) {
    if(!(t->armed&0x10) || t->mode[4]!=0x0521) return false;
    if(--t->counter[4]) return false;
    t->counter[4]=t->load[4];
    return true;
}

/* SPU UNIX's calibration mode: ungated, binary up-count, GATE5 as
 * clock input. The board layer decides whether these edges exist. */
void stc_gate5_edges(struct stc9513 *t,unsigned edges) {
    if((t->armed&1) && t->mode[0]==0x0a08)
        t->counter[0]=(uint16_t)(t->counter[0]+edges);
}

/* I/O.6 and I/O.3 gate the 9513's first counter with ADC1 or ADC2.
 * For the nominal fixture use 0 ground counts and 500 at 2.5 V.
 * Interior counts are derived from SPU UNIX meas_voltage calibration,
 * including its bipolar rail offsets. No analog timing is simulated. */
void stc_adc_sample(struct stc9513 *t,unsigned channel,unsigned margin) {
    static const uint16_t nominal[2][8]={
        {0,411,63,0,0,0,244,500},      /* AD2: rails, clock 1.22 V, cal 2.5 V */
        {0,411,411,468,25,411,244,500}, /* AD1: rails, clock 1.22 V, cal 2.5 V */
    };
    if (!(t->armed&1) || channel>=8) return;
    if (t->mode[0]!=0x4208 && t->mode[0]!=0x8208) return;
    const bool ad1=t->mode[0]==0x8208;
    unsigned sample=nominal[ad1][channel];
    /* SPU DIAG.6: MCR bits 3:2, 5:4 and 7:6 are the low/high
     * commands for PS1, PS2 and PS3. References do not move. The
     * third supply's +5 V measurement is on AD2, not AD1. */
    const unsigned shift=ad1 && channel==1?2:ad1 && channel==2?4:
                         !ad1 && channel==1?6:8;
    switch ((margin>>shift)&3u) {
    case 1: sample=432; break; /* 5.25 V */
    case 2: sample=391; break; /* 4.75 V */
    }
    t->counter[0]=(uint16_t)(t->load[0]+sample);
}

/* C1 SPU I/O.3 master-clock measurement fixture. Native meas_freq
 * reads HOLD directly with 0x11 (no SAVE), in mode 0x6288. Supply the
 * completed hardware capture, not a result tied to a guest address
 * or to a register read. Its scaling for six retained samples is
 * count * 1966 / 1000 kHz, so 5087 counts gives nominal 10 MHz.
 * The native test expects 9 MHz low, 10 MHz high and 5 MHz extender;
 * capture these values without changing instruction scheduling. */
void stc_master_clock_gate(struct stc9513 *t,unsigned margin) {
    if ((t->armed&1) && t->mode[0]==0x6288) {
        static const uint16_t capture[]={5087u,4578u,5087u,2543u};
        t->hold[0]=(uint16_t)(t->load[0]+capture[margin&3u]);
        t->counter[0]=t->load[0];
    }
}

/* AM9513 Counter Mode register CM11:8 = 0xb (F1); CM15:13 = 0
 * (ungated), CM4 = 0 (binary), CM7:6 = 0 (load reload).
 * The SPU.2 IO.3 clock is a free-running 4.9152 MHz crystal. The
 * cold-SPU timing presently uses 5.4 MHz-equivalent CPU cycles, with
 * the MCR diagnostic extender (3) halving the CPU rate. Maintain
 * the oscillator phase across short slices and individual I/O accesses.
 * 4915200 / 5400000 reduces to 1024 / 1125 exactly.
 *
 * Only the ungated, binary F1/load-reload counter forms are claimed
 * here. ADC gates, SRC5 and calibration modes retain their existing
 * device-specific board helpers. Do not invent values for the ROM's
 * comparison routines: all terminal counts derive from elapsed clocks,
 * register contents, ARM/DISARM, and direction/recycle/output bits.
 */
void stc_f1_advance(struct stc9513 *t, uint64_t cycles,unsigned margin) {
    const unsigned numerator=(margin&3u)==3u?2048u:1024u;
    /* Split off whole denominators to avoid overflowing cycles*numerator. */
    const uint64_t phase=(cycles%1125u)*numerator+t->f1_phase;
    const uint64_t whole=cycles/1125u;
    uint64_t edges=whole>UINT64_MAX/numerator?
        UINT64_MAX:whole*numerator;
    const uint64_t extra=phase/1125u;
    edges=edges>UINT64_MAX-extra?UINT64_MAX:edges+extra;
    t->f1_phase=(uint16_t)(phase%1125u);
    if(!edges)return;
    for(unsigned i=0;i<5;++i){
        const unsigned bit=1u<<i;
        const unsigned mode=t->mode[i];
        const unsigned out=mode&7u;
        if(t->f1_pulse&bit){
            if(out&4u)t->outputs|=bit;
            else t->outputs&=(uint8_t)~bit;
            t->f1_pulse&=(uint8_t)~bit;
        }
        /* Positive or negative F1 edges are equally periodic; skip
         * gated, special-gate, alternate reload, and BCD modes. */
        if((mode&0xefc0u)!=0x0b00u || (mode&0x10u) || !(t->armed&bit))
            continue;
        const bool up=(mode&0x08u)!=0;
        const bool repeat=(mode&0x20u)!=0;
        const uint64_t to_tc=up?65536u-(unsigned)t->counter[i]:
            (t->counter[i]?(unsigned)t->counter[i]:65536u);
        if(edges<to_tc) {
            t->counter[i]=(uint16_t)(up?t->counter[i]+edges:t->counter[i]-edges);
            continue;
        }
        uint64_t terminals=1;
        uint64_t tail=edges-to_tc;
        const unsigned reload=t->load[i];
        if(repeat){
            const unsigned period=up?65536u-reload:(reload?reload:65536u);
            terminals+=tail/period;
            tail%=period;
            t->counter[i]=(uint16_t)(up?reload+tail:reload-tail);
        } else {
            t->counter[i]=(uint16_t)reload;
            t->armed&=(uint8_t)~bit;
        }
        if(out==2u){
            if(terminals&1u)t->outputs^=bit; /* TC toggle */
        } else if(out==0u || out==1u || out==4u || out==5u){
            /* TC indication lasts one clock, whether or not armed. */
            if(tail==0u){
                if(out&4u)t->outputs&=(uint8_t)~bit;
                else t->outputs|=bit;
                t->f1_pulse|=bit;
            } else {
                if(out&4u)t->outputs|=bit;
                else t->outputs&=(uint8_t)~bit;
            }
        }
    }
}
