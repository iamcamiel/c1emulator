/* Copyright (c) 2026 Camiel Vanderhoeven
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
/* Module purpose: Focused Am9513 F1 oscillator regression.
 * Structure: main() constructs STC state, drives actual timer register/clock
 * operations and asserts oscillator and split-step equivalence, without guest
 * media.
 */
#include "timer.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>
int main(void){
    struct stc9513 t={0};
    assert(stc_command(&t,0xff));
    assert(stc_command(&t,0xef));
    assert(stc_command(&t,1));
    for(unsigned i=0;i<5;++i){
        assert(stc_write(&t,0x0b02));
        assert(stc_write(&t,50000));
        assert(stc_write(&t,0));
    }
    assert(stc_command(&t,0x7f));
    stc_f1_advance(&t,27465,3); /* 49998.5 F1 edges */
    assert((stc_status(&t)&0x3e)==0);
    stc_f1_advance(&t,1,3);
    assert((stc_status(&t)&0x3e)==0x3e);
    assert(t.armed==0);
    for(unsigned i=0;i<5;++i)assert(t.counter[i]==50000);
    stc_f1_advance(&t,60000,3);
    assert((stc_status(&t)&0x3e)==0x3e);
    struct stc9513 a={.armed=1,.mode={0x0b22},.load={16},.counter={16}};
    struct stc9513 b=a;
    stc_f1_advance(&a,45000,0);
    for(int i=0;i<45000;i++)stc_f1_advance(&b,1,0);
    assert(a.counter[0]==b.counter[0]&&a.outputs==b.outputs&&a.f1_phase==b.f1_phase&&a.armed==1);
    /* Existing non-F1 gate, ADC and floppy behavior must remain separate. */
    struct stc9513 n={.armed=0x11,.mode={0x0a08,0,0,0,0x0521},.counter={7,0,0,0,2},.load={0,0,0,0,5}};
    stc_f1_advance(&n,100000,0);
    assert(n.counter[0]==7&&n.counter[4]==2);
    stc_gate5_edges(&n,11); assert(n.counter[0]==18);
    assert(!stc_src5_rise(&n)&&stc_src5_rise(&n)&&n.counter[4]==5);
    puts("PASS: F1 single-shot TC, exact oscillator ratio, split-step equivalence, repeated toggle, independent external-source helpers.");
}