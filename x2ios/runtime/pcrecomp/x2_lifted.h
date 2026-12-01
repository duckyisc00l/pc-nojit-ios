/* Included first by every lifted translation unit (tools/lift64.py adds it).
 *
 * X2_DIRECT: a call or tail jump whose target is a literal address that the
 * generator lifted as a function entry.  It calls the lifted function
 * directly instead of searching the dispatch table on every call; the runtime
 * can still route it through dispatch() (x2_dispatch_all, set for X2_PROBE or
 * X2_NO_DIRECT=1) so call probes keep seeing every call.
 *
 * X2_RESTRICT: lifted functions take `CPU *X2_RESTRICT c`.  The CPU record is
 * host memory that guest code never addresses (guest loads and stores go to
 * guest addresses through rd/wr), so a guest store cannot change a register
 * field and the compiler may keep register and flag fields in host registers
 * between guest accesses.  -DX2_NO_RESTRICT removes it for comparison.
 *
 * Most lifted functions go further (tools/lift64.py localize): the parameter
 * is `gc`, the caller's record, and `c` points to a local copy whose address
 * reaches only inline helpers.  The copy is read from gc at entry and after
 * each call that leaves the function, and the fields changed since are
 * written to gc before such a call and at return; X2_DIRECT_G passes gc. */
#ifndef X2_LIFTED_H
#define X2_LIFTED_H

#include "cpu64.h"

#ifndef X2_UNLIKELY
#define X2_UNLIKELY(x) (x)
#endif

extern int x2_dispatch_all;

/* An indirect jmp the lifter classified as leaving the function (tail call)
 * reached an address inside it: stops with a report. */
void x2_bad_tail_jump(CPU *c, uint64_t target, uint64_t at);

#define X2_DIRECT_G(cpu, fn, va) \
    (X2_UNLIKELY(x2_dispatch_all) ? dispatch((cpu), (va)) : fn(cpu))
#define X2_DIRECT(fn, va) X2_DIRECT_G(c, fn, va)

#if defined(X2_NO_RESTRICT)
#define X2_RESTRICT
#elif defined(_MSC_VER) && !defined(__clang__)
#define X2_RESTRICT __restrict
#else
#define X2_RESTRICT restrict
#endif

/* Guest stack accesses: operands addressed from rsp, push and pop
 * (tools/lift64.py rewrites them to these).  A thread's stack is its own, so
 * these are plain accesses -- no ordering against other threads, no NULL
 * check (rsp is never 0) -- and the compiler may optimize them like any local
 * memory.  -DX2_STACK_ORDERED makes them the ordinary rd/wr for comparison. */
#if defined(X2_STACK_ORDERED)
#define srd8 rd8
#define srd16 rd16
#define srd32 rd32
#define srd64 rd64
#define swr8 wr8
#define swr16 wr16
#define swr32 wr32
#define swr64 wr64
#else
#define X2_STACK_RD(T, n) static inline T srd##n(uint64_t a) { T v; memcpy(&v, (const void *)(uintptr_t)a, sizeof v); return v; }
#define X2_STACK_WR(T, n) static inline void swr##n(uint64_t a, T v) { memcpy((void *)(uintptr_t)a, &v, sizeof v); }
X2_STACK_RD(uint8_t, 8)  X2_STACK_RD(uint16_t, 16) X2_STACK_RD(uint32_t, 32) X2_STACK_RD(uint64_t, 64)
X2_STACK_WR(uint8_t, 8)  X2_STACK_WR(uint16_t, 16) X2_STACK_WR(uint32_t, 32) X2_STACK_WR(uint64_t, 64)
#undef X2_STACK_RD
#undef X2_STACK_WR
#endif
static inline float  srdss(uint64_t a) { uint32_t b = srd32(a); float f; memcpy(&f, &b, 4); return f; }
static inline double srdsd(uint64_t a) { uint64_t b = srd64(a); double d; memcpy(&d, &b, 8); return d; }
static inline XMM    srdxm(uint64_t a) { XMM x; x.u64[0] = srd64(a); x.u64[1] = srd64(a + 8); return x; }
static inline void   swrss(uint64_t a, float v)  { uint32_t b; memcpy(&b, &v, 4); swr32(a, b); }
static inline void   swrsd(uint64_t a, double v) { uint64_t b; memcpy(&b, &v, 8); swr64(a, b); }
static inline void   swrxm(uint64_t a, XMM v)    { swr64(a, v.u64[0]); swr64(a + 8, v.u64[1]); }
static inline void   spush64(CPU *c, uint64_t v) { c->rsp -= 8; swr64(c->rsp, v); }
static inline uint64_t spop64(CPU *c) { uint64_t v = srd64(c->rsp); c->rsp += 8; return v; }

/* Flag helpers that store only the flags in m (EFLAGS bit positions), for
 * instructions whose other flags are overwritten before anything reads them
 * (tools/lift64.py flag_liveness).  m is a constant, so the unused
 * computations fold away; m == 0 leaves the bare arithmetic.  Same results as
 * the cpu64.h helpers they replace. */
#define X2F_CF 0x1u
#define X2F_PF 0x4u
#define X2F_AF 0x10u
#define X2F_ZF 0x40u
#define X2F_SF 0x80u
#define X2F_OF 0x800u
static inline uint64_t flags_logicz_m(unsigned m, CPU *c, uint64_t r, int sz) {
    r &= mask_sz(sz);
    if (m & X2F_CF) c->cf = 0;
    if (m & X2F_OF) c->of = 0;
    if (m & X2F_SF) c->sf = (r & signbit_sz(sz)) ? 1 : 0;
    if (m & X2F_ZF) c->zf = (r == 0);
    if (m & X2F_PF) c->pf = parity8((uint8_t)r);
    return r;
}
static inline uint64_t flags_add_m(unsigned m, CPU *c, uint64_t a, uint64_t b, int sz) {
    uint64_t k = mask_sz(sz), sb = signbit_sz(sz);
    a &= k; b &= k;
    uint64_t r = (a + b) & k;
    if (m & X2F_CF) c->cf = (r < a);
    if (m & X2F_ZF) c->zf = (r == 0);
    if (m & X2F_SF) c->sf = (r & sb) ? 1 : 0;
    if (m & X2F_OF) c->of = ((~(a ^ b) & (a ^ r)) & sb) ? 1 : 0;
    if (m & X2F_AF) c->af = ((a ^ b ^ r) >> 4) & 1;
    if (m & X2F_PF) c->pf = parity8((uint8_t)r);
    return r;
}
static inline uint64_t flags_sub_m(unsigned m, CPU *c, uint64_t a, uint64_t b, int sz) {
    uint64_t k = mask_sz(sz), sb = signbit_sz(sz);
    a &= k; b &= k;
    uint64_t r = (a - b) & k;
    if (m & X2F_CF) c->cf = (a < b);
    if (m & X2F_ZF) c->zf = (r == 0);
    if (m & X2F_SF) c->sf = (r & sb) ? 1 : 0;
    if (m & X2F_OF) c->of = (((a ^ b) & (a ^ r)) & sb) ? 1 : 0;
    if (m & X2F_AF) c->af = ((a ^ b ^ r) >> 4) & 1;
    if (m & X2F_PF) c->pf = parity8((uint8_t)r);
    return r;
}
/* inc/dec leave CF unchanged. */
static inline uint64_t flags_incs_m(unsigned m, CPU *c, uint64_t a, int sz) {
    return flags_add_m(m & ~X2F_CF, c, a, 1, sz);
}
static inline uint64_t flags_decs_m(unsigned m, CPU *c, uint64_t a, int sz) {
    return flags_sub_m(m & ~X2F_CF, c, a, 1, sz);
}

/* Packed SSE as vector operations.  The upstream lifter writes a packed op
 * lane by lane (dst.f32[i] = dst.f32[i] OP src.f32[i]); tools/lift64.py
 * rewrites the exact lane patterns into these macros -- the same per-lane
 * IEEE operation or bit operation -- so clang emits one NEON instruction
 * instead of relying on its SLP vectorizer to reassemble four lanes (it often
 * did not: a hot loop in Sekiro had 69 four-lane instructions, 121 with this).
 * `s` is always a local XMM copy, `d` an XMM lvalue.  Without vector
 * extensions the macros expand back to the lanes. */
#if defined(__clang__) || defined(__GNUC__)
typedef float x2_v4f __attribute__((vector_size(16), aligned(8), may_alias));
typedef uint32_t x2_v4u __attribute__((vector_size(16), aligned(8), may_alias));
typedef uint64_t x2_v2q __attribute__((vector_size(16), aligned(8), may_alias));
#define X2_V4F(x) (*(x2_v4f *)&(x))
#define X2_V4U(x) (*(x2_v4u *)&(x))
#define X2_V2Q(x) (*(x2_v2q *)&(x))
#define X2_PS_OP(d, op, s) (X2_V4F(d) = X2_V4F(d) op X2_V4F(s))
#define X2_PS_CMP(d, op, s) (X2_V4U(d) = (x2_v4u)(X2_V4F(d) op X2_V4F(s)))
#define X2_PS_NCMP(d, op, s) (X2_V4U(d) = ~(x2_v4u)(X2_V4F(d) op X2_V4F(s)))
#define X2_PS_SHUF(d, a, s, i0, i1, i2, i3)     (X2_V4U(d) = __builtin_shufflevector(X2_V4U(a), X2_V4U(s), i0, i1, 4 + (i2), 4 + (i3)))
#define X2_PQ_OP(d, op, s) (X2_V2Q(d) = X2_V2Q(d) op X2_V2Q(s))
#define X2_PQ_ANDN(d, s) (X2_V2Q(d) = ~X2_V2Q(d) & X2_V2Q(s))
#else
#define X2_PS_LANE(d, op, s, i) ((d).f32[i] = (d).f32[i] op (s).f32[i])
#define X2_PS_OP(d, op, s) (X2_PS_LANE(d, op, s, 0), X2_PS_LANE(d, op, s, 1), X2_PS_LANE(d, op, s, 2), X2_PS_LANE(d, op, s, 3))
#define X2_PS_CLANE(d, op, s, i, t) ((d).u32[i] = (((d).f32[i] op (s).f32[i]) ? t : ~t))
#define X2_PS_CMP(d, op, s) (X2_PS_CLANE(d, op, s, 0, 0xFFFFFFFFu), X2_PS_CLANE(d, op, s, 1, 0xFFFFFFFFu),                              X2_PS_CLANE(d, op, s, 2, 0xFFFFFFFFu), X2_PS_CLANE(d, op, s, 3, 0xFFFFFFFFu))
#define X2_PS_NCMP(d, op, s) (X2_PS_CLANE(d, op, s, 0, 0u), X2_PS_CLANE(d, op, s, 1, 0u),                               X2_PS_CLANE(d, op, s, 2, 0u), X2_PS_CLANE(d, op, s, 3, 0u))
#define X2_PS_SHUF(d, a, s, i0, i1, i2, i3)     ((d).u32[0] = (a).u32[i0], (d).u32[1] = (a).u32[i1], (d).u32[2] = (s).u32[i2], (d).u32[3] = (s).u32[i3])
#define X2_PQ_OP(d, op, s) ((d).u64[0] = (d).u64[0] op (s).u64[0], (d).u64[1] = (d).u64[1] op (s).u64[1])
#define X2_PQ_ANDN(d, s) ((d).u64[0] = ~(d).u64[0] & (s).u64[0], (d).u64[1] = ~(d).u64[1] & (s).u64[1])
#endif

#endif /* X2_LIFTED_H */
