#!/bin/sh
# Copyright (c) 2026 Camiel Vanderhoeven
# SPDX-License-Identifier: GPL-3.0-or-later
# Module purpose: Compile the standalone F1 timer test.
# Structure: Compile test_timer_f1.c and timer.c using the native C compiler
# and run the test in disposable space; no guest ROM or disk is required.
# Focused timer regression; no guest ROM or disk files required.
set -eu
ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
ENGINE="$ROOT/src/core"
BUILD=$(mktemp -d "${TMPDIR:-/tmp}/c1-f1-test.XXXXXXXX")
"${CC:-cc}" -std=c99 -O2 -I"$ENGINE" "$ROOT/tests/test_timer_f1.c" "$ENGINE/timer.c" -o "$BUILD/test-timer-f1"
"$BUILD/test-timer-f1"
