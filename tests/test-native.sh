#!/bin/sh
# Copyright (c) 2026 Camiel Vanderhoeven
# SPDX-License-Identifier: GPL-3.0-or-later
# Module purpose: Compile and execute host-interface smoke tests.
# Structure: Generate shared-core adapter source, compile test-native.c and
# dependencies in an isolated directory and run them against the synthetic
# serial program.
# Native-only smoke test. Uses synthetic ROM created from source, never archival media.
set -eu
HERE=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
ROOT=$(CDPATH= cd -- "$HERE/.." && pwd)
ENGINE="$ROOT/src/core"
ADAPTER="$ROOT/src/wasm"
BUILD=$(mktemp -d /tmp/c1-wasi-native-test.XXXXXXXX)
echo "Temporary build: $BUILD"
python3 "$ADAPTER/prepare_engine.py" "$ENGINE" "$BUILD/spu-reactor.c"
python3 "$ROOT/tools/demo_rom.py" "$BUILD/demo.bin"
cc -O1 -std=c99 -D_POSIX_C_SOURCE=200809L -DM68K_EMULATE_INT_ACK=1 -DM68K_EMULATE_FC=1 -DM68K_EMULATE_ADDRESS_ERROR=1 -DM68K_EMULATE_TRACE=1 \
 -I"$ADAPTER" -I"$ENGINE" -I"$ENGINE/3rdparty/musashi" -I"$ENGINE/3rdparty/softfloat3e" -I"$ENGINE/3rdparty/softfloat3e/include" -I"$ENGINE/3rdparty/softfloat3e/8086-SSE" \
 "$BUILD/spu-reactor.c" "$BUILD/sasi-reactor.c" "$BUILD/xylogics-reactor.c" "$ADAPTER/browser_host.c" "$HERE/test-native.c" \
 "$ENGINE/board.c" "$ENGINE/cop.c" "$ENGINE/timer.c" "$ENGINE/jp.c" "$ENGINE/ccu.c" "$ENGINE/multibus.c" "$ENGINE/mti.c" "$ENGINE/exos.c" \
 "$ENGINE/3rdparty/musashi/m68kcpu.c" "$ENGINE/3rdparty/musashi/m68kops.c" "$ENGINE/3rdparty/softfloat3e/"*.c "$ENGINE/3rdparty/softfloat3e/8086-SSE/"*.c \
 -lm -o "$BUILD/test-native"
"$BUILD/test-native" "$BUILD/demo.bin"