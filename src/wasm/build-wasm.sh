#!/bin/sh
# Copyright (c) 2026 Camiel Vanderhoeven
# SPDX-License-Identifier: GPL-3.0-or-later
# Module purpose: WebAssembly adapter build driver.
# Structure: Invoke prepare_engine.py to generate source, compile Musashi and
# the SoftFloat subset, and link the common source as a WASI reactor exporting
# the step interface.
# Linux/WSL, wasi-sdk 33.0, Python 3; builds the shared C1 source.
set -eu
HERE=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
ENGINE=${1:-"$HERE/../core"}
OUT=${2:-"$HERE/../../runtime/build/c1-core.wasm"}
: "${WASI_SDK_PATH:?Set WASI_SDK_PATH to extracted wasi-sdk-33.0-x86_64-linux}"
CLANG="$WASI_SDK_PATH/bin/clang"
test -x "$CLANG"
mkdir -p "$(dirname "$OUT")"
# Optional read-only test state is omitted from production builds.
DEBUG=
if [ "${C1_TEST_DEBUG:-0}" = 1 ]; then DEBUG=-DC1_TEST_DEBUG=1; fi
GEN="$(dirname "$OUT")/spu-reactor.c"
python3 "$HERE/prepare_engine.py" "$ENGINE" "$GEN"
"$CLANG" --target=wasm32-wasi --sysroot="$WASI_SDK_PATH/share/wasi-sysroot" \
  -std=c99 -O2 $DEBUG -fwasm-exceptions -mllvm -wasm-enable-sjlj -mllvm -wasm-use-legacy-eh=false -DM68K_EMULATE_INT_ACK=1 -DM68K_EMULATE_FC=1 -DM68K_EMULATE_ADDRESS_ERROR=1 -DM68K_EMULATE_TRACE=1 -ffunction-sections -fdata-sections \
  -I"$HERE" -I"$ENGINE" -I"$ENGINE/3rdparty/musashi" -I"$ENGINE/3rdparty/softfloat3e" -I"$ENGINE/3rdparty/softfloat3e/include" -I"$ENGINE/3rdparty/softfloat3e/8086-SSE" \
  -mexec-model=reactor -Wl,-mllvm,-wasm-enable-sjlj,-mllvm,-wasm-use-legacy-eh=false -Wl,--gc-sections -Wl,-z,stack-size=1048576 \
  -Wl,--max-memory=402653184 \
  -Wl,--export=malloc -Wl,--export=free \
  -Wl,--export=c1_start -Wl,--export=c1_step -Wl,--export=c1_put_byte \
  -Wl,--export=c1_cycles -Wl,--export=c1_mode -Wl,--export=c1_latch -Wl,--export=c1_iop_latch \
  -Wl,--export=c1_led_count -Wl,--export=c1_led_key -Wl,--export=c1_led \
  -Wl,--export=c1_front_rom -Wl,--export=c1_probe_block_fixture \
  -Wl,--export-if-defined=c1_debug_spu_pc -Wl,--export-if-defined=c1_debug_iop_pc \
  -Wl,--export-if-defined=c1_debug_spu_tx -Wl,--export-if-defined=c1_debug_iop_irq \
  -Wl,--export-if-defined=c1_debug_iop_tx -Wl,--export-if-defined=c1_debug_iop_group -Wl,--export-if-defined=c1_debug_iop_scan \
  "$GEN" "$HERE/browser_host.c" \
  "$ENGINE/board.c" "$ENGINE/cop.c" "$ENGINE/timer.c" "$ENGINE/jp.c" "$ENGINE/ccu.c" "$ENGINE/multibus.c" "$ENGINE/mti.c" "$ENGINE/exos.c" \
  "$(dirname "$GEN")/sasi-reactor.c" "$(dirname "$GEN")/xylogics-reactor.c" \
  "$ENGINE/3rdparty/musashi/m68kcpu.c" "$ENGINE/3rdparty/musashi/m68kops.c" "$ENGINE/3rdparty/softfloat3e/"*.c "$ENGINE/3rdparty/softfloat3e/8086-SSE/"*.c \
  -lm -lsetjmp -o "$OUT"
