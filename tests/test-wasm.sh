#!/bin/sh
# Copyright (c) 2026 Camiel Vanderhoeven
# SPDX-License-Identifier: GPL-3.0-or-later
# Module purpose: Build WebAssembly smoke-test fixtures.
# Structure: Invoke build-wasm.sh with the pinned SDK, create the demo ROM and
# run test-wasm.mjs against the resulting binary in temporary space.
# Build and test a standalone synthetic serial demo using the pinned SDK.
set -eu
ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
: "${WASI_SDK_PATH:?Set WASI_SDK_PATH to extracted WASI SDK 33.0}"
BUILD=$(mktemp -d "${TMPDIR:-/tmp}/c1-wasi-build-test.XXXXXXXX")
echo "Temporary build: $BUILD"
sh "$ROOT/src/wasm/build-wasm.sh" "$ROOT/src/core" "$BUILD/c1-core.wasm"
python3 "$ROOT/tools/demo_rom.py" "$BUILD/demo.bin"
sha256sum "$BUILD/c1-core.wasm"
node "$ROOT/tests/test-wasm.mjs" "$ROOT/src/app/static/runner.mjs" "$BUILD/c1-core.wasm" "$BUILD/demo.bin"
