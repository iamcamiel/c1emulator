/* Copyright (c) 2026 Camiel Vanderhoeven
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
/* Module purpose: Job Processor architecture and API.
 * Structure: struct jp_cpu contains the instruction, register and interrupt
 * state. jp_reset(), jp_step(), jp_interrupt() and jp_page_fault() expose the
 * execution API with callbacks for memory and translation.
 */
#ifndef C1_JP_H
#define C1_JP_H
#include <stdbool.h>
#include <stdint.h>

enum jp_result { JP_STEP, JP_HALT, JP_UNSUPPORTED, JP_BUS_ERROR };
/* Bus operations use byte addresses, width in bytes, a WRITE flag and a
 * value/result pointer. Returning false reports an access the wiring layer
 * could not complete; the caller owns the guest memory and translations. */
typedef bool (*jp_bus)(void *, uint32_t, unsigned, bool, uint32_t *);
typedef bool (*jp_fetch)(void *,uint32_t,uint32_t *);
typedef bool (*jp_translate)(void *,uint32_t,uint32_t *);
typedef unsigned (*jp_ldpa)(void *,uint32_t,uint32_t *,uint32_t *,uint32_t *);
typedef void (*jp_load_sdr)(void *,unsigned,const uint32_t *);
typedef void (*jp_purge_atu)(void *,bool,uint32_t);
enum jp_xmti_result { JP_XMTI_SENT, JP_XMTI_BUSY, JP_XMTI_UNROUTED };
typedef enum jp_xmti_result (*jp_xmti)(void *,uint8_t);

/* Architectural register file plus functional dispatch state. Callback
 * pointers connect this processor to the SPU-side board model; guest memory
 * and cache data live outside this structure. */
struct jp_cpu {
    uint32_t pc, a[8], vs, vl, halt_operand,psw;
    uint64_t s[8], v[8][128], vm[2];
    uint64_t interrupt_mask,interval_timer;
    uint64_t retired;
    bool clock_runs, outer_halt_enabled;
    uint64_t vector_store_bytes;
    uint16_t opcode;
    bool scalar_test, address_test, scalar_interrupts, vectors_valid;
    bool interrupt_defer;
    jp_fetch fetch;
    jp_fetch memory_fetch;
    jp_translate translate;
    jp_ldpa ldpa;
    jp_bus physical;
    bool (*atcache_transfer)(void *,uint32_t,bool);
    jp_load_sdr load_sdr;
    jp_purge_atu purge_atu;
    void (*purge_icache)(void *);
    void (*purge_lcache)(void *);
    void (*enable_lcache)(void *,bool);
    const uint32_t *sdr;
    jp_xmti xmti;
};

void jp_reset(struct jp_cpu *, uint32_t entry);
uint32_t jp_status_word(const struct jp_cpu *);
void jp_timer_advance(struct jp_cpu *,uint32_t us);
bool jp_timer_pending(const struct jp_cpu *);
bool jp_page_fault(struct jp_cpu *, jp_bus, void *, uint32_t address,unsigned code);
bool jp_interrupt(struct jp_cpu *, jp_bus, void *, unsigned channel, bool timer);
enum jp_result jp_step(struct jp_cpu *, jp_bus, void *);
#endif
