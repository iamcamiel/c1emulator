/* Copyright (c) 2026 Camiel Vanderhoeven
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
/* Module purpose: Convex Job Processor instruction emulator.
 * Structure: jp_step() fetches, decodes and executes instructions using
 * scalar/vector helpers. jp_interrupt(), jp_page_fault() and
 * jp_timer_advance() model architectural events; ieee_binary() and
 * native_fp_binary() implement floating-point paths.
 */
#include "jp.h"
#include <string.h>
#include <math.h>
#include <stdio.h>
#include "softfloat.h"  /* Berkeley SoftFloat Release 3e, BSD-3-Clause */

/* Functional Convex C1 central processor interpreter, extended from mmvinit.
 * A, S and V registers use architectural integer bit patterns; the board
 * layer supplies memory, ATU/cache, interrupt and timer callbacks. This is
 * a software instruction model, not an electrical/pipeline timing model.
 * The decoder rejects unknown encodings rather than skipping them. */
void jp_reset(struct jp_cpu *c, uint32_t entry) {
    memset(c,0,sizeof *c);
    c->pc=entry;
    c->scalar_interrupts=true;
}

static uint32_t sx16(uint32_t x) {
    return (x & 0x8000) ? (x | UINT32_C(0xffff0000)) : x;
}

static uint64_t sx32(uint32_t x) {
    return (x & UINT32_C(0x80000000)) ?
        x | UINT64_C(0xffffffff00000000) : x;
}

/* Instruction words may originate in the board instruction cache; the
 * fallback fetch callbacks allow the same decoder to run diagnostic memory
 * and normal mapped UNIX code without embedding a physical memory map here. */
static bool fetch_word(struct jp_cpu *c,jp_bus bus,void *ctx,uint32_t address,uint32_t *value) {
    if (c->fetch) return c->fetch(ctx,address,value);
    return c->memory_fetch ? c->memory_fetch(ctx,address,value) :
                             bus(ctx,address,2,false,value);
}

/* Memory-reference extension: one sign-extended word or two words form
 * the displacement; nonzero J adds A[J], then optional indirection reads
 * the resulting 32-bit pointer. Only the local next-PC cursor advances. */
static bool eff(struct jp_cpu *c,jp_bus bus,void *ctx,
                uint16_t op,uint32_t *next,uint32_t *address) {
    uint32_t hi, lo, a;
    if (!fetch_word(c,bus,ctx,*next,&hi)) return false;
    *next+=2;
    if (op&0x40) {
        if (!fetch_word(c,bus,ctx,*next,&lo)) return false;
        *next+=2;
        a=hi<<16|lo;
    } else a=sx16(hi);
    const unsigned j=(op>>3)&7;
    if (j) a+=c->a[j];
    if ((op&0x80) && !bus(ctx,a,4,false,&a)) return false;
    *address=a;
    return true;
}

/* V registers contain 128 64-bit elements. VS supplies each next address;
 * VL limits the active elements. For 64-bit transfers the bus sees two
 * big-endian words; narrower loads update just the addressed low bits.
 * This functional transfer loop does not model vector overlap or chaining. */
static bool vector_move(struct jp_cpu *c,jp_bus bus,void *ctx,
                        uint32_t a,unsigned k,unsigned n,bool store) {
    for (unsigned i=0;i<c->vl;++i,a+=c->vs) {
        uint32_t lo=(uint32_t)c->v[k][i];
        if (n==8) {
            uint32_t hi=(uint32_t)(c->v[k][i]>>32);
            if (!bus(ctx,a,4,store,&hi) || !bus(ctx,a+4,4,store,&lo)) return false;
            if (!store) c->v[k][i]=(uint64_t)hi<<32|lo;
        } else {
            const uint64_t mask=(UINT64_C(1)<<(8*n))-1;
            if (!bus(ctx,a,n,store,&lo)) return false;
            if (!store) c->v[k][i]=(c->v[k][i]&~mask)|(lo&mask);
        }
        if (store) c->vector_store_bytes+=n;
    }
    return true;
}

/* C1 SHF uses the signed low byte for every operand form.
 * Clamp out-of-width counts before shifting to avoid host C undefined behavior. */
static int shift_count(uint32_t count) {
    const unsigned n=count&255u;
    return (int)n-((n&128u)?256:0);
}
static uint32_t shift_address(uint32_t value,uint32_t count) {
    const int n=shift_count(count);
    if (n>=0) return n<32?value<<n:0;
    return n> -32?value>>-n:0;
}
static uint64_t shift_scalar(uint64_t value,uint32_t count) {
    const int n=shift_count(count);
    if (n>=0) return n<64?value<<n:0;
    return n> -64?value>>-n:0;
}
static bool push_word(struct jp_cpu *c,jp_bus bus,void *ctx,uint32_t v) {
    const uint32_t sp=c->a[0]-4u;
    if (!bus(ctx,sp,4,true,&v)) return false;
    c->a[0]=sp;
    return true;
}
static bool memory_long(jp_bus bus,void *ctx,uint32_t a,bool wr,uint64_t *v) {
    uint32_t hi=*v>>32,lo=(uint32_t)*v;
    if (!bus(ctx,a,4,wr,&hi) || !bus(ctx,a+4,4,wr,&lo)) return false;
    if (!wr) *v=(uint64_t)hi<<32|lo;
    return true;
}
static bool div_word(uint32_t dividend,uint32_t divisor,uint64_t *result) {
    /* Widen first, including the INT32_MIN/-1 boundary. Preserve
     * unsupported overflow/trap cases instead of invoking host UB. */
    if (!divisor || (dividend==UINT32_C(0x80000000) && divisor==UINT32_MAX)) return false;
    const int64_t a=(int64_t)dividend-(dividend>>31?INT64_C(0x100000000):0);
    const int64_t b=(int64_t)divisor-(divisor>>31?INT64_C(0x100000000):0);
    *result=sx32((uint32_t)(a/b));
    return true;
}

/* Address ADD/SUB update C and sticky AIV. Halfword forms preserve
 * the high half of the addressed register. */
static void address_add(struct jp_cpu *c,unsigned k,uint32_t source,bool sub,bool word) {
    const uint32_t mask=word?UINT32_MAX:0xffffu, sign=word?0x80000000u:0x8000u;
    const uint32_t a=c->a[k]&mask,b=source&mask,r=(sub?a-b:a+b)&mask;
    c->a[k]=(c->a[k]&~mask)|r;
    c->address_test=sub?a>=b:(uint64_t)a+b>mask;
    if (((a^r)&(sub?(a^b):~(a^b))&sign)!=0) c->psw|=0x40000000u;
}

/* Signed comparison without implementation-defined unsigned-to-signed casts. */
static bool lt_signed_word(uint32_t a,uint32_t b) {
    return (a^UINT32_C(0x80000000)) < (b^UINT32_C(0x80000000));
}

/* The C Series VL clamps a signed input to the architectural 0..128. */
static uint32_t vector_length(uint32_t value) {
    if (value&UINT32_C(0x80000000)) return 0;
    return value>128 ? 128 : value;
}

uint32_t jp_status_word(const struct jp_cpu *c) {
    return (c->psw&~UINT32_C(0x80800000)) |
           (c->address_test?UINT32_C(0x80000000):0) |
           (c->scalar_test?UINT32_C(0x00800000):0);
}

/* CALL and CALLS retain the trap enables and sequencing mode but
 * clear status in the callee; RTN reloads all status from the frame. */
static void enter_call_psw(struct jp_cpu *c) {
    c->psw&=~UINT32_C(0xe6ef0800);
    c->address_test=c->scalar_test=false;
}

/* 0x68-byte architectural context: return PC, status, then A7..A0
 * followed by S7..S0. In particular this is a guest frame, not a byte copy
 * of the host jp_cpu structure or its callback pointers. */
static bool push_extended(struct jp_cpu *c,jp_bus bus,void *ctx,
                          uint32_t frame,uint32_t ret) {
    uint32_t psw=(jp_status_word(c)&~UINT32_C(0x06000000))|UINT32_C(0x02000000);
    if (!bus(ctx,frame,4,true,&ret) || !bus(ctx,frame+4,4,true,&psw)) return false;
    for (unsigned j=0;j<8;++j)
        if (!bus(ctx,frame+8+4*j,4,true,&c->a[7-j])) return false;
    for (unsigned j=0;j<8;++j)
        if (!memory_long(bus,ctx,frame+0x28+8*j,true,&c->s[7-j])) return false;
    return true;
}

/* C100 non-memory system traps use the handler at +0x0c in
 * ring-zero page zero, with the error code in A5. */
static bool jp_trap_at(struct jp_cpu *c,jp_bus bus,void *ctx,
                       unsigned slot,
                           unsigned code,uint32_t *next) {
    uint32_t handler,sp=c->a[0];
    if (!bus(ctx,slot,4,false,&handler) || !handler || (handler&1u))
        return false;
    if ((c->pc>>29) && !bus(ctx,0x48,4,false,&sp)) return false;
    if (!sp || (sp&3u) || !push_extended(c,bus,ctx,sp-0x68,*next))
        return false;
    c->a[0]=c->a[7]=sp-0x68;
    c->a[4]=c->pc;
    c->a[5]=code;
    c->psw=0;
    c->address_test=c->scalar_test=false;
    *next=handler;
    if (c->purge_icache) c->purge_icache(ctx);
    return true;
}

static bool jp_system_trap(struct jp_cpu *c,jp_bus bus,void *ctx,
                           unsigned code,uint32_t *next) {
    return jp_trap_at(c,bus,ctx,0x0c,code,next);
}

static bool jp_local_trap(struct jp_cpu *c,jp_bus bus,void *ctx,
                          bool trace,uint32_t *next) {
    /* Trace and arithmetic traps use the current ring and stack, unlike
     * system faults. The saved continuation is the next instruction. */
    const uint32_t ring=c->pc&UINT32_C(0xe0000000), sp=c->a[0];
    uint32_t handler;
    if (!sp || (sp&3u) ||
        !bus(ctx,ring+(trace?0x40u:0x44u),4,false,&handler) ||
        !handler || (handler&1u) || !push_extended(c,bus,ctx,sp-0x68,*next))
        return false;
    c->a[0]=c->a[7]=sp-0x68;
    enter_call_psw(c);
    c->psw&=~UINT32_C(0x08000000);
    if (trace) c->a[5]=0; /* instruction-trace class and qualifier */
    *next=ring|(handler&UINT32_C(0x1ffffffe));
    if (c->purge_icache) c->purge_icache(ctx);
    return true;
}

/* C100 page-zero interrupt dispatch and extended return block. This
 * boot path covers ring 0; a nonzero ring additionally requires SYSC. */
bool jp_interrupt(struct jp_cpu *c,jp_bus bus,void *ctx,unsigned channel,bool timer) {
    uint32_t level,handler,isp;
    if (channel>=8 || !c->scalar_interrupts || c->interrupt_defer ||
        !bus(ctx,4,2,false,&level) || level==0xffff ||
        !bus(ctx,timer?0x10:8,4,false,&handler) || !handler || (handler&1) ||
        (!level && (!bus(ctx,0x20,4,false,&isp) || !isp || (isp&3)))) return false;
    uint32_t sp=c->a[0];
    if ((c->pc>>29) && (level || !bus(ctx,0x48,4,false,&sp))) return false;
    const uint32_t frame=sp-0x68;
    if (!sp || (sp&3u)) return false;
    if (!push_extended(c,bus,ctx,frame,c->pc)) return false;
    uint32_t new_level=level+1;
    if (!bus(ctx,4,2,true,&new_level)) return false;
    if (!level) {
        uint32_t block=frame;
        if (!bus(ctx,0x2c,4,true,&block)) return false;
    }
    c->a[0]=c->a[7]=level?frame:isp;
    c->a[5]=channel;
    c->pc=handler;
    c->psw=0;
    c->address_test=c->scalar_test=c->scalar_interrupts=false;
    if (c->purge_icache) c->purge_icache(ctx);
    return true;
}

/* The interpreter needs only the architected part of the C100 fault
 * context: a fully restartable macroinstruction, with no serialized
 * pipeline state. Report that exact frame size to the native handler. */
bool jp_page_fault(struct jp_cpu *c,jp_bus bus,void *ctx,uint32_t address,unsigned code) {
    uint32_t handler,sp;
    if (((code<0x1000 || code>0x1001) && (code<0x0c00 || code>0x0c07)) || !bus(ctx,0x0c,4,false,&handler) || !handler || (handler&1) ||
        !bus(ctx,0x24,4,false,&sp) || !sp || (sp&3u)) return false;
    uint32_t frame=sp-0x68;
    if (!push_extended(c,bus,ctx,frame,c->pc)) return false;
    uint32_t psw=jp_status_word(c)&~UINT32_C(0x06000000);
    if (!bus(ctx,frame+4,4,true,&psw) || !bus(ctx,0x24,4,true,&frame)) return false;
    c->a[0]=c->a[7]=frame;
    c->a[3]=0x68;
    c->a[4]=address;
    c->a[5]=code;
    c->pc=handler;
    c->psw=0;
    c->address_test=c->scalar_test=false;
    if (c->purge_icache) c->purge_icache(ctx);
    return true;
}

/* Native Convex D/S have a hidden 0.5 and biases 1024/128.
 * Round discarded bits to nearest even without host FP conversion. */
static uint32_t cvtd_s(uint64_t d) {
    const uint32_t sign=(uint32_t)(d>>32)&UINT32_C(0x80000000);
    const unsigned exp=(unsigned)((d>>52)&0x7ffu);
    if (!exp) return sign;
    int e=(int)exp-896;
    if (e<=0) return 0;
    uint32_t frac=(uint32_t)((d>>29)&0x7fffffu);
    const uint32_t tail=(uint32_t)d&0x1fffffffu;
    if (tail>0x10000000u || (tail==0x10000000u && (frac&1u))) ++frac;
    if (frac==0x800000u) { ++e; frac=0; }
    if (e>255) return UINT32_C(0x80000000);
    return sign|(uint32_t)e<<23|frac;
}

/* Native D uses the hidden 0.5 convention, unlike IEEE binary64. A zero
 * exponent with the sign set is a reserved operand, not a negative zero.
 * General native arithmetic below uses host long double as an approximation;
 * bit-specific conversion and C100 division have separate implementations. */
static bool native_d_value(uint64_t d,long double *v) {
    const unsigned e=(unsigned)((d>>52)&0x7ffu);
    if (!e && (d>>63)) return false; /* reserved operand */
    *v=e ? ldexpl(1.0L+(long double)(d&UINT64_C(0x000fffffffffffff))/
                    4503599627370496.0L,(int)e-1025) : 0;
    if (d>>63) *v=-*v;
    return true;
}
static uint64_t native_d_encode(long double v) {
    if (!v) return 0;
    if (!isfinite(v)) return UINT64_C(0x8000000000000000);
    int e;
    const long double f=frexpl(fabsl(v),&e);
    uint64_t mantissa=(uint64_t)nearbyintl(ldexpl(f,53));
    if (mantissa==(UINT64_C(1)<<53)) { ++e; mantissa>>=1; }
    if (e< -1023) return 0;
    if (e>1023) return UINT64_C(0x8000000000000000);
    return (v<0 ? UINT64_C(0x8000000000000000):0) |
           (uint64_t)(e+1024)<<52 | (mantissa&UINT64_C(0x000fffffffffffff));
}

/* Convert signed 64-bit integer to native S format with one rounding. */
static uint32_t cvtl_s(uint64_t bits) {
    const uint32_t sign=(uint32_t)(bits>>32)&UINT32_C(0x80000000);
    const uint64_t magnitude=sign ? UINT64_C(0)-bits : bits;
    if (!magnitude) return 0;
    unsigned highest=0;
    for (uint64_t t=magnitude; t>>1; t>>=1) ++highest;
    unsigned exp=highest+129;
    uint64_t mantissa;
    if (highest<=23) mantissa=magnitude<<(23-highest);
    else {
        const unsigned shift=highest-23;
        const uint64_t half=UINT64_C(1)<<(shift-1);
        const uint64_t tail=magnitude&((half<<1)-1);
        mantissa=magnitude>>shift;
        if (tail>half || (tail==half && (mantissa&1))) ++mantissa;
        if (mantissa==0x1000000) { mantissa>>=1; ++exp; }
    }
    return sign|(uint32_t)exp<<23|((uint32_t)mantissa&0x7fffff);
}

static uint64_t cvts_d(uint32_t v) {
    const unsigned e=(v>>23)&255u;
    const uint64_t sign=(uint64_t)(v>>31)<<63;
    return e ? sign|(uint64_t)(e+896u)<<52|(uint64_t)(v&0x7fffffu)<<29 : sign;
}

/* C100 interval timer register: separate write control and sticky
 * completion pseudo-counter. Clock time is emulated, not host calendar. */
static uint64_t jp_itsr_write(uint64_t old,uint64_t value) {
    unsigned full=(unsigned)(old>>60)&3u;
    if ((value&UINT64_C(0x2000000000000000)) && full) full=full==3?2:0;
    return (value&UINT64_C(0xc000000000000000))|(uint64_t)full<<60;
}
/* The ITR contains a 20-bit count at bit 8 and reload at bit 40.
 * Advance by simulated microseconds, including multiple wraps in one call;
 * the completion field saturates instead of losing pending timer work. */
void jp_timer_advance(struct jp_cpu *c,uint32_t us) {
    const uint64_t itr=c->interval_timer;
    if (!c->clock_runs || !us || !(itr>>63)) return;
    uint64_t count=(itr>>8)&0xfffff;
    const uint32_t reload=(itr>>40)&0xfffff;
    unsigned full=(unsigned)(itr>>60)&3u;
    count+=us;
    if (count>0xfffff) {
        const uint64_t period=0x100000u-reload;
        const uint64_t excess=count-0x100000u;
        uint64_t completions=excess/period+1;
        /* Encodings: none=00, one=10, overflow=11. */
        full=(full || completions>1)?3:2;
        count=reload+excess%period;
    }
    c->interval_timer=(itr&UINT64_C(0xcfffff0000000000))|(uint64_t)full<<60|count<<8;
}
bool jp_timer_pending(const struct jp_cpu *c) {
    return c->clock_runs && (c->interval_timer&UINT64_C(0x6000000000000000))==
                              UINT64_C(0x6000000000000000);
}

/* Compute width-limited integer arithmetic without host signed overflow. */
static uint64_t vector_integer(uint64_t a,uint64_t b,unsigned width,
                               unsigned family,bool *overflow) {
    const uint64_t sign=UINT64_C(1)<<(width-1), mask=sign|(sign-1);
    a&=mask; b&=mask;
    uint64_t r;
    if (family==12) {
        r=(a+b)&mask;
        *overflow|=((a^r)&(b^r)&sign)!=0;
    } else if (family==13) {
        r=(a-b)&mask;
        *overflow|=((a^b)&(a^r)&sign)!=0;
    } else {
        const uint64_t abs_a=(a&sign)?(0-a)&mask:a, abs_b=(b&sign)?(0-b)&mask:b;
        const uint64_t limit=((a^b)&sign)?sign:sign-1u;
        *overflow|=abs_b && abs_a>limit/abs_b;
        r=(a*b)&mask;
    }
    return r;
}

static uint64_t integer_divide_bits(uint64_t a,uint64_t b,unsigned width,
                                    bool *overflow,bool *zero) {
    const uint64_t sign=UINT64_C(1)<<(width-1), mask=sign|(sign-1);
    a&=mask; b&=mask;
    if (!b) { *zero=true; return a; }
    *overflow|=a==sign && b==mask;
    const uint64_t abs_a=(a&sign)?(0-a)&mask:a, abs_b=(b&sign)?(0-b)&mask:b;
    const uint64_t q=abs_a/abs_b;
    return (((a^b)&sign)?0-q:q)&mask;
}

enum fp_op { FP_ADD, FP_SUB, FP_MUL, FP_DIV };
enum { JP_IEEE=0x2000, JP_FDZ=0x10000, JP_RO=0x20000, JP_OV=0x40000, JP_UN=0x80000 };
static uint64_t ieee_exponent(bool dbl) {
    return dbl?UINT64_C(0x7ff0000000000000):UINT32_C(0x7f800000);
}
static uint64_t ieee_sign(bool dbl) {
    return dbl?UINT64_C(0x8000000000000000):UINT32_C(0x80000000);
}
/* The hardware divider rounds with a guard and round bit, but no
 * sticky bit. Call only with finite operands and a nonzero divisor. */
static uint64_t ieee_divide(uint64_t a,uint64_t b,bool dbl,uint32_t *psw) {
    const uint64_t exp=ieee_exponent(dbl), sign=(a^b)&ieee_sign(dbl);
    if (!(a&exp)) return sign;
    const unsigned bits=dbl?52:23, bias=dbl?1023:127;
    const uint64_t unit=UINT64_C(1)<<bits, frac=unit-1;
    const uint64_t denom=unit|(b&frac);
    uint64_t num=unit|(a&frac);
    int e=(int)((a&exp)>>bits)-(int)((b&exp)>>bits)+(int)bias;
    if (num<denom) { num<<=1; --e; }
    uint64_t q=1,r=num-denom;
    for (unsigned i=0;i<bits;++i) {
        r<<=1; q<<=1;
        if (r>=denom) { r-=denom; ++q; }
    }
    if (r*4>=denom*3 || (r*2>=denom && (q&1))) ++q;
    if (q==(unit<<1)) { q>>=1; ++e; }
    if (e<1) { *psw|=JP_UN; return sign; }
    if (e>2*(int)bias) { *psw|=JP_OV; return sign|exp; }
    return sign|((uint64_t)e<<bits)|(q&frac);
}
/* C Series IEEE mode treats infinity/NaN as reserved inputs, and
 * denormals as zero. Its returned NaN has sign and low fraction bit set.
 * C Series Architecture Reference, pp. 32–39, tables 17–20. */
static uint64_t ieee_binary(uint64_t a,uint64_t b,bool dbl,
                            enum fp_op op,uint32_t *psw) {
    const uint64_t exp=ieee_exponent(dbl), sign=ieee_sign(dbl);
    if (!(a&exp)) a&=sign;
    if (!(b&exp)) b&=sign;
    if (op==FP_DIV && !(b&exp)) *psw|=JP_FDZ;
    if ((a&exp)==exp || (b&exp)==exp) {
        *psw|=JP_RO;
        return sign|exp|1;
    }
    if (op==FP_DIV) {
        if (!(b&exp)) return (a&exp)?((a^b)&sign)|exp:sign|exp|1;
        return ieee_divide(a,b,dbl,psw);
    }
    const uint_fast8_t prev_flags=softfloat_exceptionFlags,prev_round=softfloat_roundingMode;
    const uint_fast8_t prev_tiny=softfloat_detectTininess;
    softfloat_exceptionFlags=0;
    softfloat_roundingMode=softfloat_round_near_even;
    softfloat_detectTininess=softfloat_tininess_beforeRounding;
    const uint64_t r=dbl?(op==FP_ADD?f64_add((float64_t){a},(float64_t){b}).v:op==FP_SUB?f64_sub((float64_t){a},(float64_t){b}).v:f64_mul((float64_t){a},(float64_t){b}).v):
        (op==FP_ADD?f32_add((float32_t){(uint32_t)a},(float32_t){(uint32_t)b}).v:
        op==FP_SUB?f32_sub((float32_t){(uint32_t)a},(float32_t){(uint32_t)b}).v:
        f32_mul((float32_t){(uint32_t)a},(float32_t){(uint32_t)b}).v);
    const unsigned raised=(unsigned)softfloat_exceptionFlags;
    softfloat_exceptionFlags=prev_flags;
    softfloat_roundingMode=prev_round;
    softfloat_detectTininess=prev_tiny;
    if (raised&softfloat_flag_overflow) *psw|=JP_OV;
    if ((raised&softfloat_flag_underflow) || (!(r&exp) && (r&~sign))) {
        *psw|=JP_UN;
        /* There is no gradual underflow. Preserve the sign of the
         * flushed result; exact add/sub cancellation below is +0. */
        return r&sign;
    }
    if (op==FP_ADD || op==FP_SUB) return (r&~sign)?r:0;
    return r;
}
/* Native C100 D division rounds with two guard bits and zero sticky.
 * The architecture manual allows implementation-specific sticky; the
 * stock scdivf.s case distinguishes C100 from full-remainder rounding. */
static uint64_t native_d_divide(uint64_t a,uint64_t b,uint32_t *psw) {
    const uint64_t unit=UINT64_C(1)<<52, fraction=unit-1;
    const unsigned ae=(unsigned)((a>>52)&2047u), be=(unsigned)((b>>52)&2047u);
    const uint64_t reserved=UINT64_C(0x8000000000000000);
    if (!be) {*psw|=0x00010000u; return reserved;}
    if (!ae) return 0;
    const uint64_t denominator=unit|(b&fraction);
    uint64_t numerator=unit|(a&fraction);
    int exponent=(int)ae-(int)be+1025;
    if (numerator<denominator) {numerator<<=1; --exponent;}
    uint64_t q, r;
#if defined(__SIZEOF_INT128__)
    const __uint128_t wide=(__uint128_t)numerator<<52;
    q=(uint64_t)(wide/denominator); r=(uint64_t)(wide%denominator);
#else
    q=1; r=numerator-denominator;
    for (unsigned bit=0;bit<52;++bit) {
        q<<=1; r<<=1;
        if (r>=denominator) {++q; r-=denominator;}
    }
#endif
    if (r*4>=denominator*3 || (r*2>=denominator && (q&1))) ++q;
    if (q==(unit<<1)) {q>>=1; ++exponent;}
    if (exponent<1) {*psw|=0x00080000u; return 0;}
    if (exponent>2047) {*psw|=0x00040000u; return reserved;}
    return ((a^b)&reserved)|((uint64_t)exponent<<52)|(q&fraction);
}

static bool fp_value(uint64_t a,bool dbl,uint32_t psw,long double *v) {
    if (!(psw&JP_IEEE)) return native_d_value(dbl?a:cvts_d((uint32_t)a),v);
    const uint64_t exp=ieee_exponent(dbl),sign=ieee_sign(dbl);
    const unsigned bits=dbl?52:23,bias=dbl?1023:127;
    const uint64_t unit=UINT64_C(1)<<bits;
    if ((a&exp)==exp) return false;
    const unsigned e=(unsigned)((a&exp)>>bits);
    *v=e?ldexpl((long double)(unit|(a&(unit-1))),(int)e-(int)bias-(int)bits):0;
    if (a&sign) *v= -*v;
    return true;
}
static uint64_t fp_neg(uint64_t a,bool dbl,uint32_t *psw) {
    const uint64_t sign=ieee_sign(dbl),exp=ieee_exponent(dbl);
    if (!dbl) a=(uint32_t)a;
    if (*psw&JP_IEEE) {
        if ((a&exp)==exp) { *psw|=JP_RO; return sign|exp|1; }
        return (a&exp)?a^sign:0;
    }
    if (a&exp) return a^sign;
    if (a&sign) { *psw|=JP_RO; return sign; }
    return 0;
}
static uint64_t ieee_from_int(uint64_t bits,bool dbl) {
    const long long i=bits>INT64_MAX?-(long long)(~bits)-1:(long long)bits;
    const uint_fast8_t flags=softfloat_exceptionFlags,round=softfloat_roundingMode;
    softfloat_roundingMode=softfloat_round_near_even;
    const uint64_t r=dbl?i64_to_f64(i).v:i64_to_f32(i).v;
    softfloat_exceptionFlags=flags; softfloat_roundingMode=round;
    return r;
}
static uint64_t ieee_convert(uint64_t a,bool to_double,uint32_t *psw) {
    const uint64_t exp=ieee_exponent(!to_double);
    if ((a&exp)==exp) {
        *psw|=JP_RO;
        return ieee_sign(to_double)|ieee_exponent(to_double)|1;
    }
    if (!(a&exp)) return 0;
    const uint_fast8_t flags=softfloat_exceptionFlags,round=softfloat_roundingMode,tiny=softfloat_detectTininess;
    softfloat_exceptionFlags=0; softfloat_roundingMode=softfloat_round_near_even;
    softfloat_detectTininess=softfloat_tininess_beforeRounding;
    uint64_t r=to_double?f32_to_f64((float32_t){(uint32_t)a}).v:f64_to_f32((float64_t){a}).v;
    const unsigned f=(unsigned)softfloat_exceptionFlags;
    softfloat_exceptionFlags=flags; softfloat_roundingMode=round; softfloat_detectTininess=tiny;
    if (f&softfloat_flag_overflow) *psw|=JP_OV;
    if (!(r&ieee_exponent(to_double))) { *psw|=JP_UN; r&=ieee_sign(to_double); }
    return r;
}

static uint64_t native_fp_binary(uint64_t x,uint64_t y,bool dbl,
                                 enum fp_op op,uint32_t *psw) {
    if (*psw&JP_IEEE) return ieee_binary(x,y,dbl,op,psw);
    const uint64_t reserved=dbl?UINT64_C(0x8000000000000000):UINT64_C(0x80000000);
    long double a,b;
    if (!dbl) {
        if (((uint32_t)x&0xff800000u)==0x80000000u ||
            ((uint32_t)y&0xff800000u)==0x80000000u) {
            *psw|=0x00020000u;
            return reserved;
        }
        x=cvts_d((uint32_t)x); y=cvts_d((uint32_t)y);
    }
    if (!native_d_value(x,&a) || !native_d_value(y,&b)) {
        *psw|=0x00020000u;
        return reserved;
    }
    if (dbl && op==FP_DIV) return native_d_divide(x,y,psw);
    if (op==FP_DIV && !b) {
        *psw|=0x00010000u;
        return reserved;
    }
    const long double value=op==FP_ADD?a+b:op==FP_SUB?a-b:op==FP_MUL?a*b:a/b;
    if (!value) return 0;
    if (!isfinite(value)) { *psw|=0x00040000u; return reserved; }
    int exp;
    const unsigned bits=dbl?52:23, bias=dbl?1024:128;
    const long double frac=frexpl(fabsl(value),&exp);
    uint64_t mantissa=(uint64_t)nearbyintl(ldexpl(frac,(int)bits+1));
    if (mantissa==(UINT64_C(2)<<bits)) { ++exp; mantissa>>=1; }
    const int exponent=exp+(int)bias;
    if (exponent<1) { *psw|=0x00080000u; return 0; }
    if (exponent>(int)(2*bias-1)) { *psw|=0x00040000u; return reserved; }
    return (value<0?reserved:0) | (uint64_t)exponent<<bits |
           (mantissa&((UINT64_C(1)<<bits)-1));
}
static bool jp_arithmetic_trap_pending(uint32_t psw) {
    return ((psw&0x10000000u) && (psw&0x40400000u)) || /* IVE: AIV / SIV */
           ((psw&0x00100000u) && (psw&0x20200000u)) || /* DZE: ADZ / SDZ */
           ((psw&0x00008000u) && (psw&0x00070000u)) || /* FE: OV / RO / FDZ */
           ((psw&0x00004000u) && (psw&0x00080000u));   /* FUE: UN */
}

/* Decode one architectural instruction. Extension fetches update `next`,
 * which remains separate from PC until normal dispatch completes. Bus
 * errors are reported to the calling board model, and explicit traps may
 * supply a different continuation; this is not transactional rollback of
 * earlier writes in a multi-access instruction. */
enum jp_result jp_step(struct jp_cpu *c,jp_bus bus,void *ctx) {
    uint32_t op, d, x, next=c->pc+2;
    enum jp_result result=JP_STEP;
    const bool tracing=(c->psw&0x09000000u)==0x09000000u;
    if ((c->pc&1) || !fetch_word(c,bus,ctx,c->pc,&op)) return JP_BUS_ERROR;
    c->opcode=(uint16_t)op;
    const unsigned j=(op>>3)&7, k=op&7;
    /* C100 vector-valid fault: save the faulting PC for restart, then
     * enter the dedicated ring-zero handler (Architecture Ref pp. 293–294). */
    if (!c->vectors_valid &&
        ((op&0xffc0)==0x7d80 || (op&0xff3f)==0x1800 ||
         (op&0xff00)==0x0a00 || (op&0xff00)==0x0e00 ||
         (op&0xff00)==0x0b00 || (op&0xff00)==0x0f00)) goto vector_fault;
    if (op==0x0000) {                         /* EXIT: system exception 0 */
        if (!jp_system_trap(c,bus,ctx,0,&next)) return JP_UNSUPPORTED;
    } else if (op==0x7d48) {                  /* dsi */
        c->address_test=c->scalar_interrupts;
        c->scalar_interrupts=false;
    } else if (op==0x7d40) {                  /* eni */
        c->address_test=c->scalar_interrupts;
        c->scalar_interrupts=true;
    } else if ((op&0xfff8)==0x7d50) {         /* bkpt */
        const uint32_t mask=(c->pc&0x80000000u)?0x80000000u:0xe0000000u;
        const uint32_t ring=c->pc&mask,sp=c->a[0];
        const uint32_t frame=sp-0x68;
        /* The breakpoint handler pointer is at +0x50 of the current
         * ring's page zero; save a full extended return block. */
        if (!sp || (sp&3u) || !bus(ctx,ring+0x50,4,false,&d) || (d&1u) ||
            !push_extended(c,bus,ctx,frame,next)) return JP_BUS_ERROR;
        c->a[0]=c->a[7]=frame;
        enter_call_psw(c);
        next=ring|(d&~mask);
    } else if ((op&0xfff8)==0x7d60) {         /* mski Sk */
        c->interrupt_mask=c->s[k];
    } else if ((op&0xfff8)==0x7d68) {         /* xmti Sk */
        if (!c->xmti) return JP_UNSUPPORTED;
        const enum jp_xmti_result r=c->xmti(ctx,(uint8_t)c->s[k]);
        if (r==JP_XMTI_UNROUTED) return JP_UNSUPPORTED;
        c->address_test=(r==JP_XMTI_BUSY);
    } else if ((op&0xfff8)==0x7c40) {         /* mov psw,Ak */
        c->a[k]=jp_status_word(c);
    } else if ((op&0xfff8)==0x7c48) {         /* mov Ak,psw */
        c->psw=c->a[k];
        c->address_test=(c->psw>>31)!=0;
        c->scalar_test=(c->psw&0x00800000u)!=0;
    } else if ((op&0xfff8)==0x7c50) {         /* mov PC,Ak; next sequential PC */
        c->a[k]=next;
    } else if ((op&0xfff8)==0x7c60) {         /* mov itr,Sk */
        c->s[k]=c->interval_timer;
    } else if ((op&0xfff8)==0x7c68) {         /* mov Sk,itr */
        c->interval_timer=c->clock_runs ?
            jp_itsr_write(c->interval_timer,c->s[k])|(c->s[k]&UINT64_C(0x0fffff000fffff00)) :
            c->s[k]&UINT64_C(0xffffff000fffff00);
    } else if ((op&0xfff8)==0x7c78) {         /* mov Sk,itsr */
        /* Access only the four status/control bits; interval
         * clocking and underflow acknowledgment remain separate. */
        c->interval_timer=(c->interval_timer&UINT64_C(0x0fffffffffffffff))|
            (c->clock_runs?jp_itsr_write(c->interval_timer,c->s[k]):
                           c->s[k]&UINT64_C(0xf000000000000000));
    } else if ((op&0xff00)==0x0900) {         /* ldea */
        if (!eff(c,bus,ctx,op,&next,&d)) return JP_BUS_ERROR;
        c->a[k]=d;
    } else if ((op&0xffc0)==0x5040) {         /* shf Aj,Ak */
        c->a[k]=shift_address(c->a[k],c->a[j]);
    } else if ((op&0xffc0)==0x5080) {         /* mov Aj,Ak */
        c->a[k]=c->a[j];
    } else if ((op&0xffb0)==0x1380 && j<=1) { /* shf immediate,Ak/Sk */
        if (!fetch_word(c,bus,ctx,next,&d)) return JP_BUS_ERROR;
        next+=2;
        if (op&0x40) {
            if (!fetch_word(c,bus,ctx,next,&x)) return JP_BUS_ERROR;
            next+=2;
            d=d<<16|x;
        } else d=sx16(d);
        if (j) c->s[k]=shift_scalar(c->s[k],d);
        else c->a[k]=shift_address(c->a[k],d);
    } else if ((op&0xffc0)==0x4440) {         /* shf short positive,Ak */
        c->a[k]=shift_address(c->a[k],j);
    } else if ((op&0xffc0)==0x44c0 || (op&0xffc0)==0x4480) {
        /* ld.{h,w} #j,Ak: the short address immediate is unsigned. */
        c->a[k]=(op&0x0040)?j:(c->a[k]&0xffff0000u)|j;
    } else if ((op&0xff80)==0x5800 || (op&0xff80)==0x5a00) {
        address_add(c,k,c->a[j],(op&0x0200u)!=0,(op&0x40u)!=0);
    } else if ((op&0xffc0)==0x46c0 || (op&0xffc0)==0x4680 || (op&0xffc0)==0x48c0 ||
               (op&0xffc0)==0x4ac0 || (op&0xffc0)==0x4cc0 ||
               (op&0xffc0)==0x4ec0 || (op&0xffc0)==0x4e40 || (op&0xffc0)==0x4e80 ||
               (op&0xffc0)==0x4880 || (op&0xffc0)==0x4a80 || (op&0xffc0)==0x4c80) {
        switch (op&0xffc0) {
        case 0x46c0: c->address_test=j==c->a[k]; break;
        case 0x4680: c->address_test=j==(c->a[k]&0xffffu); break;
        case 0x48c0: c->address_test=j<=c->a[k]; break;
        case 0x4880: c->address_test=j<=(c->a[k]&0xffffu); break;
        case 0x4ac0: c->address_test=j<c->a[k]; break;
        case 0x4a80: c->address_test=j<(c->a[k]&0xffffu); break;
        case 0x4cc0: c->address_test=!lt_signed_word(c->a[k],j); break;
        case 0x4c80: c->address_test=!lt_signed_word(sx16(c->a[k]&0xffffu),j); break;
        case 0x4ec0: c->address_test=lt_signed_word(j,c->a[k]); break;
        case 0x4e80: c->address_test=lt_signed_word(j,sx16(c->a[k]&0xffffu)); break;
        default: c->address_test=lt_signed_word(c->a[j],c->a[k]); break;
        }
    } else if ((op&0xffc0)==0x4640 || (op&0xffc0)==0x4840 ||
               (op&0xffc0)==0x4a40 || (op&0xffc0)==0x4c40 ||
               (op&0xffc0)==0x4600 || (op&0xffc0)==0x4800 ||
               (op&0xffc0)==0x4a00 || (op&0xffc0)==0x4c00 ||
               (op&0xffc0)==0x4e00) {
        const bool word=(op&0x40u)!=0;
        const uint32_t mask=word?UINT32_MAX:0xffffu,sign=word?0x80000000u:0x8000u;
        const uint32_t a=c->a[j]&mask,b=c->a[k]&mask;
        switch ((op>>8)&15u) {
        case 6: c->address_test=a==b; break;
        case 8: c->address_test=a<=b; break;
        case 10: c->address_test=a<b; break;
        case 12: c->address_test=(a^sign)<=(b^sign); break;
        case 14: c->address_test=(a^sign)<(b^sign); break;
        }
    } else if ((op&0xf100)==0x4100 && (op&0x0e00)>=0x0600u) {
        /* Scalar register eq/leu/ltu/le/lt at the instruction's width. */
        const unsigned width=8u<<((op>>6)&3u);
        const uint64_t sign=UINT64_C(1)<<(width-1), mask=sign|(sign-1);
        const uint64_t a=c->s[j]&mask,b=c->s[k]&mask;
        switch ((op>>8)&15u) {
        case 7: c->scalar_test=a==b; break;
        case 9: c->scalar_test=a<=b; break;
        case 11: c->scalar_test=a<b; break;
        case 13: c->scalar_test=(a^sign)<=(b^sign); break;
        case 15: c->scalar_test=(a^sign)<(b^sign); break;
        }
    } else if ((op&0xffb8)==0x1008 || (op&0xffb8)==0x1088 ||
               (op&0xffb8)==0x1108 || (op&0xffb8)==0x1188 ||
               (op&0xffb8)==0x1100 || (op&0xffb8)==0x1180) {
        /* ld.u replaces the upper word without disturbing the lower.
         * The kernel uses ld.u #0 between left and right shifts
         * to discard the high half of an intermediate value. */
        if (!fetch_word(c,bus,ctx,next,&d)) return JP_BUS_ERROR;
        next+=2;
        if (op&0x40) {
            if (!fetch_word(c,bus,ctx,next,&x)) return JP_BUS_ERROR;
            next+=2;
            d=d<<16|x;
        } else d=sx16(d);
        const unsigned form=op&0xffb8;
        if (form==0x1008) c->s[k]=(uint64_t)d<<32; /* ld.d immediate */
        else if (form==0x1108) c->s[k]=sx32(d);    /* ld.l immediate */
        else if (form==0x1188) c->s[k]=(c->s[k]&UINT64_C(0xffffffff00000000))|d;
        else if (j) c->s[k]=((uint64_t)d<<32)|(uint32_t)c->s[k];
        else if (form==0x1100) c->a[k]=(c->a[k]&0xffff0000u)|(d&0xffffu);
        else c->a[k]=d;
    } else if ((op&0xff00)==0x3200 || (op&0xff00)==0x3600 ||
               (op&0xff00)==0x2a00 || (op&0xff00)==0x2e00) {
        const bool scalar=(op&0x1000)!=0, store=(op&0x0400)!=0;
        if (!eff(c,bus,ctx,op,&next,&d)) return JP_BUS_ERROR;
        x=scalar ? (uint32_t)c->s[k] : c->a[k];
        if (!bus(ctx,d,4,store,&x)) return JP_BUS_ERROR;
        if (!store) {
            if (scalar) c->s[k]=(c->s[k]&UINT64_C(0xffffffff00000000))|x;
            else c->a[k]=x;
        }
    } else if ((op&0xfb00)==0x3300) {         /* ld.l / st.l */
        if (!eff(c,bus,ctx,op,&next,&d) ||
            !memory_long(bus,ctx,d,(op&0x0400)!=0,&c->s[k])) return JP_BUS_ERROR;
    } else if ((op&0xfc00)==0x3000 || (op&0xfc00)==0x3400 ||
               (op&0xff00)==0x2800 || (op&0xff00)==0x2900 ||
               (op&0xff00)==0x2c00 || (op&0xff00)==0x2d00) {
        /* Byte/halfword load/store; W and L were handled above. */
        const unsigned width=1u<<((op>>8)&1u), mask=(1u<<(width*8))-1u;
        const bool store=(op&0x0400u)!=0;
        const bool scalar=(op&0x1000u)!=0;
        if (!eff(c,bus,ctx,op,&next,&d)) return JP_BUS_ERROR;
        x=scalar?(uint32_t)c->s[k]:c->a[k];
        if (!bus(ctx,d,width,store,&x)) return JP_BUS_ERROR;
        if (!store) {
            if (scalar) c->s[k]=(c->s[k]&~(uint64_t)mask)|(x&mask);
            else c->a[k]=(c->a[k]&~mask)|(x&mask);
        }
    } else if ((op&0xf038)==0x1008 && ((op>>8)&15u)>=11u) {
        if (!fetch_word(c,bus,ctx,next,&d)) return JP_BUS_ERROR;
        next+=2;
        if (op&0x40) {
            if (!fetch_word(c,bus,ctx,next,&x)) return JP_BUS_ERROR;
            next+=2;
            d=d<<16|x;
        } else d=sx16(d);
        x=(uint32_t)c->s[k];
        if (!(op&0x80)) {
            if ((op&0x0600)==0x0400) { x&=0xffffu; d&=0xffffu; }
            else { x=sx16(x&0xffffu); d=sx16(d&0xffffu); }
        }
        switch ((op>>8)&15u) {
        case 11: c->scalar_test=x==d; break;
        case 12: c->scalar_test=d<=x; break;
        case 13: c->scalar_test=d<x; break;
        case 14: c->scalar_test=!lt_signed_word(x,d); break;
        case 15: c->scalar_test=lt_signed_word(d,x); break;
        }
    } else if ((op>=0x7100 && op<0x7400) || (op&0xfc00)==0x7400) {
        const unsigned cond=(op>>8)&3u;
        const bool test=op<0x7400 ? c->scalar_interrupts :
            cond<2 ? c->address_test : c->scalar_test;
        if ((op&0xff00)==0x7100 || test==((cond&1u)!=0)) {
            const unsigned b=op&255;
            next=c->pc+2u*(b<128 ? b : b-256u);
        }
    } else if ((op&0xff80)==0x6100) {          /* mov Sj,Sk,VM / mov Sj,VM,Sk */
        if (!c->vectors_valid) goto vector_fault;
        /* Only the low selector bit is significant on C100. In the
         * native vector test, a nonzero even selector still selects VM0. */
        const unsigned half=c->s[j]&1u;
        if (op&0x40) c->s[k]=c->vm[half];
        else c->vm[half]=c->s[k];
    } else if ((op&0xfff8)==0x7d70) {          /* mov Sk,vv */
        c->vectors_valid=(c->s[k]&1)!=0;
    } else if (op==0x7d78) {                   /* tstvv */
        c->scalar_test=c->vectors_valid;
    } else if ((op&0xfff8)==0x7d88) {          /* mov Ak,vs */
        c->vs=c->a[k];
    } else if ((op&0xfff8)==0x7d80) {          /* mov vs,Ak */
        c->a[k]=c->vs;
    } else if ((op&0xfff8)==0x7d98) {         /* mov Ak,vl */
        c->vl=vector_length(c->a[k]);
    } else if ((op&0xfff8)==0x7d90) {         /* mov vl,Ak */
        c->a[k]=c->vl;
    } else if ((op&0xffe0)==0x7da0) {           /* scalar ↔ VS/VL */
        const bool length=(op&0x10)!=0;
        if (op&8) {
            if (length) c->vl=vector_length((uint32_t)c->s[k]);
            else c->vs=(uint32_t)c->s[k];
        } else c->s[k]=(c->s[k]&UINT64_C(0xffffffff00000000))|(length?c->vl:c->vs);
    } else if ((op&0xff3f)==0x1800) {          /* ld.w immediate,vs/vl */
        if (!fetch_word(c,bus,ctx,next,&d)) return JP_BUS_ERROR;
        next+=2;
        if (op&0x40) {
            if (!fetch_word(c,bus,ctx,next,&x)) return JP_BUS_ERROR;
            next+=2; d=(d<<16)|x;
        } else d=sx16(d);
        if (op&0x80) c->vs=d;
        else c->vl=vector_length(d);
    } else if ((op&0xf000)==0x9000 || (op&0xf000)==0xb000) {
        if (!c->vectors_valid) goto vector_fault;
        const unsigned i=(op>>6)&7;
        const bool dbl=(op&0x0200u)!=0, scalar=(op&0x0800u)!=0;
        const enum fp_op f=(op&0xf000)==0xb000?((op&0x400)?FP_SUB:FP_ADD):
            ((op&0x400)?FP_DIV:FP_MUL);
        for (unsigned l=0;l<c->vl;++l) {
            const uint64_t r=native_fp_binary(c->v[i][l],
                scalar?c->s[j]:c->v[j][l],dbl,f,&c->psw);
            c->v[k][l]=dbl?r:(c->v[k][l]&UINT64_C(0xffffffff00000000))|r;
        }
    } else if (op>=0xc000) {    /* vector integer add/sub/mul/div */
        if (!c->vectors_valid) goto vector_fault;
        const unsigned i=(op>>6)&7, width=8u<<((op>>9)&3u);
        const uint64_t mask=UINT64_MAX>>(64-width);
        bool overflow=false,zero=false;
        for (unsigned l=0;l<c->vl;++l) {
            const uint64_t a=c->v[i][l], b=(op&0x800u)?c->s[j]:c->v[j][l];
            const uint64_t r=(op>>12)==15 ? integer_divide_bits(a,b,width,&overflow,&zero) :
                vector_integer(a,b,width,op>>12,&overflow);
            c->v[k][l]=(c->v[k][l]&~mask)|r;
        }
        if (overflow) c->psw|=0x00400000u;
        if (zero) c->psw|=0x00200000u;
    } else if ((op&0xffc0)==0x7e40) {          /* integer MAX/MIN Vk */
        if (!c->vectors_valid) goto vector_fault;
        const unsigned width=8u<<((op>>3)&3u);
        const uint64_t sign=UINT64_C(1)<<(width-1), mask=sign|(sign-1u);
        for (unsigned l=0;l<c->vl;++l) {
            const uint64_t s=c->s[k]&mask,v=c->v[k][l]&mask;
            const bool select=(op&0x20)?(v^sign)<(s^sign):(v^sign)>(s^sign);
            if (select) c->s[k]=(c->s[k]&~mask)|v;
        }
    } else if ((op&0xfff0)==0x7ee0) {          /* PLC.{T,F} VM,Sk */
        if (!c->vectors_valid) goto vector_fault;
        unsigned n=0;
        for (unsigned l=0;l<c->vl;++l)
            n+=((c->vm[l/64]>>(l%64))&1u)!=0;
        c->s[k]=(op&8)?n:c->vl-n;
    } else if ((op&0xffe0)==0x7ea0) {          /* MAX/MIN.S/D Vk */
        if (!c->vectors_valid) goto vector_fault;
        const bool dbl=(op&8)!=0, minimum=(op&0x10)!=0;
        uint64_t acc=c->s[k];
        for (unsigned l=0;l<c->vl;++l) {
            const uint64_t v=c->v[k][l];
            long double a,b;
            if (!fp_value(acc,dbl,c->psw,&a) || !fp_value(v,dbl,c->psw,&b)) {
                c->psw|=0x00020000u;
                continue;
            }
            if (minimum?b<a:b>a) acc=v;
        }
        c->s[k]=dbl?acc:(c->s[k]&UINT64_C(0xffffffff00000000))|(uint32_t)acc;
    } else if ((op&0xffe0)==0x7e80) {          /* SUM/PROD.S/D Vk */
        if (!c->vectors_valid) goto vector_fault;
        const bool dbl=(op&8)!=0;
        const enum fp_op kind=(op&0x10)?FP_MUL:FP_ADD;
        uint64_t acc=c->s[k];
        for (unsigned l=0;l<c->vl;++l)
            acc=native_fp_binary(acc,c->v[k][l],dbl,kind,&c->psw);
        c->s[k]=dbl?acc:(c->s[k]&UINT64_C(0xffffffff00000000))|(uint32_t)acc;
    } else if ((op&0xffe0)==0x7e00 || (op&0xffe0)==0x7ec0) {
        /* SUM/PROD integer reductions accumulate into matching Sk. */
        if (!c->vectors_valid) goto vector_fault;
        const unsigned width=8u<<((op>>3)&3u);
        const uint64_t mask=UINT64_MAX>>(64-width);
        const unsigned family=(op&0x80)?14:12;
        bool overflow=false;
        for (unsigned l=0;l<c->vl;++l) {
            const uint64_t r=vector_integer(c->s[k],c->v[k][l],width,family,&overflow);
            c->s[k]=(c->s[k]&~mask)|r;
        }
        if (overflow) c->psw|=0x00400000u;
    } else if ((op&0xfff8)==0x7e20 || (op&0xfff8)==0x7e28 || (op&0xfff8)==0x7e30) {
        if (!c->vectors_valid) goto vector_fault;
        for (unsigned l=0;l<c->vl;++l) {
            if (op&0x10) c->s[k]^=c->v[k][l];          /* PARITY */
            else if (op&8) c->s[k]|=c->v[k][l];        /* ANY */
            else c->s[k]&=c->v[k][l];                  /* ALL */
        }
    } else if ((op&0xfc00)==0x8000) {          /* mov Vi,Sj,Sk / mov Si,Sj,Vk */
        if (!c->vectors_valid) goto vector_fault;
        const unsigned i=(op>>6)&7, element=(unsigned)c->s[j]&127u;
        if (op&0x0200) c->v[k][element]=c->s[i];
        else c->s[k]=c->v[i][element];
    } else if ((op&0xf000)==0x8000) {          /* MERG/MASK Vi,Vj or Sj,Vk */
        if (!c->vectors_valid) goto vector_fault;
        const unsigned f=(op>>9)&7, i=(op>>6)&7;
        unsigned a=0,b=0;
        uint64_t out[128];
        for (unsigned l=0;l<c->vl;++l) {
            bool take=((c->vm[l/64]>>(l%64))&1u)!=0;
            if (f==4 || f==5) take=!take;          /* .f */
            if (take) out[l]=f>=4?c->s[j]:c->v[j][(f&1)?l:b++];
            else out[l]=c->v[i][(f&1)?l:a++];
        }
        memcpy(c->v[k],out,c->vl*sizeof *out);
    } else if ((op&0xffc0)==0x6200 || (op&0xffc0)==0x6240 || (op&0xffc0)==0x62c0) {
        if (!c->vectors_valid) goto vector_fault;
        for (unsigned l=0;l<c->vl;++l) {
            uint64_t value=c->v[j][l];
            if (op&0x80) c->v[k][l]=~value;
            else if (op&0x40) {
                unsigned bit=0;
                for (uint64_t t=value;t>>1;t>>=1) ++bit;
                c->v[k][l]=value?bit:255;
            } else {
                unsigned n=0;
                while (value && !(value&1u)) { ++n; value>>=1; }
                c->v[k][l]=value?n:64;
            }
        }
    } else if ((op&0xff00)==0x6300) {
        if (!c->vectors_valid) goto vector_fault;
        const unsigned f=(op>>6)&3;
        const uint32_t shift=(uint8_t)c->s[j];
        unsigned dest=0;
        for (unsigned l=0;l<c->vl;++l) {
            uint64_t value=c->v[j][l];
            if (f==0) c->v[k][l]=shift_scalar(c->v[k][l],shift);
            else if (f==1) {
                unsigned n=0;
                for (;value;value&=value-1) ++n;
                c->v[k][l]=n;
            } else if (((c->vm[l/64]>>(l%64))&1u)==(f==3)) {
                c->v[k][dest++]=value;
            }
        }
    } else if ((op&0xf000)==0xa000) {
        const unsigned i=(op>>6)&7;
        if (!c->vectors_valid) goto vector_fault;
        for (unsigned l=0;l<c->vl;++l) {
            const uint64_t a=c->v[i][l], b=(op&0x0800)?c->s[j]:c->v[j][l];
            switch ((op>>9)&3u) {
            case 0: c->v[k][l]=a&b; break;
            case 1: c->v[k][l]=a|b; break;
            case 2: c->v[k][l]=a^b; break;
            default: {
                c->v[k][l]=shift_scalar(a,(uint32_t)b);
                break;
            }
            }
        }
    } else if ((op&0xff00)==0x7800 || (op&0xfe00)==0x7a00) {
        /* Standard C100 LDVI/STVI use A5 plus the low 32 bits of each
         * index lane, not the vector stride. Narrow loads leave the
         * other destination bits intact (Assembly Reference 220, 437, 440). */
        if (!c->vectors_valid) goto vector_fault;
        const unsigned n=1u<<((op>>6)&3u);
        const bool store=(op&0x0200u)!=0, scalar=(op&0x0100u)!=0;
        const uint64_t mask=n==8 ? UINT64_MAX : (UINT64_C(1)<<(8*n))-1;
        for (unsigned l=0;l<c->vl;++l) {
            const uint32_t addr=c->a[5]+(uint32_t)c->v[j][l];
            uint64_t value=scalar?c->s[k]:c->v[k][l];
            if (n==8) {
                if (!memory_long(bus,ctx,addr,store,&value)) return JP_BUS_ERROR;
            } else {
                x=(uint32_t)value;
                if (!bus(ctx,addr,n,store,&x)) return JP_BUS_ERROR;
                value=(value&~mask)|(x&mask);
            }
            if (store) c->vector_store_bytes+=n;
            else c->v[k][l]=value;
        }
    } else if ((op&0xf800)==0x3800) {        /* strided vector LD/ST B/H/W/L */
        if (!c->vectors_valid) goto vector_fault;
        if (!eff(c,bus,ctx,op,&next,&d) ||
            !vector_move(c,bus,ctx,d,k,1u<<((op>>8)&3u),(op&0x0400)!=0)) return JP_BUS_ERROR;
    } else if ((op&0xfc00)==0x2400) {          /* ste.b/.h/.w/.l */
        if (!c->vectors_valid) goto vector_fault;
        if (!eff(c,bus,ctx,op,&next,&d)) return JP_BUS_ERROR;
        const unsigned n=1u<<((op>>8)&3u);
        for (unsigned l=0;l<c->vl;++l,d+=c->vs) {
            if (n==8) {
                if (!memory_long(bus,ctx,d,true,&c->s[k])) return JP_BUS_ERROR;
            } else {
                x=(uint32_t)c->s[k];
                if (!bus(ctx,d,n,true,&x)) return JP_BUS_ERROR;
            }
            c->vector_store_bytes+=n;
        }
    } else if ((op&0xff00)==0x0b00 || (op&0xff00)==0x0f00) {
        /* LD.X/ST.X VM: upper 64 bits precede lower 64 bits in memory. */
        const bool store=(op&0x0400)!=0;
        if (!c->vectors_valid) goto vector_fault;
        if (!eff(c,bus,ctx,op,&next,&d)) return JP_BUS_ERROR;
        uint64_t high=c->vm[1],low=c->vm[0];
        if (!memory_long(bus,ctx,d,store,&high) || !memory_long(bus,ctx,d+8u,store,&low))
            return JP_BUS_ERROR;
        if (!store) {c->vm[1]=high; c->vm[0]=low;}
    } else if ((op&0xff00)==0x0a00 || (op&0xff00)==0x0e00) {
        /* ld.l/st.l VLS: save and restore the paired registers. */
        uint64_t v=(uint64_t)c->vs<<32|c->vl;
        const bool store=(op&0x0400)!=0;
        if (!eff(c,bus,ctx,op,&next,&d) || !memory_long(bus,ctx,d,store,&v))
            return JP_BUS_ERROR;
        if (!store) {c->vs=(uint32_t)(v>>32); c->vl=vector_length((uint32_t)v);}
    } else if ((op&0xfff0)==0x7c00) {         /* ldsdr / ldkdr Ak */
        uint32_t desc[8];
        const unsigned first=(op&8u)?0u:1u;
        const jp_bus read_desc=first?bus:c->physical;
        const uint32_t table=c->a[k];
        if (!c->load_sdr) return JP_UNSUPPORTED;
        /* LDKDR runs in C100 physical mode; use physical memory for the
         * descriptor block, which may not straddle a page boundary. */
        if (!read_desc || (!first && (table&4095u)>4096u-sizeof desc))
            return JP_UNSUPPORTED;
        if (table&3u) return JP_BUS_ERROR;
        for (unsigned v=first;v<8;++v)
            if (!read_desc(ctx,table+4u*(v-first),4,false,&desc[v])) return JP_BUS_ERROR;
        c->load_sdr(ctx,first,desc+first);
    } else if ((op&0xffc0)==0x4580) {         /* plc.t Sj,Sk */
        uint64_t bits=c->s[j];
        unsigned count=0;
        while (bits) {bits&=bits-1; ++count;}
        c->s[k]=count;
    } else if ((op&0xffc0)==0x45c0) {         /* tzc Sj,Sk */
        uint64_t bits=c->s[j];
        unsigned count=0;
        while (count<64 && !(bits&1u)) { ++count; bits>>=1; }
        c->s[k]=count;
    } else if ((op&0xffc0)==0x5100) {         /* mov.w Sj,Sk */
        c->s[k]=(c->s[k]&UINT64_C(0xffffffff00000000))|(uint32_t)c->s[j];
    } else if ((op&0xffc0)==0x5180) {         /* mov Sj,Sk */
        c->s[k]=c->s[j];
    } else if ((op&0xffc0)==0x51c0) {         /* mov Aj,Sk */
        c->s[k]=(c->s[k]&UINT64_C(0xffffffff00000000))|c->a[j];
    } else if ((op&0xffc0)==0x5140) {         /* shf Sj,Sk */
        c->s[k]=shift_scalar(c->s[k],(uint32_t)c->s[j]);
    } else if ((op&0xfe80)==0x6400 || (op&0xfe00)==0x6600) {
        /* Native floating EQ/LE/LT, vector/vector or scalar/vector. */
        if (!c->vectors_valid) goto vector_fault;
        const bool dbl=(op&0x40)!=0, scalar=(op&0x100)!=0;
        c->vm[0]=c->vm[1]=0;
        for (unsigned l=0;l<c->vl;++l) {
            uint64_t x=scalar?c->s[j]:c->v[j][l],y=c->v[k][l];
            long double a,b;
            if (!fp_value(x,dbl,c->psw,&a) || !fp_value(y,dbl,c->psw,&b)) {
                c->psw|=0x00020000u;
                continue;
            }
            const bool match=(op&0x200)?((op&0x80)?a<b:a<=b):a==b;
            if (match) c->vm[l/64]|=UINT64_C(1)<<(l%64);
        }
    } else if (op>=0x6800 && op<0x6e00) {    /* signed vector EQ/LE/LT */
        if (!c->vectors_valid) goto vector_fault;
        const unsigned width=8u<<((op>>6)&3u);
        const uint64_t sign=UINT64_C(1)<<(width-1), mask=sign|(sign-1u);
        c->vm[0]=c->vm[1]=0;
        for (unsigned l=0;l<c->vl;++l) {
            const uint64_t a=((op&0x0100)?c->s[j]:c->v[j][l])&mask;
            const uint64_t b=c->v[k][l]&mask;
            const bool match=(op&0x0e00)==0x0800?a==b:
                (op&0x0e00)==0x0a00?(a^sign)<=(b^sign):(a^sign)<(b^sign);
            if (match) c->vm[l/64]|=UINT64_C(1)<<(l%64);
        }
    } else if ((op&0xff00)==0x6e00) {          /* neg.{b,h,w,l} Vj,Vk */
        if (!c->vectors_valid) goto vector_fault;
        const unsigned width=8u<<((op>>6)&3u);
        const uint64_t mask=UINT64_MAX>>(64-width), sign=UINT64_C(1)<<(width-1);
        for (unsigned l=0;l<c->vl;++l) {
            const uint64_t input=c->v[j][l]&mask;
            c->v[k][l]=(c->v[k][l]&~mask)|((0-input)&mask);
            if (input==sign) c->psw|=0x00400000u;
        }
    } else if ((op&0xff80)==0x6480) {          /* neg.s / neg.d Vj,Vk */
        if (!c->vectors_valid) goto vector_fault;
        const bool dbl=(op&0x40)!=0;
        const uint64_t mask=dbl?UINT64_MAX:UINT32_MAX;
        for (unsigned l=0;l<c->vl;++l) {
            const uint64_t r=fp_neg(c->v[j][l],dbl,&c->psw);
            c->v[k][l]=(c->v[k][l]&~mask)|r;
        }
    } else if ((op&0xff00)==0x6f00) {          /* neg.{b,h,w,l} Sj,Sk */
        const unsigned width=8u<<((op>>6)&3u);
        const uint64_t mask=UINT64_MAX>>(64-width), input=c->s[j]&mask;
        c->s[k]=(c->s[k]&~mask)|((0-input)&mask);
        c->scalar_test=input==0; /* carry/no borrow from zero minus input */
        if (input==(UINT64_C(1)<<(width-1))) c->psw|=0x00400000u;
    } else if ((op&0xff00)==0x4000) {          /* cvt{b,h,w} Aj,Ak */
        const unsigned width=(op&0x40u)?16u:8u;
        const uint32_t sign=1u<<(width-1), mask=2u*sign-1u;
        const uint32_t input=c->a[j], low=input&mask;
        const uint32_t extended=(low^sign)-sign;
        if (op&0x80u) c->a[k]=extended;       /* cvtb.w / cvth.w */
        else {
            c->a[k]=(c->a[k]&~mask)|low;
            if (extended!=input) c->psw|=0x40000000u;
        }
    } else if ((op&0xff80)==0x6580) {         /* neg.s / neg.d Sj,Sk */
        const bool dbl=(op&0x40)!=0;
        const uint64_t r=fp_neg(c->s[j],dbl,&c->psw);
        c->s[k]=dbl?r:(c->s[k]&UINT64_C(0xffffffff00000000))|r;
    } else if ((op&0xffc0)==0x4540) {         /* cvtw.l Sj,Sk */
        c->s[k]=sx32((uint32_t)c->s[j]);
    } else if ((op&0xff80)==0x4100 || (op&0xffc0)==0x4500) {
        /* cvtw.b, cvtw.h, cvtl.w: copy the low lane and detect overflow. */
        const unsigned width=(op&0xff00)==0x4500?32u:(op&0x40u)?16u:8u;
        const uint64_t mask=UINT64_MAX>>(64-width), sign=UINT64_C(1)<<(width-1);
        const uint64_t input=width==32?c->s[j]:sx32((uint32_t)c->s[j]);
        const uint64_t low=input&mask;
        c->s[k]=(c->s[k]&~mask)|low;
        if (((low^sign)-sign)!=input) c->psw|=0x00400000u;
    } else if ((op&0xffc0)==0x4200) {         /* cvtw.s Sj,Sk */
        const uint64_t bits=sx32((uint32_t)c->s[j]);
        const uint32_t converted=(c->psw&JP_IEEE)?(uint32_t)ieee_from_int(bits,false):cvtl_s(bits);
        c->s[k]=(c->s[k]&UINT64_C(0xffffffff00000000))|converted;
    } else if ((op&0xffc0)==0x4380) {         /* cvtl.s Sj,Sk */
        const uint32_t converted=(c->psw&JP_IEEE)?(uint32_t)ieee_from_int(c->s[j],false):cvtl_s(c->s[j]);
        c->s[k]=(c->s[k]&UINT64_C(0xffffffff00000000))|converted;
    } else if ((op&0xffc0)==0x43c0) {         /* cvtl.d Sj,Sk */
        const uint64_t bits=c->s[j];
        const long double v=bits>>63?-(long double)(0u-bits):(long double)bits;
        c->s[k]=(c->psw&JP_IEEE)?ieee_from_int(bits,true):native_d_encode(v);
    } else if ((op&0xffc0)==0x4240 || (op&0xff80)==0x4300) {
        const bool word=(op&0x100u)==0;
        const bool dbl=(op&0xffc0)==0x4340;
        const uint64_t mask=word?UINT32_MAX:UINT64_MAX;
        const long double bound=word?0x1p31L:0x1p63L;
        long double v;
        uint64_t converted;
        if (!fp_value(c->s[j],dbl,c->psw,&v)) {
            c->psw|=JP_RO;    /* C100 reserved operand */
            /* The upgraded C100's native IEEE diagnostic observes RO,
             * without SIV, on both NaN and infinity. Keep the old
             * destination lane. SIV below is for finite overflow. */
            converted=(c->psw&JP_IEEE)?c->s[k]&mask:0;
        } else if (v>=bound || v< -bound) {
            c->psw|=0x00400000u;
            /* The result lane receives the truncated low bits (e.g.
             * C100 CVTS.W of -2^32 produces zero while setting SIV). */
            const long double residue=fmodl(truncl(v),2*bound);
            converted=(residue<0?UINT64_C(0)-(uint64_t)-residue:(uint64_t)residue)&mask;
        } else converted=(uint64_t)(int64_t)v&mask;
        c->s[k]=(c->s[k]&~mask)|converted;
    } else if ((op&0xffc0)==0x42c0) {         /* cvts.d Sj,Sk */
        c->s[k]=(c->psw&JP_IEEE)?ieee_convert(c->s[j],true,&c->psw):cvts_d((uint32_t)c->s[j]);
        if (!(c->psw&JP_IEEE) && c->s[k]==UINT64_C(0x8000000000000000)) {
            c->psw|=0x00020000u;
        }
    } else if ((op&0xff38)==0x1a08) {          /* le.s / lt.s #N,Sk */
        if (!fetch_word(c,bus,ctx,next,&d)) return JP_BUS_ERROR;
        next+=2;
        if (op&0x40) {
            if (!fetch_word(c,bus,ctx,next,&x)) return JP_BUS_ERROR;
            next+=2; d=(d<<16)|x;
        } else d=sx16(d);
        long double a,b;
        if (!fp_value(d,false,c->psw,&a) || !fp_value(c->s[k],false,c->psw,&b)) {
            c->psw|=0x00020000u;
            c->scalar_test=false;
        } else c->scalar_test=(op&0x80)?a<b:a<=b;
    } else if ((op&0xff00)==0x5400 || (op&0xff80)==0x5600) {
        long double a,b;
        const bool dbl=(op&0x40)!=0;
        const uint32_t sk=(uint32_t)c->s[k], sj=(uint32_t)c->s[j];
        if ((!(c->psw&JP_IEEE) && !dbl &&
             ((sk&0xff800000u)==0x80000000u || (sj&0xff800000u)==0x80000000u)) ||
            !fp_value(c->s[j],dbl,c->psw,&a) || !fp_value(c->s[k],dbl,c->psw,&b)) {
            c->psw|=0x00020000u;
            c->scalar_test=false;
        } else c->scalar_test=(op&0x0200)?a==b:(op&0x80)?a<b:a<=b;
    } else if ((op&0xff00)==0x5500 || (op&0xff00)==0x5700) {
        const bool dbl=(op&0x40)!=0;
        const enum fp_op f=(op&0xff00)==0x5500?((op&0x80)?FP_SUB:FP_ADD):
            ((op&0x80)?FP_DIV:FP_MUL);
        const uint64_t r=native_fp_binary(c->s[k],c->s[j],dbl,f,&c->psw);
        c->s[k]=dbl?r:(c->s[k]&UINT64_C(0xffffffff00000000))|r;
    } else if ((op&0xffc0)==0x4280) {         /* cvtd.s Sj,Sk */
        const unsigned exponent=(unsigned)((c->s[j]>>52)&0x7ffu);
        const uint32_t converted=(c->psw&JP_IEEE)?
            (uint32_t)ieee_convert(c->s[j],false,&c->psw):cvtd_s(c->s[j]);
        if (!(c->psw&JP_IEEE)) {
            if (converted==0x80000000u) c->psw|=exponent?0x00040000u:0x00020000u;
            if (exponent && !converted) c->psw|=0x00080000u;
        }
        c->s[k]=(c->s[k]&UINT64_C(0xffffffff00000000))|converted;
    } else if ((op&0xffc0)==0x4180 || (op&0xffc0)==0x41c0) {
        const uint32_t sign=(op&0x40)?0x8000u:0x80u;
        const uint32_t x=(uint32_t)c->s[j]&((sign<<1)-1u);
        c->s[k]=sx32((x^sign)-sign);
    } else if ((op&0xff00)==0x5200) {
        switch ((op>>6)&3u) {
        case 0: c->a[k]&=c->a[j]; break;
        case 1: c->a[k]|=c->a[j]; break;
        case 2: c->a[k]^=c->a[j]; break;
        case 3: c->a[k]=~c->a[j]; break;
        }
    } else if ((op&0xff00)==0x5300) {
        switch ((op>>6)&3u) {
        case 0: c->s[k]&=c->s[j]; break;
        case 1: c->s[k]|=c->s[j]; break;
        case 2: c->s[k]^=c->s[j]; break;
        case 3: c->s[k]=~c->s[j]; break;
        }
    } else if ((op&0xffc0)==0x50c0) {         /* mov Sj,Ak */
        c->a[k]=(uint32_t)c->s[j];
    } else if ((op&0xffc0)==0x5000) {         /* add.w Sj,Ak */
        address_add(c,k,(uint32_t)c->s[j],false,true);
    } else if ((op&0xffc0)==0x5680 || (op&0xffc0)==0x56c0) {
        const bool word=(op&0x40u)!=0;
        const uint32_t mask=word?UINT32_MAX:0xffffu, input=c->a[j]&mask;
        c->a[k]=(c->a[k]&~mask)|((0u-input)&mask);
        c->address_test=input==0;
        if (input==(word?0x80000000u:0x8000u)) c->psw|=0x40000000u;
    } else if ((op&0xff00)==0x5c00 || (op&0xff38)==0x1600) {
        const bool immediate=(op&0xff00)==0x1600;
        const unsigned width=(op&(immediate?0x80u:0x40u))?32u:16u;
        const uint32_t mask=UINT32_MAX>>(32-width);
        if (!immediate) d=(op&0x80)?j:c->a[j];
        else {
            if (!fetch_word(c,bus,ctx,next,&d)) return JP_BUS_ERROR;
            next+=2;
            if (op&0x40) {
                if (!fetch_word(c,bus,ctx,next,&x)) return JP_BUS_ERROR;
                next+=2; d=(d<<16)|x;
            } else d=sx16(d);
        }
        bool overflow=false;
        const uint32_t r=(uint32_t)vector_integer(c->a[k],d,width,14,&overflow);
        c->a[k]=(c->a[k]&~mask)|r;
        if (overflow) c->psw|=0x40000000u;
    } else if ((op&0xfe38)==0x1608 || (op&0xfe38)==0x1808) {
        const unsigned width=(op&0x80u)?32u:16u;
        if (!fetch_word(c,bus,ctx,next,&d)) return JP_BUS_ERROR;
        next+=2;
        if (op&0x40) {
            if (!fetch_word(c,bus,ctx,next,&x)) return JP_BUS_ERROR;
            next+=2; d=(d<<16)|x;
        } else d=sx16(d);
        if ((op&0xfe00)==0x1800) {
            const enum fp_op arithmetic=(op&0x100u)?
                ((op&0x80u)?FP_DIV:FP_MUL):((op&0x80u)?FP_SUB:FP_ADD);
            const uint64_t q=native_fp_binary(c->s[k],d,false,arithmetic,&c->psw);
            c->s[k]=(c->s[k]&UINT64_C(0xffffffff00000000))|q;
        } else {
            const uint64_t mask=UINT64_MAX>>(64-width);
            bool overflow=false,zero=false;
            const uint64_t q=(op&0x100u)?
                integer_divide_bits(c->s[k],d,width,&overflow,&zero):
                vector_integer(c->s[k],d,width,14,&overflow);
            c->s[k]=(c->s[k]&~mask)|q;
            if (overflow) c->psw|=0x00400000u;
            if (zero) c->psw|=0x00200000u;
        }
    } else if ((op&0xff00)==0x5d00) {         /* mul.{b,h,w,l} Sj,Sk */
        const unsigned width=8u<<((op>>6)&3u);
        const uint64_t mask=UINT64_MAX>>(64-width);
        bool overflow=false;
        const uint64_t r=vector_integer(c->s[k],c->s[j],width,14,&overflow);
        c->s[k]=(c->s[k]&~mask)|r;
        if (overflow) c->psw|=0x00400000u;

    } else if ((op&0xff00)==0x0c00) {         /* tas */
        if (!eff(c,bus,ctx,op,&next,&d) || !bus(ctx,d,1,false,&x)) return JP_BUS_ERROR;
        c->address_test=!x;
        /* TAS always stores ff; only the previous zero test controls C. */
        x=0xff;
        if (!bus(ctx,d,1,true,&x)) return JP_BUS_ERROR;
    } else if ((op&0xff00)==0x5900 || (op&0xff00)==0x5b00) {
        const unsigned width=8u<<((op>>6)&3u);
        const uint64_t mask=UINT64_MAX>>(64-width);
        const uint64_t a=c->s[k]&mask, b=c->s[j]&mask;
        const bool sub=(op&0x0200u)!=0;
        bool overflow=false;
        const uint64_t r=vector_integer(a,b,width,sub?13:12,&overflow);
        c->s[k]=(c->s[k]&~mask)|r;
        c->scalar_test=sub?a>=b:b>mask-a;
        if (overflow) c->psw|=0x00400000u;
    } else if ((op&0xff80)==0x5880 || (op&0xff80)==0x5a80) {
        address_add(c,k,j,(op&0x0200u)!=0,(op&0x40u)!=0);
    } else if ((op&0xff00)==0x5f00) {         /* div.{b,h,w,l} Sj,Sk */
        const unsigned width=8u<<((op>>6)&3u);
        const uint64_t mask=UINT64_MAX>>(64-width);
        bool overflow=false,zero=false;
        const uint64_t q=integer_divide_bits(c->s[k],c->s[j],width,&overflow,&zero);
        c->s[k]=(c->s[k]&~mask)|q;
        if (overflow) c->psw|=0x00400000u;
        if (zero) c->psw|=0x00200000u;
    } else if ((op&0xff00)==0x5e00 || (op&0xff38)==0x1700) {
        const bool immediate=(op&0xff00)==0x1700;
        const unsigned width=(op&(immediate?0x80u:0x40u))?32u:16u;
        const uint32_t mask=UINT32_MAX>>(32-width);
        if (!immediate) d=(op&0x80)?j:c->a[j];
        else {
            if (!fetch_word(c,bus,ctx,next,&d)) return JP_BUS_ERROR;
            next+=2;
            if (op&0x40) {
                if (!fetch_word(c,bus,ctx,next,&x)) return JP_BUS_ERROR;
                next+=2; d=(d<<16)|x;
            } else d=sx16(d);
        }
        bool overflow=false,zero=false;
        const uint32_t q=(uint32_t)integer_divide_bits(c->a[k],d,width,&overflow,&zero);
        c->a[k]=(c->a[k]&~mask)|q;
        if (overflow) c->psw|=0x40000000u;
        if (zero) c->psw|=0x20000000u;
    } else if ((op&0xffb8)==0x1208 || (op&0xffb8)==0x1288 ||
               (op&0xffb8)==0x1308 || (op&0xffb8)==0x1488 ||
               (op&0xffb8)==0x1588 || (op&0xffb8)==0x1508 ||
               (op&0xffb8)==0x1408 || (op&0xffb8)==0x1688 ||
               (op&0xffb8)==0x1788) {
        if (!fetch_word(c,bus,ctx,next,&d)) return JP_BUS_ERROR;
        next+=2;
        if (op&0x40) {
            if (!fetch_word(c,bus,ctx,next,&x)) return JP_BUS_ERROR;
            next+=2;
            d=d<<16|x;
        } else d=sx16(d);
        switch ((op>>8)&7u) {
        case 2: case 3: {
            const uint32_t low=(uint32_t)c->s[k];
            const uint32_t value=((op>>8)&7u)==3 ? low^d :
                (op&0x80)? low|d : low&d;
            c->s[k]=(c->s[k]&UINT64_C(0xffffffff00000000))|value;
            break;
        }
        case 4: case 5: {
            const uint32_t a=(uint32_t)c->s[k];
            const uint32_t v=(op&0x0100)?a-d:a+d;
            const bool sub=(op&0x0100u)!=0;
            const uint32_t mask=(op&0x80)?UINT32_MAX:0xffffu;
            const uint32_t sign=(op&0x80)?0x80000000u:0x8000u;
            c->s[k]=(c->s[k]&~(uint64_t)mask)|(v&mask);
            /* SUB returns the carry out of complement/add (no borrow). */
            c->scalar_test=sub?(a&mask)>=(d&mask):(uint64_t)(a&mask)+(d&mask)>mask;
            if (((a^v)&(sub?(a^d):~(a^d))&sign)!=0) c->psw|=0x00400000u;
            break;
        }
        case 6: c->s[k]=sx32((uint32_t)c->s[k]*d); break;
        case 7:
            if (!div_word((uint32_t)c->s[k],d,&c->s[k])) return JP_UNSUPPORTED;
            break;
        }
    } else if ((op&0xfff8)==0x7d00 || (op&0xfff8)==0x7d20 ||
               (op&0xff00)==0x0d00) {         /* psh.w Ak/Sk, pshea */
        if ((op&0xff00)==0x0d00) {
            if (!eff(c,bus,ctx,op,&next,&d)) return JP_BUS_ERROR;
        } else if (op&0x20) d=(uint32_t)c->s[k];
        else d=k?c->a[k]:c->a[0]-4u; /* C100 PSH A0 stores decremented SP. */
        if (!push_word(c,bus,ctx,d)) return JP_BUS_ERROR;
    } else if ((op&0xfff8)==0x7d28 || (op&0xfff8)==0x7d38) {
        const bool push=(op&0x10)==0;
        const uint32_t sp=c->a[0]-(push?8u:0u);
        if (!memory_long(bus,ctx,sp,push,&c->s[k])) return JP_BUS_ERROR;
        c->a[0]=push?sp:sp+8u;
    } else if ((op&0xfff8)==0x7d10 || (op&0xfff8)==0x7d30) {
        if (!bus(ctx,c->a[0],4,false,&d)) return JP_BUS_ERROR;
        /* C100 POP A0 loads the word into A0, overriding the increment.
         * CPU4000 adpspp.s compares the loaded value, not that value + 4. */
        c->a[0]+=4;
        if (op&0x20) c->s[k]=(c->s[k]&UINT64_C(0xffffffff00000000))|d;
        else c->a[k]=d;
    } else if ((op&0xff00)>=0x0100 && (op&0xff00)<=0x0700) {
        const unsigned cond=op>>8;
        const bool flag=cond<4?c->scalar_interrupts:cond<6?c->address_test:c->scalar_test;
        const bool take=cond==1 || flag==((cond&1u)!=0);
        if (!eff(c,bus,ctx,take?op:op&~0x80u,&next,&d)) return JP_BUS_ERROR;
        if (take) {
            /* The effective address changes the offset, not the current ring. */
            const uint32_t ring_mask=(c->pc&0x80000000u)?0x80000000u:0xe0000000u;
            next=(c->pc&ring_mask)|(d&~ring_mask);
        }
    } else if ((op&0xff00)==0x2000) {         /* CALL: 92-byte long frame */
        if (!eff(c,bus,ctx,op,&next,&d)) return JP_BUS_ERROR;
        const uint32_t frame=c->a[0]-92u;
        uint32_t psw=(jp_status_word(c)&~UINT32_C(0x06000000))|UINT32_C(0x04000000);
        if (!bus(ctx,frame,4,true,&next) || !bus(ctx,frame+4,4,true,&psw))
            return JP_BUS_ERROR;
        for (unsigned j=0;j<7;++j)
            if (!bus(ctx,frame+8+4*j,4,true,&c->a[7-j])) return JP_BUS_ERROR;
        for (unsigned j=0;j<7;++j)
            if (!memory_long(bus,ctx,frame+36+8*j,true,&c->s[7-j]))
                return JP_BUS_ERROR;
        c->a[0]=c->a[7]=frame;
        enter_call_psw(c);
        next=(c->pc&UINT32_C(0xe0000000))|(d&UINT32_C(0x1fffffff));
    } else if ((op&0xff00)==0x2100) {         /* calls: short frame */
        if (!eff(c,bus,ctx,op,&next,&d)) return JP_BUS_ERROR;
        const uint32_t frame=c->a[0]-16u;
        uint32_t saved[]={next,(jp_status_word(c)&~0x06000000u)|0x06000000u,c->a[7],c->a[6]};
        for (unsigned i=0;i<4;++i)
            if (!bus(ctx,frame+4*i,4,true,&saved[i])) return JP_BUS_ERROR;
        c->a[0]=c->a[7]=frame;
        enter_call_psw(c);
        next=d;
    } else if (op==0x7c90 || op==0x7ca8) {    /* rtn / rtnc */
        const uint32_t frame=c->a[7];
        uint32_t saved[4];
        for (unsigned i=0;i<4;++i)
            if (!bus(ctx,frame+4*i,4,false,&saved[i])) return JP_BUS_ERROR;
        const unsigned frl=saved[1]&0x06000000u;
        if ((!frl)!=(op==0x7ca8)) return JP_UNSUPPORTED;
        switch (frl) {
        case 0x06000000u:
            c->a[0]=frame+16u;
            c->a[7]=saved[2]; c->a[6]=saved[3];
            break;
        case 0x04000000u:
            for (unsigned j=0;j<7;++j)
                if (!bus(ctx,frame+8+4*j,4,false,&c->a[7-j])) return JP_BUS_ERROR;
            for (unsigned j=0;j<7;++j)
                if (!memory_long(bus,ctx,frame+36+8*j,false,&c->s[7-j]))
                    return JP_BUS_ERROR;
            c->a[0]=frame+92u;
            break;
        case 0:
        case 0x02000000u:
            if (op==0x7ca8) {
                uint32_t sp=frame+0x68;
                if (!bus(ctx,0x24,4,true,&sp)) return JP_BUS_ERROR;
            } else if ((saved[0]>>29)!=(c->pc>>29)) {
                uint32_t sp=frame+0x68;
                if (!bus(ctx,(c->pc&UINT32_C(0xe0000000))+0x48,4,true,&sp)) return JP_BUS_ERROR;
            }
            for (unsigned j=0;j<8;++j)
                if (!bus(ctx,frame+8+4*j,4,false,&c->a[7-j])) return JP_BUS_ERROR;
            for (unsigned j=0;j<8;++j)
                if (!memory_long(bus,ctx,frame+0x28+8*j,false,&c->s[7-j]))
                    return JP_BUS_ERROR;
            break;
        default: return JP_UNSUPPORTED;
        }
        c->psw=saved[1];
        c->address_test=(saved[1]>>31)!=0;
        c->scalar_test=(saved[1]&0x00800000u)!=0;
        next=saved[0];
    } else if ((op&0xff00)==0x2200) {         /* callq */
        if (!eff(c,bus,ctx,op,&next,&d) || !push_word(c,bus,ctx,next))
            return JP_BUS_ERROR;
        next=d;
    } else if (op==0x7c80) {                  /* rtnq */
        if (!bus(ctx,c->a[0],4,false,&next)) return JP_BUS_ERROR;
        c->a[0]+=4;
    } else if ((op&0xffc0)==0x4400) {         /* ldpa Aj,Ak */
        /* Atest signals translation failure (the boot branches
         * around HALT with BRA.F after each successful LDPA). */
        const uint32_t va=c->a[j];
        if (c->ldpa) {
            uint32_t pte_addr=0,pte=0,physical=0;
            const unsigned error=c->ldpa(ctx,va,&pte_addr,&pte,&physical);
            c->address_test=error!=0;
            if (j!=k && j!=5) c->a[j]=pte_addr;
            c->a[k]=pte;
            c->a[5]=error?error:physical;
        } else {
            c->address_test=!c->translate || !c->translate(ctx,va,&d);
            if (!c->address_test) {
                /* The destination receives the PTE; the DMA mapping
                 * code reads the translated address separately from A5. */
                c->a[k]=d;
                c->a[5]=(d&UINT32_C(0x7ffff000))|(va&4095u);
            }
        }
    } else if (op==0x7c20 || (op&0xfff8)==0x7c28 || op==0x7c30 || op==0x7c38) {
        /* Table 38 (C100): PATU and PATE also purge the I-cache. */
        if (c->purge_atu && (op==0x7c20 || (op&0xfff8)==0x7c28))
            c->purge_atu(ctx,op==0x7c20,c->a[k]);
        if (c->purge_icache && op!=0x7c38) c->purge_icache(ctx);
        if (c->purge_lcache && op!=0x7c30) c->purge_lcache(ctx);
    } else if (op==0x7000) {                  /* nop */
    } else if ((op&0xffb8)==0x1400 || (op&0xffb8)==0x1500 ||
               (op&0xffb8)==0x1480 || (op&0xffb8)==0x1580 ||
               (op&0xffb8)==0x1680 || (op&0xffb8)==0x1780 ||
               (op&0xffb8)==0x1200 || (op&0xffb8)==0x1280 || (op&0xffb8)==0x1300 ||
               (op&0xffb8)==0x1b80 || (op&0xffb8)==0x1c80 ||
               (op&0xffb8)==0x1d80 || (op&0xffb8)==0x1e80 || (op&0xffb8)==0x1f80 ||
               (op&0xffb8)==0x1b00 || (op&0xffb8)==0x1c00 ||
               (op&0xffb8)==0x1d00 || (op&0xffb8)==0x1e00 || (op&0xffb8)==0x1f00) {
        if (!fetch_word(c,bus,ctx,next,&d)) return JP_BUS_ERROR;
        next+=2;
        if (op&0x40) {
            if (!fetch_word(c,bus,ctx,next,&x)) return JP_BUS_ERROR;
            next+=2;
            d=d<<16|x;
        } else d=sx16(d);
        switch ((op>>8)&15u) {
        case 2: if(op&0x80) c->a[k]|=d; else c->a[k]&=d; break;
        case 3: c->a[k]^=d; break;
        case 4: case 5: address_add(c,k,d,(op&0x0100u)!=0,(op&0x80u)!=0); break;
        case 6: c->a[k]*=d; break;
        case 7: {
            uint64_t q;
            if (!div_word(c->a[k],d,&q)) return JP_UNSUPPORTED;
            c->a[k]=(uint32_t)q;
            break;
        }
        case 11: case 12: case 13: case 14: case 15: {
            const bool word=(op&0x80u)!=0;
            const uint32_t lhs=word?d:d&0xffffu, rhs=word?c->a[k]:c->a[k]&0xffffu;
            const uint32_t sign=word?0x80000000u:0x8000u;
            switch ((op>>8)&15u) {
            case 11: c->address_test=lhs==rhs; break;
            case 12: c->address_test=lhs<=rhs; break;
            case 13: c->address_test=lhs<rhs; break;
            case 14: c->address_test=(lhs^sign)<=(rhs^sign); break;
            case 15: c->address_test=(lhs^sign)<(rhs^sign); break;
            }
            break;
        }
        }
    } else if ((op&0xffb8)==0x1080) {         /* sysc ring,gate */
        const unsigned current=(c->pc>>31)?4u:c->pc>>29;
        uint32_t table,limit,handler,sp;
        if (!fetch_word(c,bus,ctx,next,&d)) return JP_BUS_ERROR;
        next+=2;
        if (op&0x40) {
            if (!fetch_word(c,bus,ctx,next,&x)) return JP_BUS_ERROR;
            next+=2; d=(d<<16)|x;
        } else d=sx16(d);
        /* The target ring comes from the high three bits of the
         * immediate, not from the instruction's low bits. */
        const unsigned ring=d>>29;
        const uint32_t page=ring<<29;
        d&=0x1fffffffu;
        if (ring>current || ring>4) {
            if (!jp_system_trap(c,bus,ctx,0x0802,&next)) return JP_UNSUPPORTED;
            goto instruction_done;
        }
        if (!bus(ctx,page+0x4c,4,false,&table) || !table ||
            !bus(ctx,table,4,false,&limit)) return JP_BUS_ERROR;
        if (d>=limit>>16) {
            if (!jp_system_trap(c,bus,ctx,0x0804,&next)) {
                fprintf(stderr,"C1 SYSC bad gate: ring=%u gate=%u table=%08x limit=%08x\n",ring,d,table,limit);
                return JP_UNSUPPORTED;
            }
            goto instruction_done;
        }
        if (!bus(ctx,table+4u*(d+1),4,false,&handler)) return JP_BUS_ERROR;
        /* C100 uses the caller's stack for an in-ring SYSC. Only an
         * inward call takes the destination SP from its page zero. */
        sp=c->a[0];
        if (ring<current && !bus(ctx,page+0x48,4,false,&sp)) return JP_BUS_ERROR;
        if (current>handler>>29 || !sp || (sp&3u)) {
            fprintf(stderr,"C1 SYSC gate rejected: ring=%u gate=%u target=%08x kernel SP=%08x\n",ring,d,handler,sp);
            return JP_UNSUPPORTED;
        }
        if (!push_extended(c,bus,ctx,sp-0x68,next)) return JP_BUS_ERROR;
        c->a[0]=c->a[7]=sp-0x68;
        /* SYSC clears the live PSW after saving it in the return block
         * (C Series Assembly Reference, pp. 460–461). */
        c->psw=0;
        c->address_test=c->scalar_test=false;
        next=page|(handler&UINT32_C(0x1ffffffe));
    } else if ((op&0xfff8)==0x7dc0) {         /* DIAG Ak */
        const unsigned subcode=c->a[k];
        if ((c->pc>>29)!=0) return JP_UNSUPPORTED;
        if (subcode==1 || subcode==2) {       /* Disable / enable logical cache */
            if (!c->enable_lcache) return JP_UNSUPPORTED;
            c->enable_lcache(ctx,subcode==2);
        } else if (subcode==5 || subcode==6) { /* Store/load ATcache data RAM at (A5) */
            if (!c->atcache_transfer) return JP_UNSUPPORTED;
            if (!c->atcache_transfer(ctx,c->a[5],subcode==6)) return JP_BUS_ERROR;
        } else if (subcode==11) {             /* Store SDR0..7 at (A5) */
            if (!c->sdr) return JP_UNSUPPORTED;
            for (unsigned v=0;v<8;++v) {
                d=c->sdr[v];
                if (!bus(ctx,c->a[5]+4u*v,4,true,&d)) return JP_BUS_ERROR;
            }
        } else if (subcode==17 || subcode==18) {
            /* C100 DIAG controls the permission for a later outer-ring HALT. */
            c->outer_halt_enabled=subcode==17;
        } else {
            if (!c->physical || (subcode!=15 && subcode!=16)) return JP_UNSUPPORTED;
            d=(uint16_t)c->s[0];
            if (!c->physical(ctx,c->a[5],2,subcode==15,&d)) return JP_BUS_ERROR;
            if (subcode==16) c->s[0]=(uint16_t)d;
        }
    } else if ((op&0xff00)==0x1000) {         /* halt */
        /* C Series Assembly Language Reference, p. 181: HALT
         * replaces Ak with the signed immediate before stopping. */
        if ((op&0xb8) || ((c->pc>>29)!=0 && !c->outer_halt_enabled)) return JP_UNSUPPORTED;
        if (!fetch_word(c,bus,ctx,next,&d)) return JP_BUS_ERROR;
        next+=2;
        if (op&0x40) {
            if (!fetch_word(c,bus,ctx,next,&x)) return JP_BUS_ERROR;
            next+=2;
            d=d<<16|x;
        } else d=sx16(d);
        c->halt_operand=c->a[k]=d;
        result=JP_HALT;
    } else {
        return JP_UNSUPPORTED;
    }
instruction_done:
    if (result==JP_STEP) {
        if (jp_arithmetic_trap_pending(c->psw)) {
            if (!jp_local_trap(c,bus,ctx,false,&next)) return JP_BUS_ERROR;
        } else if (tracing && (c->psw&0x08000000u) &&
                   !jp_local_trap(c,bus,ctx,true,&next)) return JP_BUS_ERROR;
    }
    c->pc=next;
    /* ENI always permits the next sequential instruction to execute
     * before hardware takes a pending interrupt (Assembly Ref p166). */
    c->interrupt_defer=op==0x7d40;
    ++c->retired;
    return result;

vector_fault:
    next=c->pc;
    if (!jp_trap_at(c,bus,ctx,0x1c,0,&next)) return JP_UNSUPPORTED;
    goto instruction_done;
}
