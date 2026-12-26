/* Copyright (c) 2026 Camiel Vanderhoeven
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
/* C1 portable configuration for Berkeley SoftFloat 3e. Our WASM and native
 * x86_64 builds are little-endian; no compiler-specific 128-bit intrinsics
 * are assumed. All arithmetic source and license remain upstream. */
#ifndef C1_SOFTFLOAT_PLATFORM_H
#define C1_SOFTFLOAT_PLATFORM_H
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
#define LITTLEENDIAN 1
#elif !defined(__BYTE_ORDER__)
#error "Specify compiler byte order for this target"
#endif
#define SOFTFLOAT_FAST_INT64 1
#endif
