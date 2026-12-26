#!/usr/bin/env python3
# Copyright (c) 2026 Camiel Vanderhoeven
# SPDX-License-Identifier: GPL-3.0-or-later
# Module purpose: Adapt shared core entry points and streams for host-driven
# execution.
# Structure: replace_once() checks each source substitution. The generated
# c1_start(), c1_step() and c1_put_byte() expose initialization, bounded
# stepping and serial input; state and indicator accessors serve both host
# builds.
"""Create the WASI reactor entry point from the shared C1 engine source.
The transformation fails if the retained source layout changes. It never uses the live binary.
"""
import argparse
from pathlib import Path

p = argparse.ArgumentParser()
p.add_argument("engine", type=Path)
p.add_argument("out", type=Path)
args = p.parse_args()
source = (args.engine / "spu.c").read_text(encoding="utf-8")

def replace_once(text, old, new):
    assert text.count(old) == 1, f"Unexpected source layout: {old}"
    return text.replace(old, new, 1)

source = replace_once(source, '#include <time.h>', '#include <time.h>\n#include "browser_host.h"')
source = replace_once(source, "            putchar(c);", "            c1_host_tx(c);")
source = replace_once(source, "        putchar(value & 255);", "        c1_host_tx(value & 255);")

# Tie each write stream to its own exact media base. This deliberately does
# not change browser semantics: without C1_NATIVE_PERSISTENT the helper is
# identical to a normal private sparse tmpfile.
source = replace_once(source, "disk_bus.overlay=tmpfile()", "disk_bus.overlay=c1_media_overlay(disk_bus.disk)")

# Replace only the native nonblocking stdio feed, leaving guest USART timing intact.
start = source.index("    if ((++web_divider&63u)==0 && !console_live_pending)")
end = source.index("    console_script_wait=", start)
source = source[:start] + "    ++web_divider;\n" + source[end:]

# Split the native CLI main at its initialization, periodic execution and shutdown boundaries.
head, main = source.split("int main(int argc,char **argv) {", 1)
init = main[:main.index("    const char *live=getenv")]
# Slices belong to host scheduling in a reactor. Preserve source diag options and reject invalid values.
init = init.replace("    unsigned slices = boot_block ?\n        (disk_bus.disk ? (archive_scan_profile ? 4000000 : 500000) : 25000) : 100;\n", "")
init = init.replace("        slices=(unsigned)num;\n", "")
block_start = main.index("    for (unsigned i=0; i<slices")
block_end = main.index("    /* Native shutdown */", block_start)
step = main[block_start:block_end]
step = replace_once(step, "i<slices && !failed && !halted && !console_live_eof", "i<steps && !failed && !halted")
step = replace_once(step, "        if(boot_block && elapsed>0) {\n            spu_cycle_counter+=(unsigned)elapsed;\n            web_clock_tick();", 
                    "        if(elapsed>0) spu_cycle_counter+=(unsigned)elapsed;\n        if(boot_block && elapsed>0) {")
start = step.index("            if (web_state && (web_divider&8191u)==1) iop_sample_run_led();")
end = step.index("            if (cold_front_rom && cold_local_parity_pending", start)
step = step[:start] + "            if ((web_divider&8191u)==1) iop_sample_run_led();\n" + step[end:]
step = replace_once(step, "        if (pbus_berr_pending", 
                    "        if(!boot_block && elapsed>0) console_live_tick((unsigned)elapsed);\n        if (pbus_berr_pending")
reactor = '''
/* Browser reactor entry points: retain the same device/cycle engine as native. */
static bool c1_started;
int c1_start(int argc,char **argv) {
    if(c1_started || argc<2 || !argv) return 2;
    c1_started=true;
''' + init + '''
    console_live=true;
    web_state="wasm"; /* enable the existing serial prompt observer, not native state-file output */
    return 0;
}
int c1_step(unsigned steps) {
    if(!c1_started || steps>1024) return 3;
''' + step + '''
    return failed?3:halted?1:0;
}
int c1_put_byte(int value) {
    if(!c1_started || console_live_pending || failed || halted) return 0;
    console_live_byte=(unsigned char)value;
    console_live_pending=true;
    return 1;
}
double c1_cycles(void) { return (double)spu_cycle_counter; }
unsigned c1_mode(void) { return web_mode; }
unsigned c1_latch(void) { return diag_led_latch; }
/* Separate physical IOP diagnostic LEDs reflect the IOP test-result latch. */
unsigned c1_iop_latch(void) { return iop_trr & 15u; }
unsigned c1_led_count(void) { return WEB_LAMPS_COUNT; }
const char *c1_led_key(unsigned i) { return i<WEB_LAMPS_COUNT?web_lamps[i].key:""; }
unsigned c1_led(unsigned i) {
    if(i>=WEB_LAMPS_COUNT) return 0;
    struct scan_leds *leds=web_lamps[i].leds;
    return (leds->green_only?8u:0u)|web_encode_leds(leds);
}
int c1_front_rom(void) { return cold_front_active()?1:0; }
int c1_probe_block_fixture(void) { return -1; } /* no diagnostic fixture probe in retained engine */
#ifdef C1_TEST_DEBUG
/* Test-only observations of hardware state, not guest-visible firmware
 * shortcuts. These describe the current ROM/interrupt state at a slice
 * boundary; they do not alter the emulated machine. */
unsigned c1_debug_spu_pc(void) { return m68k_get_reg(NULL,M68K_REG_PC); }
unsigned c1_debug_iop_pc(void) { return iop_m68k_ctx?m68k_get_reg(iop_m68k_ctx,M68K_REG_PC):0; }
unsigned c1_debug_spu_tx(void) { return pbus_tx_vector|((unsigned)pbus_tx_request<<8)|((unsigned)pbus_tx_ack<<9); }
unsigned c1_debug_iop_irq(void) { return iop_pbus_pending|((unsigned)iop_pbus_delivered<<8)|((unsigned)iop_running<<16)|((unsigned)iop_reset_held<<17); }
unsigned c1_debug_iop_tx(void) { return iop_tx_vector|((unsigned)iop_tx_request<<8)|((unsigned)iop_tx_ack<<9); }
unsigned c1_debug_iop_group(void) { return iop_pbus_inpbuf[0x70]|((unsigned)iop_pbus_inpbuf[0xfe]<<8); }
unsigned c1_debug_iop_scan(void) { return ((unsigned)iop_scan_frame[9]<<16)|iop_scan_frame[IOP_SCAN_WORDS-1]; }
#endif

'''
args.out.parent.mkdir(parents=True, exist_ok=True)
args.out.write_text(head + reactor, encoding="utf-8", newline="\n")

# SASI and the main engine must use the same media-backed FILE adapters.
sasi = (args.engine / "sasi.c").read_text(encoding="utf-8")
(args.out.parent / "sasi-reactor.c").write_text('#include "browser_host.h"\n' + sasi, encoding="utf-8", newline="\n")

# Xylogics uses the same media FILE adapters and native write policy as SASI.
xy = (args.engine / "xylogics.c").read_text(encoding="utf-8")
xy = replace_once(xy, "m->overlay=tmpfile()", "m->overlay=c1_media_overlay(m->base)")
(args.out.parent / "xylogics-reactor.c").write_text('#include "browser_host.h"\n' + xy, encoding="utf-8", newline="\n")
