#!/bin/sh
# Copyright (c) 2026 Camiel Vanderhoeven
# SPDX-License-Identifier: GPL-3.0-or-later
# Module purpose: Build and run Job Processor floating-point tests.
# Structure: Build the test-jp-fp.c translation unit with the shared JP code
# and exact SoftFloat subset in a disposable directory, then run its
# assertions.
set -eu
HERE=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
ENGINE="$HERE/../src/core"
SF="$ENGINE/3rdparty/softfloat3e"
BUILD=$(mktemp -d /tmp/c1-jp-fp-test.XXXXXXXX)
echo "Temporary build: $BUILD"
cc -O2 -std=c99 -I"$ENGINE" -I"$SF" -I"$SF/include" -I"$SF/8086-SSE" "$HERE/test-jp-fp.c" "$SF/"*.c "$SF/8086-SSE/"*.c -lm -o "$BUILD/test-jp-fp"
"$BUILD/test-jp-fp"
