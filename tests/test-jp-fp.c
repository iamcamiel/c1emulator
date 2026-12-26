/* Copyright (c) 2026 Camiel Vanderhoeven
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
/* Module purpose: Focused Job Processor IEEE arithmetic regression.
 * Structure: main() directly exercises ieee_binary(), ieee_convert() and
 * related included Job Processor helpers to check result bits, conversions,
 * rounding and exception behavior without guest media.
 */
/* Original regression test for the Convex IEEE-mode wrapper, not the whole JP. */
#include <assert.h>
#include <stdio.h>
#include "jp.c"

int main(void) {
    uint32_t psw;
    /* The wrapper overrides SoftFloat's global state and restores it after each
     * guest arithmetic operation. The C1 output is round-nearest-even, even if
     * an unrelated prior SoftFloat call used directed rounding. */
    softfloat_roundingMode=softfloat_round_max;
    softfloat_detectTininess=softfloat_tininess_afterRounding;
    softfloat_exceptionFlags=softfloat_flag_inexact;
    psw=JP_IEEE; assert(ieee_binary(0x3f800000,0x33800000,0,FP_ADD,&psw)==0x3f800000 && psw==JP_IEEE);
    assert(softfloat_roundingMode==softfloat_round_max && softfloat_detectTininess==softfloat_tininess_afterRounding && softfloat_exceptionFlags==softfloat_flag_inexact);
    psw=JP_IEEE; assert(ieee_binary(0x3f800001,0x33800000,0,FP_ADD,&psw)==0x3f800002 && psw==JP_IEEE);
    psw=JP_IEEE; assert(ieee_binary(UINT64_C(0x3ff0000000000000),UINT64_C(0x3ca0000000000000),1,FP_ADD,&psw)==UINT64_C(0x3ff0000000000000));
    psw=JP_IEEE; assert(ieee_binary(0x7f7fffff,0x40000000,0,FP_MUL,&psw)==0x7f800000 && (psw&JP_OV));
    psw=JP_IEEE; assert(ieee_binary(0x00800000,0x3f000000,0,FP_MUL,&psw)==0 && (psw&JP_UN));
    psw=JP_IEEE; assert(ieee_binary(0x80800000,0x3f000000,0,FP_MUL,&psw)==0x80000000 && (psw&JP_UN));
    psw=JP_IEEE; assert(ieee_binary(1,0x3f800000,0,FP_ADD,&psw)==0x3f800000 && psw==JP_IEEE);
    psw=JP_IEEE; assert(ieee_binary(0x7fc00000,0x3f800000,0,FP_ADD,&psw)==0xff800001 && (psw&JP_RO));
    psw=JP_IEEE; assert(ieee_binary(UINT64_C(0x7ff0000000000000),UINT64_C(0x3ff0000000000000),1,FP_MUL,&psw)==UINT64_C(0xfff0000000000001) && (psw&JP_RO));
    psw=JP_IEEE; assert(ieee_binary(0x3f800000,0x3f800000,0,FP_SUB,&psw)==0 && psw==JP_IEEE);
    psw=JP_IEEE; assert(ieee_binary(0x3f800000,0,0,FP_DIV,&psw)==0x7f800000 && (psw&JP_FDZ));
    psw=JP_IEEE; assert(ieee_convert(0x3fc00000,1,&psw)==UINT64_C(0x3ff8000000000000) && psw==JP_IEEE);
    psw=JP_IEEE; assert(ieee_convert(UINT64_C(0x3ff0000010000000),0,&psw)==0x3f800000 && psw==JP_IEEE);
    psw=JP_IEEE; assert(ieee_convert(UINT64_C(0x7fefffffffffffff),0,&psw)==0x7f800000 && (psw&JP_OV));
    psw=JP_IEEE; assert(ieee_convert(UINT64_C(0x3810000000000000),0,&psw)==0x00800000 && !(psw&JP_UN));
    assert(ieee_from_int(16777217,0)==0x4b800000); /* 2^24 + 1 ties to even */
    assert(ieee_from_int(UINT64_C(0xffffffffffffffff),1)==UINT64_C(0xbff0000000000000));
    puts("PASS Convex IEEE-mode 17 arithmetic/rounding/underflow/overflow/NaN/conversion checks and SoftFloat state restoration");
    return 0;
}
