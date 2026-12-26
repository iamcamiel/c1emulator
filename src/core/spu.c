/* Copyright (c) 2026 Camiel Vanderhoeven
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
/* Module purpose: Shared C1 emulator core integration and 68000 bus model.
 * Structure: The SPU and IOP bus, RAM and ROM/scan/interrupt models share this
 * integration unit. pbus_register_access() and pbus_translate() model
 * processor-bus access, iop_dma_channel() maps device DMA, and iop_tick()
 * coordinates IOP execution. main() initializes the shared hardware and
 * advances all processor/device state; the host build generates bounded step
 * entry points.
 */
#define _POSIX_C_SOURCE 200809L
/* Convex C1 SPU board and host harness. The real cold-SPU path uses the
 * low EPROM overlay, onboard RAM, IMAP and memory-mapped peripherals;
 * the standalone serial demonstration alone uses the synthetic console map. */
#include "m68k.h"
#include "board.h"
#include "cop.h"
#include "sasi.h"
#include "timer.h"
#include "jp.h"
#include "ccu.h"
#include "iop_bus.h"
#include "multibus.h"
#include "xylogics.h"
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <time.h>

enum { ROM_SIZE=0x10000, RAM_BASE=0x10000, RAM_SIZE=0x80000,
       CON_TX=0xf00001, CON_STATUS=0xf00003, HALT_PORT=0xf00005 };
static uint8_t rom[ROM_SIZE], ram[RAM_SIZE];
static bool halted, failed, boot_block, cop_present;
/* Real front-panel EPROM, read in the reset/unmapped low 32KiB window.
 * Firmware copies to RAM and enables the IMAP itself; never preload the boot block in this mode.
 * cold_front_rom keeps the implemented board peripherals available throughout
 * execution; cold_rom_running limits the reset overlay, strict ROM diagnostic
 * bus handling and clock rate to firmware; the selector remains available
 * during the subsequent disk bootstrap until it actually enters Unix. */
static bool cold_front_rom, cold_rom_running;
/* The disk bootstrap relocates itself into the top 64 KiB of SPU RAM
 * before reading the switch and loading the Unix executable. Track the
 * actual program-fetch transition; do not extend the selector into Unix. */
static bool cold_disk_loader, cold_disk_loader_relocated;
static unsigned cold_switch=2u;
static bool cold_floppy_intr,cold_floppy_delivered;
static uint8_t cold_floppy_reg[4], cold_fifo[128];
static unsigned cold_fifo_head,cold_fifo_count;

enum { COLD_ROM_SIZE=32768, MEMPAR_BIT=0x0100, MEMPAR_IPL=7, MEMPAR_VECTOR=0xfe };
static bool cold_local_parity_pending, cold_local_parity_delivered, cold_local_parity_irq;
static uint8_t cold_ram_bad_parity[RAM_SIZE/8];
static unsigned cold_fc=6;
static void cold_set_fc(unsigned fc) { cold_fc=fc; }
static bool cold_front_active(void) { return cold_rom_running; }

static uint16_t cpu_id=0x0073u; /* Class 0, serial 115 SPU UNIX profile. */
static struct cop local_cop;
static struct sasi disk_bus;
static uint16_t irq_shadow[5]; /* Other interrupt sources are not modeled. */
static bool cold_floppy_irq_pending(void) {
    return cold_front_rom && cold_floppy_intr && !cold_floppy_delivered && (irq_shadow[0]&0x80u);
}

/* In direct boot mode, firmware initialization is skipped. Kernel's
 * first command assumes word data, so explicitly seed that bus mode. */
static struct stc9513 timer = {.master=0x2000};
static unsigned timer_writes;
/* Virtual clock, not host wall time. One 50 Hz line edge per 8 MHz
 * equivalent 160,000 CPU cycles. DIAG.6 / I/O.2 latch until W1C. */
enum { LINECLK_PERIOD = 160000, LINECLK_BIT = 0x10 };
/* ROM-free boot approximation: the original wiring for the kernel's
 * GATE5 calibration source isn't established. Supply a slow virtual
 * reference clock, not a hardcoded HOLD result. */
enum { VIRTUAL_CAL_PERIOD = 160 };
static unsigned lineclk_phase, cal_phase;
static bool lineclk_pending, lineclk_delivered, iop_lineclk_pending;
static unsigned lineclk_interrupts;
static uint64_t spu_cycle_counter, jp_diag_spu_start;
static unsigned jp_diag_clock_start;
static bool trace_diag_mailbox;
static uint32_t trace_diag_flag_pa=UINT32_MAX;


/* Native mmvinit registers SPU vector 0xbf ("System interrupt 08"),
 * uses IER bit 11 and arms/clears the bit 8 system-interrupt latch. */
enum { JP_IPL=5, JP_VECTOR=0xbf, JP_IER=0x0800, JP_IRQ=0x0100 };
/* IO.10/IO.11: PBUS transmitter is separate from the incoming HALT IRQ.
 * Upper-byte WRPBIREQ uses D15, and RDPBIREQ returns status on D8.
 * Lower-byte WRPBVECT loads an eight-bit latch; it has no read select.
 * The archive model below routes the observed endpoints without
 * modeling electrical arbitration or other PBUS destinations. */
enum { PBUS_TX_REQ=0xffb81c, PBUS_TX_VECT=0xffb81d };
enum { CCU_IPL=5, CCU_VECTOR=0xbc, CCU_RX_ENABLE=0x0800, PBUS_TX_ACK=0x8000 };
enum { JP_CONSOLE_VECTOR=0xbd, JP_CONSOLE_ENABLE=0x0400 };
/* Incoming SPU system interrupt 09 follows 08 in ISRHI and
 * precedes it in the descending SPU vector table (11..08). */
enum { JP_DIAG_VECTOR=0xbe, JP_DIAG_IRQ=0x0200 };
static bool jp_diag_irq_latched,jp_diag_irq_delivered;
static uint64_t jp_diag_irq_sent,jp_diag_irq_acked;
/* SPU CPU interrupt channels 8–11 occupy ISRHI bits 8–11. */
static uint16_t spu_direct_irq_pending,spu_direct_irq_delivered;
static unsigned spu_direct_irq_ready(void) {
    return spu_direct_irq_pending&~spu_direct_irq_delivered&irq_shadow[1];
}
static bool jp_diag_irq_ready(void) {
    return jp_diag_irq_latched && !jp_diag_irq_delivered &&
        (irq_shadow[0]&JP_IER) && (irq_shadow[1]&JP_DIAG_IRQ);
}
static bool jp_console_pending;
static unsigned jp_console_irqs;
static bool jp_console_irq_ready(void) {
    return jp_console_pending && (irq_shadow[1]&JP_CONSOLE_ENABLE);
}
static bool ccu_enabled, ccu_rx_pending, pbus_tx_ack;
static struct ccu_boot ccu;
static unsigned ccu_irqs;
static bool ccu_irq_pending(void) {
    return ccu_rx_pending && (irq_shadow[1]&CCU_RX_ENABLE);
}
static bool pbus_tx_request;
static uint8_t pbus_tx_vector;
static bool jp_halt_pending, jp_halt_delivered;
static unsigned jp_halt_interrupts;
static bool jp_irq_pending(void) {
    return jp_halt_pending && !jp_halt_delivered &&
        (irq_shadow[0]&JP_IER) && (irq_shadow[1]&JP_IRQ);
}
enum { LINECLK_IPL = 2, LINECLK_VECTOR = 0xde,
       SASI_IPL = 2, SASI_VECTOR = 0x5f, SASI_IRQ_BIT = 0x40 };
/* IO.1: serial group priority encoder feeds IPL 4. In SPU UNIX
   vector 0x9c invokes the transmit handler with console unit 0. */
enum { CON_TX_IPL = 4, CON_TX_VECTOR = 0x9c, CON_TX_BIT = 0x04,
       CON_RX_IPL = 4, CON_RX_VECTOR = 0x9e, CON_RX_BIT = 0x08,
       CON_RX_SPACING = 80000 };
static struct spu_usart console, remote;
static uint8_t cold_serial_glue[2];
static unsigned con_tx_interrupts, con_rx_interrupts;
static const unsigned char *console_script;
static unsigned console_script_match, console_script_wait, console_script_sent;
static bool console_script_armed;

static bool console_live, console_live_eof;
static const char *web_state;
static char web_state_tmp[4096];
static unsigned web_divider;
static unsigned web_match_spu, web_match_unix, web_mode;
static unsigned web_previous_mode=~0u, web_previous_diag=~0u;
struct scan_leds { bool valid; unsigned lights; bool green_only; };
static struct scan_leds ipu_leds, pcu_leds, vpu_leds[2], vcu_leds, fasu_leds, mcu_leds;
static struct scan_leds iop_run_led={.green_only=true}, atu_leds;
static struct scan_leds mau_leds[8]={
    {.green_only=true},{.green_only=true},{.green_only=true},{.green_only=true},
    {.green_only=true},{.green_only=true},{.green_only=true},{.green_only=true},
};
static struct { const char *key; struct scan_leds *leds; unsigned last; } web_lamps[]={
    {"vpu1",&vpu_leds[0],~0u},{"vpu2",&vpu_leds[1],~0u},{"vcu",&vcu_leds,~0u},
    {"fasu",&fasu_leds,~0u},{"ipu",&ipu_leds,~0u},{"pcu",&pcu_leds,~0u},{"mcu",&mcu_leds,~0u},{"iop",&iop_run_led,~0u},
    {"atu",&atu_leds,~0u},
    {"mau0",&mau_leds[0],~0u},{"mau1",&mau_leds[1],~0u},{"mau2",&mau_leds[2],~0u},{"mau3",&mau_leds[3],~0u},
    {"mau4",&mau_leds[4],~0u},{"mau5",&mau_leds[5],~0u},{"mau6",&mau_leds[6],~0u},{"mau7",&mau_leds[7],~0u},
};
enum { WEB_LAMPS_COUNT=sizeof web_lamps/sizeof web_lamps[0] };
static unsigned web_encode_leds(const struct scan_leds *leds) {
    return leds->valid?leds->lights+1u:0u;
}
static bool web_leds_changed(void) {
    for (unsigned i=0;i<WEB_LAMPS_COUNT;i++)
        if (web_lamps[i].last!=web_encode_leds(web_lamps[i].leds)) return true;
    return false;
}
static void web_write_leds(FILE *state) {
    for (unsigned i=0;i<WEB_LAMPS_COUNT;i++) {
        const struct scan_leds *leds=web_lamps[i].leds;
        fprintf(state,"%s\"%s\":",i?",":"",web_lamps[i].key);
        if (leds->valid)
            fprintf(state,"{\"red\":%s,\"green\":%s}",
                    leds->green_only?"null":leds->lights&1u?"true":"false",
                    leds->lights&2u?"true":"false");
        else fputs("null",state);
    }
}
static bool console_live_pending;
static unsigned char console_live_byte;
/* For web clients, cap the whole simulated clock at the nominal 8 MHz
 * SPU domain. Re-anchor each quantum after sleeping or a host stall; no
 * backlogged cycles are replayed faster to catch up. Offline mode is unchanged. */
static bool web_clock_paced;
static uint64_t web_clock_origin, web_clock_cycles;
static uint64_t web_monotonic_ns(void) {
    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC,&now)<0) return 0;
    return (uint64_t)now.tv_sec*UINT64_C(1000000000)+(uint64_t)now.tv_nsec;
}
static void web_clock_tick(void) {
    uint64_t cycles=spu_cycle_counter-web_clock_cycles;
    if (!web_clock_paced || cycles<8000) return;
    uint64_t now=web_monotonic_ns();
    if (!now) return;
    uint64_t due=web_clock_origin+cycles*125;
    while (due>now) {
        uint64_t delta=due-now;
        struct timespec wait={(time_t)(delta/UINT64_C(1000000000)),
                              (long)(delta%UINT64_C(1000000000))};
        if (nanosleep(&wait,NULL)<0 && errno!=EINTR) break;
        uint64_t updated=web_monotonic_ns();
        if (!updated) break;
        now=updated;
    }
    web_clock_origin=now;
    web_clock_cycles=spu_cycle_counter;
}
static void web_observe(unsigned char value) {
    const char spu_prompt[]="(spu)> ";
    const char unix_banner[]="CONVEX UNIX, RELEASE";
    if (!web_state) return;
    if (value==spu_prompt[web_match_spu]) {
        if (++web_match_spu==sizeof spu_prompt-1) { web_mode=1; web_match_spu=0; }
    } else web_match_spu=value=='(';
    if (value==unix_banner[web_match_unix]) {
        if (++web_match_unix==sizeof unix_banner-1) { web_mode=2; web_match_unix=0; }
    } else web_match_unix=value=='C';
}
static void console_live_tick(unsigned cycles) {
    if (!console_live) return;
    if ((++web_divider&63u)==0 && !console_live_pending) {
        const ssize_t n=read(STDIN_FILENO,&console_live_byte,1);
        if (n==1) console_live_pending=true;
        else if (!n || (errno!=EAGAIN && errno!=EWOULDBLOCK && errno!=EINTR))
            console_live_eof=true;
    }
    console_script_wait=cycles>=console_script_wait?0:console_script_wait-cycles;
    if (!console_live_pending || console_script_wait || console.rx_ready || !(console.command&4)) return;
    spu_usart_receive(&console,console_live_byte&0x7f);
    if (console.rx_ready) { console_live_pending=false; console_script_wait=CON_RX_SPACING; }
}

static bool console_rx_ready(void) {
    return (console.command&4) && console.rx_ready;
}
static bool console_rx_irq_pending(void) {
    return (irq_shadow[0]&CON_RX_BIT) && console_rx_ready();
}
static void console_script_observe(unsigned char value) {
    const char prompt[]="(spu)> ";
    if (!console_script || console_script_armed) return;
    if (value==prompt[console_script_match]) {
        if (++console_script_match==sizeof prompt-1) console_script_armed=true;
    } else console_script_match=value=='(';
}
static void console_script_tick(unsigned cycles) {
    if (!console_script_armed || !*console_script) return;
    console_script_wait=cycles>=console_script_wait?0:console_script_wait-cycles;
    if (console_script_wait || console.rx_ready || !(console.command&4)) return;
    spu_usart_receive(&console,*console_script&0x7f);
    if (console.rx_ready) {
        ++console_script;
        ++console_script_sent;
        console_script_wait=CON_RX_SPACING;
    }
}
static bool console_tx_ready(void) {
    /* The attached terminal keeps CTS asserted; no modem timing here. */
    return console.configured && (console.mode&3) && (console.command&1) &&
           !console.tx_pending;
}
static bool console_tx_irq_pending(void) {
    return (irq_shadow[0]&CON_TX_BIT) && console_tx_ready();
}
static bool cold_remote_rx_irq_pending(void) {
    return cold_front_rom && (irq_shadow[0]&2u) && remote.rx_ready && (remote.command&4u);
}
static bool cold_remote_tx_irq_pending(void) {
    return cold_front_rom && (irq_shadow[0]&1u) &&
           remote.configured && (remote.mode&3u) && (remote.command&1u) && !remote.tx_pending;
}
static unsigned sasi_acked_selection;
static bool sasi_command_irq_pending(void) {
    return disk_bus.phase==SASI_CMD && !disk_bus.count &&
           !(disk_bus.control&2) && disk_bus.selections!=sasi_acked_selection;
}
static int ack_irq(int level) {
    if (cold_front_rom && level==MEMPAR_IPL && cold_local_parity_pending) {
        cold_local_parity_delivered=true;
        m68k_set_irq(0);
        return MEMPAR_VECTOR;
    }
    if (boot_block && level==CCU_IPL && ccu_irq_pending()) {
        ccu_rx_pending=false;
        ++ccu_irqs;
        m68k_set_irq(0);
        return CCU_VECTOR;
    }
    if (boot_block && level==JP_IPL && jp_console_irq_ready()) {
        jp_console_pending=false;
        ++jp_console_irqs;
        m68k_set_irq(0);
        return JP_CONSOLE_VECTOR;
    }
    if (boot_block && level==JP_IPL && spu_direct_irq_ready()) {
        const unsigned ready=spu_direct_irq_ready();
        for (unsigned channel=8;channel<=11;++channel) {
            if (!(ready&(1u<<channel))) continue;
            spu_direct_irq_delivered|=1u<<channel;
            m68k_set_irq(0);
            return JP_VECTOR-(channel-8);
        }
    }
    if (boot_block && level==JP_IPL && jp_diag_irq_ready()) {
        jp_diag_irq_delivered=true;
        m68k_set_irq(0);
        return JP_DIAG_VECTOR;
    }
    if (boot_block && level==JP_IPL && jp_irq_pending()) {
        jp_halt_delivered=true;
        ++jp_halt_interrupts;
        m68k_set_irq(0);
        return JP_VECTOR;
    }
    if (boot_block && level==CON_RX_IPL && console_rx_irq_pending()) {
        ++con_rx_interrupts;
        m68k_set_irq(0);
        return CON_RX_VECTOR;
    }
    if (boot_block && level==CON_TX_IPL && console_tx_irq_pending()) {
        ++con_tx_interrupts;
        m68k_set_irq(0);
        return CON_TX_VECTOR;
    }
    if (level==SASI_IPL && cold_floppy_irq_pending()) {
        cold_floppy_delivered=true; m68k_set_irq(0); return 0x5e;
    }
    if (level==CON_RX_IPL && cold_remote_rx_irq_pending()) {m68k_set_irq(0);return 0x9f;}
    if (level==CON_TX_IPL && cold_remote_tx_irq_pending()) {m68k_set_irq(0);return 0x9d;}
    if (boot_block && level==SASI_IPL && (irq_shadow[0]&SASI_IRQ_BIT) && sasi_command_irq_pending()) {
        sasi_acked_selection=disk_bus.selections;
        m68k_set_irq(0);
        return SASI_VECTOR;
    }
    if (boot_block && level==LINECLK_IPL && (irq_shadow[0]&LINECLK_BIT) && lineclk_pending && !lineclk_delivered) {
        ++lineclk_interrupts;
        lineclk_delivered=true;
        m68k_set_irq(0);
        return LINECLK_VECTOR;
    }
    return M68K_INT_ACK_SPURIOUS;
}
static uint8_t mcr; /* DIAG.1 clock select and DIAG.6 supply margin outputs. */
static uint64_t cold_timer_at;
static void cold_timer_sync(uint64_t now) {
    if(!cold_front_active() || now<=cold_timer_at)return;
    const unsigned elapsed=(unsigned)(now-cold_timer_at);
    cold_timer_at=now;
    stc_f1_advance(&timer,elapsed,mcr&3u);
}
static uint64_t cold_access_cycle(void) {
    int elapsed=m68k_cycles_run();
    return spu_cycle_counter+(elapsed>0?(unsigned)elapsed:0u);
}
static void advance_lineclk(unsigned cycles) {
    cold_timer_sync(spu_cycle_counter);
    stc_master_clock_gate(&timer,mcr);
    cal_phase += cycles;
    stc_gate5_edges(&timer,cal_phase / VIRTUAL_CAL_PERIOD);
    cal_phase %= VIRTUAL_CAL_PERIOD;
    lineclk_phase += cycles;
    const unsigned line_period=cold_front_active()?108000u:LINECLK_PERIOD;
    if (lineclk_phase >= line_period) {
        lineclk_phase -= line_period;
        iop_lineclk_pending=true;
        if (!lineclk_pending) lineclk_delivered=false;
        lineclk_pending = true;
    }
}
/* SPU I/O.8-9, empty drive. Two upper-lane glue registers
 * interleave with WD2793 low-lane command/status. */
static uint8_t floppy_control[2];
static bool floppy_d0;
/* RTM3 calendar, SPU I/O.7. Deterministic ROM-free test date:
 * 1991-03-04 12:00:00, Monday. Separate BCD digits, units first. */
static const uint8_t rtc_digits[] = {0,0,0,0,2,1,1,4,0,3,0,1,9};
static uint8_t rtc_control;
static uint8_t diag_led_latch, diag_srr;
/* CGR, DIAG.1/2/8. Retain the requested phase fields; this SPU-only
 * harness has no C1 clock-card or processor clocks to drive. */
static uint16_t dcr, cmr, cgr;
/* DIAG.4/ECR1: parallel load and readback. The SPU-only model
   has no C1 event source driving CNT, so it does not count host cycles. */
static uint16_t ecr;
/* DIAG.3: SPU-side parallel load and shift-register readback.
   The boot fixture has no board on the selected scan ring. */
static uint16_t sdr_load, sdr_shift;
struct scan_slot {
    bool present;
    uint8_t collar; /* four scan bits connected to CS, SK, DI and DO */
    struct cop eeprom;
};
static struct scan_slot scan_slots[16]; /* bit index in CMR */
static bool archive_scan_profile;

static bool c1_run;
static bool jp_kernel_started;
static uint8_t jp_device_pending;
static bool jp_diag_mode;
static unsigned c1_run_armed;
/* Compatibility placeholder pending verification of high-bank Y6. */
static uint16_t diag_hi_y6;
static uint8_t adctl; /* I/O.6: channel select plus conversion start. */
/* CPU.5: 256 two-byte entries, addressable before enabling translation. */
static uint16_t imap[256];
static unsigned imap_writes;
/* PBUS.4: 256 address slots, two 16-bit words per mapping entry.
 * The translated transactions are handled by a separate target decoder. */
static uint16_t pmap[512];
static bool pmap_bad_parity[512];
static unsigned pmap_writes;
static int pmap_port(unsigned addr,unsigned n) {
    return boot_block && n==2 && !(addr&1) && (addr&0xfffc00u)==0xffa000u;
}
/* CPU.2 and PBUS.4: the 1 MiB SPU window selects a 4 KiB
 * PMAP descriptor with VA[19:12]. In the descriptor's first word,
 * bit 12 is 68KVALID and bits 7:5 are PMAPCMD. */
static bool pbus_window(unsigned a) {
    return boot_block && (a&0xf00000u)==0x400000u;
}
static bool pbus_translate(unsigned a, uint32_t *target, unsigned *cmd) {
    unsigned i=(a>>12)&255u;
    unsigned hi=pmap[2*i];
    *cmd=(hi>>5)&7u;
    *target=((uint32_t)(hi&7u)<<28)|((uint32_t)pmap[2*i+1]<<12)|(a&4095u);
    return (hi&0x1000u)!=0;
}
/* The native COP utility stores 0x80 | (MAU index << 4) at this
 * target before accessing the selected MAU through the MCU scan path. */
enum { PBUS_MAU_SELECT=0x6ffffe10u, PBUS_MAU_MASK=0x6ffffe08u,
       PBUS_MCU_SOFTLOG=0x6ffffe00u, PBUS_MCU_SOFTLOG_SIZE=8,
       PBUS_MEM_TABLE=0x6ffffc00u, PBUS_MEM_TABLE_SIZE=512,
       C1_MEM_SIZE=128u*1024u*1024u, C1_PAGE_SIZE=4096 };
/* The native initializer clears the group mask before probing and
 * constructs it from the usable 2 MiB segments after initialization. */
static uint8_t mau_select,mau_mask;
static uint8_t pbus_mem_table[PBUS_MEM_TABLE_SIZE];
static uint64_t pbus_pcm_known;
static uint8_t mcu_softlog[PBUS_MCU_SOFTLOG_SIZE];
enum { MCU_SLOT=0x80, MCU_WORDS=16, MCU_PREFIX=12 };
static uint16_t mcu_frame[MCU_WORDS],mcu_stage[MCU_WORDS];
static unsigned mcu_bits(unsigned top,unsigned width) {
    unsigned v=0;
    for (unsigned i=0;i<width;++i) {
        const unsigned bit=top-i;
        v=(v<<1)|((mcu_frame[MCU_WORDS-1-bit/16]>>(bit%16))&1u);
    }
    return v;
}
static void mcu_set_bit(unsigned bit,bool v) {
    uint16_t *p=&mcu_frame[MCU_WORDS-1-bit/16], k=1u<<(bit%16);
    if (v) *p|=k; else *p&=~k;
}
static void mcu_set_bits(unsigned top,unsigned width,unsigned data) {
    for (unsigned i=0;i<width;++i)
        mcu_set_bit(top-i,(data>>(width-1u-i))&1u);
}
static unsigned mcu_softlog_reads,mcu_softlog_clears;
static uint8_t *c1_mem_pages[C1_MEM_SIZE/C1_PAGE_SIZE];
static unsigned pbus_trace_count;
static bool trace_pbus_writes;
static uint32_t pbus_trace_lo,pbus_trace_hi;
static void trace_spu_diag_stop(void);
static bool trace_jp_isp;
static bool pbus_ram_access(uint32_t addr,unsigned n,bool write,unsigned *data) {
    if (!archive_scan_profile || addr>=C1_MEM_SIZE || n>C1_MEM_SIZE-addr)
        return false;
    if (trace_pbus_writes && write && addr<=pbus_trace_hi && addr+n>pbus_trace_lo)
        fprintf(stderr,"PBUS trace store PA=%08x width=%u data=%08x 68kPC=%06x\n",
                addr,n,*data,m68k_get_reg(NULL,M68K_REG_PC));
    if (trace_jp_isp && write && addr<0x24 && addr+n>0x20)
        fprintf(stderr,"PBUS ISP store PA=%08x size=%u data=%08x\n",addr,n,*data);
    /* Instruction fetches and the two-level page walk repeatedly read
     * contiguous words. Resolve the sparse page once for those reads,
     * retaining the bytewise path for page crossings and stores. */
    const unsigned off0=addr&(C1_PAGE_SIZE-1u);
    if (!write && n<=C1_PAGE_SIZE-off0 && (n==1 || n==2 || n==4)) {
        const uint8_t *page=c1_mem_pages[addr/C1_PAGE_SIZE];
        if (!page) *data=0;
        else {
            const uint8_t *q=page+off0;
            if (n==1) *data=q[0];
            else if (n==2) *data=(unsigned)q[0]<<8|q[1];
            else *data=(unsigned)q[0]<<24|(unsigned)q[1]<<16|(unsigned)q[2]<<8|q[3];
        }
        return true;
    }
    unsigned result=0;
    for (unsigned i=0;i<n;++i) {
        const unsigned at=addr+i, page=at/C1_PAGE_SIZE, off=at&(C1_PAGE_SIZE-1u);
        uint8_t *p=c1_mem_pages[page];
        if (write) {
            const uint8_t value=(uint8_t)(*data>>(8u*(n-i-1)));
            if (!p && !value) continue;
            if (!p) {
                c1_mem_pages[page]=p=calloc(C1_PAGE_SIZE,1);
                if (!p) return false;
            }
            p[off]=value;
        } else {
            result=(result<<8)|(p?p[off]:0);
        }
    }
    if (!write) *data=result;
    return true;
}
/* Check bits normally follow from the data. Allocate sidecar storage
 * only for longwords whose check byte is explicitly forced to differ. */
struct mcu_check_page { uint16_t entries[C1_PAGE_SIZE/8]; };
static struct mcu_check_page *mcu_check_pages[C1_MEM_SIZE/C1_PAGE_SIZE];
static bool mcu_edc_valid;
static uint8_t mcu_edc_cb,mcu_edc_syn,mcu_latched_syndrome;
static bool mcu_edc_native_pending;
static void mcu_note_edc_error(uint32_t address,uint8_t syndrome) {
    /* The first event owns the address and syndrome until CLRSOFT. */
    if (mcu_bits(55,1)) return;
    const unsigned source=address>>3;
    mcu_set_bits(98,27,source);
    mcu_set_bit(55,true);
    mcu_set_bit(101,true);
    mcu_set_bit(100,false);
    mcu_set_bit(103,false);
    mcu_set_bits(251,4,8);
    mcu_latched_syndrome=syndrome;
    mcu_edc_native_pending=true;
    const uint64_t record=(UINT64_C(1)<<63)|((uint64_t)source<<24)|
                          ((unsigned)syndrome<<16);
    for (unsigned i=0;i<8;++i)
        mcu_softlog[i]=(uint8_t)(record>>(56u-8u*i));
}
/* An unsuccessful SPU PBUS read presents no data phase and latches
 * the MCU status. The three PBUS error cause inputs are active low. */
static void mcu_pbus_fault(uint32_t addr,bool unimplemented,bool bad_cmd,bool bad_address) {
    mcu_set_bit(55,true);
    mcu_set_bit(100,true);
    mcu_set_bit(101,false);
    mcu_set_bit(103,true);
    mcu_set_bits(251,4,8);
    mcu_set_bits(98,27,addr>>3);
    mcu_set_bit(127,!unimplemented);
    mcu_set_bit(126,!bad_cmd);
    mcu_set_bit(124,!bad_address);
}
static void mcu_pbus_probe_fault(uint32_t addr,unsigned cmd) {
    const bool bad_cmd=cmd!=0 && cmd!=1 && cmd!=2 && cmd!=7;
    const bool unimplemented=!bad_cmd && addr>=C1_MEM_SIZE && addr<0x40000000u;
    mcu_pbus_fault(addr,unimplemented,bad_cmd,!bad_cmd && !unimplemented);
}
static uint8_t mcu_checkbits(uint64_t word) {
    /* XOR matrix from the original C100 diagnostic calc_checkbits. */
    static const uint64_t mask[8]={
        UINT64_C(0x00000001ffffffff),UINT64_C(0xaaaaaaabaaaaaaaa),
        UINT64_C(0xcccccccccccccccc),UINT64_C(0xf0f0f0f0f0f0f0f0),
        UINT64_C(0xff00ff00ff00ff00),UINT64_C(0xffff0000ffff0000),
        UINT64_C(0xffffffff00000001),UINT64_C(0x9669699696696997)
    };
    unsigned out=0x77;
    for (unsigned i=0;i<8;++i) {
        uint64_t bits=word&mask[i];
        bits^=bits>>32; bits^=bits>>16; bits^=bits>>8; bits^=bits>>4;
        out^=((0x6996u>>(bits&15u))&1u)<<i;
    }
    return (uint8_t)out;
}
static bool mcu_read_word(uint32_t addr,uint64_t *word) {
    unsigned hi,lo;
    if (!pbus_ram_access(addr,4,false,&hi) || !pbus_ram_access(addr+4,4,false,&lo)) return false;
    *word=(uint64_t)hi<<32|lo;
    return true;
}
static bool mcu_check_write(uint32_t address,unsigned n) {
    const bool force=mcu_bits(244,1) && mcu_bits(245,1);
    const uint8_t supplied=mcu_bits(243,8);
    for (uint32_t a=address&~7u;a<address+n;a+=8) {
        struct mcu_check_page **slot=&mcu_check_pages[a/C1_PAGE_SIZE];
        const unsigned ix=(a%C1_PAGE_SIZE)/8;
        if (!force) { if (*slot) (*slot)->entries[ix]=0; continue; }
        uint64_t word;
        if (!mcu_read_word(a,&word)) return false;
        if (mcu_checkbits(word)==supplied) { if (*slot) (*slot)->entries[ix]=0; continue; }
        if (!*slot && !(*slot=calloc(1,sizeof **slot))) return false;
        (*slot)->entries[ix]=0x100u|supplied;
    }
    return true;
}
static bool mcu_check_read(uint32_t address,unsigned n,unsigned *data) {
    const bool force=mcu_bits(244,1) && !mcu_bits(245,1);
    const uint8_t supplied=mcu_bits(243,8);
    const bool disabled=mcu_bits(247,1);
    unsigned result=0;
    for (uint32_t a=address&~7u;a<address+n;a+=8) {
        const struct mcu_check_page *slot=mcu_check_pages[a/C1_PAGE_SIZE];
        const unsigned reg=slot?slot->entries[(a%C1_PAGE_SIZE)/8]:0;
        uint64_t word;
        if (!mcu_read_word(a,&word)) return false;
        const uint8_t natural=mcu_checkbits(word),stored=reg?(uint8_t)reg:natural;
        const uint8_t cb=force?supplied:stored,syndrome=natural^cb;
        if (force || reg || !disabled) {
            mcu_edc_valid=true; mcu_edc_cb=cb; mcu_edc_syn=syndrome;
        }
        if (!disabled && !force) mcu_set_bit(101,syndrome!=0);
        if (!disabled && syndrome && reg && !force) mcu_note_edc_error(a,syndrome);
        if (!disabled && syndrome && (syndrome&(syndrome-1u))) {
            bool correctable=false;
            for (unsigned bit=0;bit<64;++bit) {
                if ((mcu_checkbits(UINT64_C(1)<<bit)^0x77u)==syndrome) {
                    word^=UINT64_C(1)<<bit;
                    correctable=true;
                    break;
                }
            }
            /* An uncorrectable normal read has no PBUS data phase. */
            if (!correctable && !force) word=0;
        }
        for (unsigned off=0;off<8;++off)
            if (a+off>=address && a+off<address+n)
                result=(result<<8)|((unsigned)(word>>(56-8*off))&255u);
    }
    *data=result;
    return true;
}
/* PMAP command 2 uses a byte-read strobe to scrub one memory word.
 * Commit only repairs for correctable data or check-bit errors. */
static bool mcu_scrub(uint32_t addr) {
    if ((addr&7u) || addr>C1_MEM_SIZE-8u || !archive_scan_profile) return false;
    struct mcu_check_page *page=mcu_check_pages[addr/C1_PAGE_SIZE];
    if (!page) return true;
    const unsigned ix=(addr%C1_PAGE_SIZE)/8;
    if (!page->entries[ix]) return true;
    uint64_t word;
    if (!mcu_read_word(addr,&word)) return false;
    const unsigned syndrome=mcu_checkbits(word)^(uint8_t)page->entries[ix];
    if (!syndrome || !(syndrome&(syndrome-1u))) {
        page->entries[ix]=0;
        return true;
    }
    for (unsigned bit=0;bit<64;++bit) {
        if ((mcu_checkbits(UINT64_C(1)<<bit)^0x77u)!=syndrome) continue;
        word^=UINT64_C(1)<<bit;
        unsigned hi=word>>32,lo=(unsigned)word;
        if (!pbus_ram_access(addr,4,true,&hi) || !pbus_ram_access(addr+4,4,true,&lo))
            return false;
        page->entries[ix]=0;
        break;
    }
    return true;
}
/* The native block-fill path issues one byte write every eight
 * addresses using PMAP command 7. Support the aligned zeroing used
 * at startup; nonzero data and controller timing remain unmodeled. */
static unsigned pbus_fill_beats;
static bool pbus_fill(uint32_t addr,unsigned value,unsigned n) {
    if (n!=1 || (value&255u) || (addr&7u) || addr>C1_MEM_SIZE-8u || !archive_scan_profile)
        return false;
    value=0;
    if (!pbus_ram_access(addr,4,true,&value) || !pbus_ram_access(addr+4,4,true,&value) ||
        !mcu_check_write(addr,8))
        return false;
    ++pbus_fill_beats;
    return true;
}
static bool pbus_register_access(uint32_t addr,unsigned n,bool write,unsigned *data) {
    uint8_t *p=NULL;
    if (addr>=PBUS_MCU_SOFTLOG && addr-PBUS_MCU_SOFTLOG<PBUS_MCU_SOFTLOG_SIZE) {
        const unsigned off=addr-PBUS_MCU_SOFTLOG;
        /* MCU.8: RDSOFT reads the eight byte error record. CLRSOFT
         * clears it on a write strobe, not a RAM store. */
        if (write) {
            if (off || n!=1) return false;
            memset(mcu_softlog,0,sizeof mcu_softlog);
            mcu_set_bit(55,false);
            mcu_edc_native_pending=false;
            ++mcu_softlog_clears;
            return true;
        }
        if (n>sizeof mcu_softlog-off) return false;
        *data=0;
        for (unsigned i=0;i<n;++i) *data=(*data<<8)|mcu_softlog[off+i];
        ++mcu_softlog_reads;
        return true;
    }
    if (n==1 && addr==PBUS_MAU_SELECT) p=&mau_select;
    else if (n==1 && addr==PBUS_MAU_MASK) {
        /* Native mminit clears this byte then sets a bit per working MAU.
         * MCU.8: LEDWREN* clocks U117B2, whose F240 inverters drive each
         * MAU's active-low LEDON* (MAU.20 green DS1). Red DS2 indicates
         * the separate foreplane AUXVCC rail, which is not modeled. */
        if (write) for (unsigned index=0;index<8;++index) {
            mau_leds[index].lights=(*data&(1u<<index))?2u:0u;
            mau_leds[index].valid=true;
        }
        p=&mau_mask;
    }
    else if (addr>=PBUS_MEM_TABLE && addr-PBUS_MEM_TABLE<PBUS_MEM_TABLE_SIZE &&
             n<=PBUS_MEM_TABLE_SIZE-(addr-PBUS_MEM_TABLE))
        p=&pbus_mem_table[addr-PBUS_MEM_TABLE];
    if (!p) return false;
    const bool trace_pcm=getenv("C1_PCM_TRACE") &&
        addr>=PBUS_MEM_TABLE && addr-PBUS_MEM_TABLE<PBUS_MEM_TABLE_SIZE;
    if (write) {
        if (addr>=PBUS_MEM_TABLE && addr-PBUS_MEM_TABLE<PBUS_MEM_TABLE_SIZE &&
            !((addr-PBUS_MEM_TABLE)&7u))
            pbus_pcm_known|=UINT64_C(1)<<((addr-PBUS_MEM_TABLE)/8u);
        for (unsigned i=0;i<n;++i) p[i]=(uint8_t)(*data>>(8u*(n-i-1)));
    } else {
        *data=0;
        for (unsigned i=0;i<n;++i) *data=(*data<<8)|p[i];
    }
    if (trace_pcm) fprintf(stderr,"PCM %c %08x %u data=%08x SPU PC=%06x\n",
                           write?'W':'R',addr,n,*data,m68k_get_reg(NULL,M68K_REG_PC));
    return true;
}
static struct scan_slot mau_slots[8];
/* Bounded 68000 RAM-sizing probe fault. Musashi's bus error entry uses
 * a 68010 format-8 frame; the 68000 SPU handler expects 8 extra bytes. */
static struct { bool pending; unsigned pc,sr; } probe_fault;
static unsigned pbus_fault_log,pbus_fault_va;
static bool pbus_berr_pending,pbus_berr_read;
static void pbus_stop_with_berr(unsigned addr,bool read,unsigned log) {
    if (pbus_berr_pending) return; /* Keep the first beat of a split long access. */
    pbus_fault_log=log;
    pbus_fault_va=addr;
    pbus_berr_read=read;
    pbus_berr_pending=true;
    m68k_end_timeslice();
}
/* A no-side-effects TST used by the native stack probe can be replayed
 * after the guest's fault handler maps the missing stack page. */
static struct { bool pending; unsigned pc,sr,ir,address; } spu_stack_fault;
static int imap_port(unsigned addr, unsigned n) {
    return boot_block && n==2 && !(addr&1) && (addr&0xfffe00u)==0xff8000u;
}
static unsigned transactions, local_base;
static int irq_index(unsigned a, unsigned n) {
    if (!boot_block || n!=2 || (a&1) || a<0xffb810 || a>0xffb818) return -1;
    return (a-0xffb810)/2;
}
static struct spu_usart *serial_access(unsigned addr, unsigned n) {
    if (!local_base || n != 1 || !(addr&1)) return NULL;
    enum spu_loc0 device=spu_decode_loc0(addr,local_base,true,false);
    return device==CONSOLE ? &console : device==REMOTE ? &remote : NULL;
}

static void fault(const char *op, unsigned addr, unsigned width) {
    if (!failed) fprintf(stderr, "%s%d at %06x (PC %06x)\n", op, width,
                         addr, m68k_get_reg(NULL,M68K_REG_PC));
    if (!failed && boot_block) {
        unsigned pc=m68k_get_reg(NULL,M68K_REG_PPC);
        fprintf(stderr,"PPC=%06x SR=%04x SP=%06x A0=%06x D0=%08x IR=%04x\n",
            pc,m68k_get_reg(NULL,M68K_REG_SR),m68k_get_reg(NULL,M68K_REG_SP),
            m68k_get_reg(NULL,M68K_REG_A0),m68k_get_reg(NULL,M68K_REG_D0),
            m68k_get_reg(NULL,M68K_REG_IR));

    }
    failed = true;
    m68k_end_timeslice();
}
/* CPU.5 replaces address bits 19:12 with an IMAP page number.
 * The current bring-up models valid RAM mappings in both modes.
 * Supervisor accesses without a valid entry still use the existing
 * direct path; precise protection/parity exceptions are not modeled. */
extern void c1_m68k_bus_error(unsigned address,unsigned fc,unsigned is_read);
static bool cold_fault_handling;
static void cold_bus_error(unsigned addr,bool read) {
    if (cold_fault_handling) { fault("nested cold SPU bus error",addr,16); return; }
    fprintf(stderr,"cold SPU BERR %s fc=%u at %06x PC=%06x\n",read?"read":"write",cold_fc,
            addr,m68k_get_reg(NULL,M68K_REG_PC));
    c1_m68k_bus_error(addr,cold_fc,read);
}
static bool translate_ram(unsigned *addr) {
    if (!boot_block || !(irq_shadow[4]&1)) return true;
    bool supervisor=(m68k_get_reg(NULL,M68K_REG_SR)&0x2000)!=0;
    if (*addr<0x100000) {
        uint16_t pte=imap[*addr>>12];
        if(pte&0x8000) {
            *addr=((unsigned)(pte&255)<<12)|(*addr&4095);
            return true;
        }
    }
    if(cold_front_active()) {
        if(*addr<0x100000) return false;
        if(*addr>=0xff0000 || pbus_window(*addr))
            return supervisor || (irq_shadow[4]&2u)!=0;
        return false;
    }
    return supervisor || ((irq_shadow[4]&2)!=0 && (*addr>=0xff0000 || pbus_window(*addr)));
}
/* The high IMAP nibble is V/R/W/X. Supervisor still requires a valid
 * page, but user mode also needs authorization for its bus function. */
static bool cold_map_permits(unsigned addr,bool write) {
    if(!cold_front_active() || !(irq_shadow[4]&1) || (cold_fc&4u))return true;
    if(addr>=0x100000u)return (irq_shadow[4]&2u)!=0 && (cold_fc&3u)==1u;
    const unsigned pte=imap[addr>>12];
    const unsigned permission=(cold_fc&3u)==2u?0x1000u:write?0x2000u:0x4000u;
    return (pte&0x8000u) && (pte&permission)!=0;
}
static uint8_t *range(unsigned addr, unsigned n, bool writing) {
    if (boot_block) {
        if (cold_front_active() && !(irq_shadow[4]&1) && addr<COLD_ROM_SIZE &&
            n<=COLD_ROM_SIZE-addr) return writing?NULL:rom+addr;
        return addr<RAM_SIZE && n<=RAM_SIZE-addr?ram+addr:NULL;
    }
    if (addr < ROM_SIZE && n <= ROM_SIZE - addr && !writing) return rom + addr;
    if (addr >= RAM_BASE && addr < RAM_BASE + RAM_SIZE &&
        n <= RAM_BASE + RAM_SIZE - addr) return ram + addr - RAM_BASE;
    return NULL;
}
/* CPU.2 decodes A[6:4]; DIAG.8 then decodes A[3:1]. */
enum {
    DIAG_RHR = 0xffb840, DIAG_SDR = 0xffb842, DIAG_ECR = 0xffb844, DIAG_DCR = 0xffb846, DIAG_CMR = 0xffb848, DIAG_CMR_PAD = 0xffb84a, DIAG_CGR = 0xffb84c, DIAG_CGR_PAD = 0xffb84e,
    DIAG_ESR = 0xffb850, DIAG_ADCTL = 0xffb854, DIAG_EMR = 0xffb856,
    DIAG_SRR = 0xffb858, DIAG_HI_Y6 = 0xffb85c, DIAG_MCR = 0xffb85e,
};
static unsigned diag_reg(unsigned addr) { return addr & ~1u; }
static unsigned diag_read_word(uint16_t word, unsigned addr, unsigned n) {
    return n==2 ? word : (addr&1) ? word&255u : word>>8;
}
static void diag_write_word(uint16_t *word, unsigned addr, unsigned value, unsigned n) {
    if (n==2) *word=(uint16_t)value;
    else if (addr&1) *word=(uint16_t)((*word&0xff00u)|(value&255u));
    else *word=(uint16_t)((*word&255u)|(value&255u)<<8);
}
/* FASU ring 100, 228 bits. The SPU shifts a leading 4-bit field
 * followed by fourteen 16-bit words. Its control-store transactions
 * use a shared 12-bit address space, including EPCS addresses.
 * Retain writable bits only as seen by SPU diagnostics, not as C1
 * microinstructions. The other rings remain independent. */
enum { VCU_SLOT=4, VCU_WORDS=16, VCU_ADDR=13, VCU_STATE=15,
       FASU_SLOT=8, FASU_WORDS=15, FASU_ADDR=5, FASU_DATA=6, FASU_WIDTH=6,
       IPU_SLOT=16, IPU_WORDS=25, IPU_EPCS_ADDR=4, IPU_EPCS_SCAN=0x0400, JP_SCAN_LED_MASK=0x0030 };
static uint16_t fasu_store[4096][FASU_WIDTH], fasu_frame[FASU_WORDS], fasu_return[FASU_WORDS];
/* VCU ring 2: LCS (56 bits), ACS and MCS (48 bits each), packed
 * into different fields, with a shared 12-bit scan address. */
static const struct { unsigned start, words; uint16_t first_mask; } vcu_layout[]={
    {0,5,0x000f}, /* LCS */
    {7,4,0x0fff}, /* ACS */
    {4,4,0x0fff}, /* MCS */
};
static uint16_t vcu_store[3][4096][5], vcu_frame[VCU_WORDS], vcu_return[VCU_WORDS];
enum { VPU_WORDS=4, VPU_PREFIX=8 };
static uint16_t vpu_frame[2][VPU_WORDS],vpu_stage[VPU_WORDS];
static unsigned vcu_bank, cs_scan_slot, cs_scan_count, cs_scan_last, cs_read_slot, cs_read_pos, epcs_addr;
static uint16_t ipu_epcs_pair;
static bool fasu_bscan_valid;
static bool fasu_irq_projection;
static bool fasu_clocked_ucode;
static unsigned fasu_clocked_upc;
static uint32_t fasu_bscan;
static bool fasu_staged, fasu_result, epcs_selected, vcu_staged, vcu_result;

/* IPU ring 100, bits numbered from the end of the scan stream.
 * The bootstrap writes pairs of eight-byte chunks, then the SPU
 * reads each indexed halfword through the instruction decoder. */
static uint16_t ipu_frame[IPU_WORDS], ipu_return[IPU_WORDS], ipu_cache[2048];
static bool ipu_staged, ipu_result, ipu_cache_valid[2048], ipu_decode_rom;
static unsigned ipu_row, ipu_half;
static uint32_t ipu_opcode[2048];
static uint16_t board_hard_errors;
static bool spu_hard_error_pending,spu_soft_error_pending;
static void scan_hard_error(unsigned source,bool asserted) {
    if (asserted) {
        board_hard_errors|=source;
        spu_hard_error_pending=true;
    } else board_hard_errors&=~source;
}
enum { ATU_SLOT=32, ATU_WORDS=18, ATU_PREFIX=13,
       ATU_SELSDR=0x3f6, ATU_GETSDR=0x3f7, ATU_PUTSDR=0x3f8, ATU_HARDERR=0x3ff };
static uint16_t atu_frame[ATU_WORDS];
static uint32_t atu_sdr[8];
static void jp_invalidate_atu(void *,bool,uint32_t);
static unsigned atu_rom, atu_sdr_sel;
static bool atu_staged;
static const uint16_t ipu_write_address[]={
    319,318,317,316,315,314,313,312,311,310,309,308,307,306,305,304,
    303,302,301,300,299,298,297,296,295,294,293,292,291,290,125,354
};
static const uint16_t ipu_idf_bits[]={
    67,66,65,64,63,62,61,60,59,58,57,56,55,54,53,52,
    83,82,81,80,79,78,77,76,75,74,73,72,71,70,69,68
};
static const uint16_t ipu_idfp_bits[]={89,88,91,90};

static unsigned ipu_bit(const uint16_t *frame,unsigned bit) {
    return (frame[IPU_WORDS-1-bit/16]>>(bit%16))&1u;
}
static uint32_t ipu_bits(const uint16_t *frame,unsigned top,unsigned count) {
    uint32_t result=0;
    for (unsigned i=0;i<count;++i) result=(result<<1)|ipu_bit(frame,top-i);
    return result;
}
static bool atu_try_scan(void) {
    const unsigned mode=dcr&255u;
    if (mode==0x1d && ecr==ATU_PREFIX) {
        cs_scan_slot=ATU_SLOT;
        cs_scan_count=1;
        atu_frame[0]=sdr_load>>(16-ATU_PREFIX);
        atu_staged=false;
        return true;
    }
    if (mode==0x5d && ecr==ATU_PREFIX) {
        cs_read_slot=ATU_SLOT;
        cs_read_pos=0;
        return true;
    }
    if (!atu_staged) return false;
    /* Archive ring 100: active-low JAM bit 90; micro-ROM address
     * 89:80, VL 99:92, VS 187:156. The diagnostic microprograms
     * access descriptor registers independently of address translation. */
    if (mode==0x0b && ecr==2 && !(atu_frame[12]&0x0400u)) {
        atu_rom=atu_frame[12]&0x03ffu;
        board_hard_errors&=~ATU_SLOT;
        atu_staged=false;
        return true;
    }
    if (mode==0x0a && ecr==2 && (atu_frame[12]&0x0400u) && atu_rom==ATU_HARDERR) {
        /* Execute the jammed ATU hardware diagnostic microprogram. */
        scan_hard_error(ATU_SLOT,true);
        atu_staged=false;
        return true;
    }
    if (ecr!=1 || !(atu_frame[12]&0x0400u)) return false;
    if (mode==0x8b && atu_rom==ATU_SELSDR) {
        const unsigned vl=((atu_frame[11]&15u)<<4)|(atu_frame[12]>>12);
        atu_sdr_sel=(vl+1)&7u;
    } else if (mode==0x8b && atu_rom==ATU_PUTSDR && ipu_staged) {
        const uint32_t descriptor=ipu_bits(ipu_frame,235,32);
        if (atu_sdr[atu_sdr_sel]!=descriptor) jp_invalidate_atu(NULL,true,0);
        atu_sdr[atu_sdr_sel]=descriptor;
        fprintf(stderr,"ATU SDR[%u] write=%08x\n",atu_sdr_sel,atu_sdr[atu_sdr_sel]);
    } else if (mode==0x3b && atu_rom==ATU_GETSDR) {
        const uint32_t v=atu_sdr[atu_sdr_sel];
        for (unsigned i=0;i<32;++i) {
            const unsigned bit=187-i;
            uint16_t *word=&atu_frame[ATU_WORDS-1-bit/16];
            const uint16_t mask=(uint16_t)(1u<<(bit%16));
            *word=(uint16_t)((*word&~mask)|((v>>(31-i))&1u ? mask:0u));
        }
        fprintf(stderr,"ATU SDR[%u] read=%08x\n",atu_sdr_sel,v);
    } else return false;
    atu_staged=false;
    return true;
}
static void ipu_put_bit(uint16_t *frame,unsigned bit,unsigned value) {
    uint16_t *word=&frame[IPU_WORDS-1-bit/16], mask=(uint16_t)(1u<<(bit%16));
    *word=(uint16_t)((*word&~mask)|((value&1u)?mask:0u));
}
static void ipu_put_bits(uint16_t *frame,unsigned top,unsigned width,uint32_t value) {
    for (unsigned i=0;i<width;++i) ipu_put_bit(frame,top-i,value>>(width-1-i));
}
static void ipu_put_scattered(uint16_t *frame,const uint16_t *bits,unsigned n,uint32_t value) {
    for (unsigned i=0;i<n;++i) ipu_put_bit(frame,bits[i],value>>(n-1-i));
}
static unsigned bit_parity(uint32_t value) {
    unsigned result=0;
    while(value) { result^=1; value&=value-1; }
    return result;
}
static unsigned hex_digit(int c) {
    if (c>='0' && c<='9') return (unsigned)(c-'0');
    if (c>='A' && c<='F') return (unsigned)(c-'A'+10);
    if (c>='a' && c<='f') return (unsigned)(c-'a'+10);
    return 16;
}
/* Read the archived opcode.1135 file in place, from its two known
 * extents. Validate all 2048 addressed records before using it.
 * The source tree does not contain a copy of the decoder ROM. */
static bool load_archive_ipu_rom(FILE *disk) {
    enum { FIRST=0xcfe8b0, FIRST_END=0xd01000, SECOND=0xd01400 };
    unsigned pos=FIRST;
    if (fseek(disk,FIRST,SEEK_SET)) return false;
    for (unsigned i=0;i<2048;++i) {
        char row[19];
        for (unsigned j=0;j<sizeof row;++j) {
            if (pos==FIRST_END) {
                if (fseek(disk,SECOND,SEEK_SET)) return false;
                pos=SECOND;
            }
            ++pos;
            const int c=fgetc(disk);
            if (c==EOF) return false;
            row[j]=(char)c;
        }
        if (row[0]!=' ' || row[1]!=' ' || row[2]!=' ' ||
            row[7]!=' ' || row[8]!=' ' || row[9]!=' ' || row[18]!='\n') return false;
        unsigned addr=0;
        uint32_t data=0;
        for (unsigned j=3;j<7;++j) {
            const unsigned h=hex_digit(row[j]); if (h>15) return false;
            addr=(addr<<4)|h;
        }
        for (unsigned j=10;j<18;++j) {
            const unsigned h=hex_digit(row[j]); if (h>15) return false;
            data=(data<<4)|h;
        }
        if (addr!=i) return false;
        ipu_opcode[i]=data>>12;
    }
    return true;
}
static void ipu_capture(unsigned index) {
    for (unsigned i=0;i<IPU_WORDS;++i) ipu_return[i]=ipu_frame[i];
    ipu_result=true;
    index&=2047u;
    if (!ipu_cache_valid[index]) return;
    const unsigned inst=ipu_cache[index];
    uint32_t code=0, idf=0;
    unsigned idfp=0;
    static const unsigned prefix[]={0x380,0,0x80,0x100,0x180,0x200,0x280,0x300};
    unsigned shifted=inst<<1, form=0;
    if (!(inst&0x8000u)) {
        while (shifted&0x8000u) { shifted<<=1; ++form; }
        ++form;
        shifted<<=1;
    }
    if (ipu_decode_rom && form<sizeof prefix/sizeof *prefix) {
        const unsigned dec=((inst&8u)<<7)|prefix[form]|((shifted>>9)&255u);
        code=ipu_opcode[dec];
    }
    if (form==1) {
        const unsigned lo=ipu_cache[(index+1)&2047u];
        if (inst&0x40u) {
            code|=0x30000;
            const unsigned hi2=ipu_cache[(index+2)&2047u];
            idf=(lo<<16)|hi2;
            idfp=(bit_parity(lo>>8)<<3)|(bit_parity(lo&255u)<<2)|
                (bit_parity(hi2>>8)<<1)|bit_parity(hi2&255u);
        } else {
            code|=0x20000;
            idf=(lo&0x8000u?0xffff0000u:0u)|lo;
            idfp=(bit_parity(lo>>8)<<1)|bit_parity(lo&255u);
        }
    } else {
        code|=0x10000;
        idf=(inst&0x38u)>>3;
    }
    const unsigned op=inst&0x1ffu;
    const unsigned parity=15u^((bit_parity(op)<<3)|(bit_parity((code>>16)&15u)<<2)|
                          (bit_parity((code>>8)&255u)<<1)|bit_parity(code&255u));
    ipu_put_bits(ipu_return,39,20,code);
    ipu_put_bits(ipu_return,48,9,op);
    ipu_put_scattered(ipu_return,ipu_idf_bits,32,idf);
    ipu_put_scattered(ipu_return,ipu_idfp_bits,4,idfp);
    ipu_put_bits(ipu_return,87,4,parity);
}
static void ipu_clock(void) {
    if (ecr==5) { ipu_half=0; return; }
    if (ecr!=1 || !ipu_bit(ipu_frame,11)) return;
    const unsigned mask=ipu_bits(ipu_frame,287,4);
    if (mask==15) {
        unsigned addr=0;
        for (unsigned i=0;i<sizeof ipu_write_address/sizeof *ipu_write_address;++i)
            addr=(addr<<1)|ipu_bit(ipu_frame,ipu_write_address[i]);
        /* The first eight bytes use the initial address latch. Each
         * following paired write starts eight bytes past its row key. */
        ipu_row=((addr>>1)+4u)&2047u;
        ipu_half=0;
    }
    const unsigned offset=(ipu_row+4u*ipu_half)&2047u;
    for (unsigned i=0;i<4;++i) {
        const unsigned top=(i<2?267u:235u)-16u*(i&1u);
        const unsigned index=(offset+i)&2047u;
        ipu_cache[index]=(uint16_t)ipu_bits(ipu_frame,top,16);
        ipu_cache_valid[index]=true;
    }
    ipu_half=1;
}

static void fasu_capture(unsigned addr) {
    for (unsigned i=0;i<FASU_WORDS;++i) fasu_return[i]=fasu_frame[i];
    for (unsigned i=0;i<FASU_WIDTH;++i) fasu_return[FASU_DATA+i]=fasu_store[addr][i];
    fasu_result=true;
}
static struct jp_cpu jp;
static uint32_t fasu_t[8], fasu_start_pc, fasu_start_ctl;
static bool fasu_start_valid;
static bool jp_diag_physical_mode;
static uint32_t ipu_scan_npc, ipu_scan_ca;

static bool ipu_scan_fetch(void *ctx,uint32_t address,uint32_t *data) {
    (void)ctx;
    const unsigned i=address>>1;
    if ((address&1u) || i>=sizeof ipu_cache/sizeof *ipu_cache || !ipu_cache_valid[i])
        return false;
    *data=ipu_cache[i];
    ipu_scan_npc=address+2u;
    return true;
}
static uint32_t fasu_scan_word(void) {
    return (uint32_t)(fasu_frame[11]&255u)<<24 |
           (uint32_t)fasu_frame[12]<<8 | fasu_frame[13]>>8;
}
static void fasu_capture_bscan(uint32_t value) {
    /* Ring 100 BSCAN is bits 55..24; preserve surrounding fields. */
    memcpy(fasu_return,fasu_frame,sizeof fasu_return);
    fasu_return[11]=(uint16_t)((fasu_return[11]&0xff00u)|(value>>24));
    fasu_return[12]=(uint16_t)(value>>8);
    fasu_return[13]=(uint16_t)((fasu_return[13]&0x00ffu)|(value<<8));
    fasu_result=true;
    fasu_bscan=value;
    fasu_bscan_valid=true;
}
static bool fasu_register_clock(void) {
    const uint16_t *const u=fasu_frame+FASU_DATA;
    if (u[0]!=0x8307 || u[3]!=0x81df || (u[5]&0xff00u))
        return false;
    const bool read=u[1]==0x66f4 && u[2]==0x0eb0 && u[4]==0x0017;
    const bool write=((u[1]==0x66f4 && u[2]==0x0eb0) || (u[1]==0x66f6 && u[2]==0xeeb0)) && u[4]==0x0027;
    uint32_t value=fasu_scan_word();
    if (read || write) {
        const uint16_t *const patch=fasu_store[read?1:2];
        if ((patch[0]&0xfc0f)!=(read?0x8005:0x8007) ||
            (patch[1]&~4u)!=(read?0x66f2:0x67f2) ||
            patch[2]!=(read?0x0eb0:0x9eb0) || patch[3]!=0x81df ||
            patch[4]!=(read?0x0017:0x0007)) return false;
        /* FASU diagnostic rreg/wreg jump through EPCS microaddress 1
         * or 2. BREG (bits 137..132) selects A, T, or half of S. */
        const unsigned r=(patch[0]>>4)&63u;
        if (r<16) {
            uint32_t *reg=r<8? &jp.a[7-r]: &fasu_t[15-r];
            if (read) value=*reg; else *reg=value;
        } else if (r<32) {
            uint64_t *reg=&jp.s[(31-r)/2];
            const unsigned shift=(r&1)?0:32;
            if (read) value=(uint32_t)(*reg>>shift);
            else *reg=(*reg&~(UINT64_C(0xffffffff)<<shift))|((uint64_t)value<<shift);
        } else return false;
    } else if (u[1]==0x66f6 && u[2]==0x0eb0 && u[4]==0x00a7) value=jp.fetch ? ipu_scan_npc : jp.pc;
    else if (u[1]==0x66f4 && u[2]==0x0eb0 && u[4]==0x0047) value=jp_status_word(&jp);
    else if (u[1]==0x66f6 && u[2]==0x0eb0 && u[4]==0x0067) {
        value &= UINT32_C(0xfffff003); /* reserved PSW bits 11..2 */
        jp.psw=value;
        jp.address_test=(value&0x80000000u)!=0;
        jp.scalar_test=(value&0x00800000u)!=0;
    } else return false;
    fasu_capture_bscan(value);
    return true;
}
enum { IOP_SCAN_SLOT=0x8000, IOP_SCAN_WORDS=13 };
static uint8_t iop_trr, iop_dcr;
/* IOP.2 CPU.9: U042P9 PBUS receive map is 256 x 4, addressed by
 * CPU word address or incoming vector. Reset does not clear SRAM; ROM
 * initializes it before enabling its interrupt receiver. */
enum { IOP_PBUS_INPBUF=0xffba00, IOP_PBUS_INPBUF_SIZE=0x200 };
static uint8_t iop_pbus_inpbuf[256];
enum { IOP_EPROM_LANE_SIZE=8192, IOP_EPROM_SIZE=2*IOP_EPROM_LANE_SIZE };
static uint8_t iop_eprom[IOP_EPROM_SIZE];
static bool iop_eprom_present,iop_reset_held,iop_reset_pending;
static void iop_diag_reset_pulse(void);
static uint16_t iop_scan_frame[IOP_SCAN_WORDS],iop_scan_stage[IOP_SCAN_WORDS];
/* The diagnostic SDR can clock either end of a board's functional
 * ring. Model preserved bits for the one-clock serial endpoint tests.
 * Full frame streaming and EEPROM collar transfers have their own
 * paths below. The per-board lengths come from the archived rings. */
static uint8_t scan_serial[16][548];
static bool short_scan_pulse(void) {
    static const unsigned lengths[16]={56,56,244,228,388,285,548,252,[15]=208};
    const unsigned mode=dcr&255u;
    if (!archive_scan_profile || ecr!=1 || !cmr || (cmr&(cmr-1u)) ||
        (mode!=0x1d && mode!=0x2d && mode!=0x5d && mode!=0x6d)) return false;
    unsigned slot=0;
    while ((1u<<slot)!=cmr) ++slot;
    const unsigned len=lengths[slot];
    if (!len || !scan_slots[slot].present) return false;
    uint8_t *bits=scan_serial[slot];
    if (mode==0x1d || mode==0x5d) {
        const unsigned out=bits[len-1];
        memmove(bits+1,bits,len-1);
        bits[0]=(uint8_t)(sdr_shift>>15);
        if (mode&0x40u) sdr_shift=(uint16_t)((sdr_shift<<1)|out);
    } else {
        const unsigned out=bits[0];
        memmove(bits,bits+1,len-1);
        bits[len-1]=(uint8_t)(sdr_shift&1u);
        if (mode&0x40u) sdr_shift=(uint16_t)((sdr_shift>>1)|(out<<15));
    }
    return true;
}
/* Diagnostic serial stream. Keep native boot's EPCS and the four-clock
 * COP collar separate; functional scan captures take readback priority. */
static const unsigned scan_lengths[16]={56,56,244,228,388,285,548,252,[15]=208};
static unsigned serial_mode, serial_cmr, serial_slot;
static uint16_t serial_rx;
static bool serial_pending, serial_bulk_right;
static void serial_clock(unsigned count,uint16_t tx) {
    const unsigned last=scan_lengths[serial_slot]-1u;
    uint8_t *ring=scan_serial[serial_slot];
    const bool reading=(serial_mode&0x40u)!=0;
    uint16_t in=reading?0:tx,out=0;
    while (count--) {
        if ((serial_mode&0x30u)==0x10u) {
            out=(uint16_t)((out<<1)|ring[last]);
            memmove(ring+1,ring,last);
            ring[0]=(uint8_t)(in>>15);
            in=(uint16_t)(in<<1);
        } else {
            out=(uint16_t)((out>>1)|((unsigned)ring[0]<<15));
            memmove(ring,ring+1,last);
            ring[last]=(uint8_t)(in&1);
            in>>=1;
        }
    }
    if (reading) {
        serial_rx=out;
        serial_pending=true;
    }
}
static bool serial_start(void) {
    const bool continuation=serial_cmr==cmr && serial_mode==0x6d &&
                            serial_bulk_right;
    serial_pending=false;
    serial_mode=serial_cmr=0;
    serial_bulk_right=false;
    if (!archive_scan_profile || cgr!=0x0100u || !cmr || (cmr&(cmr-1u)))
        return false;
    const unsigned mode=dcr&255u;
    if (mode==0x6d && ecr==4 && !continuation)
        return false;
    serial_bulk_right=mode==0x6d && (ecr==16 || continuation);
    if (mode!=0x1d && mode!=0x2d && mode!=0x5d && mode!=0x6d)
        return false;
    unsigned slot=0;
    while ((cmr>>slot)!=1u) ++slot;
    if (!scan_slots[slot].present || !scan_lengths[slot])
        return false;
    serial_mode=mode;
    serial_cmr=cmr;
    serial_slot=slot;
    serial_clock((ecr&15u)?(ecr&15u):16,sdr_load);
    return true;
}
enum { PCU_SLOT=0x40, PCU_WORDS=35, PCU_PREFIX=4 };
static uint16_t pcu_stage[PCU_WORDS];
static bool cs_scan_start(void) {
    if (archive_scan_profile && fasu_clocked_ucode && cmr==(FASU_SLOT|MCU_SLOT) &&
        (dcr&255u)==0x0eu && ecr>=4) {
        /* Dispatch the loaded FASU microsequence for sending CHANSEL
         * through the MCU. Recognize actual WCS contents, not a PC. */
        static const uint16_t transmit[][FASU_WIDTH]={
            {0x80e7,0xe7f0,0x9eb2,0x81df,0x05d7,0x8000},
            {0x38e5,0x61f0,0x5eba,0x81df,0x0007,0x8000},
            {0x8305,0x66f4,0x0eb0,0x81df,0x33e7,0x4000},
            {0x8305,0x66f4,0x0eb0,0x81d8,0x0007,0x8000}
        };
        fasu_clocked_ucode=false;
        if (fasu_clocked_upc<=4096-sizeof transmit/sizeof transmit[0] &&
            !memcmp(&fasu_store[fasu_clocked_upc],transmit,sizeof transmit)) {
            const unsigned channel=((fasu_frame[4]&15u)<<4)|(fasu_frame[5]>>12);
            if (channel>=8 && channel<=11)
                spu_direct_irq_pending|=1u<<channel;
            return true;
        }
    }
    if (archive_scan_profile && (cmr&MCU_SLOT) && ecr==MCU_PREFIX &&
        (dcr&255u)==0x0eu && mcu_bits(216,1)) {
        const unsigned channel=mcu_bits(215,8);
        if (channel>=8 && channel<=11)
            spu_direct_irq_pending|=1u<<channel;
    }
    if (archive_scan_profile && cmr==PCU_SLOT && ecr==PCU_PREFIX && (dcr&255u)==0x5d) {
        cs_read_slot=PCU_SLOT;
        cs_read_pos=0;
        return true;
    }
    if (archive_scan_profile && cmr==PCU_SLOT && ecr==PCU_PREFIX && (dcr&255u)==0x1d) {
        cs_scan_slot=PCU_SLOT;
        cs_scan_count=1;
        pcu_stage[0]=sdr_load>>(16-PCU_PREFIX);
        return false; /* The initial four bits feed the COP collar too. */
    }
    /* IOP ring 31 is 208 bits. Its full functional shifts use
     * ECR=0, distinct from the 4-bit serial COP collar shifts. */
    if (archive_scan_profile && cmr==IOP_SCAN_SLOT && !ecr) {
        if ((dcr&255u)==0x1d) {
            cs_scan_slot=cmr; cs_scan_count=1; iop_scan_stage[0]=sdr_load;
            return true;
        }
        if ((dcr&255u)==0x5d) {
            cs_read_slot=cmr; cs_read_pos=0;
            return true;
        }
    }
    if (getenv("C1_DIAG_SCAN_PC") &&
        ((fasu_staged && cmr==FASU_SLOT && (dcr&255u)!=0x8b) ||
         (ipu_staged && cmr==IPU_SLOT) || (cmr==0xfeffu && (dcr&255u)==0x0e))) {
            fprintf(stderr,"DIAG clock PC=%06x CMR=%04x DCR=%04x ECR=%04x staged=%d/%d BSCAN=%08x JPPC=%08x PSW=%08x IPU_NPC=%08x IPU_CA=%08x",
                m68k_get_reg(NULL,M68K_REG_PC),cmr,dcr,ecr,fasu_staged,ipu_staged,
                fasu_scan_word(),jp.pc,jp.psw,ipu_scan_npc,ipu_scan_ca);
        if (cmr==FASU_SLOT)
            for (unsigned i=0;i<FASU_WORDS;++i) fprintf(stderr," %04x",fasu_frame[i]);
        if (cmr==IPU_SLOT)
            for (unsigned i=0;i<IPU_WORDS;++i) fprintf(stderr," %04x",ipu_frame[i]);
        fputc('\n',stderr);
    }
    if (archive_scan_profile && (cmr==1 || cmr==2) && ecr==VPU_PREFIX) {
        const unsigned mode=dcr&255u;
        if (mode==0x1d) {
            cs_scan_slot=cmr;
            cs_scan_count=1;
            vpu_stage[0]=sdr_load>>(16-VPU_PREFIX);
            return true;
        }
        if (mode==0x5d) {
            cs_read_slot=cmr;
            cs_read_pos=0;
            return true;
        }
    }
    if (archive_scan_profile && cmr==MCU_SLOT && ecr==MCU_PREFIX) {
        switch (dcr&255u) {
        case 0x1d:
            cs_scan_slot=MCU_SLOT; cs_scan_count=1;
            mcu_stage[0]=sdr_load>>(16-MCU_PREFIX);
            return true;
        case 0x5d:
            cs_read_slot=MCU_SLOT; cs_read_pos=0;
            return true;
        case 0x0e:
            /* The clock pulse latches the scanned soft-error inputs
             * onto PBUS. Signal positions: MCU ring 50 and MCU.15. */
            if (mcu_bits(55,1) && mcu_bits(219,1)) spu_soft_error_pending=true;
            scan_hard_error(MCU_SLOT,mcu_bits(53,1) && mcu_bits(220,1));
            if (mcu_bits(55,1)) {
                const uint64_t raw=((uint64_t)mcu_bits(101,2)<<62)|
                    ((uint64_t)mcu_bits(103,1)<<52)|((uint64_t)mcu_bits(251,4)<<48)|
                    ((uint64_t)(~mcu_bits(98,24)&0xffffffu)<<24)|
                    (mcu_bits(235,8)<<16)|(mcu_bits(127,4)<<8)|mcu_bits(123,8);
                for (unsigned i=0;i<8;++i) mcu_softlog[i]=(uint8_t)(raw>>(56u-8u*i));
            }
            return true;
        }
    }
    if (archive_scan_profile && cmr==ATU_SLOT && atu_try_scan()) return true;
    if (!archive_scan_profile || (cmr!=FASU_SLOT && cmr!=IPU_SLOT && cmr!=VCU_SLOT)) return false;
    const unsigned mode=dcr&255;
    if (mode==0x1d && ecr==4) {
        cs_scan_slot=cmr;
        cs_scan_count=1;
        if (cmr==FASU_SLOT) {
            fasu_staged=false;
            fasu_frame[0]=sdr_load>>12;
        } else if (cmr==VCU_SLOT) {
            vcu_staged=false;
            vcu_frame[0]=sdr_load>>12;
        } else {
            epcs_selected=false;
            ipu_staged=false;
            ipu_frame[0]=sdr_load>>12;
        }
        return false; /* Same first four bits also feed the COP collar. */
    }
    if (mode==0x5d && ecr==4) {
        if (cmr==IPU_SLOT && (jp.fetch || ((cgr!=0x0100u || jp_diag_mode) && ipu_staged && !epcs_selected))) {
            /* The archived IPU ring layout maps PC[31:1] to 155..125
             * and CA[31:1] to 122..92. Both use bit 354 for the
             * low bit, zero for fetched instructions. Preserve a
             * separately captured decoder result if one is pending. */
            if (!ipu_result) {
                if (jp.fetch) memcpy(ipu_return,ipu_frame,sizeof ipu_return);
                else memset(ipu_return,0,sizeof ipu_return);
            }
            ipu_put_bits(ipu_return,155,31,ipu_scan_npc>>1);
            ipu_put_bits(ipu_return,122,31,ipu_scan_ca>>1);
            ipu_put_bit(ipu_return,354,ipu_scan_npc&1u);
            ipu_result=true;
        }
        if (cmr==VCU_SLOT && !vcu_result && vcu_staged) {
            /* Functional ring shift-in followed by readback, not a WCS cycle. */
            memcpy(vcu_return,vcu_frame,sizeof vcu_return);
            vcu_result=true;
        }
        cs_read_slot=cmr;
        cs_read_pos=0;
        return true;
    }
    if (cmr==IPU_SLOT) {
        if (!ipu_staged) return false;
        if (mode==0x0a && (ecr==1 || ecr==5)) ipu_clock();
        else if (mode==0x8a && ecr==1) ipu_capture(ipu_bits(ipu_frame,155,31));
        else return false;
        ipu_staged=false;
        return true;
    }
    if (cmr==VCU_SLOT) {
        if (ecr!=1 || !vcu_staged || (mode!=0x8b && mode!=0x3b)) return false;
        /* The native loader configures the bank in the scan control
         * field before the address sweep. Zero in later frames leaves
         * the selection unchanged in this diagnostic model. */
        const unsigned select=(vcu_frame[VCU_STATE]>>13)&3u, addr=vcu_frame[VCU_ADDR]>>4;
        if (select) vcu_bank=select-1;
        uint16_t *entry=vcu_store[vcu_bank][addr];
        const unsigned offset=vcu_layout[vcu_bank].start, length=vcu_layout[vcu_bank].words;
        if (mode==0x3b) {
            for (unsigned i=0;i<VCU_WORDS;++i) vcu_return[i]=vcu_frame[i];
            vcu_result=true;
        }
        for (unsigned i=0;i<length;++i) {
            const uint16_t mask=i+1==length?0xf000u:
                                i==0?vcu_layout[vcu_bank].first_mask:0xffffu;
            if (mode==0x8b) entry[i]=vcu_frame[offset+i]&mask;
            else vcu_return[offset+i]=(vcu_frame[offset+i]&~mask)|entry[i];
        }
        vcu_staged=false;
        return true;
    }
    /* EPCS reads use the IPU's paired address fields on ring 100,
       followed by a FASU load-scan pulse rather than a WCS clock. */
    if (mode==0x3b && ecr==1 && epcs_selected && (fasu_frame[2]&0x0020)) {
        fasu_capture(epcs_addr);
        epcs_selected=false;
        fasu_staged=false;
        return true;
    }
    if (ecr==2 && mode==0x0a && fasu_staged && fasu_irq_projection &&
        !jp_kernel_started && fasu_frame[6]==0x8307 && fasu_frame[7]==0x66f4 &&
        fasu_frame[8]==0x0eb0 && fasu_frame[9]==0x81df && fasu_frame[10]==0x01f7) {
        /* Stock ROM form for the paused FASU interrupt acknowledge.
         * Retire one request from the same PBUS channel latch. */
        if (jp_device_pending) jp_device_pending&=(uint8_t)(jp_device_pending-1u);
        fasu_clocked_ucode=false;
        fasu_staged=false;
        return true;
    }
    if (ecr==2 && mode==0x0a && fasu_staged &&
        fasu_frame[6]==0x8307 && fasu_frame[7]==0x66f4 && fasu_frame[8]==0x0eb0 &&
        fasu_frame[9]==0x81df && fasu_frame[10]==0x0207) {
        /* Archive FASU CJMP 20h, two clocks: take initial PC from
         * BSCAN and retain the processor-control field, bits 187..156. */
        fasu_start_pc=fasu_scan_word();
        fasu_start_ctl=(uint32_t)(fasu_frame[3]&0x0fffu)<<20 |
            (uint32_t)fasu_frame[4]<<4 | fasu_frame[5]>>12;
        /* Active-high FRC_FLT in the archived FASU scan frame drives
         * the board error source and sets the sticky SPU ISR latch. */
        scan_hard_error(FASU_SLOT,(fasu_frame[3]&0x0020u)!=0);
        fasu_start_valid=true;
        fasu_staged=false;
        if (getenv("C1_DIAG_TRACE"))
            fprintf(stderr,"FASU initial processor state: BSCAN=%08x JPCTL=%08x\n",
                fasu_start_pc,fasu_start_ctl);
        return true;
    }
    if (ecr==8 && mode==0x0a && fasu_staged && fasu_irq_projection &&
        fasu_frame[6]==0x8307 && fasu_frame[7]==0x66f4 && fasu_frame[8]==0x0eb0 &&
        fasu_frame[9]==0x81df && fasu_frame[10]==0x00b7) {
        /* Capture the pending ASU channel into BSCAN without
         * acknowledging it. The following ROM cycle performs ACK. */
        unsigned channel=0;
        while (channel<7 && !(jp_device_pending&(1u<<channel))) ++channel;
        fasu_capture_bscan(jp_device_pending?channel:0);
        fasu_staged=false;
        return true;
    }
    if (ecr==8 && mode==0x0a && fasu_staged &&
        fasu_frame[6]==0x8307 && fasu_frame[7]==0x66f6 && fasu_frame[8]==0x0eb0 &&
        fasu_frame[9]==0x81df && fasu_frame[10]==0x0147) {
        fasu_clocked_upc=fasu_scan_word()&0xfffu;
        fasu_clocked_ucode=true;
        return true;
    }
    if (ecr==5 && mode==0x0a && fasu_staged && fasu_register_clock()) {
        fasu_staged=false;
        return true;
    }
    if (ecr==1 && fasu_staged && (mode==0x8b || mode==0x0a)) {
        const unsigned addr=fasu_frame[FASU_ADDR]&0xfffu;
        if (mode==0x8b) {
            for (unsigned i=0;i<FASU_WIDTH;++i) fasu_store[addr][i]=fasu_frame[FASU_DATA+i];
        } else {
            fasu_capture(addr);
        }
        fasu_staged=false;
        return true;
    }
    return false;
}
static void cs_scan_stop(void) {
    if (cs_scan_slot==MCU_SLOT && cs_scan_count==MCU_WORDS) {
        memcpy(mcu_frame,mcu_stage,sizeof mcu_frame);
        /* MCU.29 Board Control Register plus the native ring: red bit
         * 217 and green bit 218, direct active-low cathode sinks. */
        mcu_leds.lights=(mcu_bits(217,1)?0u:1u)|(mcu_bits(218,1)?0u:2u);
        mcu_leds.valid=true;
        scan_hard_error(MCU_SLOT,(mcu_frame[12]&0x0020u)!=0); /* hard_err */
    }
    if (cs_scan_slot==PCU_SLOT && cs_scan_count==PCU_WORDS) {
        /* PCU drawing, U170W5: red Q2 and green Q1 are active low.
         * The ring descriptor maps fail to bit 6 and pass to bit 5. */
        const unsigned pcu_tail=pcu_stage[PCU_WORDS-1];
        pcu_leds.lights=(pcu_tail&0x40u?0u:1u)|(pcu_tail&0x20u?0u:2u);
        pcu_leds.valid=true;
        /* badreq* asserted, tag_parerr* released, parity/halt gate enabled. */
        scan_hard_error(PCU_SLOT,(pcu_stage[33]&3u)==2u &&
                        (pcu_stage[34]&0x0190u)==0x0190u);
    }
    if (cs_scan_slot==IOP_SCAN_SLOT && cs_scan_count==IOP_SCAN_WORDS) {
        memcpy(iop_scan_frame,iop_scan_stage,sizeof iop_scan_frame);
        iop_trr=(uint8_t)((iop_scan_frame[IOP_SCAN_WORDS-1]>>4)&15u);
    }
    if ((cs_scan_slot==1 || cs_scan_slot==2) && cs_scan_count==VPU_WORDS) {
        memcpy(vpu_frame[cs_scan_slot-1],vpu_stage,sizeof vpu_stage);
        /* VPU.4: PASS (150-100) green and FAIL (150-101) red, active low.
         * Both native VPU ring descriptors place them at bits 5 and 4. */
        const unsigned vpu_tail=vpu_frame[cs_scan_slot-1][VPU_WORDS-1];
        struct scan_leds *leds=&vpu_leds[cs_scan_slot-1];
        leds->lights=(vpu_tail&0x10u?0u:1u)|(vpu_tail&0x20u?0u:2u);
        leds->valid=true;
        /* VCU M-FU error is routed through the selected VPU's scan
         * injection path with APARER* released. ESR lanes are swapped
         * relative to the VPU scan select bits. */
        scan_hard_error(3u-cs_scan_slot,(vcu_frame[VCU_WORDS-1]&0x0800u)!=0 &&
                        (vpu_stage[VPU_WORDS-1]&0x0040u)!=0);
    }
    if (cs_scan_slot==FASU_SLOT) {
        fasu_staged=cs_scan_count==FASU_WORDS;
        if (fasu_staged) {
            /* The native FASU FORMAT – REV A describes independent
             * low-active red bit 4 and green bit 5 in the 228-bit ring. */
            const unsigned fasu_tail=fasu_frame[FASU_WORDS-1];
            fasu_leds.lights=(fasu_tail&0x10u?0u:1u)|(fasu_tail&0x20u?0u:2u);
            fasu_leds.valid=true;
        }
    }
    if (cs_scan_slot==VCU_SLOT) {
        vcu_staged=cs_scan_count==VCU_WORDS;
        if (vcu_staged) {
            /* VCU.6: PASS green, FAIL red, both active low.
             * The native 16-word scan assigns them to bits 5 and 4. */
            const unsigned vcu_tail=vcu_frame[VCU_WORDS-1];
            vcu_leds.lights=(vcu_tail&0x10u?0u:1u)|(vcu_tail&0x20u?0u:2u);
            vcu_leds.valid=true;
            scan_hard_error(VCU_SLOT,(vcu_tail&0x0400u)!=0); /* a_fuerror */
        }
    }
    if (cs_scan_slot==IPU_SLOT) {
        ipu_staged=cs_scan_count==IPU_WORDS;
        if (ipu_staged) {
            /* IPU.14 (U133V5): red D0 and green D1 are active low.
             * The functional ring descriptor maps them to bits 4 and 5.
             * Latch only a completed ring transfer, not the mutable staging frame. */
            ipu_leds.lights=(ipu_bit(ipu_frame,4)?0u:1u)|(ipu_bit(ipu_frame,5)?0u:2u);
            ipu_leds.valid=true;
            scan_hard_error(IPU_SLOT,(ipu_frame[0]&1u)!=0); /* ipu_err */
            /* CPU4030 wpc/rpc use this full functional-ring load/read,
             * not a change to the running processor's instruction cursor. */
            const unsigned low=ipu_bit(ipu_frame,354);
            ipu_scan_npc=(ipu_bits(ipu_frame,155,31)<<1)|low;
            ipu_scan_ca=(ipu_bits(ipu_frame,122,31)<<1)|low;
        }
    }
    if (cs_scan_slot==ATU_SLOT) {
        atu_staged=cs_scan_count==ATU_WORDS;
        if (atu_staged) {
            /* ATU.38 shows the direct cathode sinks. Exact rev 4 scan
             * fields 16/17 in the archive have inverted single-bit
             * descriptors; atu_default writes logical zero to red. */
            const unsigned pins=atu_frame[ATU_WORDS-2];
            atu_leds.lights=(~pins)&3u;
            atu_leds.valid=true;
        }
    }
    if (cs_scan_slot==IPU_SLOT && ipu_staged &&
        /* Independent lamp outputs must not alter EPCS selection. */
        (cs_scan_last&~JP_SCAN_LED_MASK)==IPU_EPCS_SCAN &&
        (ipu_epcs_pair>>8)==(ipu_epcs_pair&255u)) {
        epcs_addr=0xc00u+4u*(ipu_epcs_pair&255u);
        epcs_selected=true;
    }
    cs_scan_slot=0;
}
static void cs_scan_word(uint16_t word) {
    if (!c1_run || !cs_scan_slot || cmr!=cs_scan_slot) return;
    if ((cmr==1 || cmr==2) && cs_scan_count<VPU_WORDS) vpu_stage[cs_scan_count]=word;
    if (cmr==FASU_SLOT && cs_scan_count<FASU_WORDS) fasu_frame[cs_scan_count]=word;
    if (cmr==VCU_SLOT && cs_scan_count<VCU_WORDS) vcu_frame[cs_scan_count]=word;
    if (cmr==IPU_SLOT && cs_scan_count<IPU_WORDS) ipu_frame[cs_scan_count]=word;
    if (cmr==ATU_SLOT && cs_scan_count<ATU_WORDS) atu_frame[cs_scan_count]=word;
    if (cmr==PCU_SLOT && cs_scan_count<PCU_WORDS) pcu_stage[cs_scan_count]=word;
    if (cmr==IPU_SLOT && cs_scan_count==IPU_EPCS_ADDR) ipu_epcs_pair=word;
    if (cmr==IOP_SCAN_SLOT && cs_scan_count<IOP_SCAN_WORDS)
        iop_scan_stage[cs_scan_count]=word;
    if (cmr==MCU_SLOT && cs_scan_count<MCU_WORDS) mcu_stage[cs_scan_count]=word;
    cs_scan_last=word;
    ++cs_scan_count;
}

/* This is the COP collar, not the board's functional microstate scan
   ring. Modes and count are from the native COP utility and DIAG.3/.4. */
static bool scan_cop_run(void) {
    if (!archive_scan_profile) return true;
    struct scan_slot *slot=NULL;
    for (unsigned bit=0;bit<16;++bit) {
        if (cmr==(1u<<bit) && scan_slots[bit].present) slot=&scan_slots[bit];
    }
    if (cmr==0x0080 && (mau_select&0x80)) {
        struct scan_slot *memory=&mau_slots[(mau_select>>4)&7u];
        slot=memory->present?memory:NULL;
    }
    const unsigned mode=dcr&255;
    if (ecr==4 && mode==0x6d) {
        sdr_shift=slot?(uint16_t)(slot->collar<<12):0;
    } else if (slot && ecr==4 && mode==0x1d) {
        slot->collar=(uint8_t)(sdr_load>>12);
    } else if (slot && ecr==1 && mode==0x8b) {
        return cop_put(&slot->eeprom,slot->collar);
    } else if (slot && ecr==1 && mode==0x3b) {
        slot->collar=cop_get(&slot->eeprom);
    }
    return true;
}

static void seed_identity(struct cop *c,uint32_t part,uint32_t serial,
                          uint8_t ring,uint16_t assembly) {
    /* Pack the observed identifiers in the native utility's modern COP
       layout. Fields absent from the archive are not original EEPROM data. */
    c->words[0]=410; c->words[1]=200;
    c->words[2]=(uint16_t)(part>>16); c->words[3]=(uint16_t)part;
    /* The archived utility's modern COP converter derives the optional
       trailing test-level column from a decimal suffix. Without that
       column scnlink discards the reconstructed row. Use synthetic
       level 1 only in this profile, not as a recorded hardware claim. */
    if (assembly&255u) {
        c->words[4]=assembly; c->words[5]=0x2e31; c->words[6]=0;
    } else {
        c->words[4]=(assembly&0xff00u)|0x2e; c->words[5]=0x3100;
    }
    c->words[8]=(uint16_t)(serial>>16); c->words[9]=(uint16_t)serial;
    c->words[10]=ring;
}
static void setup_archive_scan_profile(bool xp_ieee) {
    static const struct {
        unsigned bit; uint32_t part, serial; uint8_t ring; uint16_t assembly;
    } boards[]={
        {0,1127,70324,3,0x6b00}, {1,1127,70295,3,0x6b00},
        {2,1128,60350,2,0x6165}, {3,1134,90587,100,0x7000},
        {4,1135,50590,100,0x6500}, {5,2125,80591,4,0x7800},
        {6,2137,40656,50,0x6600}, {7,2136,20613,50,0x6800},
        {15,1121,100074,1,0x6500},
    };
    for (unsigned i=0;i<sizeof boards/sizeof *boards;++i) {
        struct scan_slot *slot=&scan_slots[boards[i].bit];
        slot->present=true;
        /* Re-create the XP's newer VPU assembly/revision when explicitly
         * requested. The archive profile retains the older XL donor pair
         * recorded in cop.out, which cannot advertise IEEE capability. */
        if (xp_ieee && boards[i].bit < 2) {
            seed_identity(&slot->eeprom,2127,boards[i].bit?70451:70594,
                          100,0x6500);
        } else {
            seed_identity(&slot->eeprom,boards[i].part,boards[i].serial,
                          boards[i].ring,boards[i].assembly);
        }
    }
    static const uint32_t mau_serials[] = {
        31064,30527,30239,30669,31015,30906,30904,30937,
    };
    for (unsigned i=0;i<sizeof mau_serials/sizeof *mau_serials;++i) {
        mau_slots[i].present=true;
        seed_identity(&mau_slots[i].eeprom,i?1103:103,mau_serials[i],0,
                      i?0x6200:0x3100);
    }
    /* FP settings (word 15) are independent of the COP board identity.
     * A blank identity with a programmed FP mode word still needs the
     * synthetic archive identity; preserve configuration words. */
    bool erased=true;
    for (unsigned i=0;i<=10;++i) {
        if (local_cop.words[i]!=0xffffu) erased=false;
    }
    if (!cop_present || erased) {
        seed_identity(&local_cop,1131,10322,0,0x6a00);
        cop_present=true;
    }
}
static bool jp_active, jp_initialized;
static bool jp_native_halted;
static bool jp_kernel_mode,jp_diag_flat_image;
static bool jp_diag_monitor_image;
static unsigned jp_diag_quantum=64;
static uint32_t jp_trace_first,jp_trace_last;
static bool trace_jp_range;
static unsigned jp_trace_regs_left=4096, jp_trace_mem_left=4096;
static bool jp_trace_here(void) {
    return trace_jp_range && jp_diag_mode && jp.pc>=jp_trace_first && jp.pc<=jp_trace_last;
}
/* Experimental diagnostic scheduler. Shared time is expressed in 40 MHz
 * units: an emulated 8 MHz SPU cycle is 5 units; a 10 MHz JP major cycle
 * is 4. A negative balance carries an atomic instruction's cost forward. */
static bool jp_diag_timed;
static int jp_diag_credit;
static unsigned jp_diag_timer_phase;
static uint64_t jp_diag_charged, jp_diag_wait_visits, jp_diag_send_visits;
enum { TIMED_SPU_SLICE=32, SPU_TIME_UNITS=5, JP_TIME_UNITS=4 };

static unsigned jp_diag_major_cycles(uint16_t op, unsigned vl) {
    /* Coarse serial costs, not a C1 latency table. Account for vector work
     * per element; do not model issue overlap, chaining or memory stalls. */
    if (op>=0x8400 ||
        (op>=0x6800 && op<0x6e00) ||
        (op&0xf800)==0x3800 || (op&0xfc00)==0x2400 ||
        (op&0xff00)==0x7800 || (op&0xfe00)==0x7a00 ||
        (op>=0x7e00 && op<0x7ef0) ||
        (op>=0x6200 && op<0x6400))
        return 2u+vl;
    return 1;
}
enum { JP_REF_BASE=0x40000000u, JP_REF_SIZE=0x8000u, JP_DIRTY_BASE=0x40008000u };
static uint8_t jp_referenced[JP_REF_SIZE], jp_dirty[JP_REF_SIZE];
static unsigned jp_rm_reads,jp_rm_writes;
static struct { bool pending; uint32_t address; unsigned code; } jp_page_miss;
static unsigned jp_page_faults;
static bool jp_ram(void *ctx,uint32_t a,unsigned n,bool write,uint32_t *value) {
    (void)ctx;
    return pbus_ram_access(a,n,write,value);
}

static void jp_note_page_access(uint32_t physical,bool write) {
    const unsigned pfn=physical>>12;
    const uint8_t bit=(uint8_t)(1u<<(pfn&7u));
    jp_referenced[pfn>>3]|=bit;
    if (write) jp_dirty[pfn>>3]|=bit;
}

/* DIAG physical accesses originate at the C1 CPU, not on PBUS. */
static bool jp_diag_physical(void *ctx,uint32_t a,unsigned n,bool write,uint32_t *value) {
    if (!jp_ram(ctx,a,n,write,value)) return false;
    jp_note_page_access(a,write);
    if ((a>>12)!=((a+n-1)>>12)) jp_note_page_access(a+n-1,write);
    return true;
}

/* ATU drawing ATU.19: a 1K-by-32 translation data RAM. DIAG 5/6
 * transfers its words to/from main memory. The functional translation
 * cache's software lookup tags and hardware parity aren't serialized. */
static uint32_t jp_atcache_ram[1024];
static bool jp_atcache_transfer(void *ctx,uint32_t a,bool load) {
    if ((a&7u) || a>C1_MEM_SIZE-sizeof jp_atcache_ram) return false;
    for (unsigned i=0;i<sizeof jp_atcache_ram/sizeof jp_atcache_ram[0];++i)
        if (!jp_ram(ctx,a+4u*i,4,!load,&jp_atcache_ram[i])) return false;
    return true;
}

/* Return the C100 hardware trap class/qualifier for an unsuccessful walk. */
static unsigned jp_kernel_walk(uint32_t a,uint32_t *result) {
    const uint32_t mask=UINT32_C(0x7ffff000), valid=UINT32_C(0x80000000);
    const uint32_t dir=atu_sdr[a>>29];
    uint32_t pde,pte;
    if (!(dir&valid)) return 0x0c04;
    if (!pbus_ram_access((dir&UINT32_C(0x3ffffe00))+4u*((a>>22)&127u),4,false,&pde) ||
        !(pde&valid)) return 0x0c05;
    if (!(pde&1u)) return 0x1000;
    if (!pbus_ram_access((pde&mask)+4u*((a>>12)&1023u),4,false,&pte) ||
        !(pte&valid)) return 0x0c06;
    *result=pte;
    return 0;
}
static bool jp_kernel_pte(uint32_t a,uint32_t *result) {
    return jp_kernel_walk(a,result)==0;
}

/* Functional C100 ATU. Entries contain the entire bottom-level PTE,
 * including protection; edits to a backing PTE do not alter a hit.
 * The table size and replacement policy are emulator choices. */
enum { JP_ATU_ENTRIES=1024 };
static struct jp_atu_entry { uint32_t page,pte; } jp_atu[JP_ATU_ENTRIES];
static struct jp_atu_entry *jp_atu_slot(uint32_t address) {
    const uint32_t vpn=address>>12;
    return &jp_atu[(vpn^(vpn>>10))&(JP_ATU_ENTRIES-1u)];
}
static void jp_invalidate_atu(void *ctx,bool all,uint32_t address) {
    (void)ctx;
    if (all) memset(jp_atu,0,sizeof jp_atu);
    else {
        struct jp_atu_entry *entry=jp_atu_slot(address);
        if (entry->page==address>>12) entry->pte=0;
    }
}
static unsigned jp_atu_translate(uint32_t a,uint32_t *pte) {
    struct jp_atu_entry *entry=jp_atu_slot(a);
    if (entry->page==a>>12 && entry->pte&UINT32_C(0x80000000)) {
        *pte=entry->pte;
        return 0;
    }
    const unsigned exception=jp_kernel_walk(a,pte);
    if (!exception && (*pte&UINT32_C(0x40000001)))
        *entry=(struct jp_atu_entry){a>>12,*pte};
    return exception;
}

static bool jp_kernel_translate(uint32_t a,uint32_t *physical) {
    uint32_t pte;
    if (!jp_kernel_pte(a,&pte)) return false;
    *physical=(pte&UINT32_C(0x7ffff000))|(a&4095u);
    return true;
}

/* C100 logical cache, tagged by virtual address. The native PLCH
 * diagnostic observes that bypassed reads see old backing memory
 * until PLCH drains cached stores. Keep dirty lanes with their
 * original physical address even if the virtual mapping changes. */
enum { JP_LCACHE_ENTRIES=2048 };
static bool jp_lcache_enabled;
static unsigned jp_lcache_dirty;
static uint32_t jp_lcache_epoch=1;
static struct jp_lcache_entry { uint32_t addr,epoch,word,physical; unsigned dirty; }
    jp_lcache[JP_LCACHE_ENTRIES];
static void jp_flush_lcache_word(struct jp_lcache_entry *line) {
    for (unsigned j=0;j<4;++j) if (line->dirty&(1u<<j)) {
        uint32_t b=(line->word>>(8u*(3-j)))&255u;
        pbus_ram_access(line->physical+j,1,true,&b);
    }
    line->dirty=0;
    --jp_lcache_dirty;
}
static void jp_purge_lcache(void *ctx) {
    (void)ctx;
    for (unsigned i=0;jp_lcache_dirty && i<JP_LCACHE_ENTRIES;++i)
        if (jp_lcache[i].dirty) jp_flush_lcache_word(&jp_lcache[i]);
    if (++jp_lcache_epoch==0) {
        memset(jp_lcache,0,sizeof jp_lcache);
        jp_lcache_epoch=1;
    }
}
static void jp_enable_lcache(void *ctx,bool enabled) {
    (void)ctx;
    jp_lcache_enabled=enabled;
}
static bool jp_cache_data(uint32_t a,uint32_t physical,unsigned n,bool write,uint32_t *value) {
    uint32_t data=0;
    for (unsigned j=0;j<n;++j) {
        const uint32_t v=a+j, tag=v&~3u;
        const unsigned shift=8u*(3u-(v&3u));
        struct jp_lcache_entry *line=&jp_lcache[(v>>2)&(JP_LCACHE_ENTRIES-1u)];
        if (line->epoch!=jp_lcache_epoch || line->addr!=tag) {
            if (line->dirty) jp_flush_lcache_word(line);
            uint32_t word;
            if (!pbus_ram_access((physical+j)&~3u,4,false,&word)) return false;
            *line=(struct jp_lcache_entry){tag,jp_lcache_epoch,word,(physical+j)&~3u,0};
        }
        if (write) {
            const uint32_t b=(*value>>(8u*(n-1u-j)))&255u;
            line->word=(line->word&~(255u<<shift))|(b<<shift);
            if (!line->dirty) ++jp_lcache_dirty;
            line->dirty|=1u<<(v&3u);
        } else data=(data<<8)|((line->word>>shift)&255u);
    }
    if (!write) *value=data;
    return true;
}

static bool jp_memory_pte(uint32_t a,unsigned n,bool write,bool fetch,uint32_t *result) {
    uint32_t pte=0;
    unsigned exception=jp.purge_atu ? jp_atu_translate(a,&pte) :
                                      jp_kernel_walk(a,&pte);
    if (!exception) {
        if (write && !(pte&4u)) exception=0x0c01; /* PTE write protection, including fork COW */
        else if (jp_diag_mode && !write) {
            /* C100 Table 51: distinct PTE read and execute faults. */
            if (fetch && !(pte&2u)) exception=0x0c02;
            else if (!fetch && !(pte&8u)) exception=0x0c00;
        }
        if (!exception && jp_diag_mode && (pte&0x40000000u) && n!=1)
            exception=0x0c07; /* C100 I/O physical accesses are byte-only */
        if (!exception && !(pte&UINT32_C(0x40000001))) exception=0x1001;
    }
    if (exception) {
        jp_page_miss.pending=true;
        jp_page_miss.address=a;
        jp_page_miss.code=exception;
        return false;
    }
    *result=pte;
    return true;
}

static bool jp_memory_access(uint32_t a,unsigned n,bool write,uint32_t *value,bool fetch) {
    uint32_t pte;
    if (!n || n>4) return false;
    const unsigned left=4096u-(a&4095u);
    if (n>left) {
        /* Unaligned C100 operands can span two independent mappings.
         * Check both descriptors before a store to avoid a partial
         * update when the second page takes a restartable fault. */
        const unsigned rest=n-left;
        if (!jp_memory_pte(a,n,write,fetch,&pte) ||
            !jp_memory_pte(a+left,n,write,fetch,&pte)) return false;
        uint32_t hi=write?*value>>(8u*rest):0, lo=write?*value&((1u<<(8u*rest))-1u):0;
        if (!jp_memory_access(a,left,write,&hi,fetch) ||
            !jp_memory_access(a+left,rest,write,&lo,fetch)) return false;
        if (!write) *value=(hi<<(8u*rest))|lo;
        return true;
    }
    if (!jp_memory_pte(a,n,write,fetch,&pte)) return false;
    const uint32_t physical=(pte&UINT32_C(0x7ffff000))|(a&4095u);
    if (write && physical<0x24 && physical+n>0x20 && trace_jp_isp)
        fprintf(stderr,"C1 ISP store VA=%08x PA=%08x size=%u data=%08x PC=%08x SP=%08x FP=%08x\n",
            a,physical,n,*value,jp.pc,jp.a[0],jp.a[7]);
    /* C100 longword/vector and unaligned halfword/word stores use
     * the lower memory path and invalidate the logical cache.
     * See the manufacturer diagnostic manual, cpu4000 subtest 951. */
    const unsigned op=jp.opcode;
    const bool wide_store=(op&0xff00u)==0x3700u || (op&0xfc00u)==0x3c00u ||
                          (op&0xfe00u)==0x7a00u || (op&0xfc00u)==0x2400u ||
                          (op&0xff00u)==0x0e00u || (op&0xff00u)==0x0f00u;
    const bool bypass=write && (wide_store || (n==2 && (a&1u)) || (n==4 && (a&3u)));
    if (bypass && (jp_lcache_enabled || jp_lcache_dirty))
        jp_purge_lcache(NULL);
    const bool cached=!fetch && !bypass && jp_lcache_enabled && !(pte&0x100u) &&
                      physical<C1_MEM_SIZE && n<=C1_MEM_SIZE-physical;
    if (cached ? jp_cache_data(a,physical,n,write,value) :
                 pbus_ram_access(physical,n,write,value)) {
        if (!fetch && jp_trace_mem_left && jp_trace_here()) {
            --jp_trace_mem_left;
            fprintf(stderr,"JP trace memory PC=%08x %s%u VA=%08x PA=%08x PTE=%08x cache=%d value=%08x\n",
                    jp.pc,write?"write":"read",8u*n,a,physical,pte,cached,*value);
        }
        if (trace_diag_mailbox && jp_diag_mode && a==0x3c658u) {
            static unsigned reads,writes;
            unsigned *count=write?&writes:&reads;
            if (++*count<=8)
                fprintf(stderr,"DIAG C1 flag %s VA=%08x PA=%08x width=%u value=%08x PC=%08x\n",
                        write?"write":"read",a,physical,n,*value,jp.pc);
            trace_diag_flag_pa=physical;
        }
        jp_note_page_access(physical,write);
        return true;
    }
    /* C1 PCU byte-wide R&M bitmaps. These are 32 KiB each, not
     * aliases of main memory or the SPU's MCU memory bitmap. */
    if (n==1 && physical>=JP_REF_BASE && physical-JP_REF_BASE<2*JP_REF_SIZE) {
        uint8_t *byte=physical<JP_DIRTY_BASE ? &jp_referenced[physical-JP_REF_BASE] :
                                             &jp_dirty[physical-JP_DIRTY_BASE];
        if (write) { *byte=(uint8_t)*value; ++jp_rm_writes; }
        else { *value=*byte; ++jp_rm_reads; }
        return true;
    }
    fprintf(stderr,"C1 unmodeled physical target: VA=%08x PA=%08x %s%u\n",
            a,physical,write?"write":"read",8*n);
    return false;
}
static bool jp_kernel_ram(void *ctx,uint32_t a,unsigned n,bool write,uint32_t *value) {
    (void)ctx;
    return jp_memory_access(a,n,write,value,false);
}
/* Separate instruction and data paths. A store does not update an
 * instruction halfword already fetched; software uses PICH to do so.
 * The functional model fetches only the addressed halfword. */
enum { JP_ICACHE_ENTRIES=8192 };
static uint32_t jp_icache_epoch=1;
static struct { uint32_t address,epoch; uint16_t word; } jp_icache[JP_ICACHE_ENTRIES];
static void jp_purge_icache(void *ctx) {
    (void)ctx;
    if (++jp_icache_epoch==0) {
        memset(jp_icache,0,sizeof jp_icache);
        jp_icache_epoch=1;
    }
}
static bool jp_cached_fetch(void *ctx,uint32_t a,uint32_t *word) {
    const unsigned i=(a>>1)&(JP_ICACHE_ENTRIES-1u);
    if (jp_icache[i].epoch==jp_icache_epoch && jp_icache[i].address==a) {
        *word=jp_icache[i].word;
        return true;
    }
    (void)ctx;
    if (!jp_memory_access(a,2,false,word,true)) return false;
    jp_icache[i].epoch=jp_icache_epoch;
    jp_icache[i].address=a;
    jp_icache[i].word=(uint16_t)*word;
    return true;
}
static bool ipu_memory_fetch(void *ctx,uint32_t a,uint32_t *value) {
    if (!jp_cached_fetch(ctx,a,value)) return false;
    ipu_scan_npc=a+2u;
    return true;
}

/* C100 LDPA reports the failing or successful descriptor and its
 * physical location, as well as a status/physical byte address in A5.
 * It bypasses normal read/write protection checks (Assembly Ref 215–218). */
static unsigned jp_ldpa_descriptor(void *ctx,uint32_t a,uint32_t *where,
                                   uint32_t *pte,uint32_t *physical) {
    (void)ctx;
    const uint32_t valid=UINT32_C(0x80000000), frame=UINT32_C(0x7ffff000);
    const uint32_t dir=atu_sdr[a>>29];
    if (!(dir&valid)) return 0x0c04;
    *where=(dir&UINT32_C(0x3ffffe00))+4u*((a>>22)&127u);
    if (!pbus_ram_access(*where,4,false,pte) || !(*pte&valid)) return 0x0c05;
    if (!(*pte&1u)) return 0x1000;
    *where=(*pte&frame)+4u*((a>>12)&1023u);
    if (!pbus_ram_access(*where,4,false,pte) || !(*pte&valid)) return 0x0c06;
    if (!(*pte&UINT32_C(0x40000001))) return 0x1001;
    *physical=(*pte&frame)|(a&4095u);
    return 0;
}
static bool jp_lookup_descriptor(void *ctx,uint32_t a,uint32_t *pte) {
    (void)ctx;
    /* Boot stores the LDPA result directly into new PTEs for its
     * stack aliases, so preserve the descriptor's attribute bits. */
    return jp_kernel_pte(a,pte);
}
static void jp_kernel_load_sdr(void *ctx,unsigned first,const uint32_t *desc) {
    (void)ctx;
    /* LDSDR installs the process descriptors (segments 1–7).
     * Segment zero remains the kernel mapping from the SPU. */
    jp_purge_lcache(NULL);
    memcpy(atu_sdr+first,desc,(8u-first)*sizeof *desc);
    jp_invalidate_atu(NULL,true,0);
    jp_purge_icache(NULL);
}
static enum jp_xmti_result jp_route_iop(uint8_t channel);
static void jp_receive_device(unsigned channel);
static enum jp_xmti_result jp_kernel_doorbell(void *ctx,uint8_t channel) {
    (void)ctx;
    if (channel<8) {
        /* The eight low-numbered channels belong to this CPU. */
        jp_receive_device(channel);
        return JP_XMTI_SENT;
    }
    if (channel==0x09) {
        if (getenv("C1_DIAG_TRACE")) {
            static unsigned events;
            if (++events<=12) fprintf(stderr,"XMTI 09 C1 PC=%08x SPU IER=%04x IERHI=%04x pending=%d\n",
                jp.pc,irq_shadow[0],irq_shadow[1],jp_diag_irq_latched);
        }
        if (jp_diag_irq_latched) return JP_XMTI_BUSY;
        jp_diag_irq_latched=true;
        jp_diag_irq_delivered=false;
        ++jp_diag_irq_sent;
        return JP_XMTI_SENT;
    }
    if (channel==0x0b) {
        if (ccu_rx_pending) return JP_XMTI_BUSY;
        ccu_rx_pending=true;
        return JP_XMTI_SENT;
    }
    if (channel!=0x0a) return jp_route_iop(channel);
    if (jp_console_pending) return JP_XMTI_BUSY;
    jp_console_pending=true;
    return JP_XMTI_SENT;
}

static bool jp_try_kernel_start(unsigned rhr) {
    if (!archive_scan_profile || diag_srr!=8u || cmr!=0xfeff ||
        dcr!=0x000e || ecr!=4 || (rhr!=1 && rhr!=7)) return false;
    if (jp_kernel_started) return true; /* Reassertion is not a reset. */
    /* Entry from the archived vmunix SOFF header, not reconstructed
     * from the IPU/FASU microstate. Verify it in the mapping that the
     * original loader installed, before starting instruction fetch. */
    const uint32_t entry=0x11000;
    uint32_t physical,i0,i1;
    if (!jp_kernel_translate(entry,&physical) ||
        !jp_kernel_ram(NULL,entry,2,false,&i0) || i0!=0x0940 ||
        !jp_kernel_ram(NULL,entry+6,2,false,&i1) || i1!=0x5087)
        return false;
    jp_reset(&jp,entry);
    jp_invalidate_atu(NULL,true,0);
    jp_purge_icache(NULL);
    jp_purge_lcache(NULL);
    jp_enable_lcache(NULL,false);
    jp.translate=jp_lookup_descriptor;
    jp.load_sdr=jp_kernel_load_sdr;
    /* The archived UNIX boot uses the coherent interpreter path by
     * default: the functional cache model has not yet been validated
     * with this kernel's context, exception and DMA interactions. */
    if (getenv("C1_KERNEL_CACHES")) {
        jp.purge_atu=jp_invalidate_atu;
        jp.purge_icache=jp_purge_icache;
        jp.memory_fetch=jp_cached_fetch;
    }
    jp.sdr=atu_sdr;
    jp.xmti=jp_kernel_doorbell;
    jp.clock_runs=getenv("C1_GUEST_TIMER")!=NULL;
    jp_kernel_started=jp_kernel_mode=jp_active=true;
    jp_native_halted=false;
    jp_diag_mode=jp_diag_flat_image=jp_diag_physical_mode=false;
    trace_jp_isp=getenv("C1_CPU_TRACE")!=NULL;
    jp_halt_pending=jp_halt_delivered=false;
    fprintf(stderr,"C1 kernel start: VA=%08x PA=%08x SDR0=%08x RHR=%u\n",
            entry,physical,atu_sdr[0],rhr);
    return true;
}

/* This archive path still bypasses loading the initial PC and mode from
 * scan/microcode. Match the observed JP clock selection and diagnostic
 * mode, then take the entry and layout from the program the SPU loaded.
 * Never confuse earlier test clocks, COPs and scan shifts with a CPU start. */
static bool jp_start(unsigned run_mode) {
    if (!archive_scan_profile || dcr!=0x000e || cmr!=0xfeff)
        return false;
    /* A mode-7 PBUS result-window open after native HALT must not
     * reload a stale program header. Fresh FASU and monitor resumes
     * remain eligible for a real processor dispatch. */
    if (run_mode==7 && jp_native_halted && !fasu_start_valid && !jp_diag_monitor_image)
        return false;
    if (run_mode==1 && ecr==4 && jp_diag_mode && jp_native_halted &&
        fasu_staged && fasu_frame[6]==0x8307 && fasu_frame[7]==0x66f4 &&
        fasu_frame[8]==0x0eb0 && fasu_frame[9]==0x81df && fasu_frame[10]==0x0407) {
        /* Warm FASU dispatch: the scanned CJMP 40h form redirects the
         * instruction stream at the full-clock start. Unlike the
         * CJMP 20h initialization, register/PSW scan writes survive. */
        const uint32_t target=fasu_scan_word();
        uint32_t pte;
        if (!(target&1u) && jp_kernel_pte(target,&pte) && (pte&3u)==3u) {
            jp.pc=ipu_scan_ca=ipu_scan_npc=target;
            jp.fetch=NULL;
            /* The SPU may have replaced the page tables while setting
             * up this externally dispatched program. Do not retain
             * translations from the previously dispatched program. */
            jp_invalidate_atu(NULL,true,0);
            jp_purge_icache(NULL);
            jp_native_halted=false;
            jp_halt_pending=jp_halt_delivered=false;
            fasu_staged=false;
            jp_active=true;
            fprintf(stderr,"C1 JP FASU warm dispatch: PC=%08x\n",target);
            return true;
        }
    }
    unsigned entry=0,vectors=0,status=0;
    uint32_t physical,opcode;
    /* libtest maps the diagnostic's compact header into VA 0x1000,
     * but may put it in different physical pages for its memory tests. */
    bool diagnostic=false,scanned_memory=false,monitor_image=false,physical_start=false;
    const bool scanned_cache=ecr==4 && fasu_start_valid &&
        !(fasu_start_pc&1u) && fasu_start_pc<sizeof ipu_cache &&
        ipu_cache_valid[fasu_start_pc>>1];
    if (scanned_cache) {
        entry=fasu_start_pc;
        diagnostic=true;
    } else if (run_mode==1 && ecr==4 && fasu_start_valid &&
        !(fasu_start_ctl&0x800u) && fasu_start_pc>=0x1000 && !(fasu_start_pc&1u) &&
        pbus_ram_access(fasu_start_pc,2,false,&opcode) && opcode && opcode!=0xffffu) {
        /* The scanned JPCTL ATF_ON bit selects address translation.
         * A full-clock start with ATF off fetches from the scanned PA. */
        entry=fasu_start_pc;
        diagnostic=physical_start=true;
    } else if (ecr==4 && jp_kernel_translate(0x1000,&physical) &&
        pbus_ram_access(physical,4,false,&entry) &&
        pbus_ram_access(physical+4,4,false,&vectors) &&
        pbus_ram_access(physical+8,2,false,&opcode)) {
        if (entry==0x1008 && vectors==0x2000 && opcode==0x0940) {
            diagnostic=true;
        } else if (entry>>16==0x0940 && (vectors&0xffffu)==0x5087 && opcode==0x7d48) {
            /* The load/store/execute tests load flat code at VA 0x1000.
             * Its prologue does LEA stack,A0; MOV A0,A7; DI. */
            entry=0x1000;
            diagnostic=true;
        } else if (fasu_start_valid && (fasu_start_pc&0x1fffffffu)>=0x1000 &&
                   !(fasu_start_pc&1u) &&
                   ((entry==0x2a010024 && vectors==0x58e12e01) ||
                    (jp_diag_flat_image && entry<0x1000 && !vectors)) &&
                   jp_kernel_translate(fasu_start_pc,&physical) &&
                   pbus_ram_access(physical,2,false,&opcode) && opcode && opcode!=0xffffu) {
            /* CPU4000's ring initializer in segment 0 is flat native
             * code, not a header. The opened outer rings use their own
             * mapped instruction image. Keep the full FASU PC and its
             * ring, and require a mapped instruction in that image. */
            entry=fasu_start_pc;
            diagnostic=jp_diag_flat_image=true;
        } else if (fasu_start_valid && jp.fetch && entry==0x1460 && vectors==0x11460 &&
                   fasu_start_pc>=0x1000 && !(fasu_start_pc&1u) &&
                   jp_kernel_translate(fasu_start_pc,&physical) &&
                   pbus_ram_access(physical,2,false,&opcode) && opcode && opcode!=0xffffu) {
            /* CPU4030's memory class uses the same scan setup as its
             * prior cache tests, but starts a mapped code sequence. */
            entry=fasu_start_pc;
            diagnostic=scanned_memory=true;
        } else if (fasu_start_valid && entry==fasu_start_pc &&
                   entry>=0x1024 && entry<0x2000 && !(entry&1u) &&
                   !(vectors&3u) && vectors>=0x2000) {
            /* The larger libtest image begins with a 36-byte table of
             * control/parameter addresses rather than a vector-page pointer.
             * Check the mapped entry's LEA/MOV prologue and the first table
             * pointer before running it with native translation. */
            uint32_t entry_pa, param_pa, save_fp;
            diagnostic=jp_kernel_translate(entry,&entry_pa) &&
                jp_kernel_translate(vectors,&param_pa) &&
                pbus_ram_access(entry_pa,2,false,&opcode) && opcode==0x0940 &&
                pbus_ram_access(entry_pa+6,2,false,&save_fp) && save_fp==0x5087;
            monitor_image=diagnostic;
        }
    }
    if (diagnostic) {
        if (jp_kernel_translate(0x2004,&physical))
            pbus_ram_access(physical,4,false,&status);
        /* A fresh, already validated FASU entry inside the diagnostic
         * header page is the monitor, unlike the page-first ring tests. */
        monitor_image=monitor_image || (!scanned_cache && !scanned_memory &&
            fasu_start_valid && entry>0x1000u && entry<0x2000u);
    } else if (!pbus_ram_access(0x1000,4,false,&entry) ||
               !pbus_ram_access(0x1004,4,false,&vectors) ||
               !pbus_ram_access(0x2004,4,false,&status) ||
               vectors!=0x2000 || entry<0x1014 || entry>=0x2000 || (entry&1)) {
        /* RHR without a new start sequence can resume after HALT, at
         * the following instruction with the updated scan registers. */
        uint32_t resume_pte;
        if ((run_mode==1 || (run_mode==7 && jp_diag_monitor_image)) &&
            ecr==4 && !fasu_start_valid && jp_diag_mode && jp_native_halted &&
            !(jp.pc&1u) && jp_kernel_pte(jp.pc,&resume_pte) && (resume_pte&3u)==3u) {
            /* The monitor's mode-7 completion request traverses its
             * continuation once. Later mode-7 scan/clock pulses must
             * not keep running through subsequent stopped contexts. */
            if (run_mode==7) jp_diag_monitor_image=false;
            jp_native_halted=false;
            jp_halt_pending=jp_halt_delivered=false;
            jp_active=true;
            fprintf(stderr,"C1 JP resume after HALT: PC=%08x\n",jp.pc);
            return true;
        }
        if (getenv("C1_DIAG_TRACE") && ecr==4) {
            uint32_t pcpa=0, first=0, second=0, zero=0;
            const bool mapped=jp_kernel_translate(entry,&pcpa);
            if (mapped) {
                pbus_ram_access(pcpa,4,false,&first);
                pbus_ram_access(pcpa+4,4,false,&second);
            }
            pbus_ram_access(0,4,false,&zero);
            if (fasu_start_valid) {
                const uint32_t va=fasu_start_pc, sdr=atu_sdr[va>>29];
                uint32_t pde=0,pte=0,result=0;
                pbus_ram_access((sdr&0x3ffffe00u)+4u*((va>>22)&127u),4,false,&pde);
                pbus_ram_access((pde&0x7ffff000u)+4u*((va>>12)&1023u),4,false,&pte);
                const unsigned err=jp_kernel_walk(va,&result);
                const uint32_t fpa=(result&0x7ffff000u)|(va&4095u);
                uint32_t text0=0,text1=0;
                if (!err) {
                    pbus_ram_access(fpa,4,false,&text0);
                    pbus_ram_access(fpa+4,4,false,&text1);
                }
                fprintf(stderr,"DIAG FASU start map: VA=%08x SDR=%08x PDE=%08x PTE=%08x walk=%04x PA=%08x code=%08x,%08x\n",
                        va,sdr,pde,pte,err,fpa,text0,text1);
            }
            fprintf(stderr,"C1 unresolved start: SDR0=%08x header=%08x,%08x PA0=%08x entry-pte=%d PA=%08x code=%08x,%08x\n",
                    atu_sdr[0],entry,vectors,zero,mapped,pcpa,first,second);
        }
        return false;
    }
    if (scanned_cache || scanned_memory) {
        /* Scan has already initialized the register state. Replace only
         * the fetch source and starting PC, not the scanned registers. */
        jp.pc=ipu_scan_ca=ipu_scan_npc=entry;
        /* JPCTL bit 173 is cold_strt* in the archive FASU descriptor.
         * On a cold scan start, reset status but keep the separately
         * scanned register file; warm starts retain status. */
        if (!(fasu_start_ctl&0x00020000u)) {
            jp.psw=0;
            jp.address_test=jp.scalar_test=jp.scalar_interrupts=false;
        }
        jp.retired=0;
        jp.vector_store_bytes=0;
        jp.opcode=0;
        jp.fetch=scanned_memory?ipu_memory_fetch:ipu_scan_fetch;
        jp_initialized=true;
        if (scanned_memory && getenv("C1_DIAG_TRACE"))
            fprintf(stderr,"IPU scanned start (mapped memory): PC=%08x PSW=%08x\n",entry,jp.psw);
        if (scanned_cache && getenv("C1_DIAG_TRACE")) {
            fprintf(stderr,"IPU scanned start: PC=%08x PSW=%08x cache:",entry,jp.psw);
            for (unsigned i=entry>>1;i<(entry>>1)+16 && i<sizeof ipu_cache/sizeof *ipu_cache;++i)
                fprintf(stderr," %s%04x",ipu_cache_valid[i]?"":"?",ipu_cache[i]);
            fputc('\n',stderr);
        }
    } else if (!jp_initialized || diagnostic) {
        jp_reset(&jp,entry);
        jp_initialized=true;
    } else {
        jp.pc=entry;
        jp.fetch=NULL;
        jp.retired=0;
        jp.vector_store_bytes=0;
        jp.opcode=0;
    }
    jp_halt_pending=jp_halt_delivered=false;
    jp_native_halted=false;
    jp_kernel_mode=false;
    jp_diag_mode=diagnostic;
    jp_diag_physical_mode=physical_start;
    jp_diag_monitor_image=monitor_image;
    if (diagnostic) jp_invalidate_atu(NULL,true,0);
    jp_purge_icache(NULL);
    jp_purge_lcache(NULL);
    jp_enable_lcache(NULL,false);
    if (diagnostic) {
        jp_diag_spu_start=spu_cycle_counter;
        jp_diag_clock_start=lineclk_interrupts;
        jp_diag_credit=0;
        jp_diag_charged=jp_diag_wait_visits=jp_diag_send_visits=0;
        jp_diag_timer_phase=0;
        jp.clock_runs=true;
        /* The native JPCTL scan descriptor labels flag bit 175 as
         * active-low VECVAL. With a valid CJMP 20h scan, use its state
         * rather than assuming the vector registers start disabled. */
        if (fasu_start_valid) jp.vectors_valid=(fasu_start_ctl&0x00080000u)==0;
        jp.physical=jp_diag_physical;
        jp.translate=jp_lookup_descriptor;
        jp.ldpa=jp_ldpa_descriptor;
        jp.load_sdr=jp_kernel_load_sdr;
        jp.purge_atu=jp_invalidate_atu;
        jp.purge_icache=jp_purge_icache;
        jp.purge_lcache=jp_purge_lcache;
        jp.enable_lcache=jp_enable_lcache;
        jp.memory_fetch=physical_start?NULL:jp_cached_fetch;
        jp.atcache_transfer=physical_start?jp_atcache_transfer:NULL;
        jp.sdr=atu_sdr;
        jp.xmti=jp_kernel_doorbell;
    }
    fasu_start_valid=false;
    jp_active=true;
    if (diagnostic && entry==0x1024 && getenv("C1_DIAG_CODE_TRACE")) {
        for (uint32_t va=0x1000;va<0x7000;va+=16) {
            fprintf(stderr,"DIAG C1 text %08x:",va);
            for (unsigned off=0;off<16;off+=2) {
                uint32_t pa=0,word=0;
                if (jp_kernel_translate(va+off,&pa) && pbus_ram_access(pa,2,false,&word))
                    fprintf(stderr," %04x",word&0xffffu);
                else fputs(" ----",stderr);
            }
            fputc('\n',stderr);
        }
    }
    fprintf(stderr,"C1 JP start: PC=%08x, status=%08x\n",entry,status);
    return true;
}

static unsigned jp_device_irqs,jp_timer_irqs,jp_clock_phase;
static void jp_receive_device(unsigned channel) {
    jp_device_pending|=(uint8_t)(1u<<channel);
}
static struct { uint32_t pc,sp,fp; uint16_t op; } jp_history[32];
static unsigned jp_history_count;
static void jp_tick(void) {
    const unsigned quantum=jp_diag_mode?jp_diag_quantum:64;
    const bool timed=jp_diag_mode && jp_diag_timed;
    for (unsigned i=0;jp_active && (timed?jp_diag_credit>0:i<quantum);++i) {
        const bool virtual_mode=jp_kernel_mode || (jp_diag_mode && !jp_diag_physical_mode);
        if (virtual_mode && jp.scalar_interrupts && !jp.interrupt_defer &&
            (jp_device_pending&jp.interrupt_mask)) {
            for (unsigned channel=0;channel<8;++channel) {
                unsigned bit=1u<<channel;
                if (!(jp_device_pending&jp.interrupt_mask&bit)) continue;
                if (jp_interrupt(&jp,jp_kernel_ram,NULL,channel,false)) {
                    jp_device_pending&=(uint8_t)~bit;
                    ++jp_device_irqs;
                    fprintf(stderr,"C1 device IRQ %u entered at %08x\n",channel,jp.pc);
                } else if (getenv("C1_CPU_TRACE")) {
                    static unsigned failures;
                    if (++failures<=8 || !(failures&(failures-1))) {
                        uint32_t level=0,isp=0,handler=0,rs=0;
                        jp_kernel_ram(NULL,4,2,false,&level);
                        jp_kernel_ram(NULL,0x20,4,false,&isp);
                        jp_kernel_ram(NULL,8,4,false,&handler);
                        jp_kernel_ram(NULL,0x48,4,false,&rs);
                        fprintf(stderr,"C1 device IRQ %u stalled: PC=%08x SP=%08x level=%04x ISP=%08x handler=%08x RSP=%08x miss=%u:%08x\n",
                            channel,jp.pc,jp.a[0],level,isp,handler,rs,jp_page_miss.code,jp_page_miss.address);
                    }
                }
                break;
            }
        }
        if (virtual_mode && jp.scalar_interrupts && !jp.interrupt_defer && jp_timer_pending(&jp) &&
            jp_interrupt(&jp,jp_kernel_ram,NULL,0,true)) ++jp_timer_irqs;
        const unsigned pc=jp.pc;
        if (jp_trace_regs_left && jp_trace_here()) {
            --jp_trace_regs_left;
            uint32_t pa=0,op=0,ext=0;
            if (jp_kernel_translate(pc,&pa)) {
                pbus_ram_access(pa,2,false,&op);
                pbus_ram_access(pa+2,4,false,&ext);
            }
            fprintf(stderr,"JP trace PC=%08x op=%04x ext=%08x A0-7=%08x %08x %08x %08x %08x %08x %08x %08x psw=%08x\n",
                    pc,op,ext,jp.a[0],jp.a[1],jp.a[2],jp.a[3],jp.a[4],jp.a[5],jp.a[6],jp.a[7],jp_status_word(&jp));
        }
        if (jp.fetch) ipu_scan_ca=pc;
        if (trace_diag_mailbox && jp_diag_mode && pc==0x44c6) {
            static unsigned calls;
            if (++calls<=8) {
                unsigned arg=0,mode=0,fast=0,flag=0;
                uint32_t pa=0;
                if (jp_kernel_translate(jp.a[6],&pa))
                    pbus_ram_access(pa,4,false,&arg);
                pbus_ram_access(0x3c630,4,false,&fast);
                pbus_ram_access(0x3c63c,4,false,&mode);
                pbus_ram_access(0x3c658,1,false,&flag);
                fprintf(stderr,"DIAG CPU4040 progress call: flag=%02x 3c630=%08x arg=%08x 3c63c=%08x\n",
                        flag,fast,arg,mode);
            }
        }
        const unsigned slot=jp_history_count++%32;
        jp_history[slot].pc=pc; jp_history[slot].sp=jp.a[0]; jp_history[slot].fp=jp.a[7];
        jp_page_miss.pending=false;
        const uint64_t diag_irqs_before=jp_diag_irq_sent;
        const enum jp_result result=jp_step(&jp,virtual_mode?jp_kernel_ram:
                                            jp_diag_physical_mode?jp_diag_physical:jp_ram,NULL);
        jp_history[slot].op=jp.opcode;
        if (jp_diag_mode && jp.clock_runs && (jp.interval_timer>>63)) {
            /* A 1-us ITC tick is ten 100-ns job-processor major cycles.
             * Use emulated JP cycles so accelerated diagnostics neither
             * freeze the timer nor skip ticks at a host slice boundary. */
            jp_diag_timer_phase+=result==JP_STEP ? jp_diag_major_cycles(jp.opcode,jp.vl) : 1;
            if (jp_diag_timer_phase>=10) {
                jp_timer_advance(&jp,jp_diag_timer_phase/10u);
                jp_diag_timer_phase%=10u;
            }
        }
        if (timed) {
            const unsigned cycles=result==JP_STEP?jp_diag_major_cycles(jp.opcode,jp.vl):1;
            jp_diag_credit-=(int)(cycles*JP_TIME_UNITS);
            jp_diag_charged+=cycles;
            /* These addresses belong to the archived CPU4040 diagnostic. */
            if (pc==0x35d8) ++jp_diag_wait_visits;
            if (pc==0x35d4) ++jp_diag_send_visits;
        }
        if (result==JP_STEP) {
            /* Give the SPU a scheduling opportunity at an actual XMTI
             * before a later HALT can be presented in the same burst. */
            if (jp_diag_mode && jp_diag_irq_sent!=diag_irqs_before) break;
            /* Observe the first execution of the CPU4040 opcode that
             * previously stopped the JP. Do not alter diagnostic state. */
            if (jp_diag_mode && jp.opcode==0x3a10 && pc==0x7004) {
                static bool reported;
                if (!reported && getenv("C1_DIAG_TRACE")) {
                    fprintf(stderr,"DIAG executed strided LD.W at %08x after %llu instructions\n",
                            pc,(unsigned long long)jp.retired);
                    reported=true;
                }
            }
            continue;
        }
        if (result==JP_BUS_ERROR && virtual_mode && jp_page_miss.pending) {
            const uint32_t va=jp_page_miss.address;
            const unsigned code=jp_page_miss.code;
            jp_page_miss.pending=false;
            if (jp_page_fault(&jp,jp_kernel_ram,NULL,va,code)) {
                ++jp_page_faults;
                fprintf(stderr,"C1 page fault VA=%08x PC=%08x handler=%08x code=%04x\n",va,pc,jp.pc,code);
                continue;
            }
        }
        jp_active=false;
        if (jp_kernel_mode) {
            fprintf(stderr,"C1 kernel stopped at VA=%08x opcode=%04x after %llu instructions (%s)\n",
                    pc,jp.opcode,(unsigned long long)jp.retired,result==JP_HALT?"halt":
                    result==JP_BUS_ERROR?"bus error":"unsupported instruction");
            if (result!=JP_HALT && getenv("C1_CPU_TRACE"))
                for (unsigned j=jp_history_count<32?0:jp_history_count-32;j<jp_history_count;++j) {
                    const unsigned k=j%32;
                    fprintf(stderr,"C1 prev PC=%08x op=%04x SP=%08x FP=%08x\n",
                            jp_history[k].pc,jp_history[k].op,jp_history[k].sp,jp_history[k].fp);
                }
        } else if (result==JP_HALT) {
            /* The IPU has advanced CA by the time the diagnostic
             * scans the stopped pipe (compare the live-spin path). */
            if (jp.fetch) ipu_scan_ca=jp.pc;
            c1_run=false; /* HALT stops the processor clock, not just retirement. */
            jp_halt_pending=true;
            jp_native_halted=true;
            unsigned status;
            status=0;
            uint32_t physical=0x2004;
            if (!virtual_mode || jp_kernel_translate(0x2004,&physical))
                pbus_ram_access(physical,4,false,&status);
            fprintf(stderr,"C1 JP HALT at %08x after %llu instructions, status=%08x, operand=%08x\n",
                    pc,(unsigned long long)jp.retired,status,jp.halt_operand);
            fprintf(stderr,"C1 JP vector stores: %llu bytes\n",
                    (unsigned long long)jp.vector_store_bytes);
            if (trace_jp_range && jp_trace_last-jp_trace_first<=8192) {
                for (uint32_t va=jp_trace_first&~1u;va<=jp_trace_last;) {
                    uint32_t pa=0,word=0;
                    if (jp_kernel_translate(va,&pa) && pbus_ram_access(pa,2,false,&word))
                        fprintf(stderr,"JP trace code %08x: %04x\n",va,word&0xffffu);
                    if (va>UINT32_MAX-2u) break;
                    va+=2;
                }
            }
            if (getenv("C1_DIAG_HALT_TAIL"))
                for (unsigned j=jp_history_count<32?0:jp_history_count-32;j<jp_history_count;++j) {
                    const unsigned k=j%32;
                    fprintf(stderr,"C1 diagnostic halt tail PC=%08x op=%04x SP=%08x FP=%08x\n",
                            jp_history[k].pc,jp_history[k].op,jp_history[k].sp,jp_history[k].fp);
                }
        } else {
            fprintf(stderr,"C1 JP stopped at %08x opcode=%04x after %llu instructions (%s)\n",
                    pc,jp.opcode,(unsigned long long)jp.retired,
                    result==JP_BUS_ERROR?"bus error":"unsupported instruction");
            if (jp_diag_mode) {
                fprintf(stderr,"C1 diagnostic stop register A%u=%08x, A5=%08x\n",
                    jp.opcode&7u,jp.a[jp.opcode&7u],jp.a[5]);
                if (getenv("C1_DIAG_TRACE"))
                    for (unsigned j=jp_history_count<10?0:jp_history_count-10;j<jp_history_count;++j) {
                        const unsigned k=j%32;
                        fprintf(stderr,"C1 diagnostic PC=%08x op=%04x SP=%08x FP=%08x\n",
                            jp_history[k].pc,jp_history[k].op,jp_history[k].sp,jp_history[k].fp);
                    }
            }
        }
    }
}

static void *spu_m68k_ctx, *iop_m68k_ctx;
static bool iop_start(uint32_t entry);
static void iop_tick(void);
static uint8_t iop_pbus_pending,iop_pbus_delivered;
static bool iop_tx_ack, iop_tx_ack_delivered;
static bool iop_parity_pending, iop_parity_delivered;
/* IOP.2 CPU.5/6 separate parity storage for each RAM byte lane.
 * Track whether parity disagrees with data; ordinary writes generate
 * correct parity, and IMAPCR.WR-BAD-PAR deliberately inverts it. */
static uint8_t iop_ram_bad_parity[CCU_RAM_SIZE/8];
enum { IOP_PARITY_BIT=0x0100, IOP_PARITY_VECTOR=0xfe, IOP_PARITY_IPL=6 };
static void iop_ram_mark_parity(unsigned offset,unsigned n,bool bad) {
    for (unsigned j=0;j<n;++j) {
        const unsigned a=offset+j;
        const uint8_t bit=(uint8_t)(1u<<(a&7));
        if (bad) iop_ram_bad_parity[a>>3]|=bit;
        else iop_ram_bad_parity[a>>3]&=(uint8_t)~bit;
    }
}
static bool iop_ram_has_bad_parity(unsigned offset,unsigned n) {
    for (unsigned j=0;j<n;++j) {
        const unsigned a=offset+j;
        if (iop_ram_bad_parity[a>>3]&(1u<<(a&7))) return true;
    }
    return false;
}
static uint8_t iop_pbus_receive_mask(uint8_t vector) {
    if (iop_reset_held || iop_reset_pending) return 0;
    if (iop_eprom_present) return iop_pbus_inpbuf[vector]&15u;
    /* Retain the old direct bootstrap routing only when no ROM exists. */
    return (vector&0xfcu)==0x70u ? (uint8_t)(1u<<(vector&3u)) : 0;
}
static void iop_receive_pbus(uint8_t mask) {
    iop_pbus_delivered&=(uint8_t)~(mask&~iop_pbus_pending);
    iop_pbus_pending|=mask;
}

static enum jp_xmti_result jp_route_iop(uint8_t channel) {
    const uint8_t mask=iop_m68k_ctx?iop_pbus_receive_mask(channel):0;
    if (mask) {
        if (iop_pbus_pending&mask) return JP_XMTI_BUSY;
        iop_receive_pbus(mask);
        fprintf(stderr,"C1 XMTI to IOP 7, interrupt mask %x\n",(unsigned)mask);
        return JP_XMTI_SENT;
    }
    fprintf(stderr,"C1 XMTI unrouted channel %02x\n",channel);
    return JP_XMTI_UNROUTED;
}
static void ccu_doorbell(void) {
    /* On the archive, vector 0x70 addresses CCU 7; 0xfe is its
     * bootstrap attention broadcast. Acknowledge transport only, not
     * the queued software command. Every load reply requires the copy. */
    unsigned head;
    if (!archive_scan_profile) return;
    /* IOP CPU.9: the programmed receive SRAM decodes all eight vector
     * bits, independently of the conventional software channel numbers.
     * Independent receivers latch the shared vector in parallel. */
    if (iop_eprom_present && iop_m68k_ctx) {
        const uint8_t mask=iop_pbus_receive_mask(pbus_tx_vector);
        if (mask) {
            iop_receive_pbus(mask);
            pbus_tx_request=false;
            pbus_tx_ack=true;
        }
    }
    if (pbus_tx_vector>=8 && pbus_tx_vector<=11) {
        /* Channel addresses 08–0b target the SPU itself. */
        spu_direct_irq_pending|=1u<<pbus_tx_vector;
        pbus_tx_request=false;
        pbus_tx_ack=true;
        return;
    }
    if (pbus_tx_vector<8 && (jp_kernel_started ||
        (cmr==(MCU_SLOT|FASU_SLOT) && (dcr&255u)==0x0eu))) {
        if (!jp_kernel_started) fasu_irq_projection=true;
        jp_receive_device(pbus_tx_vector);
        pbus_tx_request=false;
        pbus_tx_ack=true;
        return;
    }
    if (iop_m68k_ctx) {
        if (iop_eprom_present) return; /* Already decoded shared vector. */
        const uint8_t mask=iop_pbus_receive_mask(pbus_tx_vector);
        if (mask) {
            iop_receive_pbus(mask);
            pbus_tx_request=false;
            pbus_tx_ack=true;
        }
        return;
    }
    if (iop_eprom_present || (pbus_tx_vector!=0x70 && pbus_tx_vector!=0xfe) ||
        !pbus_ram_access(0xf38,2,false,&head) || !head || head>=0x2c0) return;
    ccu_enabled=true;
    pbus_tx_request=false;
    pbus_tx_ack=true;
}

static bool ccu_launch_iop(void *ctx,uint32_t entry) {
    (void)ctx;
    return iop_start(entry);
}

static void ccu_tick(void) {
    if (iop_eprom_present || !ccu_enabled || ccu_rx_pending) return;
    const enum ccu_result r=ccu_step(&ccu,jp_ram,NULL,ccu_launch_iop);
    if (r==CCU_RESET) fprintf(stderr,"CCU7 bootstrap reset\n");
    if (r==CCU_LOAD) {
        ccu_rx_pending=true;
        if (ccu.blocks<4 || !(ccu.blocks%32))
            fprintf(stderr,"CCU7 load %u: address=%08x len=%u checksum=%08x\n",
                    ccu.blocks,ccu.address,ccu.count,ccu.checksum);
    }
    if (r==CCU_START) {
        ccu_enabled=false;
        ccu_rx_pending=true;
        fprintf(stderr,"CCU7 ROM start accepted at %06x; native IOP takes later doorbells\n",ccu.address);
        return;
    }
    if (r==CCU_BLOCKED || r==CCU_ERROR) {
        fprintf(stderr,"CCU7 bootstrap stopped: command=%u address=%08x len=%u (%s)\n",
                ccu.command,ccu.address,ccu.count,r==CCU_ERROR?"invalid packet":"not modeled");
        ccu_enabled=false;
    }
}

static void cold_check_handoff(unsigned addr,unsigned phys) {
    if(!cold_front_active() || !(irq_shadow[4]&1u) || (cold_fc&3u)!=2u ||
       addr!=phys || addr>=COLD_ROM_SIZE || (imap[0]&0x80ffu)!=0x8000u)return;
    const unsigned sp=((unsigned)ram[0]<<24)|((unsigned)ram[1]<<16)|((unsigned)ram[2]<<8)|ram[3];
    const unsigned pc=((unsigned)ram[4]<<24)|((unsigned)ram[5]<<16)|((unsigned)ram[6]<<8)|ram[7];
    if(pc && pc==addr && !(pc&1u) && !(sp&1u) && sp>=COLD_ROM_SIZE && sp<=RAM_SIZE) {
        cold_rom_running=false; cold_disk_loader=true; lineclk_phase=0;
        fprintf(stderr,"SPU cold ROM handed off to disk bootstrap PC=%06x SSP=%06x\n",pc,sp);
    }
}
static unsigned read_bus(unsigned addr, unsigned n) {
    addr &= 0xffffff;
    if (failed) return 0;
    unsigned phys=addr;
    if (!cold_map_permits(addr,false) || !translate_ram(&phys)) {
        if(cold_front_active()) { cold_bus_error(addr,true); return 0; }
        const unsigned sr=m68k_get_reg(NULL,M68K_REG_SR);
        const unsigned ir=m68k_get_reg(NULL,M68K_REG_IR);
        /* TST d16(SP), user data. This instruction does not alter
         * its address register, so only SR and PC need replay state. */
        if (!(sr&0x2000) && addr>=0x0f0000 && addr<0x100000 &&
            (ir&0xff3f)==0x4a2f) {
            if (!spu_stack_fault.pending) {
                spu_stack_fault.pending=true;
                /* Native trap code finds the TST at stacked PC-2
                 * and rewinds two bytes on successful stack growth. */
                spu_stack_fault.pc=m68k_get_reg(NULL,M68K_REG_PPC)+2;
                spu_stack_fault.sr=sr;
                spu_stack_fault.ir=ir;
                spu_stack_fault.address=addr;
                m68k_end_timeslice();
            }
            return 0;
        }
        fault("unmodeled IMAP read fault",addr,n*8);
        return 0;
    }
    cold_check_handoff(addr,phys);
    if(cold_disk_loader && (cold_fc&3u)==2u) {
        if(addr>=RAM_SIZE-0x10000u && addr<RAM_SIZE) cold_disk_loader_relocated=true;
        else if(cold_disk_loader_relocated) {
            cold_disk_loader=false;
            fprintf(stderr,"SPU disk bootstrap entered loaded kernel at PC=%06x\n",addr);
        }
    }
    if (pbus_window(addr)) {
        uint32_t target; unsigned cmd;
        if(!pbus_translate(addr,&target,&cmd)) {fault("invalid PBUS map read",addr,n*8);return 0;}
        unsigned data;
        /* Diagnostic clock path: the selected MCU/PCU drive bytes from
         * the scanned MCU data latches back onto the SPU bus. */
        const unsigned lane=target&7u;
        if (archive_scan_profile && !cmd && cgr==0x0100u &&
            (dcr&0x02ffu)==0x000eu && cmr==(MCU_SLOT|PCU_SLOT) && ecr==MCU_PREFIX &&
            target<C1_MEM_SIZE && (n==1 || n==2) && n<=8u-lane) {
            if (mcu_bits(246,1)) { /* int_par forces bad parity on this beat. */
                pbus_stop_with_berr(addr,true,4);
                return 0;
            }
            const uint64_t word=(uint64_t)mcu_bits(199,32)<<32 | mcu_bits(167,32);
            return (unsigned)(word>>(8u*(8u-lane-n))) & (n==1?255u:65535u);
        }
        if (!cmd && pbus_register_access(target,n,false,&data)) return data;
        /* PCM has 64 eight-byte descriptors, one for each 2 MiB.
         * Before a descriptor is programmed, keep bootstrap RAM visible. */
        const unsigned pcm=target>>21;
        if (archive_scan_profile && target<C1_MEM_SIZE &&
            (pbus_pcm_known&(UINT64_C(1)<<pcm)) && !pbus_mem_table[pcm*8u]) {
            mcu_pbus_probe_fault(target,cmd);
            return 0;
        }
        if (cmd==2 && n==1 && mcu_scrub(target)) return 0;
        /* Native /dev/wndw mmtas at SPU PC 0x0113b6 reads one byte
         * through a command-1 window. Model that atomic test-and-set:
         * return the old value and set the selected byte to ones, even
         * when it was already nonzero (native MEM4000 subtest 202).
         * Preserve adjacent lanes and observed word reads.
         * Command-1 writes and wider test-and-set remain unmodeled. */
        if ((cmd==0 || cmd==1) && pbus_ram_access(target,n,false,&data)) {
            if ((!mcu_bits(247,1) || mcu_bits(244,1) ||
                 mcu_check_pages[target/C1_PAGE_SIZE]) && !mcu_check_read(target,n,&data)) {
                fault("MCU checked memory read",addr,n*8);
                return 0;
            }
            if (trace_pbus_writes && target<=pbus_trace_hi && target+n>pbus_trace_lo) {
                fprintf(stderr,"SPU PBUS trace read PA=%08x width=%u data=%08x SPU PC=%06x\n",
                        target,n,data,m68k_get_reg(NULL,M68K_REG_PC));
                static bool dumped_pbus_read;
                if (!dumped_pbus_read && getenv("C1_DIAG_TRACE_PBUS_STACK")) {
                    dumped_pbus_read=true;
                    trace_spu_diag_stop();
                }
            }
            if (trace_diag_mailbox && target<=0x3c658u && n>0x3c658u-target) {
                static unsigned tas_reads;
                if (++tas_reads<=20)
                    fprintf(stderr,"DIAG SPU reads C1 mailbox: VA=%06x PA=%08x cmd=%u width=%u data=%08x SPU PC=%06x\n",
                            addr,target,cmd,n,data,m68k_get_reg(NULL,M68K_REG_PC));
            }
            if (cmd==1 && n==1) {
                unsigned locked=0xff;
                if (!pbus_ram_access(target,1,true,&locked) || !mcu_check_write(target,1))
                    fault("PBUS test-and-set store",addr,8);
            }
            return data;
        }
        fprintf(stderr,"PBUS read VA=%06x target=%08x cmd=%u\n",addr,target,cmd);
        if (archive_scan_profile &&
            ((target>=C1_MEM_SIZE && target<0x40000008u) ||
             (cmd>=3 && cmd<=6))) {
            mcu_pbus_probe_fault(target,cmd);
            return 0;
        }
        fault("unmodeled PBUS target read",addr,n*8); return 0;
    }
    if (boot_block && n==1) {
        if (addr==0xffb83f) return rtc_control;
        if (addr>=0xffb830 && addr<0xffb830+sizeof rtc_digits)
            return rtc_digits[addr-0xffb830];
    }
    if (boot_block) switch (diag_reg(addr)) {
    case DIAG_RHR: return diag_read_word((c1_run?1u:0u)|(c1_run_armed?8u:0u),addr,n);
    case DIAG_SDR: {
        const bool serial=serial_pending && serial_cmr==cmr && n==2 &&
            ((dcr&255u)==serial_mode || (!c1_run && (dcr&255u)<=1u));
        const uint16_t serial_result=serial_rx;
        if (serial) {
            serial_pending=false;
            if (c1_run) serial_clock(16,0);
        }
        const bool capture=cs_read_slot==cmr && cs_read_slot &&
            ((cmr==FASU_SLOT && (fasu_result || fasu_bscan_valid || fasu_irq_projection)) ||
             (cmr==VCU_SLOT && vcu_result) ||
             (cmr==IPU_SLOT && ipu_result) ||
             cmr==ATU_SLOT || cmr==IOP_SCAN_SLOT || cmr==MCU_SLOT || cmr==PCU_SLOT || cmr==1 || cmr==2);
        if (serial && !capture && !(dcr==0x6d && ecr==4))
            return serial_result;
        if (cs_read_slot && cmr==cs_read_slot && n==2 &&
            (dcr==0x5d || (!c1_run && (dcr&255)<=1))) {
            if (cs_read_slot==1 || cs_read_slot==2) {
                const unsigned word=vpu_frame[cs_read_slot-1][cs_read_pos++];
                if (cs_read_pos==VPU_WORDS) cs_read_slot=0;
                return word;
            }
            if (cs_read_slot==PCU_SLOT) {
                unsigned word=serial?serial_result:sdr_shift;
                if (++cs_read_pos==PCU_WORDS) {
                    if (pcu_leds.valid)
                        word=(word&~0x60u)|((pcu_leds.lights&1u)?0u:0x40u)|((pcu_leds.lights&2u)?0u:0x20u);
                    cs_read_slot=0;
                }
                return word;
            }
            if (cs_read_slot==IOP_SCAN_SLOT) {
                unsigned word=iop_scan_frame[cs_read_pos++];
                if (cs_read_pos==IOP_SCAN_WORDS) {
                    /* TRR is shared by the scan and local CPU ports. */
                    word=(word&0xff0fu)|((unsigned)iop_trr<<4);
                    cs_read_slot=0;
                }
                return word;
            }
            if (cs_read_slot==MCU_SLOT) {
                const unsigned f=cs_read_pos++;
                unsigned word=mcu_frame[f];
                if (mcu_edc_valid && f==0) word=(word&0xfff0u)|(mcu_edc_cb>>4);
                if (mcu_edc_valid && f==1)
                    word=(word&15u)|((unsigned)(mcu_edc_cb&15u)<<12)|((unsigned)(mcu_edc_native_pending?mcu_latched_syndrome:mcu_edc_syn)<<4);
                if (cs_read_pos==MCU_WORDS) cs_read_slot=0;
                return word;
            }
            if (cs_read_slot==ATU_SLOT) {
                const unsigned word=atu_frame[cs_read_pos++];
                if (cs_read_pos==ATU_WORDS) cs_read_slot=0;
                return word;
            }
            const bool vcu=cs_read_slot==VCU_SLOT, ipu=cs_read_slot==IPU_SLOT;
            bool *ready=ipu?&ipu_result:vcu?&vcu_result:&fasu_result;
            const unsigned pos=cs_read_pos++, count=ipu?IPU_WORDS:vcu?VCU_WORDS:FASU_WORDS;
            unsigned word=*ready && pos<count ? (ipu?ipu_return:vcu?vcu_return:fasu_return)[pos] : 0;
            /* BSCAN is a persistent board latch, not a queued event. */
            if (!*ready && !ipu && !vcu && fasu_bscan_valid) {
                if (pos==11) word=fasu_bscan>>24;
                else if (pos==12) word=(fasu_bscan>>8)&0xffffu;
                else if (pos==13) word=(fasu_bscan<<8)&0xff00u;
            }
            if (!ipu && !vcu && fasu_irq_projection && pos==3) {
                word=(word&~0x1000u)|(jp_device_pending?0x1000u:0);
                if (!jp_device_pending) {
                    /* The ACK status has now been scanned. Return
                     * subsequent frames to ordinary live scan data. */
                    fasu_irq_projection=false;
                    fasu_bscan_valid=false;
                }
            }
            if (cs_read_pos==count) {
                /* A native scan save/restore must read the same physical
                 * lamp latches. Do not lose them when the preceding capture
                 * supplied only functional fields or fell back to zero. */
                const struct scan_leds *leds=ipu?&ipu_leds:&fasu_leds;
                if (!vcu && leds->valid)
                    word=(word&~JP_SCAN_LED_MASK)|((~leds->lights&3u)<<4);
                *ready=false;
                cs_read_slot=0;
            }
            return word;
        }
        /* Complete one empty serial receive word in the observed read
           mode. No board replies, scan clocks or ECR pulses are invented. */
        if (c1_run && (dcr&0x7fu)==0x6du &&
            (!archive_scan_profile || ecr!=4)) sdr_shift=0;
        return diag_read_word(sdr_shift,addr,n);
    }
    case DIAG_ECR: return diag_read_word(ecr,addr,n);
    case DIAG_DCR: {
        unsigned value=dcr;
        /* REF IN PROG is supplied by the MCU, not writable state.
         * Use a periodic virtual refresh window for the SPU diagnostic
         * mode, rather than tying it to host wall time. */
        if (archive_scan_profile && (cmr&MCU_SLOT) && (dcr&0x02ffu)==0x020au) {
            const uint64_t cycles=spu_cycle_counter+(unsigned)m68k_cycles_run();
            value=(value&~0x0400u)|((cycles&127u)<32u?0x0400u:0);
        }
        return diag_read_word(value,addr,n);
    }
    case DIAG_CMR: return diag_read_word(cmr,addr,n);
    case DIAG_CMR_PAD: case DIAG_CGR_PAD: return 0; /* Unconnected Y5/Y7. */
    case DIAG_CGR: return diag_read_word(cgr,addr,n);
    case DIAG_ESR:
        return diag_read_word(board_hard_errors?board_hard_errors:
                              (cmr==MCU_SLOT?0xff7fu:0xffffu),addr,n);
    case DIAG_ADCTL: return diag_read_word(adctl,addr,n);
    case DIAG_EMR:
        /* DIAG.6 drives the low byte: healthy three-supply XP fixture,
           battery OK, no power-up or over-temperature indication. */
        return diag_read_word(0x000cu,addr,n);
    case DIAG_SRR:
        /* The front-panel selector is an input during ROM and disk-loader
         * startup, not a latched subsystem reset. Once the disk loader
         * enters the loaded Unix kernel, preserve the writable SRR latch; forcing
         * the local selector into the OS's SRR read-modify-write asserts
         * reset bit 1 and prevents the Convex processor from starting. */
        return diag_read_word((cold_front_active()||cold_disk_loader)?((diag_srr&~3u)|cold_switch):diag_srr,addr,n);
    case DIAG_HI_Y6: return diag_read_word(diag_hi_y6,addr,n);
    case DIAG_MCR: return diag_read_word(mcr,addr,n);
    }
    /* CPU.2/.8 RDSERNUM* gates the machine profile’s external PSERIAL. */
    if (boot_block && diag_reg(addr)==0xffb87e)
        return diag_read_word(cpu_id,addr,n);
    if(boot_block && ((n==1 && addr==0xffb85b) || (n==2 && addr==0xffb85a))) return diag_led_latch;
    if(cold_front_rom && n==1 && addr==0xffb878u) {
        if(!(floppy_control[0]&4u)||!cold_fifo_count)return 0;
        const unsigned value=cold_fifo[cold_fifo_head];
        cold_fifo_head=(cold_fifo_head+1u)&127u; --cold_fifo_count;
        return value;
    }
    if(cold_front_rom && n==1 && addr>=0xffb870u && addr<=0xffb877u) {
        if(addr==0xffb870u) return (cold_fifo_count==0?0x10u:0u)|(cold_fifo_count==128?0x20u:0u)|(cold_floppy_intr?0x80u:0u);
        if(addr==0xffb871u) {
            cold_floppy_intr=cold_floppy_delivered=false;
            return 0x80u; /* drive not ready */
        }
        if(addr==0xffb872u)return floppy_control[1];
        if(addr&1u)return cold_floppy_reg[(addr-0xffb871u)>>1];
        return 0;
    }
    if(boot_block && n==1) {
        if(addr==0xffb870) return floppy_control[0];
        if(addr==0xffb872) return floppy_control[1];
        if(addr==0xffb871 && floppy_d0) return 0x80; /* not ready, not busy */
    }
    if(boot_block && n==2 && addr==0xffb808) {
        cold_timer_sync(cold_access_cycle()); return stc_status(&timer);
    }
    if(boot_block && n==2 && addr==0xffb80a) {
        cold_timer_sync(cold_access_cycle());
        uint16_t value=0;
        if(!stc_read(&timer,&value)) fault("unmodeled timer data read",addr,16);
        return value;
    }
    if (cold_front_rom && n==1 && addr>=0xff8000 && addr<0xff8200) {
        const unsigned word=imap[(addr-0xff8000)>>1]&0xf0ffu;
        return (word>>((addr&1)?0:8))&255u;
    }
    if (imap_port(addr,n)) return imap[(addr-0xff8000)>>1];
    if (pmap_port(addr,n)) {
        const unsigned word=(addr-0xffa000)>>1;
        if (pmap_bad_parity[word]) {
            pbus_stop_with_berr(addr,true,8); /* Local PBUS map parity. */
            return 0;
        }
        return pmap[word];
    }
    if (boot_block && addr==0xffb80c && (n==1 || n==2)) {
        unsigned status=sasi_lines(&disk_bus);
        return n==2 ? (status<<8)|(cold_front_rom?(disk_bus.control&6u):0u) : status;
    }
    if (cold_front_rom && addr==0xffb80d && n==1) return disk_bus.control&6u;
    if (boot_block && addr==0xffb80f && n==1) {
        if(cold_front_rom && disk_bus.phase==SASI_IDLE && (disk_bus.control&4u)) return disk_bus.latch;
        uint8_t v=0;
        if (!sasi_in(&disk_bus,&v)) {
            fprintf(stderr,"SASI read: %s\n",disk_bus.why);
            fault("SASI read",addr,8);
        }
        return v;
    }
    if (boot_block && cop_present && ((n==1 && addr==0xffb81b) || (n==2 && addr==0xffb81a))) return cop_get(&local_cop);
    if(boot_block && n==1 && addr==0xffb819) return irq_shadow[4]&255;
    if (boot_block && addr==PBUS_TX_REQ && (n==1 || n==2))
        return pbus_tx_request ? (n==1 ? 1u : 0x0100u) : 0u;
    /* PBUS.5 error log and CPU.3 BERRLOG; both are low-byte latches. */
    if (boot_block && ((addr==0xffb824 && n==2)||(addr==0xffb825 && n==1)))
        return pbus_fault_log?4:0;
    if (boot_block && ((addr==0xffb820 && n==2)||(addr==0xffb821 && n==1)))
        return pbus_fault_log;
    if (cold_front_rom && n==1 && addr>=0xffb810 && addr<0xffb819) {
        unsigned word=read_bus(addr&~1u,2);
        return (word>>((addr&1)?0:8))&255u;
    }
    int i=irq_index(addr,n);
    if (i==2) return (cold_local_parity_pending?MEMPAR_BIT:0u)|(lineclk_pending?LINECLK_BIT:0)
        | (spu_hard_error_pending?0x0800u:0)
        | (spu_soft_error_pending?0x0400u:0)
        | (disk_bus.phase!=SASI_IDLE?SASI_IRQ_BIT:0)
        | (console_tx_ready()?CON_TX_BIT:0)
        | (console_rx_ready()?CON_RX_BIT:0)
        | (cold_front_rom && remote.rx_ready && (remote.command&4u)?2u:0u)
        | (cold_front_rom && remote.configured && (remote.mode&3) && (remote.command&1u) && !remote.tx_pending?1u:0u);
    if (i==3) {
        const unsigned status=(irq_shadow[i]&~(PBUS_TX_ACK|0x0f00u)) |
            (pbus_tx_ack?PBUS_TX_ACK:0) | (jp_diag_irq_latched?JP_DIAG_IRQ:0) |
            spu_direct_irq_pending;
        if (jp_diag_irq_latched && getenv("C1_DIAG_TRACE")) {
            static unsigned reads;
            if (++reads<=20) fprintf(stderr,"XMTI09 ISRHI poll PC=%06x ISRHI=%04x\n",
                m68k_get_reg(NULL,M68K_REG_PC),status);
        }
        if (jp_diag_mode && jp_halt_pending) {
            static unsigned polls;
            if (++polls<20)
                if (getenv("C1_DIAG_TRACE")) fprintf(stderr,"DIAG ISRHI poll after HALT, SPU PC=%06x IER=%04x IERHI=%04x status=%04x\n",
                  m68k_get_reg(NULL,M68K_REG_PC),irq_shadow[0],irq_shadow[1],status);
            return status|JP_IRQ;
        }
        return status;
    }
    if (i>=0) return irq_shadow[i];
    uint8_t *p = range(phys,n,false);
    if (p) {
        if (cold_front_rom && p==ram+phys) {
            for(unsigned k=0;k<n;k++) {
                unsigned a=phys+k;
                if(cold_ram_bad_parity[a>>3]&(1u<<(a&7u))) {
                    cold_local_parity_pending=true;
                    /* CPU.4/IO.1: supervisor accesses report parity in ISR; a user-memory parity error requests the highest interrupt. */
                    if(!cold_local_parity_irq && (cold_fc&4u)==0 && (irq_shadow[0]&MEMPAR_BIT)) {
                        cold_local_parity_irq=true; cold_local_parity_delivered=false; m68k_end_timeslice();
                    }
                }
            }
        }
        return n == 1 ? p[0] : ((unsigned)p[0] << 8) | p[1];
    }
    if (cold_front_rom && n==1 && (addr==local_base || addr==local_base+4))
        return cold_serial_glue[(addr-local_base)>>2];
    struct spu_usart *u=serial_access(addr,n);
    if (u) {
        if (addr&2) return spu_usart_data_in(u);
        unsigned status=spu_usart_status(u);
        /* The attached console terminal asserts the 8251 DSR pin.
           SPU UNIX explicitly discards received characters without it. */
        return status|((boot_block && u==&console)?0x80u:0);
    }
    if (addr == CON_STATUS && n == 1) return 1;
    if(boot_block && addr==RAM_SIZE && n==2 &&
       m68k_get_reg(NULL,M68K_REG_A0)==addr) {
        unsigned pc=m68k_get_reg(NULL,M68K_REG_PC);
        if (pc>=2 && pc<RAM_SIZE && ram[pc-2]==0x4a && ram[pc-1]==0x50) {
            probe_fault.pending=true;
            probe_fault.pc=pc;
            probe_fault.sr=m68k_get_reg(NULL,M68K_REG_SR);
            m68k_end_timeslice();
            return 0;
        }
    }
    if (cold_front_active()) { cold_bus_error(addr,true); return 0; }
    fault("unmapped read",addr,n*8);
    return 0;
}
/* Debug-only snapshot of SPU text and its immediate call frame.
 * Translate and copy bytes from RAM; never read device registers. */
static void trace_spu_diag_text(const char *label,unsigned pc) {
    for (unsigned base=pc-64; base<pc+192; base+=16) {
        fprintf(stderr,"DIAG SPU %s %06x:",label,base);
        for (unsigned i=0;i<16;++i) {
            unsigned pa=base+i;
            const uint8_t *b=translate_ram(&pa)?range(pa,1,false):NULL;
            if (b) fprintf(stderr," %02x",*b); else fputs(" --",stderr);
        }
        fputc('\n',stderr);
    }
}
static uint32_t trace_spu_diag_peek(unsigned a) {
    unsigned pa=a; const uint8_t *b=translate_ram(&pa)?range(pa,4,false):NULL;
    return b?(uint32_t)b[0]<<24|(uint32_t)b[1]<<16|(uint32_t)b[2]<<8|b[3]:0;
}
static void trace_spu_diag_stop(void) {
    const unsigned pc=m68k_get_reg(NULL,M68K_REG_PC), sp=m68k_get_reg(NULL,M68K_REG_SP);
    fprintf(stderr,"DIAG SPU code around PC=%06x SR=%04x SP=%06x A6=%06x\n",
            pc,m68k_get_reg(NULL,M68K_REG_SR),sp,m68k_get_reg(NULL,M68K_REG_A6));
    if (pc>=64 && pc<0x100000-64) trace_spu_diag_text("text",pc);
    unsigned frame=m68k_get_reg(NULL,M68K_REG_A6);
    for (unsigned j=0;j<5 && frame && frame<0x100000-8;++j) {
        unsigned p0=frame,p1=frame+4;
        const uint8_t *a=translate_ram(&p0)?range(p0,4,false):NULL;
        const uint8_t *b=translate_ram(&p1)?range(p1,4,false):NULL;
        if (!a || !b) break;
        const unsigned prev=(unsigned)a[0]<<24|(unsigned)a[1]<<16|(unsigned)a[2]<<8|a[3];
        const unsigned caller=(unsigned)b[0]<<24|(unsigned)b[1]<<16|(unsigned)b[2]<<8|b[3];
        fprintf(stderr,"DIAG SPU frame %u at %06x links to %06x, return %06x\n",j,frame,prev,caller);
        if (caller>=64 && caller<0x100000-64) trace_spu_diag_text("caller",caller);
        /* Known registered addresses in the preserved cpu4040.t monitor
         * are diagnostic observations only, never writes. */
        if (caller==0x081548 && prev>frame && prev<0x100000 && prev>=0x1f8) {
            unsigned event_ptr=trace_spu_diag_peek(prev-0x1f0);
            fprintf(stderr,"DIAG CPU4040 SPU time=%u deadline=%u interval=%u, event pointer=%06x snapshot=%08x, control PA=%08x done PA=%08x\n",
                    trace_spu_diag_peek(prev-0xe0),trace_spu_diag_peek(prev-0xe4),
                    trace_spu_diag_peek(0xaea6c),event_ptr,trace_spu_diag_peek(prev-0x1f8),
                    trace_spu_diag_peek(0xafbd0),trace_spu_diag_peek(0xafbe4));
            fprintf(stderr,"DIAG CPU4040 transfer addresses: afbe0=%08x afbd4=%08x afbc4=%08x\n",
                    trace_spu_diag_peek(0xafbe0),trace_spu_diag_peek(0xafbd4),
                    trace_spu_diag_peek(0xafbc4));
            trace_spu_diag_text("transfer",0x096ec0);
            trace_spu_diag_text("transfer_strings",0x0a6b70);
        }
        if (prev<=frame) break;
        frame=prev;
    }
}
static void write_bus(unsigned addr,unsigned value,unsigned n) {
    addr &= 0xffffff;
    if (failed || halted) return;
    unsigned phys=addr;
    if (!cold_map_permits(addr,true) || !translate_ram(&phys)) {
        if (cold_front_active()) cold_bus_error(addr,false);
        else fault("unmodeled IMAP write fault",addr,n*8);
        return;
    }
    if (pbus_window(addr)) {
        uint32_t target; unsigned cmd;
        if(!pbus_translate(addr,&target,&cmd)) {fault("invalid PBUS map write",addr,n*8);return;}
        if (trace_diag_mailbox) {
            /* The archived CPU4040 test initially identity-maps its mailbox.
             * Also follow the active translation once the C1 accesses it. */
            static unsigned writes;
            const uint32_t flag=trace_diag_flag_pa==UINT32_MAX?0x3c658u:trace_diag_flag_pa;
            if (target<=flag && n>flag-target && ++writes<=20)
                fprintf(stderr,"DIAG SPU writes C1 flag: PA=%08x width=%u value=%08x SPU PC=%06x\n",
                        target,n,value,m68k_get_reg(NULL,M68K_REG_PC));
        }
        /* HSC0 bit 2 inverts parity on SPU-originated PBUS writes.
         * The MCU records failed lanes and does not commit the write. */
        const bool pcm_reg=target>=PBUS_MEM_TABLE &&
                           target-PBUS_MEM_TABLE<PBUS_MEM_TABLE_SIZE;
        const bool clock_stepped=archive_scan_profile && n==2 &&
            (dcr&0x02ffu)==0x020au && (cmr&MCU_SLOT);
        const uint32_t data=(uint32_t)(uint16_t)value<<16 | (uint16_t)value;
        if (archive_scan_profile && (irq_shadow[4]&4u) &&
            (target<C1_MEM_SIZE || pcm_reg) && (cmd==0 || cmd==7)) {
            mcu_pbus_fault(target,false,false,false);
            mcu_set_bits(123,8,0);
            if (clock_stepped) {
                mcu_set_bits(199,32,data);
                mcu_set_bits(167,32,data);
                pbus_stop_with_berr(addr,false,4);
            }
            return;
        }
        const bool ok=!cmd && (pbus_register_access(target,n,true,&value) ||
                             (pbus_ram_access(target,n,true,&value) && mcu_check_write(target,n)));
        /* Command 7 also strobes the PCM configuration register bank.
         * The word transfer updates the descriptor, not a RAM fill. */
        if (cmd==7 && pcm_reg && pbus_register_access(target,n,true,&value)) {
            if (clock_stepped) {
                /* A PCM write drives the same 16-bit word on each
                 * lane; the MCU retains the PBUS beat for scanning. */
                mcu_set_bits(98,27,target>>3);
                mcu_set_bits(199,32,data);
                mcu_set_bits(167,32,data);
                mcu_set_bits(123,8,0xffu);
            }
            return;
        }
        if (cmd==7 && clock_stepped && target<C1_MEM_SIZE) {
            /* Four clocks expose the command/header beat; ten expose
             * the written data. The stopped exchange has no PBUS ACK. */
            mcu_set_bits(98,27,target>>3);
            mcu_set_bits(199,32,ecr==4?0x0008f8ffu:data);
            mcu_set_bits(167,32,ecr==4?target:data);
            mcu_set_bits(123,8,0xffu);
            pbus_stop_with_berr(addr,false,4);
            return;
        }
        if (cmd==7 && pbus_fill(target,value,n)) return;
        if (!ok || pbus_trace_count++<24)
            fprintf(stderr,"PBUS write VA=%06x target=%08x cmd=%u width=%u data=%04x\n",
                    addr,target,cmd,n*8,value&0xffff);
        if (ok) return;
        fault("unmodeled PBUS target write",addr,n*8); return;
    }
    if (boot_block && n==1 && addr==0xffb83f) {
        rtc_control=value&3; /* CLKHOLD and CLKTEST */
        return;
    }
    if (boot_block) switch (diag_reg(addr)) {
    case DIAG_RHR:
        /* DIAG.4: the run request can be armed before the diagnostic
         * clock gate permits it to take effect. RUN_ARM is read bit 3. */
        if (n==2 || (addr&1)) {
            const bool run=(value&1)!=0;
            if (!run) c1_run_armed=0;
            else if (!c1_run && !cmr && (dcr&0x020fu)==0x020du && !(cgr&0x0100u)) {
                /* The local run-after-refresh path is separate from
                 * finite board scan pulses, even with DCR bit 9 set. */
                c1_run_armed=value&7u;
                return;
            }
            if (run && !c1_run && cmr==0xfeffu && dcr==0x000eu && jp_native_halted &&
                !fasu_start_valid && getenv("C1_DIAG_TRACE_RESUME"))
                trace_spu_diag_stop();
            if (getenv("C1_DIAG_TRACE") && run && (dcr&255u)!=0x1d && (dcr&255u)!=0x5d) {
                unsigned entry=0,vectors=0,status=0;
                pbus_ram_access(0x1000,4,false,&entry);
                pbus_ram_access(0x1004,4,false,&vectors);
                pbus_ram_access(0x2004,4,false,&status);
                fprintf(stderr,"DIAG RHR %x SPU PC=%06x SRR=%02x CMR=%04x DCR=%04x ECR=%04x CGR=%04x header=%08x,%08x status=%08x\n",
                  value&7u,m68k_get_reg(NULL,M68K_REG_PC),diag_srr,cmr,dcr,ecr,cgr,entry,vectors,status);

            }
            if (!run && c1_run) {
                if (jp_active && jp_diag_mode && getenv("C1_DIAG_TRACE")) {
                    fprintf(stderr,"SPU halted running C1 diagnostic at PC=%08x after %llu instructions\n",jp.pc,(unsigned long long)jp.retired);
                    fprintf(stderr,"DIAG SPU watchdog: SPU PC=%06x, +%llu SPU cycles, +%u clock interrupts\n",
                            m68k_get_reg(NULL,M68K_REG_PC),
                            (unsigned long long)(spu_cycle_counter-jp_diag_spu_start),
                            lineclk_interrupts-jp_diag_clock_start);
                    if (jp_diag_timed)
                        fprintf(stderr,"DIAG shared clock: %llu JP major cycles, credit %d/40 MHz units, CPU4040 wait entries %llu, sender visits %llu\n",
                            (unsigned long long)jp_diag_charged,jp_diag_credit,
                            (unsigned long long)jp_diag_wait_visits,
                            (unsigned long long)jp_diag_send_visits);
                    trace_spu_diag_stop();
                    for (int off=-8;off<=16;off+=2) {
                        uint32_t va=jp.pc+off, pa, word;
                        if (jp_kernel_translate(va,&pa) && pbus_ram_access(pa,2,false,&word))
                            fprintf(stderr,"C1 diagnostic code %08x: %04x\n",va,word);
                    }
                    for (unsigned j=jp_history_count<12?0:jp_history_count-12;j<jp_history_count;++j) {
                        const unsigned k=j%32;
                        fprintf(stderr,"C1 diagnostic PC=%08x op=%04x SP=%08x FP=%08x\n",
                            jp_history[k].pc,jp_history[k].op,jp_history[k].sp,jp_history[k].fp);
                    }
                }
                jp_active=false; cs_scan_stop();
            }
            if (run && !c1_run && cmr==IOP_SCAN_SLOT &&
                (dcr&255u)==0x0eu && (cgr&IOP_SCAN_SLOT)) iop_diag_reset_pulse();
            const bool kernel=run && jp_try_kernel_start(value&7u);
            if (run && !c1_run && !cmr) {
                /* With no board selected, the SPU diagnostic data
                 * bus loops its serial output back into the SDR. */
                const unsigned mode=dcr&255u,n=ecr&15u,word=sdr_shift;
                if (n && mode==0x1d) sdr_shift=(uint16_t)((word<<n)|(word>>(16-n)));
                if (n && mode==0x2d) sdr_shift=(uint16_t)((word>>n)|(word<<(16-n)));
            }
            const bool serial=run && !c1_run && serial_start();
            if (serial && ecr==1) cs_read_slot=0;
            if (run && !kernel && !c1_run && !(serial && ecr==1) &&
                !short_scan_pulse() &&
                !cs_scan_start() && !jp_start(value&7u) && !scan_cop_run())
                fault("unsupported scan COP command",addr,n*8);
            c1_run=run;
        }
        return;
    case DIAG_SDR:
        diag_write_word(&sdr_load,addr,value,n);
        sdr_shift=sdr_load;
        if (n==2) {
            if (c1_run && serial_cmr && serial_cmr==cmr && (serial_mode&0x40u)==0 &&
                ((dcr&255u)==serial_mode))
                serial_clock(16,sdr_load);
            cs_scan_word(sdr_load);
        }
        return;
    case DIAG_ECR: diag_write_word(&ecr,addr,value,n); return;
    case DIAG_DCR:
        /* DIAG.3/.4: retain the three four-bit diagnostic fields. */
        diag_write_word(&dcr,addr,value,n);
        dcr &= 0x0fffu;
        return;
    case DIAG_CMR: diag_write_word(&cmr,addr,value,n); return;
    case DIAG_CMR_PAD: case DIAG_CGR_PAD: return; /* No write select. */
    case DIAG_CGR: {
        const unsigned old=cgr;
        diag_write_word(&cgr,addr,value,n);
        if (!(old&0x0100u) && (cgr&0x0100u) && c1_run_armed && !c1_run)
            write_bus(DIAG_RHR,c1_run_armed,2);
        return;
    }
    case DIAG_ESR: return; /* No write select. */
    case DIAG_ADCTL:
        if (n==2 || (addr&1)) {
            adctl=(uint8_t)(value&15u);
            if (adctl&8) {
                stc_adc_sample(&timer,adctl&7u,mcr);
                if (getenv("C1_ADC_TRACE"))
                    fprintf(stderr,"ADC channel=%u gate=%04x mcr=%02x count=%u SPU PC=%06x\n",
                            adctl&7u,timer.mode[0],mcr,timer.counter[0],m68k_get_reg(NULL,M68K_REG_PC));
            }
        }
        return;
    case DIAG_SRR:
        /* DIAG.7/8: WRSRR* loads U082P6 from DIAGDATA[3:0],
         * RDSRR* reads the latched low nibble. Subsystem resets
         * require clocking the clear outputs into their boards. */
        if (n==2 || (addr&1)) {
            diag_srr=(uint8_t)(value&15u);
            fprintf(stderr,"SPU SRR=%x\n",(unsigned)diag_srr);
        }
        return;
    case DIAG_HI_Y6: diag_write_word(&diag_hi_y6,addr,value,n); return;
    case DIAG_MCR:
        if (n==2 || (addr&1)) {
            cold_timer_sync(cold_access_cycle());
            mcr=(uint8_t)value;
            if (getenv("C1_ADC_TRACE")) fprintf(stderr,"MCR=%02x SPU PC=%06x\n",
                                                mcr,m68k_get_reg(NULL,M68K_REG_PC));
        }
        return;
    }
    if(boot_block && ((n==1 && addr==0xffb85b) || (n==2 && addr==0xffb85a))) {
        diag_led_latch=value&15;
        return;
    }
    if(cold_front_rom && n==1 && addr==0xffb878u) {
        if(!(floppy_control[0]&4u) && cold_fifo_count<128u) {
            cold_fifo[(cold_fifo_head+cold_fifo_count)&127u]=(uint8_t)value;
            ++cold_fifo_count;
        }
        return;
    }
    if(cold_front_rom && n==1 && addr>=0xffb870u && addr<=0xffb877u) {
        if(addr==0xffb870u || addr==0xffb872u) {
            floppy_control[(addr>>1)&1u]=value;
            if(addr==0xffb870u && (value&2u))cold_fifo_head=cold_fifo_count=0;
        }
        else if(addr==0xffb871u) {
            cold_floppy_reg[0]=value;
            if((value&0xf0u)==0xd0u) {
                cold_floppy_intr=(value&8u)!=0; cold_floppy_delivered=false;
                if(cold_floppy_irq_pending())m68k_end_timeslice();
            }
        } else if(addr&1u) cold_floppy_reg[(addr-0xffb871u)>>1]=value;
        return;
    }
    if(boot_block && n==1) {
        if(addr==0xffb870 || addr==0xffb872) {
            floppy_control[(addr>>1)&1]=value;
            return;
        }
        if(addr==0xffb871 && (value&255)==0xd0) {
            floppy_d0=true;
            fprintf(stderr,"WD2793 D0 force interrupt (no media, no pending IRQ)\n");
            return;
        }
    }
    if (boot_block && n==2 && (addr==0xffb808 || addr==0xffb80a)) {
        cold_timer_sync(cold_access_cycle());
        bool cmd=addr==0xffb808;
        if(++timer_writes<=44) fprintf(stderr,"9513 %s %04x\n",cmd?"command":"data",value&0xffff);
        if(!(cmd?stc_command(&timer,value):stc_write(&timer,value)))
            fault("unmodeled timer write",addr,16);
        return;
    }
    if (pmap_port(addr,n)) {
        const unsigned word=(addr-0xffa000)>>1;
        pmap[word]=value;
        /* HSC0 inverts the stored PMAP parity, not the data bits.
         * A later ordinary write repairs the word. */
        pmap_bad_parity[word]=archive_scan_profile && (irq_shadow[4]&4u);
        ++pmap_writes;
        if (pmap_writes==512)
            fprintf(stderr,"PBUS PMAP: 512 word writes, last %06x=%04x\n",addr,value&0xffff);
        return;
    }
    if (cold_front_rom && n==1 && addr>=0xff8000 && addr<0xff8200) {
        uint16_t *entry=&imap[(addr-0xff8000)>>1];
        if(addr&1)*entry=(uint16_t)((*entry&0xf000u)|(value&255u));
        else *entry=(uint16_t)((*entry&255u)|((value&0xf0u)<<8));
        return;
    }
    if (imap_port(addr,n)) {
        imap[(addr-0xff8000)>>1]=cold_front_rom?value&0xf0ffu:value;
        ++imap_writes;
        if (addr==0xff8000 || addr==0xff81fe)
            fprintf(stderr,"SPU IMAP write %06x=%04x (%u writes)\n",addr,value&0xffff,imap_writes);
        return;
    }
    if (boot_block && addr==0xffb80d && n==1) {
        sasi_control(&disk_bus,value);
        return;
    }
    if (boot_block && addr==0xffb80f && n==1) {
        if (!sasi_out(&disk_bus,value)) {
            fprintf(stderr,"SASI write: %s\n",disk_bus.why);
            fault("SASI write",addr,8);
        }
        return;
    }
    if(boot_block && n==1 && addr==0xffb819) {
        irq_shadow[4]=(irq_shadow[4]&0xff00)|(value&255);
        fprintf(stderr,"IRQ glue low-byte write: ffb819=%02x\n",value&255);
        return;
    }
    if (boot_block && addr==PBUS_TX_REQ && (n==1 || n==2)) {
        pbus_tx_request=(value & (n==1 ? 0x80u : 0x8000u))!=0;
        if (n==2) { pbus_tx_vector=(uint8_t)value; ccu_doorbell(); }
        fprintf(stderr,"PBUS TX request=%u vector=%02x\n",
                (unsigned)pbus_tx_request,(unsigned)pbus_tx_vector);
        return;
    }
    if (boot_block && addr==PBUS_TX_VECT && n==1) {
        pbus_tx_vector=(uint8_t)value;
        ccu_doorbell();
        fprintf(stderr,"PBUS TX vector=%02x\n",(unsigned)pbus_tx_vector);
        return;
    }
    if (cold_front_rom && n==1 && addr>=0xffb810 && addr<0xffb819) {
        unsigned base=addr&~1u;
        unsigned lane=(addr&1)?0:8;
        unsigned data=(value&255u)<<lane;
        if (base!=0xffb814 && base!=0xffb816)
            data|=read_bus(base,2)&(lane?0xffu:0xff00u);
        write_bus(base,data,2);
        return;
    }
    int i=irq_index(addr,n);
    if (i>=0) {
        if(i==2) {
            if(value&MEMPAR_BIT) {
                cold_local_parity_pending=false; cold_local_parity_delivered=false; cold_local_parity_irq=false;
                m68k_set_irq(0);
            }
            if (value&0x0800u) spu_hard_error_pending=false;
            if (value&0x0400u) spu_soft_error_pending=false;
            if (value&PBUS_TX_ACK) pbus_tx_ack=false;
            if(value&LINECLK_BIT) { lineclk_pending=false; m68k_set_irq(0); }
            return;
        }
        if (i==3) {
            spu_direct_irq_pending&=~value;
            spu_direct_irq_delivered&=~value;
        }
        if (i==3 && (value&PBUS_TX_ACK)) pbus_tx_ack=false;
        if (i==3 && (value&JP_DIAG_IRQ)) {
            if (jp_diag_irq_latched) ++jp_diag_irq_acked;
            jp_diag_irq_latched=false;
        }
        if (i==3 && jp_diag_mode && (value&JP_IRQ)) jp_halt_pending=false;
        /* IERHI gates delivery only. The native CPU monitor masks
         * delivery before polling ISRHI, so its HALT latch holds until
         * the ISR write-one-to-clear or a new JP launch. */
        irq_shadow[i]=value;
        if(cold_front_rom && i==0 && cold_floppy_irq_pending())m68k_end_timeslice();
        fprintf(stderr,"IRQ register shadow write: %06x=%04x\n",addr,value&0xffff);
        return;
    }
    uint8_t *p = range(phys,n,true);
    if (p) {
        if (cold_front_rom && p==ram+phys) for(unsigned k=0;k<n;k++){
            unsigned a=phys+k;
            uint8_t bit=(uint8_t)(1u<<(a&7u));
            if(irq_shadow[4]&4u) cold_ram_bad_parity[a>>3]|=bit;
            else cold_ram_bad_parity[a>>3]&=(uint8_t)~bit;
        }
        if (n == 2) *p++ = value >> 8;
        *p = value;
        return;
    }
    if (boot_block && n==1 && (addr==local_base || addr==local_base+4)) {
        if(cold_front_rom) cold_serial_glue[(addr-local_base)>>2]=(uint8_t)value;
        else fprintf(stderr,"serial glue write: %06x=%02x (not modeled)\n",addr,value&255);
        return;
    }
    if (boot_block && ((n==1 && addr==0xffb81b) || (n==2 && addr==0xffb81a))) {
        if (!cop_present) {
            fprintf(stderr,"COP port write: ffb81b=%02x (trace only)\n",value&255);
        } else if (!cop_put(&local_cop,value)) {
            fprintf(stderr,"unmodeled COP command %02x\n",local_cop.cmd);
            fault("unsupported COP write",addr,n*8);
        } else if (local_cop.reading && local_cop.data_bit==15 && (value&4)) {
            fprintf(stderr,"COP READ word %u -> %04x\n",local_cop.cmd&15,local_cop.words[local_cop.cmd&15]);
        }
        return;
    }
    struct spu_usart *u=serial_access(addr,n);
    if (u) {
        if (addr&2) spu_usart_data_out(u,value);
        else spu_usart_control(u,value);
        uint8_t c;
        if (spu_usart_transmit(u,&c)) {
            const unsigned glue=cold_serial_glue[u==&console?0:1];
            if(cold_front_rom && (glue&2u)) {
                spu_usart_receive(u,c);
            } else if(u==&console) {
                if(boot_block)c&=0x7f;
                console_script_observe(c); web_observe(c);
            putchar(c);
                transactions++;
            }
        }
        return;
    }
    if (addr == CON_TX && n == 1) {
        putchar(value & 255);
        transactions++;
        return;
    }
    if (addr == HALT_PORT && n == 1) {
        halted = true;
        m68k_end_timeslice();
        return;
    }
    if (cold_front_active()) cold_bus_error(addr,false);
    else fault("unmapped or read-only write",addr,n*8);
}
/* Musashi takes one active context at a time. Never nest m68k_execute:
 * register, exception, IRQ and stack state are saved before switching
 * bus identity, and the original SPU context is restored every slice. */
static bool on_iop_bus, iop_running;
static unsigned iop_private_writes, iop_pbus_reads, iop_pbus_writes;
/* IOP CPU.2 and CPU.10: seven wired IER inputs over both byte lanes
 * and four PBUS group enables on the low lane of IER2. These masks
 * belong to the IOP, not the SPU registers at the same addresses.
 * Interrupt production/routing is a separate device model. */
enum { IOP_IER=0xffb810, IOP_IER2=0xffb812, IOP_IER_MASK=0x87d0, IOP_IER2_MASK=0x000f };
static uint16_t iop_ier,iop_ier2;
static uint8_t iop_tx_vector,iop_mbdr;
static bool iop_tx_request;
enum { IOP_MULTIBUS_IPL=4 };
static unsigned iop_fc=5;
static void iop_set_fc(unsigned fc) { iop_fc=fc; }
static struct { bool pending,write; unsigned addr,pc,sr,ir,fc; } iop_mb_fault;
static bool iop_multibus_missing(unsigned a,bool write,unsigned *data) {
    if (!iop_mb_fault.pending) {
        iop_mb_fault.pending=true;
        iop_mb_fault.write=write;
        iop_mb_fault.addr=a;
        iop_mb_fault.pc=m68k_get_reg(NULL,M68K_REG_PC);
        iop_mb_fault.sr=m68k_get_reg(NULL,M68K_REG_SR);
        iop_mb_fault.ir=m68k_get_reg(NULL,M68K_REG_IR);
        iop_mb_fault.fc=iop_fc;
        m68k_end_timeslice();
    }
    if (!write) *data=0;
    return true;
}
static bool iop_multibus_access(unsigned a,unsigned n,bool write,unsigned *data) {
    const enum multibus_result result=multibus_access(a,n,write,data);
    if(result==MB_TIMEOUT) return iop_multibus_missing(a,write,data);
    return result==MB_OK;
}

static void iop_multibus_timeout(void) {
    const unsigned sr=iop_mb_fault.sr;
    iop_mb_fault.pending=false;
    /* Group-zero exception entry switches to SSP even for a fault from
     * user mode; the saved SR still describes the faulting instruction. */
    m68k_set_reg(M68K_REG_SR,(sr|0x2000)&0x7fff);
    iop_fc=5; /* supervisor data accesses for vector/frame */
    const unsigned sp=m68k_get_reg(NULL,M68K_REG_SP);
    const unsigned handler=m68k_read_memory_32(8);
    if (sp<14 || sp>sizeof ccu.ram || (sp&1) ||
        handler<8 || handler>=sizeof ccu.ram || (handler&1)) {
        fprintf(stderr,"IOP Multibus timeout without valid vector 2 context\n");
        iop_running=false;
        return;
    }
    /* Musashi's bus-error helper builds a 68010 frame. The native
     * IOP 68000 vector-2 handler consumes a 14-byte group-zero frame. */
    const unsigned f=sp-14;
    const unsigned fc=iop_mb_fault.fc&7u;
    const unsigned instruction=(fc==2u || fc==6u);
    m68k_write_memory_16(f,(iop_mb_fault.write?0u:0x10u)|
                          (instruction?0u:8u)|fc);
    m68k_write_memory_32(f+2,iop_mb_fault.addr);
    m68k_write_memory_16(f+6,iop_mb_fault.ir);
    m68k_write_memory_16(f+8,sr);
    m68k_write_memory_32(f+10,iop_mb_fault.pc);
    m68k_set_reg(M68K_REG_SP,f);
    m68k_set_reg(M68K_REG_SR,(sr|0x2000)&0x7fff);
    m68k_set_reg(M68K_REG_PC,handler);
    fprintf(stderr,"IOP Multibus timeout at %06x -> vector 2 at %06x\n",
            iop_mb_fault.addr,handler);
}
static bool iop_irq_enable_access(unsigned a,unsigned n,bool write,unsigned *data) {
    const unsigned word=a&~1u;
    if ((word!=IOP_IER && word!=IOP_IER2) ||
        (n!=1 && !(n==2 && !(a&1)))) return false;
    uint16_t *reg=word==IOP_IER ? &iop_ier : &iop_ier2;
    const unsigned mask=word==IOP_IER ? IOP_IER_MASK : IOP_IER2_MASK;
    if (write) {
        diag_write_word(reg,a,*data,n);
        *reg&=mask;
        fprintf(stderr,"IOP %s=%04x\n",word==IOP_IER?"IER":"IER2",(unsigned)*reg);
    } else {
        *data=diag_read_word(*reg,a,n);
    }
    return true;
}
/* CPU.11: line-clock status is D4; PBUS group state lives in ISR2. */
enum { IOP_ISR=0xffb814, IOP_ISR2=0xffb816 };
enum { IOP_LINE_IPL=6, IOP_PBUS_IPL=5, IOP_PBUS_VECTOR0=0xbf };
static bool iop_line_delivered;
static unsigned iop_lineclk_clears,iop_line_irqs,iop_pbus_irqs,iop_to_spu_irqs;
static bool iop_irq_status_access(unsigned a,unsigned n,bool write,unsigned *data) {
    const unsigned word=a&~1u;
    if ((word!=IOP_ISR && word!=IOP_ISR2) ||
        (n!=1 && !(n==2 && !(a&1)))) return false;
    if (!write) {
        const uint16_t status=word==IOP_ISR ?
            (iop_lineclk_pending ? LINECLK_BIT : 0)|(iop_tx_ack?PBUS_TX_ACK:0)|
            (iop_parity_pending?IOP_PARITY_BIT:0) :
            iop_pbus_pending;
        *data=diag_read_word(status,a,n);
    } else {
        uint16_t bits=0;
        diag_write_word(&bits,a,*data,n);
        if (word==IOP_ISR) {
            if (bits&LINECLK_BIT) {
                iop_lineclk_pending=iop_line_delivered=false;
                ++iop_lineclk_clears;
            }
            if (bits&PBUS_TX_ACK) iop_tx_ack=iop_tx_ack_delivered=false;
            if (bits&IOP_PARITY_BIT) iop_parity_pending=iop_parity_delivered=false;
        } else {
            iop_pbus_pending&=(uint8_t)~bits;
            iop_pbus_delivered&=(uint8_t)~bits;
        }
    }
    return true;
}

/* IOP CACHE.10/PMAP.1 and original lmap/pq helpers: 256
 * descriptors, 19-bit physical page number, and two 68000 word ports
 * per entry. This is not the SPU's PMAP command field layout. */
enum { IOP_PMAP=0xffa000, IOP_WINDOW=0x400000, IOP_PMAP_SIZE=1024, IOP_WINDOW_SIZE=0x100000 };
#define IOP_MAP_ACC      UINT32_C(0x10000000)
#define IOP_MAP_PBUS     UINT32_C(0x20000000)
#define IOP_PFN_MASK     UINT32_C(0x0007ffff)
#define IOP_MAP_FLUSH    UINT32_C(0x00100000)
#define IOP_MAP_TAS      UINT32_C(0x00200000)
#define IOP_MAP_SEM_RELEASE UINT32_C(0x80000000)
static uint32_t iop_pmap[256];
static unsigned iop_pmap_writes,iop_pmap_flushes;
/* IOP.5 CACHE.3/4/10/18: 256 page-associated 128-byte buffers.
 * TAG is the 5-bit line address within a 4 KiB page. Each buffer
 * exposes 16 dirty bytes (one bit per byte lane, eight data bytes
 * per diagnostic word), with BUFLOADED in tag bit 9. */
enum { IOP_DIRTY_RAM=0xff0000, IOP_DIRTY_RAM_SIZE=0x2000,
       IOP_TAG_RAM=0xff9000, IOP_TAG_RAM_SIZE=0x400,
       IOP_CACHE_BUFFER_BYTES=128, IOP_CACHE_LOADED=0x200,
       IOP_CACHE_DIRTY=0x100 };
static uint8_t iop_cache_data[256][IOP_CACHE_BUFFER_BYTES];
static uint8_t iop_cache_dirty[256][16];
static uint16_t iop_cache_tags[256][2];
static bool iop_cache_control_access(unsigned a,unsigned n,bool write,unsigned *data) {
    if (!(n==1 || (n==2 && !(a&1)))) return false;
    if (a>=IOP_DIRTY_RAM && a-IOP_DIRTY_RAM<IOP_DIRTY_RAM_SIZE) {
        const unsigned off=(a-IOP_DIRTY_RAM)>>1;
        uint8_t *d=&iop_cache_dirty[off>>4][off&15u];
        if (write) {
            if (n==2 || (a&1)) *d=(uint8_t)*data;
        } else *data=n==2 || (a&1)?*d:0;
        return true;
    }
    if (a>=IOP_TAG_RAM && a-IOP_TAG_RAM<IOP_TAG_RAM_SIZE) {
        const unsigned off=(a-IOP_TAG_RAM)>>1;
        if (write) diag_write_word(&iop_cache_tags[off>>1][off&1],a,*data,n);
        else *data=diag_read_word(iop_cache_tags[off>>1][off&1],a,n);
        return true;
    }
    return false;
}
static bool iop_cache_buffer_access(unsigned offset,unsigned n,bool write,unsigned *data) {
    const unsigned page=offset>>12, line=(offset>>7)&31u, lane=offset&127u;
    if (page>=256 || n>128u-lane) return false;
    uint16_t *tag=&iop_cache_tags[page][1];
    if (((*tag)&31u)!=line) {
        if (!write) return false;
        /* A different buffer line replaces this tag. Backed PBUS RAM
         * writes are write-through in this model; this does not model
         * asynchronous dirty eviction of inaccessible memory. */
        *tag=(uint16_t)line;
        memset(iop_cache_dirty[page],0,sizeof iop_cache_dirty[page]);
    }
    if (write) {
        for (unsigned j=0;j<n;++j) {
            const unsigned b=lane+j;
            iop_cache_data[page][b]=(uint8_t)(*data>>(8u*(n-j-1u)));
            iop_cache_dirty[page][b>>3]|=(uint8_t)(1u<<(b&7u));
        }
        *tag|=IOP_CACHE_DIRTY;
        bool full=true;
        for (unsigned j=0;j<16;++j) if(iop_cache_dirty[page][j]!=0xffu) full=false;
        if (full) *tag|=IOP_CACHE_LOADED;
    } else {
        for (unsigned j=0;j<n;++j) {
            const unsigned b=lane+j;
            if (!(*tag&IOP_CACHE_LOADED) &&
                !(iop_cache_dirty[page][b>>3]&(1u<<(b&7u)))) return false;
        }
        *data=0;
        for (unsigned j=0;j<n;++j) *data=(*data<<8)|iop_cache_data[page][lane+j];
    }
    return true;
}
static bool iop_mapped_pbus_access(unsigned offset,unsigned target,unsigned n,bool write,unsigned *data) {
    /* PBUS register addresses (memory table etc.) have actual device
     * semantics, not cacheable backing memory. */
    if (pbus_register_access(target,n,write,data)) return true;
    /* In normal backed memory retain coherent write-through behavior
     * of the existing emulator. The hardware diagnostic cache model
     * also retains actual buffer contents for isolated/cache-line use. */
    if (!(iop_dcr&8u) && pbus_ram_access(target,n,write,data)) {
        if (write) (void)iop_cache_buffer_access(offset,n,true,data);
        return true;
    }
    return iop_cache_buffer_access(offset,n,write,data);
}
static bool iop_sem_page0[2048];
static unsigned iop_sem_acquires,iop_sem_busy,iop_sem_releases;

/* MBSEL 0 reaches IOP-local RAM via the same page map used by the
 * 68000's window. D28 grants access and D29 selects PBUS instead. */
static uint8_t *iop_pmap_local_base(unsigned offset,unsigned count) {
    if (offset>=IOP_WINDOW_SIZE || count>4096u-(offset&4095u)) return NULL;
    const uint32_t entry=iop_pmap[offset>>12];
    if (entry&IOP_MAP_PBUS) return NULL;
    const uint32_t addr=((entry&IOP_PFN_MASK)<<12)|(offset&4095u);
    return addr<sizeof ccu.ram && count<=sizeof ccu.ram-addr ? ccu.ram+addr : NULL;
}
static uint8_t *iop_pmap_local(unsigned offset,unsigned count) {
    if (offset>=IOP_WINDOW_SIZE || !(iop_pmap[offset>>12]&IOP_MAP_ACC)) return NULL;
    return iop_pmap_local_base(offset,count);
}
bool iop_dma_channel(unsigned channel,unsigned addr,uint8_t *bytes,
                            unsigned count,bool store) {
    if (addr>=IOP_WINDOW_SIZE || count>IOP_WINDOW_SIZE-addr) return false;
    for (unsigned j=0;j<count;) {
        const unsigned p=addr+j,off=p&4095;
        const uint32_t entry=iop_pmap[p>>12];
        unsigned n=4096-off;
        if (n>count-j) n=count-j;
        if (!(entry&(UINT32_C(0x01000000)<<channel)) || !(entry&IOP_MAP_ACC)) return false;
        if (!(entry&IOP_MAP_PBUS)) {
            uint8_t *local=iop_pmap_local(p,n);
            if (!local) return false;
            if (store) {
                memcpy(local,bytes+j,n);
                iop_ram_mark_parity((unsigned)(local-ccu.ram),n,false);
            } else memcpy(bytes+j,local,n);
        } else {
            const unsigned target=((entry&IOP_PFN_MASK)<<12)|off;
            if (trace_jp_isp && store && target<0x24 && target+n>0x20)
                fprintf(stderr,"Multibus DMA ISP overlap MB=%05x PMAP[%u]=%08x -> PA=%08x count=%u\n",
                        p,p>>12,entry,target,n);
            for (unsigned k=0;k<n;++k) {
                unsigned v=store?bytes[j+k]:0;
                if (!pbus_ram_access(target+k,1,store,&v)) return false;
                if (!store) bytes[j+k]=(uint8_t)v;
            }
        }
        j+=n;
    }
    return true;
}

static bool iop_pmap_access(unsigned a,unsigned n,bool write,unsigned *data) {
    if (a<IOP_PMAP || a-IOP_PMAP>=IOP_PMAP_SIZE ||
        !(n==1 || (n==2 && !(a&1)))) return false;
    const unsigned idx=(a-IOP_PMAP)>>2, offset=a&3;
    const unsigned shift=8*(4-n-offset);
    const uint32_t bits=(n==2 ? UINT32_C(0xffff) : UINT32_C(0xff))<<shift;
    if (write) {
        const uint32_t val=((uint32_t)*data<<shift)&bits;
        iop_pmap[idx]=(iop_pmap[idx]&~bits)|val;
        ++iop_pmap_writes;
        if (val&IOP_MAP_FLUSH) ++iop_pmap_flushes;
        if (iop_pmap_writes<=6)
            fprintf(stderr,"IOP PMAP[%u]=%08x\n",idx,iop_pmap[idx]);
    } else *data=(iop_pmap[idx]&bits)>>shift;
    return true;
}

static bool iop_pbus_translate(unsigned a,unsigned n,uint32_t *target) {
    if (a<IOP_WINDOW || a-IOP_WINDOW>=IOP_WINDOW_SIZE) return false;
    const unsigned off=a&4095;
    const uint32_t entry=iop_pmap[((a-IOP_WINDOW)>>12)&255];
    if (n>4096-off || (entry&(IOP_MAP_ACC|IOP_MAP_PBUS))!=(IOP_MAP_ACC|IOP_MAP_PBUS))
        return false;
    *target=((entry&IOP_PFN_MASK)<<12)|off;
    return true;
}

static bool iop_semaphore_access(unsigned a,unsigned n,bool write,unsigned *data) {
    if (n!=1 || (a&1) || a<IOP_WINDOW || a-IOP_WINDOW>=IOP_WINDOW_SIZE) return false;
    const unsigned page=(a-IOP_WINDOW)>>12, slot=(a&4095)>>1;
    /* IOP CACHE.10/13 TASACCESS: the ROM temporarily sets PMAP bit
     * 21 on a mapped PBUS page when acquiring the real mailbox lock.
     * Return its previous byte and set all bits in the shared byte;
     * this interoperates atomically with the SPU's PMAP TAS command. */
    const uint32_t entry=iop_pmap[page];
    if (!write && (entry&(IOP_MAP_TAS|IOP_MAP_ACC|IOP_MAP_PBUS))==
                  (IOP_MAP_TAS|IOP_MAP_ACC|IOP_MAP_PBUS)) {
        uint32_t target;
        if (iop_pbus_translate(a,n,&target) &&
            pbus_ram_access(target,1,false,data)) {
            unsigned locked=0xffu;
            if (!pbus_ram_access(target,1,true,&locked)) return false;
            if (*data) ++iop_sem_busy;
            else ++iop_sem_acquires;
            return true;
        }
    }
    /* Native IOP initialization installs adjacent TAS and release
     * aliases sharing PFN 0. FLUSH is a strobe, not an address bit.
     * Keep this special semaphore page separate from ordinary RAM. */
    const uint32_t acquire=IOP_MAP_TAS, release=IOP_MAP_SEM_RELEASE;
    if (!write && page<255 && (iop_pmap[page]&~IOP_MAP_FLUSH)==acquire &&
        (iop_pmap[page+1]&~IOP_MAP_FLUSH)==release) {
        *data=iop_sem_page0[slot]?1u:0u;
        if (*data) ++iop_sem_busy;
        else ++iop_sem_acquires;
        iop_sem_page0[slot]=true;
        return true;
    }
    if (write && !(*data&0xffu) && page && (iop_pmap[page]&~IOP_MAP_FLUSH)==release &&
        (iop_pmap[page-1]&~IOP_MAP_FLUSH)==acquire) {
        iop_sem_page0[slot]=false;
        ++iop_sem_releases;
        return true;
    }
    return false;
}

/* IOP CPU.5 is a page-protection map, not the SPU's RAM remapper:
 * U021K2 stores CPUDATA[15:8], selected by VA[19:12]. On direct CPU
 * accesses the local-memory address mux keeps 68KADDR[19:1].
 * The actual protection/error PAL is not inferred from the data RAM. */
enum { IOP_IMAP=0xff8000, IOP_IMAP_SIZE=0x200, IOP_IMAPCR=0xffb819 };
static uint8_t iop_imap[256],iop_imapcr;
static unsigned iop_imap_writes;

static bool iop_imap_access(unsigned a,unsigned n,bool write,unsigned *data) {
    if ((a==IOP_IMAPCR && n==1) || (a==IOP_IMAPCR-1 && n==2)) {
        if (write) iop_imapcr=(uint8_t)(*data&15);
        else *data=iop_imapcr;
        return true;
    }
    if (a<IOP_IMAP || a-IOP_IMAP>=IOP_IMAP_SIZE ||
        !(n==1 || (n==2 && !(a&1)))) return false;
    const unsigned i=(a-IOP_IMAP)>>1;
    if (a&1) {
        /* No lower-byte storage on CPU.5. */
        if (!write) *data=0;
        return true;
    }
    if (write) {
        iop_imap[i]=(uint8_t)(*data>>(n==2?8:0));
        if (++iop_imap_writes<=3)
            fprintf(stderr,"IOP IMAP[%u]=%02x\n",i,(unsigned)iop_imap[i]);
    } else *data=(unsigned)iop_imap[i]<<(n==2?8:0);
    return true;
}

static bool iop_parity_irq_ready(void) {
    return (iop_ier&IOP_PARITY_BIT) && iop_parity_pending && !iop_parity_delivered;
}
static void iop_ram_parity_check(unsigned offset,unsigned n) {
    if (!iop_ram_has_bad_parity(offset,n)) return;
    if (!iop_parity_pending) iop_parity_delivered=false;
    iop_parity_pending=true;
    /* Musashi services IRQs at slice entry, so end this slice as soon as
     * an enabled parity interrupt is asserted. Do not execute another
     * guest instruction which could mask the interrupt before delivery. */
    if (iop_parity_irq_ready()) m68k_end_timeslice();
}
static bool iop_line_irq_ready(void) {
    return (iop_ier&LINECLK_BIT) && iop_lineclk_pending && !iop_line_delivered;
}
static unsigned iop_pbus_irq_ready(void) {
    return iop_pbus_pending&iop_ier2&~iop_pbus_delivered;
}
/* IOP CPU.10 U032T8 selects vector BB for PBIACK at PBUS IPL. */
static bool iop_tx_ack_irq_ready(void) {
    return iop_tx_ack && !iop_tx_ack_delivered && (iop_ier&PBUS_TX_ACK);
}
static int iop_int_ack(int level) {
    if (level==IOP_PARITY_IPL && iop_parity_irq_ready()) {
        iop_parity_delivered=true;
        m68k_set_irq(0);
        return IOP_PARITY_VECTOR;
    }
    if (level==IOP_LINE_IPL && iop_line_irq_ready()) {
        iop_line_delivered=true;
        ++iop_line_irqs;
        m68k_set_irq(0);
        return LINECLK_VECTOR;
    }
    if (level==IOP_PBUS_IPL) {
        /* CPU.10 U032T8 selects ACK vector before group encoder when ACK asserted. */
        if (iop_tx_ack_irq_ready()) {
            iop_tx_ack_delivered=true;
            m68k_set_irq(0);
            m68k_end_timeslice();
            return 0xbb;
        }
        const unsigned ready=iop_pbus_irq_ready();
        for (unsigned group=0;group<4;++group) if (ready&(1u<<group)) {
            iop_pbus_delivered|=(uint8_t)(1u<<group);
            ++iop_pbus_irqs;
            m68k_set_irq(0);
            m68k_end_timeslice();
            return IOP_PBUS_VECTOR0-(int)group;
        }

    }
    if (level==IOP_MULTIBUS_IPL) {
        const int vector=multibus_vector(true);
        if (vector>=0) {
            m68k_set_irq(0);
            return vector;
        }
    }
    return M68K_INT_ACK_SPURIOUS;
}
static bool iop_allocate_contexts(void) {
    if (iop_m68k_ctx) return true;
    const unsigned size=m68k_context_size();
    spu_m68k_ctx=malloc(size);
    iop_m68k_ctx=calloc(1,size);
    if (!spu_m68k_ctx || !iop_m68k_ctx) {
        free(spu_m68k_ctx); free(iop_m68k_ctx);
        spu_m68k_ctx=iop_m68k_ctx=NULL;
        return false;
    }
    return true;
}
static bool iop_start(uint32_t entry) {
    if (iop_eprom_present || iop_m68k_ctx || entry>=sizeof ccu.ram-1 ||
        (entry&1) || !iop_allocate_contexts()) return false;
    m68k_get_context(spu_m68k_ctx);
    m68k_set_context(iop_m68k_ctx);
    on_iop_bus=true;
    iop_running=true;
    iop_lineclk_pending=false;
    iop_mbdr=0; /* CPU.8: RESET* clears the F194. */
    /* Seed only the original direct-boot low shared window. The
     * board ROM would ordinarily establish its initial PMAP state. */
    for (unsigned i=0;i<16;++i) iop_pmap[i]=IOP_MAP_ACC|IOP_MAP_PBUS|i;
    m68k_init();
    m68k_set_cpu_type(M68K_CPU_TYPE_68000);
    m68k_set_int_ack_callback(iop_int_ack);
    m68k_set_fc_callback(iop_set_fc);
    iop_fc=6;
    m68k_pulse_reset();
    /* Direct bootstrap: the actual IOP ROM has not been run. The SPU
     * request supplies PC; use a private supervisor stack until the
     * startup code establishes the kernel's own SP. */
    m68k_set_reg(M68K_REG_SP,sizeof ccu.ram-4u);
    m68k_set_reg(M68K_REG_PC,entry);
    m68k_get_context(iop_m68k_ctx);
    on_iop_bus=false;
    m68k_set_context(spu_m68k_ctx);
    fprintf(stderr,"IOP 68000 start: PC=%06x SR=2700 (direct bootstrap)\n",entry);
    return true;
}
static void iop_diag_reset_pulse(void) {
    if (!iop_eprom_present) return;
    /* IOP ring 31, active-low reset bit 51. The scan write latches it,
     * and a subsequent board clock pulses it into the real reset path. */
    const bool held=(iop_scan_frame[9]&8u)==0;
    if (held==iop_reset_held) return;
    iop_reset_held=held;
    if (held) { iop_reset_pending=false; iop_running=false; }
    else iop_reset_pending=true;
}
static bool iop_start_eprom(void) {
    if (!iop_allocate_contexts()) return false;
    iop_ier=iop_ier2=iop_imapcr=iop_trr=iop_dcr=iop_mbdr=0;
    iop_pbus_pending=iop_pbus_delivered=iop_tx_vector=0;
    iop_tx_ack=iop_tx_ack_delivered=false;
    iop_parity_pending=iop_parity_delivered=false;
    iop_lineclk_pending=iop_line_delivered=iop_tx_request=false;
    iop_mb_fault.pending=false;
    m68k_get_context(spu_m68k_ctx);
    m68k_set_context(iop_m68k_ctx);
    on_iop_bus=iop_running=true;
    m68k_init();
    m68k_set_cpu_type(M68K_CPU_TYPE_68000);
    m68k_set_int_ack_callback(iop_int_ack);
    m68k_set_fc_callback(iop_set_fc);
    iop_fc=6;
    m68k_pulse_reset();
    fprintf(stderr,"IOP 68000 EPROM reset PC=%06x SSP=%06x\n",
            m68k_get_reg(NULL,M68K_REG_PC),m68k_get_reg(NULL,M68K_REG_SP));
    m68k_get_context(iop_m68k_ctx);
    on_iop_bus=false;
    m68k_set_context(spu_m68k_ctx);
    return true;
}
static void iop_sample_run_led(void) {
    /* Early IOP CPU drawing p3: 150-100 RUN through U055P2 follows
     * the 68000 external HALT output, not the software STOP state.
     * With the bootstrap model, state before context/reset is unknown.
     * The separate diagnostic TRR indicators are not this signal. */
    iop_run_led.valid=iop_m68k_ctx!=NULL || iop_reset_held;
    iop_run_led.lights=iop_running && !iop_reset_held && !iop_reset_pending &&
        iop_m68k_ctx && !m68k_context_halted(iop_m68k_ctx) ? 2u : 0u;
}
static void iop_tick(void) {
    if (iop_reset_pending && !iop_reset_held) {
        iop_reset_pending=false;
        if (!iop_start_eprom()) {
            fputs("could not initialize IOP EPROM CPU context\n",stderr);
            failed=true;
            return;
        }
    }
    /* IOP.6 and SPU.2 DIAG.2: CC7 GPHASE comes from CGR bit 15;
     * the independent MPHASE still shifts the scan latch. */
    /* SPU DIAG.2 U082M6/ U167X9: GPHASE requires RUN before CGR. */
    /* DIAG.4 decodes DCR[3:1]=110 as SCAN; DIAG.2 SCANHOLD stops GPHASE independently of MPHASE. */
    if (!iop_running || iop_reset_held || !c1_run || !(cgr&IOP_SCAN_SLOT) || (dcr&0x0e)==0x0c) return;
    m68k_get_context(spu_m68k_ctx);
    m68k_set_context(iop_m68k_ctx);
    on_iop_bus=true;
    m68k_set_irq(iop_parity_irq_ready()?IOP_PARITY_IPL:
                  iop_line_irq_ready()?IOP_LINE_IPL:(iop_pbus_irq_ready()||iop_tx_ack_irq_ready())?IOP_PBUS_IPL:
                multibus_vector(false)>=0?IOP_MULTIBUS_IPL:0);
    const int elapsed=m68k_execute(1000);
    if (elapsed>0) multibus_tick((unsigned)elapsed);
    if (iop_mb_fault.pending && iop_running) iop_multibus_timeout();
    m68k_get_context(iop_m68k_ctx);
    on_iop_bus=false;
    m68k_set_context(spu_m68k_ctx);
}

static void iop_send_pbus(void) {
    /* Archive SPU inbound descriptor at physical 0xf40, byte +5:
     * 0x0b, which the SPU takes at vector BC. Queue unit 8 is not
     * encoded in this doorbell byte. */
    /* CPU.9 receives the shared PBUS vector even when this board was
     * the transmitter. There is no separate software loopback route. */
    const uint8_t own_mask=iop_pbus_receive_mask(iop_tx_vector);
    if (own_mask) {
        iop_receive_pbus(own_mask);
        iop_tx_request=false;
        iop_tx_ack=true; iop_tx_ack_delivered=false;
    }
    if (iop_tx_vector>=8 && iop_tx_vector<=9) {
        spu_direct_irq_pending|=1u<<iop_tx_vector;
        iop_tx_request=false; iop_tx_ack=true; iop_tx_ack_delivered=false;
    } else if (jp_kernel_started && iop_tx_vector<8) {
        jp_receive_device(iop_tx_vector);
        iop_tx_request=false;
        iop_tx_ack=true; iop_tx_ack_delivered=false;
    } else if (iop_tx_vector==0x0au && !jp_console_pending) {
        iop_tx_request=false;
        iop_tx_ack=true; iop_tx_ack_delivered=false;
        jp_console_pending=true;
    } else if (iop_tx_vector==0x0bu && !ccu_rx_pending) {
        iop_tx_request=false;
        iop_tx_ack=true; iop_tx_ack_delivered=false;
        ccu_rx_pending=true;
        ++iop_to_spu_irqs;
    }
    /* A real PBUS ACK/group line can interrupt at the next instruction,
     * not after an arbitrary 1000-cycle execution quantum. */
    if (iop_tx_ack_irq_ready() || iop_pbus_irq_ready()) m68k_end_timeslice();
}

static bool iop_memory(unsigned a,unsigned n,bool write,unsigned *data) {
    if (!iop_running) return false;
    a&=0xffffffu;
    /* IOP CPU.4/CPU.7: MAPENABLE=0 overlays low 16 KiB with two
     * interleaved EPROMs on reads; writes still go to underlying RAM. */
    if (iop_eprom_present && !(iop_imapcr&1u) && !write &&
        a<IOP_EPROM_SIZE && n<=IOP_EPROM_SIZE-a) {
        *data=0;
        for (unsigned j=0;j<n;++j) *data=(*data<<8)|iop_eprom[a+j];
        return true;
    }
    if (iop_pmap_access(a,n,write,data) || iop_imap_access(a,n,write,data) ||
        iop_cache_control_access(a,n,write,data) ||
        iop_semaphore_access(a,n,write,data)) return true;
    uint32_t target;
    if (iop_pbus_translate(a,n,&target) &&
        iop_mapped_pbus_access(a-IOP_WINDOW,target,n,write,data)) {
        if (write) ++iop_pbus_writes;
        else {
            if (!iop_pbus_reads)
                fprintf(stderr,"IOP PBUS first read: VA=%06x target=%08x data=%04x\n",
                        a,target,*data);
            ++iop_pbus_reads;
        }
        return true;
    }
    if (a>=IOP_WINDOW && a-IOP_WINDOW<IOP_WINDOW_SIZE) {
        uint8_t *local=iop_pmap_local(a-IOP_WINDOW,n);
        if (local) {
            unsigned readback=0;
            for (unsigned j=0;j<n;++j) {
                if (write) local[j]=(uint8_t)(*data>>(8*(n-1-j)));
                else readback=(readback<<8)|local[j];
            }
            if (!write) {
                *data=readback;
                iop_ram_parity_check((unsigned)(local-ccu.ram),n);
            } else iop_ram_mark_parity((unsigned)(local-ccu.ram),n,(iop_imapcr&4u)!=0);
            return true;
        }
    }
    /* CPU diagnostics addressing the four 1 MiB Multibus channels
     * use channel-specific page-permission bits, independently of
     * the 68000 ACC bit. CPU.2 MBCSEL and CACHE.10 PMAP. */
    if (a>=0x800000u && a<0xc00000u) {
        const unsigned channel=(a-0x800000u)>>20;
        const unsigned offset=a&0xfffffu;
        const uint32_t entry=iop_pmap[offset>>12];
        if ((entry&(UINT32_C(0x01000000)<<channel)) && n<=4096u-(offset&4095u)) {
            if (entry&IOP_MAP_PBUS) {
                const uint32_t target=((entry&IOP_PFN_MASK)<<12)|(offset&4095u);
                if (iop_mapped_pbus_access(offset,target,n,write,data)) return true;
            } else {
                uint8_t *local=iop_pmap_local_base(offset,n);
                if (local) {
                    unsigned value=0;
                    for(unsigned j=0;j<n;++j) {
                        if(write) local[j]=(uint8_t)(*data>>(8u*(n-j-1u)));
                        else value=(value<<8)|local[j];
                    }
                    if(write) iop_ram_mark_parity((unsigned)(local-ccu.ram),n,false);
                    else *data=value;
                    return true;
                }
            }
        }
        return iop_multibus_missing(a,write,data);
    }
    if (iop_irq_enable_access(a,n,write,data) || iop_irq_status_access(a,n,write,data)) return true;
    /* IOP.2 CPU.2 MISC2SEL and IOP.5 CACHE.18 RDLOG2..7.
     * Six read-only words. Existing model has no cache fault log bits;
     * expose reset/no-fault value until a real cache-error model is added.
     * Do not turn arbitrary unmapped reads/writes into successful cycles. */
    if (!write && a>=0xffb824 && a+n<=0xffb830 &&
        (n==1 || (n==2 && !(a&1)))) {
        *data=0;
        return true;
    }
    /* CPU.8: DCR is the two parallel-load F194s, visible on D7..D0.
     * ROM tests bit 6 to permit a diagnostic override; reset leaves it 0.
     * Error injection and ERR-to-SPU side effects are not yet modeled. */
    if ((a==0xffb863 && n==1) || (a==0xffb862 && n==2)) {
        if (write) iop_dcr=(uint8_t)*data;
        else *data=iop_dcr;
        return true;
    }
    /* CPU.9: writes populate the four-group PBUS vector routing SRAM.
     * The chip's outputs drive receive logic, not the CPU data bus;
     * no software-visible readback is assumed. */
    if (write && a>=IOP_PBUS_INPBUF && a-IOP_PBUS_INPBUF<IOP_PBUS_INPBUF_SIZE &&
        (n==1 || (n==2 && !(a&1)))) {
        if (n==2 || (a&1)) iop_pbus_inpbuf[(a-IOP_PBUS_INPBUF)>>1]=(uint8_t)(*data&15u);
        return true;
    }
    if (iop_multibus_access(a,n,write,data)) return true;
    /* IOP CPU.2/CPU.9 and native IOPutil pis/pic. The IOP transmitter
     * registers use the same byte lanes as the SPU, but not its latch
     * state or the SPU-to-CCU ROM service. A routed vector acknowledges
     * transmission, not completion of any software command. */
    if (a==PBUS_TX_REQ && (n==1 || n==2)) {
        if (write) {
            iop_tx_request=(*data&(n==1?0x80u:0x8000u))!=0;
            if (n==2) {
                iop_tx_vector=(uint8_t)*data;
                iop_send_pbus();
            }
            fprintf(stderr,"IOP PBUS TX request=%u vector=%02x\n",
                    (unsigned)iop_tx_request,(unsigned)iop_tx_vector);
        } else *data=iop_tx_request ? (n==1?1u:0x100u) : 0;
        return true;
    }
    if (a==PBUS_TX_VECT && n==1 && write) {
        iop_tx_vector=(uint8_t)*data;
        iop_tx_request=true; /* WRPBVECT is also an input to the TX PAL. */
        iop_send_pbus();
        fprintf(stderr,"IOP PBUS TX vector=%02x\n",(unsigned)iop_tx_vector);
        return true;
    }
    /* Native IOPutil's "trr" uses byte 0xffb85b; CPU.8 shows the
     * independent low-nibble LED latch and RDTRR* readback. */
    if ((a==0xffb85b && n==1) || (a==0xffb85a && n==2)) {
        if (write) {
            iop_trr=(uint8_t)(*data&15);
            fprintf(stderr,"IOP TRR=%x\n",(unsigned)iop_trr);
        } else *data=iop_trr;
        return true;
    }
    /* IOP CPU.8, U032T4: parallel load and non-inverting readback of
     * D3..D0. Model the latch, not the downstream Multibus devices. */
    if ((a==0xffb861 && n==1) || (a==0xffb860 && n==2)) {
        if (write) {
            iop_mbdr=(uint8_t)(*data&15u);
            fprintf(stderr,"IOP MBDR=%x\n",(unsigned)iop_mbdr);
        } else *data=iop_mbdr;
        return true;
    }
    /* IOP CPU.2/CPU.8: RDBPSLOTID drives the four low data bits.
     * Archive IOP is PBUS unit 7 (not the chassis card ordinal). */
    if (!write && ((a==0xffb86a && n==2) || (a==0xffb86b && n==1))) {
        *data=7;
        return true;
    }
    if (a<sizeof ccu.ram && n<=sizeof ccu.ram-a) {
        /* CPU.5: 256-entry protection map, one 4 KiB page per high
         * nibble. V=bit7, user R/W/X=bits6/5/4. The supervisor uses
         * valid pages without user access restrictions. */
        if (iop_imapcr&1u) {
            const unsigned flags=iop_imap[a>>12];
            unsigned need=0x80u;
            if (!(iop_fc&4u)) need|=(iop_fc==2u?0x10u:write?0x20u:0x40u);
            if ((flags&need)!=need)
                return iop_multibus_missing(a,write,data);
        }
        unsigned result=0;
        for (unsigned i=0;i<n;++i) {
            if (write) ccu.ram[a+i]=(uint8_t)(*data>>(8u*(n-i-1)));
            else result=result<<8|ccu.ram[a+i];
        }
        if (!write) {
            *data=result;
            iop_ram_parity_check(a,n);
        } else {
            ++iop_private_writes;
            iop_ram_mark_parity(a,n,(iop_imapcr&4u)!=0);
        }
        return true;
    }
    /* The IOP ROM probes local memory in 128 KiB increments. Unpopulated
     * local RAM responds with the 68000 bus-error mechanism, not halt.
     * Its vector 2 handler uses D7 to distinguish this expected probe. */
    if (a>=sizeof ccu.ram && a<0x400000u)
        return iop_multibus_missing(a,write,data);
    fprintf(stderr,"IOP 68000 stopped: unmapped %s%u at %06x PC=%06x SP=%06x data=%08x\n",
            write?"write":"read",n*8,a,m68k_get_reg(NULL,M68K_REG_PPC),
            m68k_get_reg(NULL,M68K_REG_SP),write?*data:0);
    iop_running=false;
    m68k_end_timeslice();
    return false;
}

static unsigned selected_read(unsigned a,unsigned n) {
    if (!on_iop_bus) return read_bus(a,n);
    unsigned d=0;
    iop_memory(a,n,false,&d);
    return d;
}
static void selected_write(unsigned a,unsigned v,unsigned n) {
    if (!on_iop_bus) write_bus(a,v,n);
    else iop_memory(a,n,true,&v);
}
unsigned m68k_read_memory_8(unsigned a) { return selected_read(a,1); }
unsigned m68k_read_memory_16(unsigned a) { return selected_read(a,2); }
unsigned m68k_read_memory_32(unsigned a) {
    unsigned hi = selected_read(a,2);
    return (hi<<16) | selected_read(a+2,2);
}
void m68k_write_memory_8(unsigned a,unsigned v) { selected_write(a,v,1); }
void m68k_write_memory_16(unsigned a,unsigned v) { selected_write(a,v,2); }
void m68k_write_memory_32(unsigned a,unsigned v) { selected_write(a,v>>16,2); selected_write(a+2,v,2); }

static void inject_probe_bus_error(void) {
    unsigned sp=m68k_get_reg(NULL,M68K_REG_SP);
    unsigned sr=probe_fault.sr;
    unsigned handler=m68k_read_memory_32(8);
    probe_fault.pending=false;
    if ((sr & 0x2000)==0 || sp<14 || sp>RAM_SIZE || (sp&1) ||
        handler<8 || handler>=RAM_SIZE || (handler&1)) {
        fault("unsupported probe fault context",RAM_SIZE,16);
        return;
    }
    sp-=14;
    m68k_write_memory_16(sp,0x1d);  /* read, data cycle, supervisor data */
    m68k_write_memory_32(sp+2,RAM_SIZE);
    m68k_write_memory_16(sp+6,0x4a50);
    m68k_write_memory_16(sp+8,sr);
    m68k_write_memory_32(sp+10,probe_fault.pc);
    m68k_set_reg(M68K_REG_SP,sp);
    m68k_set_reg(M68K_REG_SR,(sr|0x2000)&0x7fff);
    m68k_set_reg(M68K_REG_PC,handler);
    fprintf(stderr,"SPU RAM sizing BERR at %06x -> vector 2 at %06x\n",RAM_SIZE,handler);
}

static void inject_pbus_bus_error(void) {
    const unsigned pc=m68k_get_reg(NULL,M68K_REG_PC);
    const unsigned sr=m68k_get_reg(NULL,M68K_REG_SR);
    const unsigned ir=m68k_get_reg(NULL,M68K_REG_IR);
    const unsigned usp=m68k_get_reg(NULL,M68K_REG_USP);
    const unsigned isp=m68k_get_reg(NULL,M68K_REG_ISP);
    pbus_berr_pending=false;
    if (isp<14 || (isp&1u)) {
        fault("unsupported PBUS fault stack",pbus_fault_va,16);
        return;
    }
    m68k_set_reg(M68K_REG_SR,(sr|0x2000u)&0x7fffu);
    m68k_set_reg(M68K_REG_USP,usp);
    const unsigned sp=isp-14u;
    const unsigned handler=m68k_read_memory_32(8);
    m68k_write_memory_16(sp,((sr&0x2000u)?0x0du:0x09u)|(pbus_berr_read?0x10u:0));
    m68k_write_memory_32(sp+2,pbus_fault_va);
    m68k_write_memory_16(sp+6,ir);
    m68k_write_memory_16(sp+8,sr);
    m68k_write_memory_32(sp+10,pc);
    m68k_set_reg(M68K_REG_SP,sp);
    m68k_set_reg(M68K_REG_PC,handler);
}
static void inject_user_stack_bus_error(void) {
    const unsigned usp=m68k_get_reg(NULL,M68K_REG_USP);
    const unsigned isp=m68k_get_reg(NULL,M68K_REG_ISP);
    const unsigned sr=spu_stack_fault.sr;
    spu_stack_fault.pending=false;
    if (isp<14 || (isp&1)) {
        fault("unsupported SPU fault stack",spu_stack_fault.address,16);
        return;
    }
    m68k_set_reg(M68K_REG_SR,(sr|0x2000)&0x7fff);
    m68k_set_reg(M68K_REG_USP,usp);
    unsigned handler=m68k_read_memory_32(8),sp=isp-14;
    if (!handler || (handler&1)) {
        fault("invalid SPU vector 2",spu_stack_fault.address,16);
        return;
    }
    m68k_write_memory_16(sp,0x19); /* read, data cycle, user data */
    m68k_write_memory_32(sp+2,spu_stack_fault.address);
    m68k_write_memory_16(sp+6,spu_stack_fault.ir);
    m68k_write_memory_16(sp+8,sr);
    m68k_write_memory_32(sp+10,spu_stack_fault.pc);
    m68k_set_reg(M68K_REG_SP,sp);
    m68k_set_reg(M68K_REG_PC,handler);
    fprintf(stderr,"SPU stack BERR at %06x PC=%06x -> vector 2 at %06x\n",
            spu_stack_fault.address,spu_stack_fault.pc,handler);
}

static bool iop_eprom_load(const char *even,const char *odd) {
    if (!even && !odd) return true;
    if (!even || !odd || !boot_block || !archive_scan_profile) {
        fputs("IOP EPROMs require both lane images and an archive scan profile\n",stderr);
        return false;
    }
    const char *path[2]={even,odd};
    uint8_t lane[IOP_EPROM_LANE_SIZE];
    for (unsigned side=0;side<2;++side) {
        FILE *f=fopen(path[side],"rb");
        if (!f) { perror(path[side]); return false; }
        bool ok=fread(lane,1,sizeof lane,f)==sizeof lane && fgetc(f)==EOF && !ferror(f);
        fclose(f);
        if (!ok) {
            fprintf(stderr,"IOP EPROM %s lane must be exactly %zu bytes\n",
                    side?"odd":"even",sizeof lane);
            return false;
        }
        for (unsigned j=0;j<sizeof lane;++j) iop_eprom[2*j+side]=lane[j];
    }
    iop_eprom_present=iop_reset_pending=true;
    iop_scan_frame[9]|=8u;
    return true;
}
int main(int argc,char **argv) {
    boot_block = (argc >= 3 && argc <= 6) && !strcmp(argv[1],"--boot-block");
    if (argc != 2 && argc != 3 && !(boot_block && argc >= 4)) {
        fprintf(stderr,"usage: %s synthetic-rom.bin [test-local-base] | --boot-block extracted-copy.bin [cop-words.bin [spu-disk.img [first-lba]]]\n",argv[0]); return 2;
    }
    if (boot_block) {
        local_base=0xffb800;
        console_script=(const unsigned char *)getenv("SPU_CONSOLE_INPUT");
        const char *profile=getenv("SPU_CPU_ID");
        if (profile) {
            char *end;
            unsigned long word=strtoul(profile,&end,0);
            if (end==profile || *end || word>0xffffu) {
                fputs("invalid SPU_CPU_ID; expected a 16-bit class/serial word\n",stderr);
                return 2;
            }
            cpu_id=(uint16_t)word;
        }
    } else if (argc == 3) {
        char *end;
        unsigned long parsed = strtoul(argv[2],&end,0);
        if (end == argv[2] || *end || parsed>0xffffff ||
            spu_decode_loc0(parsed,parsed,true,false)!=CONSOLE) {
            fprintf(stderr,"invalid local I/O test window\n"); return 2;
        }
        local_base = parsed;
    }
    FILE *f=fopen(argv[boot_block?2:1],"rb");
    if (!f) { perror(argv[boot_block?2:1]); return 2; }
    size_t n=fread(boot_block?ram:rom,1,boot_block?sizeof ram:sizeof rom,f);
    bool invalid = n<8 || fgetc(f) != EOF || ferror(f);
    fclose(f);
    const char *cold=getenv("C1_SPU_COLD_ROM");
    if (boot_block && cold && *cold) {
        f=fopen(cold,"rb");
        if (!f) { perror(cold); return 2; }
        bool ok=fread(rom,1,COLD_ROM_SIZE,f)==COLD_ROM_SIZE && fgetc(f)==EOF && !ferror(f);
        fclose(f);
        if (!ok) { fprintf(stderr,"SPU cold ROM must contain exactly 32768 bytes\n"); return 2; }
        memset(ram,0,sizeof ram);
        cold_front_rom=cold_rom_running=true;
        const char *switch_mode=getenv("C1_SPU_KEYSWITCH");
        if(switch_mode && !strcmp(switch_mode,"secure"))cold_switch=0;
        else if(switch_mode && strcmp(switch_mode,"local")) {
            fprintf(stderr,"invalid C1_SPU_KEYSWITCH; expected local or secure\n"); return 2;
        }
    }
    if (invalid) { fprintf(stderr,"bad initial image size\n"); return 2; }
    if (boot_block && argc>=4) {
        uint8_t seed[32];
        f=fopen(argv[3],"rb");
        if (!f) { perror(argv[3]); return 2; }
        bool ok=fread(seed,1,sizeof seed,f)==sizeof seed && fgetc(f)==EOF && !ferror(f);
        fclose(f);
        if (!ok) { fprintf(stderr,"COP seed must contain exactly 16 big-endian words\n"); return 2; }
        for (unsigned i=0;i<16;++i) local_cop.words[i]=((uint16_t)seed[2*i]<<8)|seed[2*i+1];
        cop_present=true;
    }
    const char *scan_profile=getenv("SPU_SCAN_PROFILE");
    if (boot_block && scan_profile) {
        const bool xp_ieee=!strcmp(scan_profile,"xp-ieee");
        if (!xp_ieee && strcmp(scan_profile,"archive")) {
            fputs("invalid SPU_SCAN_PROFILE; expected archive or xp-ieee\n",stderr);
            return 2;
        }
        archive_scan_profile=true;
        setup_archive_scan_profile(xp_ieee);
    }
    if (boot_block && argc==6) {
        char *end;
        unsigned long parsed=strtoul(argv[5],&end,0);
        if (end==argv[5] || *end || parsed>0x1fffff) {
            fprintf(stderr,"invalid disk first LBA\n"); return 2;
        }
        disk_bus.disk_base=parsed;
    }
    if (boot_block && argc>=5) {
        disk_bus.disk=fopen(argv[4],"rb");
        if (!disk_bus.disk) { perror(argv[4]); return 2; }
        if (archive_scan_profile) ipu_decode_rom=load_archive_ipu_rom(disk_bus.disk);
    }
    const char *overlay_requested=getenv("SPU_SASI_OVERLAY");
    if (disk_bus.disk && overlay_requested && !strcmp(overlay_requested,"1")) {
        disk_bus.overlay=tmpfile();
        if (!disk_bus.overlay) { perror("disposable SASI overlay"); fclose(disk_bus.disk); return 2; }
    }
    if (!iop_eprom_load(getenv("SPU_IOP_ROM_EVEN"),getenv("SPU_IOP_ROM_ODD"))) return 2;
    if (!xy_media_open(0,getenv("C1_DA0")) || !xy_media_open(1,getenv("C1_DA1"))) return 2;
    m68k_init();
    m68k_set_cpu_type(M68K_CPU_TYPE_68000);
    m68k_set_int_ack_callback(ack_irq);
    m68k_set_fc_callback(cold_set_fc);
    m68k_pulse_reset();
    fprintf(stderr,"reset PC=%06x SSP=%06x\n",
            m68k_get_reg(NULL,M68K_REG_PC),m68k_get_reg(NULL,M68K_REG_SP));
    unsigned slices = boot_block ?
        (disk_bus.disk ? (archive_scan_profile ? 4000000 : 500000) : 25000) : 100;
    const char *slice_text=getenv("C1_SLICE_BUDGET");
    if (slice_text && *slice_text) {
        char *end=NULL;
        unsigned long num=strtoul(slice_text,&end,10);
        if (!num || num>500000000ul || *end) return 2;
        slices=(unsigned)num;
    }
    trace_diag_mailbox=getenv("C1_DIAG_MAILBOX")!=NULL;
    const char *timed_diag=getenv("C1_DIAG_TIMED");
    jp_diag_timed=timed_diag && !strcmp(timed_diag,"1");
    const char *trace_range=getenv("C1_DIAG_TRACE_RANGE");
    if (trace_range) {
        unsigned first,last;
        char extra;
        if (sscanf(trace_range,"%x:%x%c",&first,&last,&extra)!=2 || first>last) return 2;
        jp_trace_first=first;
        jp_trace_last=last;
        trace_jp_range=true;
    }
    const char *trace_pbus=getenv("C1_DIAG_TRACE_PBUS");
    if (trace_pbus) {
        unsigned first,last;
        char extra;
        if (sscanf(trace_pbus,"%x:%x%c",&first,&last,&extra)!=2 || first>last) return 2;
        pbus_trace_lo=first;
        pbus_trace_hi=last;
        trace_pbus_writes=true;
    }
    const char *diag_quantum=getenv("C1_DIAG_QUANTUM");
    if (diag_quantum && *diag_quantum) {
        char *end=NULL;
        unsigned long num=strtoul(diag_quantum,&end,10);
        if (!num || num>131072ul || *end) return 2;
        jp_diag_quantum=(unsigned)num;
    }
    const char *live=getenv("SPU_CONSOLE_LIVE");
    console_live=boot_block && live && !strcmp(live,"1");
    if (console_live) {
        int flags=fcntl(STDIN_FILENO,F_GETFL);
        if (console_script || flags<0 || fcntl(STDIN_FILENO,F_SETFL,flags|O_NONBLOCK)<0)
            return 2;
        web_state=getenv("SPU_WEB_STATE");
        if (web_state && snprintf(web_state_tmp,sizeof web_state_tmp,"%s.tmp",web_state)>=(int)sizeof web_state_tmp)
            return 2;
        if (!slice_text) slices=500000000;
    }
    setvbuf(stdout,NULL,console_live?_IONBF:_IOLBF,0);
    const char *realtime=getenv("C1_WEB_REALTIME");
    if (console_live && realtime && !strcmp(realtime,"1")) {
        web_clock_origin=web_monotonic_ns();
        web_clock_cycles=spu_cycle_counter;
        web_clock_paced=web_clock_origin!=0;
    }
    for (unsigned i=0; i<slices && !failed && !halted && !console_live_eof; ++i) {
        const bool shared_before=jp_diag_timed && jp_diag_mode && jp_active;
        int elapsed=m68k_execute(shared_before?TIMED_SPU_SLICE:1000);
        if(boot_block && elapsed>0) {
            spu_cycle_counter+=(unsigned)elapsed;
            web_clock_tick();
            if (jp.clock_runs && !jp_diag_mode) {
                jp_clock_phase+=(unsigned)elapsed;
                jp_timer_advance(&jp,jp_clock_phase/8u);
                jp_clock_phase%=8u;
            }
            const bool shared_now=jp_diag_timed && jp_diag_mode && jp_active;
            if (shared_now) {
                /* Do not give the JP credit for a pre-start SPU slice. */
                if (shared_before) jp_diag_credit+=elapsed*SPU_TIME_UNITS;
                advance_lineclk((unsigned)elapsed);
                jp_tick();
            } else jp_tick();
            ccu_tick();
            iop_tick();
            if (!shared_now)
                advance_lineclk((unsigned)elapsed);
            console_script_tick((unsigned)elapsed);
            console_live_tick((unsigned)elapsed);
            if (web_state && (web_divider&8191u)==1) iop_sample_run_led();
            if (web_state && (web_divider&8191u)==1 &&
                (web_mode!=web_previous_mode || diag_led_latch!=web_previous_diag || web_leds_changed())) {
                FILE *state=fopen(web_state_tmp,"w");
                if (state) {
                    const char *mode=web_mode==2?"unix":web_mode==1?"spu":"starting";
                    fprintf(state,"{\"mode\":\"%s\",\"spuDiagnosticLatch\":%u,\"boardLeds\":{",mode,(unsigned)diag_led_latch);
                    web_write_leds(state);
                    fputs("}}\n",state);
                    if (fclose(state)==0 && rename(web_state_tmp,web_state)==0) {
                        web_previous_mode=web_mode;
                        web_previous_diag=diag_led_latch;
                        for (unsigned i=0;i<WEB_LAMPS_COUNT;i++)
                            web_lamps[i].last=web_encode_leds(web_lamps[i].leds);
                    }
                }
            }
            if (cold_front_rom && cold_local_parity_pending && cold_local_parity_irq && !cold_local_parity_delivered &&
                (irq_shadow[0]&MEMPAR_BIT)) m68k_set_irq(MEMPAR_IPL);
            else if (ccu_irq_pending())
                m68k_set_irq(CCU_IPL);
            else if (jp_console_irq_ready())
                m68k_set_irq(JP_IPL);
            else if (spu_direct_irq_ready() || jp_diag_irq_ready() || jp_irq_pending())
                m68k_set_irq(JP_IPL);
            else if (console_rx_irq_pending())
                m68k_set_irq(CON_RX_IPL);
            else if (console_tx_irq_pending())
                m68k_set_irq(CON_TX_IPL);
            else if (cold_remote_rx_irq_pending() || cold_remote_tx_irq_pending())
                m68k_set_irq(CON_RX_IPL);
            else if(cold_floppy_irq_pending())m68k_set_irq(SASI_IPL);
            else if ((irq_shadow[0]&SASI_IRQ_BIT) && sasi_command_irq_pending())
                m68k_set_irq(SASI_IPL);
            else if (lineclk_pending && !lineclk_delivered && (irq_shadow[0]&LINECLK_BIT))
                m68k_set_irq(LINECLK_IPL);
            else m68k_set_irq(0);
        }
        if (pbus_berr_pending && !failed) inject_pbus_bus_error();
        if (probe_fault.pending && !failed) inject_probe_bus_error();
        if (spu_stack_fault.pending && !failed) inject_user_stack_bus_error();
    }
    /* Native shutdown */
    if (!xy_shutdown(getenv("C1_DA0_PATCH"))) failed=true;
    if (disk_bus.overlay) fclose(disk_bus.overlay);
    if (disk_bus.disk) fclose(disk_bus.disk);
    if (pbus_fill_beats)
        fprintf(stderr,"PBUS fill: %u eight-byte beats\n",pbus_fill_beats);
    if (mcu_softlog_reads || mcu_softlog_clears)
        fprintf(stderr,"MCU softlog: %u reads, %u clears\n",mcu_softlog_reads,mcu_softlog_clears);
    if (iop_m68k_ctx)
        fprintf(stderr,"IOP 68000: %u private RAM stores, saved PC=%06x\n",
                iop_private_writes,m68k_get_reg(iop_m68k_ctx,M68K_REG_PC));
    if (iop_lineclk_clears) fprintf(stderr,"IOP ISR: %u line-clock clears\n",iop_lineclk_clears);
    if (iop_m68k_ctx) fprintf(stderr,"IOP IRQ: %u line-clock, %u PBUS incoming, %u PBUS to SPU\n",
                            iop_line_irqs,iop_pbus_irqs,iop_to_spu_irqs);
    if (iop_sem_acquires || iop_sem_busy || iop_sem_releases)
        fprintf(stderr,"IOP semaphore: %u acquired, %u busy, %u released\n",
                iop_sem_acquires,iop_sem_busy,iop_sem_releases);
    if (jp_kernel_started)
        fprintf(stderr,"C1 kernel final: PC=%08x retired=%llu active=%u ION=%u ITR=%016llx mask=%016llx pending=%02x IRQs=%u\n",
                jp.pc,(unsigned long long)jp.retired,jp_active,jp.scalar_interrupts,
                (unsigned long long)jp.interval_timer,(unsigned long long)jp.interrupt_mask,
                jp_device_pending,jp_device_irqs);
    if (jp_diag_mode && getenv("C1_DIAG_TRACE"))
        fprintf(stderr,"C1 diagnostic final: PC=%08x retired=%llu active=%u; channel 9 sent=%llu acknowledged=%llu\n",
                jp.pc,(unsigned long long)jp.retired,jp_active,
                (unsigned long long)jp_diag_irq_sent,
                (unsigned long long)jp_diag_irq_acked);
    if (jp_timer_irqs) fprintf(stderr,"C1 interval timer IRQs: %u dispatched\n",jp_timer_irqs);
    if (jp_page_faults) fprintf(stderr,"C1 page faults: %u dispatched\n",jp_page_faults);
    if (jp_rm_reads || jp_rm_writes)
        fprintf(stderr,"C1 PCU R&M: %u byte reads, %u byte writes\n",jp_rm_reads,jp_rm_writes);
    if (jp_console_irqs)
        fprintf(stderr,"C1 console doorbell: %u acknowledged\n",jp_console_irqs);
    if (iop_imap_writes) fprintf(stderr,"IOP IMAP: %u protection-byte writes\n",iop_imap_writes);
    if (iop_pmap_writes) fprintf(stderr,"IOP PMAP: %u register writes, %u flush requests\n",
                                 iop_pmap_writes,iop_pmap_flushes);
    if (iop_pbus_reads || iop_pbus_writes)
        fprintf(stderr,"IOP PBUS: %u shared reads, %u shared writes\n",iop_pbus_reads,iop_pbus_writes);
    free(iop_m68k_ctx);
    free(spu_m68k_ctx);
    if (ccu.blocks || ccu_irqs) fprintf(stderr,"CCU7: %u blocks, %u bytes, %u reply IRQs acknowledged\n",ccu.blocks,ccu.bytes,ccu_irqs);
    if (jp_halt_interrupts) fprintf(stderr,"C1 JP HALT IRQ: %u acknowledged\n",jp_halt_interrupts);
    if(boot_block && lineclk_interrupts)
        fprintf(stderr,"SPU line clock: %u acknowledged interrupts\n",lineclk_interrupts);
    if (console_script_sent || con_rx_interrupts)
        fprintf(stderr,"SPU console RX: %u scripted bytes, %u acknowledged interrupts\n",
                console_script_sent,con_rx_interrupts);
    if (con_tx_interrupts)
        fprintf(stderr,"SPU console TX: %u acknowledged interrupts\n",con_tx_interrupts);
    if (failed) return 3;
    if (console_live_eof) return 0;
    if (!halted) { fprintf(stderr,"cycle budget exhausted at PC=%06x\n",m68k_get_reg(NULL,M68K_REG_PC)); return 4; }
    fprintf(stderr,"halt: %u console writes\n",transactions);
    return 0;
}
