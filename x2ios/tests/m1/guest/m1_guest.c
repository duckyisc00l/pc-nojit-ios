/* M1 guest: a Win64 test program without CRT. Each item prints tag=value; the native run's output is the expectation.
 * Covers: integers/flags, 128-bit multiply, bit operations, jump tables, indirect calls, recursion, scalar and packed SSE,
 * string instructions, lock atomics, guest->host->guest callbacks. TLS and C++ exceptions are in the second batch. */
#include <stdint.h>
#include <intrin.h>
#include <emmintrin.h>
#include "x2host.h"

int _fltused = 0; /* must be provided to use floating point without CRT */

static volatile uint64_t g_seed = 0x0123456789abcdefull;
static uint64_t g_buf[64];
static volatile int64_t g_counter;

__declspec(noinline) static uint64_t mix(uint64_t x)
{
    x ^= x >> 33; x *= 0xff51afd7ed558ccdull;
    x ^= x >> 33; x *= 0xc4ceb9fe1a85ec53ull;
    return x ^ (x >> 33);
}

/* ---- Integers and flags ---- */
__declspec(noinline) static uint64_t t_int(uint64_t s)
{
    uint64_t a = mix(s), b = mix(s + 1) | 1, hi, r = 0;
    int64_t sa = (int64_t)a;
    r += a / b + a % b;
    r += (uint64_t)(sa / (int64_t)(b >> 3 | 1)) + (uint64_t)(sa % 7);
    r += _umul128(a, b, &hi) ^ hi;
    r += (uint64_t)_mul128(sa, (int64_t)b, (int64_t *)&hi) + hi;
    r ^= _rotl64(a, 13) + _rotr64(b, 7);
    r += (a >> 17) + (uint64_t)(sa >> 23) + (b << 9);
    r += (uint32_t)a * (uint32_t)b;          /* 32-bit writes must zero-extend */
    unsigned char c = _addcarry_u64(0, a, b, &hi);
    c = _addcarry_u64(c, hi, ~a, &hi);
    r += hi + c;
    r += a < b ? a - b : b - a;               /* cmov / setcc */
    r += (int64_t)a < (int64_t)b;
    return r;
}

__declspec(noinline) static uint64_t t_bits(uint64_t s)
{
    uint64_t a = mix(s) | 0x100, r = 0;
    unsigned long idx;
    _BitScanForward64(&idx, a); r += idx;
    _BitScanReverse64(&idx, a); r += idx << 8;
    r += _byteswap_uint64(a) ^ _byteswap_ulong((unsigned long)a);
    r += __popcnt64(a);
    r += _bittest64((const int64_t *)&a, 37);
    r += __shiftleft128(a, ~a, 11) ^ __shiftright128(a, ~a, 5);
    return r;
}

/* ---- Dense switch -> jump table ---- */
__declspec(noinline) static uint64_t t_switch(uint64_t v)
{
    switch (v & 15) {
    case 0: return v * 3;      case 1: return v ^ 0x55;   case 2: return v + 1000;
    case 3: return v >> 2;     case 4: return ~v;         case 5: return v * v;
    case 6: return v - 77;     case 7: return v | 0xf0f0; case 8: return v << 3;
    case 9: return v & 0xff;   case 10: return v + v / 3; case 11: return v ^ (v >> 7);
    case 12: return 12345;     case 13: return v * 13;    case 14: return v - (v >> 1);
    default: return v + 15;
    }
}

/* ---- Indirect calls ---- */
static uint64_t op_add(uint64_t a, uint64_t b) { return a + b; }
static uint64_t op_mul(uint64_t a, uint64_t b) { return a * b; }
static uint64_t op_xor(uint64_t a, uint64_t b) { return a ^ (b << 1); }
static uint64_t op_sub(uint64_t a, uint64_t b) { return a - b * 3; }
typedef uint64_t (*binop)(uint64_t, uint64_t);
static binop const g_ops[4] = { op_add, op_mul, op_xor, op_sub };

typedef struct obj { const struct vt *vt; uint64_t val; } obj;
typedef struct vt { uint64_t (*get)(const obj *); uint64_t (*scale)(const obj *, uint64_t); } vt;
static uint64_t a_get(const obj *o) { return o->val + 1; }
static uint64_t a_scale(const obj *o, uint64_t k) { return o->val * k; }
static uint64_t b_get(const obj *o) { return o->val ^ 0xabcdef; }
static uint64_t b_scale(const obj *o, uint64_t k) { return o->val + k * 7; }
static const vt vt_a = { a_get, a_scale }, vt_b = { b_get, b_scale };

__declspec(noinline) static uint64_t t_indirect(uint64_t s)
{
    uint64_t r = s;
    for (int i = 0; i < 16; i++) r = g_ops[(r >> 3) & 3](r, (uint64_t)i + 1);
    obj objs[2] = { { &vt_a, s }, { &vt_b, s >> 4 } };
    for (int i = 0; i < 6; i++) {
        const obj *o = &objs[(r ^ (uint64_t)i) & 1];
        r += o->vt->get(o) + o->vt->scale(o, (uint64_t)i);
    }
    return r;
}

__declspec(noinline) static uint64_t fib(uint64_t n) { return n < 2 ? n : fib(n - 1) + fib(n - 2); }

/* ---- SSE ---- */
__declspec(noinline) static double t_scalar(uint64_t s)
{
    double x = (double)(int64_t)(mix(s) >> 12) / 4096.0, y = (double)(uint32_t)s + 0.25;
    float f = (float)x * 1.5f + (float)y;
    double r = x * y - x / (y + 1.0) + (double)f;
    r += _mm_cvtsd_f64(_mm_sqrt_pd(_mm_set1_pd(y)));
    r += (double)(int64_t)(x * 3.7);          /* cvttsd2si */
    r = r > 1e6 ? r - 1e6 : r + (x < y ? 2.0 : -2.0);
    return r;
}

static uint64_t fold_ps(__m128 v)
{
    __m128i i = _mm_castps_si128(v);
    return (uint64_t)_mm_cvtsi128_si64(i) ^ ((uint64_t)_mm_cvtsi128_si64(_mm_srli_si128(i, 8)) << 1);
}

__declspec(noinline) static uint64_t t_packed(uint64_t s)
{
    __m128 a = _mm_set_ps((float)(s & 0xff), 2.5f, -1.0f, (float)(s >> 60));
    __m128 b = _mm_set_ps(3.0f, (float)((s >> 8) & 0xff), 0.5f, -4.0f);
    uint64_t r = 0;
    r ^= fold_ps(_mm_add_ps(a, b)) + fold_ps(_mm_mul_ps(a, b));
    r ^= fold_ps(_mm_min_ps(a, b)) - fold_ps(_mm_max_ps(a, b));
    r ^= fold_ps(_mm_shuffle_ps(a, b, _MM_SHUFFLE(1, 3, 0, 2)));
    r += (uint64_t)_mm_movemask_ps(_mm_sub_ps(a, b));
    r ^= fold_ps(_mm_cmple_ps(a, b)) * 3;     /* cmpleps: a known pcrecomp bug */
    r ^= fold_ps(_mm_cmplt_ps(b, a)) * 5;
    __m128i ia = _mm_set_epi32((int)s, 7, -9, (int)(s >> 32));
    __m128i ib = _mm_set_epi32(3, (int)(s >> 16), 100000, -2);
    __m128i p = _mm_add_epi32(ia, ib);
    p = _mm_xor_si128(p, _mm_mullo_epi16(ia, ib));
    p = _mm_packs_epi32(p, _mm_sub_epi32(ia, ib));
    p = _mm_add_epi8(p, _mm_unpacklo_epi8(p, ia));
    r += (uint64_t)_mm_cvtsi128_si64(p) + (uint64_t)_mm_extract_epi16(p, 7);
    __m128d d = _mm_div_pd(_mm_set_pd(1.0, (double)s), _mm_set_pd(3.0, 7.0));
    r ^= (uint64_t)_mm_cvtsi128_si64(_mm_castpd_si128(d)) + (uint64_t)_mm_movemask_pd(_mm_cmplt_pd(d, _mm_set1_pd(0.5)));
    return r;
}

/* ---- String instructions and atomics ---- */
__declspec(noinline) static uint64_t t_mem(uint64_t s)
{
    uint64_t r = 0;
    __stosq((unsigned long long *)g_buf, s, 32);
    __movsq((unsigned long long *)(g_buf + 32), (const unsigned long long *)g_buf, 16);
    for (int i = 0; i < 64; i++) r = r * 31 + g_buf[i] + (uint64_t)i;
    __stosb((unsigned char *)g_buf + 3, 0x7f, 21);
    for (int i = 0; i < 8; i++) r ^= g_buf[i] << i;
    _InterlockedIncrement64(&g_counter);
    _InterlockedExchangeAdd64(&g_counter, 41);
    r += (uint64_t)_InterlockedCompareExchange64(&g_counter, 1000, 42);
    r += (uint64_t)_InterlockedExchange64(&g_counter, 7) + (uint64_t)g_counter;
    return r;
}

/* ---- Callbacks: host calls back into the guest ---- */
static uint64_t cb_body(uint64_t a, uint64_t b) { return t_switch(a) + fib(b & 15); }

void x2_entry(void)
{
    uint64_t s = g_seed, total = 0, v;
    v = t_int(s);       x2_out_u64("int", v);      total ^= v;
    v = t_bits(s);      x2_out_u64("bits", v);     total ^= v;
    v = 0;
    for (uint64_t i = 0; i < 64; i++) v = v * 7 + t_switch(mix(i) ^ s);
    x2_out_u64("switch", v);                       total ^= v;
    v = t_indirect(s);  x2_out_u64("indirect", v); total ^= v;
    v = fib(20);        x2_out_u64("fib", v);      total ^= v;
    double d = t_scalar(s);
    x2_out_f64("scalar", d);
    v = t_packed(s);    x2_out_u64("packed", v);   total ^= v;
    v = t_mem(s);       x2_out_u64("mem", v);      total ^= v;
    v = x2_callback(cb_body, s, 13);
    x2_out_u64("callback", v);                     total ^= v;
    x2_out_u64("total", total);
    x2_exit(0);
}
