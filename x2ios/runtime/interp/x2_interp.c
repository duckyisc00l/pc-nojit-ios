/* pc-nojit-ios: a no-JIT x86-64 interpreter for guest code the lifter missed.
 *
 * Installed as x2_unresolved_hook: when dispatch() reaches an address inside a
 * loaded module that has no lifted entry, the instructions are decoded (Zydis)
 * and executed one by one on the same CPU record the lifted code uses, with the
 * same cpu64.h helpers, so flags and edge cases match the translated code.
 *
 * Nothing is generated at run time: this is plain C, so it runs on a stock
 * iPhone with no JIT.  It is slow (every instruction is decoded each time it
 * runs); its job is to keep the program going, and to record which addresses it
 * ran so the next build can translate them (Documents/x2_interp_targets.txt).
 *
 * Calling convention, as the lifted code has it: on entry the guest stack's top
 * holds the return address; a function returns to C by doing `rsp += 8`.  A
 * guest `call` here pushes the return address and calls dispatch(), which comes
 * back once the callee has popped it.  A `ret` at the entry stack depth returns
 * to C.  A `jmp` to a lifted entry or a host function is a tail call:
 * dispatch() runs it and its `ret` consumes our caller's return address.
 *
 * X2_INTERP=0 turns the hook off; X2_INTERP_FORCE=1 interprets every function
 * (testing: the program must give the same answers as the translated build).
 */
#include "cpu64.h"

#ifndef ZYDIS_STATIC_BUILD
#define ZYDIS_STATIC_BUILD
#endif
#ifndef ZYCORE_STATIC_BUILD
#define ZYCORE_STATIC_BUILD
#endif
#include <Zydis/Zydis.h>

#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

void dispatch(CPU *c, uint64_t target);
extern void (*x2_unresolved_hook)(CPU *c, uint64_t target);
int x2_rt_classify(uint64_t target);   /* x2_pcrecomp.c: 1 lifted, 2 module code not lifted, 0 other */
extern int x2_interp_force;            /* x2_pcrecomp.c */
#if defined(X2_PORTABLE_SEG) || !defined(_MSC_VER)
extern uint8_t *x2_guest_teb(void);
#endif

/* ---------------------------------------------------------------- logging */
static pthread_mutex_t g_log_lock = PTHREAD_MUTEX_INITIALIZER;
static FILE *g_targets;
enum { SEEN_SLOTS = 4096 };
static uint64_t g_seen[SEEN_SLOTS];
static unsigned long g_insns;   /* instructions run, approximate (not atomic) */

static void note_target(uint64_t t)
{
    pthread_mutex_lock(&g_log_lock);
    uint32_t h = (uint32_t)((t * 0x9E3779B97F4A7C15ull) >> 52) & (SEEN_SLOTS - 1);
    for (uint32_t i = 0; i < SEEN_SLOTS; i++) {
        uint32_t k = (h + i) & (SEEN_SLOTS - 1);
        if (g_seen[k] == t) { pthread_mutex_unlock(&g_log_lock); return; }
        if (!g_seen[k]) { g_seen[k] = t; break; }
    }
    if (!g_targets) {
        char path[1200];
        const char *home = getenv("HOME");
        snprintf(path, sizeof path, "%s/Documents/x2_interp_targets.txt", home ? home : ".");
        g_targets = fopen(path, "a");
        if (!g_targets) g_targets = fopen("x2_interp_targets.txt", "a");
    }
    if (g_targets) { fprintf(g_targets, "%#llx\n", (unsigned long long)t); fflush(g_targets); }
    fprintf(stderr, "x2 interp: running %#llx (not translated)\n", (unsigned long long)t);
    pthread_mutex_unlock(&g_log_lock);
}

static void __attribute__((noreturn)) fail(const ZydisDecodedInstruction *in, uint64_t rip, const char *why)
{
    fprintf(stderr, "x2 interp: %s: %s at %#llx (%u bytes:", why,
            in ? ZydisMnemonicGetString(in->mnemonic) : "?", (unsigned long long)rip, in ? in->length : 0);
    for (unsigned i = 0; in && i < in->length; i++) fprintf(stderr, " %02x", rd8(rip + i));
    fprintf(stderr, ")\n");
    fflush(stderr);
    abort();
}

/* ---------------------------------------------------------------- operands */
typedef struct {
    CPU *c;
    const ZydisDecodedInstruction *in;
    const ZydisDecodedOperand *op;
    uint64_t rip, next;
} Ctx;

static uint64_t *gpr(CPU *c, ZydisRegister r)
{
    ZydisRegister big = ZydisRegisterGetLargestEnclosing(ZYDIS_MACHINE_MODE_LONG_64, r);
    if (big >= ZYDIS_REGISTER_RAX && big <= ZYDIS_REGISTER_R15) return &c->rax + (big - ZYDIS_REGISTER_RAX);
    return NULL;
}

static int is_high8(ZydisRegister r)
{
    return r == ZYDIS_REGISTER_AH || r == ZYDIS_REGISTER_CH || r == ZYDIS_REGISTER_DH || r == ZYDIS_REGISTER_BH;
}

static XMM *xmmr(CPU *c, ZydisRegister r)
{
    if (r >= ZYDIS_REGISTER_XMM0 && r <= ZYDIS_REGISTER_XMM15) return &c->xmm[r - ZYDIS_REGISTER_XMM0];
    return NULL;
}

static uint64_t ea(const Ctx *x, const ZydisDecodedOperand *o)
{
    CPU *c = x->c;
    uint64_t a = (uint64_t)o->mem.disp.value;
    if (o->mem.base == ZYDIS_REGISTER_RIP) a += x->next;
    else if (o->mem.base != ZYDIS_REGISTER_NONE) {
        uint64_t *p = gpr(c, o->mem.base);
        if (!p) fail(x->in, x->rip, "unsupported base register");
        uint64_t v = *p;
        if (ZydisRegisterGetWidth(ZYDIS_MACHINE_MODE_LONG_64, o->mem.base) == 32) v = (uint32_t)v;
        a += v;
    }
    if (o->mem.index != ZYDIS_REGISTER_NONE) {
        uint64_t *p = gpr(c, o->mem.index);
        if (!p) fail(x->in, x->rip, "unsupported index register");
        uint64_t v = *p;
        if (ZydisRegisterGetWidth(ZYDIS_MACHINE_MODE_LONG_64, o->mem.index) == 32) v = (uint32_t)v;
        a += v * (o->mem.scale ? o->mem.scale : 1);
    }
    if (x->in->address_width == 32) a = (uint32_t)a;
    return a;
}

/* address including the segment base (gs = this thread's TEB) */
static uint64_t addr(const Ctx *x, const ZydisDecodedOperand *o)
{
    uint64_t a = ea(x, o);
    if (o->mem.segment == ZYDIS_REGISTER_GS) a += (uint64_t)(uintptr_t)x2_guest_teb();
    return a;
}

static uint64_t mask(int sz) { return sz >= 8 ? ~0ull : ((1ull << (sz * 8)) - 1); }

static uint64_t rdm(uint64_t a, int sz)
{
    switch (sz) {
    case 1: return rd8(a);
    case 2: return rd16(a);
    case 4: return rd32(a);
    default: return rd64(a);
    }
}

static void wrm(uint64_t a, uint64_t v, int sz)
{
    switch (sz) {
    case 1: wr8(a, (uint8_t)v); break;
    case 2: wr16(a, (uint16_t)v); break;
    case 4: wr32(a, (uint32_t)v); break;
    default: wr64(a, v); break;
    }
}

static int osz(const ZydisDecodedOperand *o) { return o->size / 8; }

/* integer value of an operand, zero-extended from its size */
static uint64_t get(const Ctx *x, const ZydisDecodedOperand *o)
{
    switch (o->type) {
    case ZYDIS_OPERAND_TYPE_REGISTER: {
        if (is_high8(o->reg.value)) return (*gpr(x->c, o->reg.value) >> 8) & 0xFF;
        uint64_t *p = gpr(x->c, o->reg.value);
        if (p) return *p & mask(osz(o));
        XMM *m = xmmr(x->c, o->reg.value);
        if (m) return m->u64[0] & mask(osz(o) > 8 ? 8 : osz(o));
        fail(x->in, x->rip, "unsupported register operand");
    }
    case ZYDIS_OPERAND_TYPE_MEMORY: return rdm(addr(x, o), osz(o));
    case ZYDIS_OPERAND_TYPE_IMMEDIATE:
        return (o->imm.is_signed ? (uint64_t)o->imm.value.s : o->imm.value.u) & mask(osz(o));
    default: fail(x->in, x->rip, "unsupported operand type");
    }
}

/* immediate or register, sign-extended to `sz` bytes (for imm8 forms of 32/64-bit ops) */
static uint64_t get_sx(const Ctx *x, const ZydisDecodedOperand *o, int sz)
{
    if (o->type == ZYDIS_OPERAND_TYPE_IMMEDIATE)
        return (o->imm.is_signed ? (uint64_t)o->imm.value.s : o->imm.value.u) & mask(sz);
    return get(x, o) & mask(sz);
}

/* write with the x86 rules: 32-bit register writes zero the upper half,
 * 8/16-bit writes keep the rest */
static void set(const Ctx *x, const ZydisDecodedOperand *o, uint64_t v)
{
    int sz = osz(o);
    if (o->type == ZYDIS_OPERAND_TYPE_REGISTER) {
        if (is_high8(o->reg.value)) { SET8H(*gpr(x->c, o->reg.value), v); return; }
        uint64_t *p = gpr(x->c, o->reg.value);
        if (p) {
            switch (sz) {
            case 1: SET8L(*p, v); break;
            case 2: SET16(*p, v); break;
            case 4: SET32(*p, v); break;
            default: SET64(*p, v); break;
            }
            return;
        }
        XMM *m = xmmr(x->c, o->reg.value);
        if (m) { m->u64[0] = v; m->u64[1] = 0; return; }
        fail(x->in, x->rip, "unsupported register destination");
    }
    if (o->type == ZYDIS_OPERAND_TYPE_MEMORY) { wrm(addr(x, o), v, sz); return; }
    fail(x->in, x->rip, "unsupported destination");
}

/* 128-bit source: a register, or memory of the operand's size into the low bytes */
static XMM getx(const Ctx *x, const ZydisDecodedOperand *o)
{
    XMM r; memset(&r, 0, sizeof r);
    if (o->type == ZYDIS_OPERAND_TYPE_REGISTER) {
        XMM *m = xmmr(x->c, o->reg.value);
        if (m) return *m;
        uint64_t *p = gpr(x->c, o->reg.value);
        if (p) { r.u64[0] = *p & mask(osz(o)); return r; }
        fail(x->in, x->rip, "unsupported vector source");
    }
    if (o->type == ZYDIS_OPERAND_TYPE_MEMORY) {
        uint64_t a = addr(x, o);
        int n = osz(o);
        if (n >= 16) rd128(a, &r);
        else if (n == 8) r.u64[0] = rd64(a);
        else if (n == 4) r.u32[0] = rd32(a);
        else if (n == 2) r.u16[0] = rd16(a);
        else r.u8[0] = rd8(a);
        return r;
    }
    fail(x->in, x->rip, "unsupported vector operand");
}

static XMM *dstx(const Ctx *x, const ZydisDecodedOperand *o)
{
    XMM *m = o->type == ZYDIS_OPERAND_TYPE_REGISTER ? xmmr(x->c, o->reg.value) : NULL;
    if (!m) fail(x->in, x->rip, "vector destination is not an xmm register");
    return m;
}

/* ---------------------------------------------------------------- conditions */
static int cond(const CPU *c, ZydisMnemonic m)
{
    switch (m) {
    case ZYDIS_MNEMONIC_JO: case ZYDIS_MNEMONIC_SETO: case ZYDIS_MNEMONIC_CMOVO: return c->of;
    case ZYDIS_MNEMONIC_JNO: case ZYDIS_MNEMONIC_SETNO: case ZYDIS_MNEMONIC_CMOVNO: return !c->of;
    case ZYDIS_MNEMONIC_JB: case ZYDIS_MNEMONIC_SETB: case ZYDIS_MNEMONIC_CMOVB: return c->cf;
    case ZYDIS_MNEMONIC_JNB: case ZYDIS_MNEMONIC_SETNB: case ZYDIS_MNEMONIC_CMOVNB: return !c->cf;
    case ZYDIS_MNEMONIC_JZ: case ZYDIS_MNEMONIC_SETZ: case ZYDIS_MNEMONIC_CMOVZ: return c->zf;
    case ZYDIS_MNEMONIC_JNZ: case ZYDIS_MNEMONIC_SETNZ: case ZYDIS_MNEMONIC_CMOVNZ: return !c->zf;
    case ZYDIS_MNEMONIC_JBE: case ZYDIS_MNEMONIC_SETBE: case ZYDIS_MNEMONIC_CMOVBE: return c->cf || c->zf;
    case ZYDIS_MNEMONIC_JNBE: case ZYDIS_MNEMONIC_SETNBE: case ZYDIS_MNEMONIC_CMOVNBE: return !c->cf && !c->zf;
    case ZYDIS_MNEMONIC_JS: case ZYDIS_MNEMONIC_SETS: case ZYDIS_MNEMONIC_CMOVS: return c->sf;
    case ZYDIS_MNEMONIC_JNS: case ZYDIS_MNEMONIC_SETNS: case ZYDIS_MNEMONIC_CMOVNS: return !c->sf;
    case ZYDIS_MNEMONIC_JP: case ZYDIS_MNEMONIC_SETP: case ZYDIS_MNEMONIC_CMOVP: return c->pf;
    case ZYDIS_MNEMONIC_JNP: case ZYDIS_MNEMONIC_SETNP: case ZYDIS_MNEMONIC_CMOVNP: return !c->pf;
    case ZYDIS_MNEMONIC_JL: case ZYDIS_MNEMONIC_SETL: case ZYDIS_MNEMONIC_CMOVL: return c->sf != c->of;
    case ZYDIS_MNEMONIC_JNL: case ZYDIS_MNEMONIC_SETNL: case ZYDIS_MNEMONIC_CMOVNL: return c->sf == c->of;
    case ZYDIS_MNEMONIC_JLE: case ZYDIS_MNEMONIC_SETLE: case ZYDIS_MNEMONIC_CMOVLE: return c->zf || c->sf != c->of;
    case ZYDIS_MNEMONIC_JNLE: case ZYDIS_MNEMONIC_SETNLE: case ZYDIS_MNEMONIC_CMOVNLE: return !c->zf && c->sf == c->of;
    default: return -1;
    }
}

/* ---------------------------------------------------------------- helpers */
static int64_t sx(uint64_t v, int sz)
{
    switch (sz) {
    case 1: return (int8_t)v;
    case 2: return (int16_t)v;
    case 4: return (int32_t)v;
    default: return (int64_t)v;
    }
}

static uint64_t atomic_cas(uint64_t a, uint64_t cmp, uint64_t nv, int sz)
{
    switch (sz) {
    case 1: return atomic_cmpxchg8(a, (uint8_t)cmp, (uint8_t)nv);
    case 2: return atomic_cmpxchg16(a, (uint16_t)cmp, (uint16_t)nv);
    case 4: return atomic_cmpxchg32(a, (uint32_t)cmp, (uint32_t)nv);
    default: return atomic_cmpxchg64(a, cmp, nv);
    }
}

static int32_t cvt_i32(double v)
{
    double r = nearbyint(v);
    if (!(r >= -2147483648.0 && r < 2147483648.0)) return INT32_MIN;
    return (int32_t)r;
}

static int64_t cvt_i64(double v)
{
    double r = nearbyint(v);
    if (!(r >= -9223372036854775808.0 && r < 9223372036854775808.0)) return INT64_MIN;
    return (int64_t)r;
}

static double round_mode(double v, unsigned imm)
{
    if (imm & 4) return nearbyint(v);
    switch (imm & 3) {
    case 0: return nearbyint(v);
    case 1: return floor(v);
    case 2: return ceil(v);
    default: return trunc(v);
    }
}

static int cmp_pred(double a, double b, unsigned p)
{
    int un = a != a || b != b;
    switch (p & 7) {
    case 0: return !un && a == b;
    case 1: return !un && a < b;
    case 2: return !un && a <= b;
    case 3: return un;
    case 4: return un || a != b;
    case 5: return un || !(a < b);
    case 6: return un || !(a <= b);
    default: return !un;
    }
}

static int8_t sat8(int v) { return v > 127 ? 127 : v < -128 ? -128 : (int8_t)v; }
static uint8_t satu8(int v) { return v > 255 ? 255 : v < 0 ? 0 : (uint8_t)v; }
static int16_t sat16(int v) { return v > 32767 ? 32767 : v < -32768 ? -32768 : (int16_t)v; }
static uint16_t satu16(int v) { return v > 65535 ? 65535 : v < 0 ? 0 : (uint16_t)v; }

/* string-instruction element size from the mnemonic */
static int str_size(ZydisMnemonic m)
{
    switch (m) {
    case ZYDIS_MNEMONIC_MOVSB: case ZYDIS_MNEMONIC_STOSB: case ZYDIS_MNEMONIC_LODSB: case ZYDIS_MNEMONIC_CMPSB: case ZYDIS_MNEMONIC_SCASB: return 1;
    case ZYDIS_MNEMONIC_MOVSW: case ZYDIS_MNEMONIC_STOSW: case ZYDIS_MNEMONIC_LODSW: case ZYDIS_MNEMONIC_CMPSW: case ZYDIS_MNEMONIC_SCASW: return 2;
    case ZYDIS_MNEMONIC_MOVSD: case ZYDIS_MNEMONIC_STOSD: case ZYDIS_MNEMONIC_LODSD: case ZYDIS_MNEMONIC_CMPSD: case ZYDIS_MNEMONIC_SCASD: return 4;
    default: return 8;
    }
}

/* The direction flag is not in the CPU record (the lifter treats it as always
 * clear, as the Win64 ABI requires at calls); cld/std inside interpreted code
 * keep it here, per thread. */
static _Thread_local int t_df;

static int is_xmm_op(const ZydisDecodedOperand *o)
{
    return o->type == ZYDIS_OPERAND_TYPE_REGISTER && o->reg.value >= ZYDIS_REGISTER_XMM0 && o->reg.value <= ZYDIS_REGISTER_XMM31;
}

/* ---------------------------------------------------------------- the loop */
enum { GO_ON, GO_RETURN };

static int string_op(Ctx *x)
{
    CPU *c = x->c;
    const ZydisDecodedInstruction *in = x->in;
    ZydisMnemonic m = in->mnemonic;
    int sz = str_size(m);
    int64_t step = t_df ? -sz : sz;
    int rep = !!(in->attributes & (ZYDIS_ATTRIB_HAS_REP | ZYDIS_ATTRIB_HAS_REPE | ZYDIS_ATTRIB_HAS_REPNE));
    int repe = !!(in->attributes & ZYDIS_ATTRIB_HAS_REPE), repne = !!(in->attributes & ZYDIS_ATTRIB_HAS_REPNE);
    for (;;) {
        if (rep && c->rcx == 0) break;
        switch (m) {
        case ZYDIS_MNEMONIC_MOVSB: case ZYDIS_MNEMONIC_MOVSW: case ZYDIS_MNEMONIC_MOVSD: case ZYDIS_MNEMONIC_MOVSQ:
            wrm(c->rdi, rdm(c->rsi, sz), sz); c->rsi += step; c->rdi += step; break;
        case ZYDIS_MNEMONIC_STOSB: case ZYDIS_MNEMONIC_STOSW: case ZYDIS_MNEMONIC_STOSD: case ZYDIS_MNEMONIC_STOSQ:
            wrm(c->rdi, c->rax & mask(sz), sz); c->rdi += step; break;
        case ZYDIS_MNEMONIC_LODSB: case ZYDIS_MNEMONIC_LODSW: case ZYDIS_MNEMONIC_LODSD: case ZYDIS_MNEMONIC_LODSQ: {
            uint64_t v = rdm(c->rsi, sz); c->rsi += step;
            if (sz == 1) SET8L(c->rax, v); else if (sz == 2) SET16(c->rax, v); else if (sz == 4) SET32(c->rax, v); else c->rax = v;
            break; }
        case ZYDIS_MNEMONIC_CMPSB: case ZYDIS_MNEMONIC_CMPSW: case ZYDIS_MNEMONIC_CMPSD: case ZYDIS_MNEMONIC_CMPSQ:
            flags_sub(c, rdm(c->rsi, sz), rdm(c->rdi, sz), sz); c->rsi += step; c->rdi += step; break;
        case ZYDIS_MNEMONIC_SCASB: case ZYDIS_MNEMONIC_SCASW: case ZYDIS_MNEMONIC_SCASD: case ZYDIS_MNEMONIC_SCASQ:
            flags_sub(c, c->rax & mask(sz), rdm(c->rdi, sz), sz); c->rdi += step; break;
        default: fail(in, x->rip, "string op");
        }
        if (!rep) break;
        c->rcx--;
        if (repe && !c->zf) break;
        if (repne && c->zf) break;
    }
    return GO_ON;
}

/* integer read-modify-write ops (add, sub, and, ...), with lock support */
static int rmw(Ctx *x, uint64_t (*f)(CPU *, uint64_t, uint64_t, int), int write)
{
    CPU *c = x->c;
    const ZydisDecodedOperand *d = &x->op[0];
    int sz = osz(d);
    uint64_t s = x->in->operand_count_visible > 1 ? get_sx(x, &x->op[1], sz) : 0;
    if (write && (x->in->attributes & ZYDIS_ATTRIB_HAS_LOCK) && d->type == ZYDIS_OPERAND_TYPE_MEMORY) {
        uint64_t a = addr(x, d);
        for (;;) {
            uint64_t old = rdm(a, sz);
            CPU tmp = *c;
            uint64_t r = f(&tmp, old, s, sz);
            if (atomic_cas(a, old, r, sz) == old) { *c = tmp; return GO_ON; }
        }
    }
    uint64_t r = f(c, get(x, d), s, sz);
    if (write) set(x, d, r);
    return GO_ON;
}

static uint64_t f_add(CPU *c, uint64_t a, uint64_t b, int sz) { return flags_add(c, a, b, sz); }
static uint64_t f_adc(CPU *c, uint64_t a, uint64_t b, int sz) { return flags_adc(c, a, b, sz); }
static uint64_t f_sub(CPU *c, uint64_t a, uint64_t b, int sz) { return flags_sub(c, a, b, sz); }
static uint64_t f_sbb(CPU *c, uint64_t a, uint64_t b, int sz) { return flags_sbb(c, a, b, sz); }
static uint64_t f_and(CPU *c, uint64_t a, uint64_t b, int sz) { return flags_logicz(c, a & b, sz); }
static uint64_t f_or (CPU *c, uint64_t a, uint64_t b, int sz) { return flags_logicz(c, a | b, sz); }
static uint64_t f_xor(CPU *c, uint64_t a, uint64_t b, int sz) { return flags_logicz(c, a ^ b, sz); }
static uint64_t f_inc(CPU *c, uint64_t a, uint64_t b, int sz) { (void)b; return flags_incs(c, a, sz); }
static uint64_t f_dec(CPU *c, uint64_t a, uint64_t b, int sz) { (void)b; return flags_decs(c, a, sz); }
static uint64_t f_neg(CPU *c, uint64_t a, uint64_t b, int sz) { (void)b; return flags_sub(c, 0, a, sz); }
static uint64_t f_not(CPU *c, uint64_t a, uint64_t b, int sz) { (void)c; (void)b; return ~a & mask(sz); }

static int vector_op(Ctx *x);

/* one instruction; sets c->rip to the next instruction unless it branches */
static int step(Ctx *x, uint64_t entry_rsp)
{
    CPU *c = x->c;
    const ZydisDecodedInstruction *in = x->in;
    const ZydisDecodedOperand *op = x->op;
    ZydisMnemonic m = in->mnemonic;
    int nvis = in->operand_count_visible;
    c->rip = x->next;

    int cc = cond(c, m);
    switch (m) {
    /* ---- moves */
    case ZYDIS_MNEMONIC_MOV:
        set(x, &op[0], get_sx(x, &op[1], osz(&op[0])));
        return GO_ON;
    case ZYDIS_MNEMONIC_MOVZX:
        set(x, &op[0], get(x, &op[1]));
        return GO_ON;
    case ZYDIS_MNEMONIC_MOVSX: case ZYDIS_MNEMONIC_MOVSXD:
        set(x, &op[0], (uint64_t)sx(get(x, &op[1]), osz(&op[1])));
        return GO_ON;
    case ZYDIS_MNEMONIC_LEA:
        set(x, &op[0], ea(x, &op[1]));
        return GO_ON;
    case ZYDIS_MNEMONIC_XCHG: {
        if (op[0].type == ZYDIS_OPERAND_TYPE_MEMORY || op[1].type == ZYDIS_OPERAND_TYPE_MEMORY) {
            const ZydisDecodedOperand *mo = op[0].type == ZYDIS_OPERAND_TYPE_MEMORY ? &op[0] : &op[1];
            const ZydisDecodedOperand *ro = mo == &op[0] ? &op[1] : &op[0];
            int sz = osz(mo);
            uint64_t a = addr(x, mo), v = get(x, ro), old;
            if (sz == 4) old = atomic_xchg32(a, (uint32_t)v);
            else if (sz == 8) old = atomic_xchg64(a, v);
            else { do old = rdm(a, sz); while (atomic_cas(a, old, v, sz) != old); }
            set(x, ro, old);
        } else {
            uint64_t a = get(x, &op[0]), b = get(x, &op[1]);
            set(x, &op[0], b); set(x, &op[1], a);
        }
        return GO_ON; }
    case ZYDIS_MNEMONIC_CMPXCHG: {
        int sz = osz(&op[0]);
        uint64_t acc = c->rax & mask(sz), nv = get(x, &op[1]), old;
        if (op[0].type == ZYDIS_OPERAND_TYPE_MEMORY) old = atomic_cas(addr(x, &op[0]), acc, nv, sz);
        else { old = get(x, &op[0]); if (old == acc) set(x, &op[0], nv); }
        flags_sub(c, acc, old, sz);
        if (!c->zf) { ZydisDecodedOperand ra = op[0]; ra.type = ZYDIS_OPERAND_TYPE_REGISTER;
            ra.reg.value = sz == 1 ? ZYDIS_REGISTER_AL : sz == 2 ? ZYDIS_REGISTER_AX : sz == 4 ? ZYDIS_REGISTER_EAX : ZYDIS_REGISTER_RAX;
            set(x, &ra, old); }
        return GO_ON; }
    case ZYDIS_MNEMONIC_XADD: {
        int sz = osz(&op[0]);
        uint64_t s = get(x, &op[1]), old;
        if (op[0].type == ZYDIS_OPERAND_TYPE_MEMORY) {
            uint64_t a = addr(x, &op[0]);
            if (sz == 4) old = atomic_xadd32(a, (uint32_t)s);
            else if (sz == 8) old = atomic_xadd64(a, s);
            else { do old = rdm(a, sz); while (atomic_cas(a, old, (old + s) & mask(sz), sz) != old); }
            flags_add(c, old, s, sz);
        } else {
            old = get(x, &op[0]);
            set(x, &op[0], flags_add(c, old, s, sz));
        }
        set(x, &op[1], old);
        return GO_ON; }
    case ZYDIS_MNEMONIC_BSWAP: {
        uint64_t v = get(x, &op[0]);
        set(x, &op[0], osz(&op[0]) == 8 ? op_bswap64(v) : op_bswap32(v));
        return GO_ON; }

    /* ---- arithmetic */
    case ZYDIS_MNEMONIC_ADD: return rmw(x, f_add, 1);
    case ZYDIS_MNEMONIC_ADC: return rmw(x, f_adc, 1);
    case ZYDIS_MNEMONIC_SUB: return rmw(x, f_sub, 1);
    case ZYDIS_MNEMONIC_SBB: return rmw(x, f_sbb, 1);
    case ZYDIS_MNEMONIC_AND: return rmw(x, f_and, 1);
    case ZYDIS_MNEMONIC_OR:  return rmw(x, f_or, 1);
    case ZYDIS_MNEMONIC_XOR: return rmw(x, f_xor, 1);
    case ZYDIS_MNEMONIC_CMP: return rmw(x, f_sub, 0);
    case ZYDIS_MNEMONIC_TEST: return rmw(x, f_and, 0);
    case ZYDIS_MNEMONIC_INC: return rmw(x, f_inc, 1);
    case ZYDIS_MNEMONIC_DEC: return rmw(x, f_dec, 1);
    case ZYDIS_MNEMONIC_NEG: return rmw(x, f_neg, 1);
    case ZYDIS_MNEMONIC_NOT: return rmw(x, f_not, 1);

    case ZYDIS_MNEMONIC_IMUL: {
        if (nvis == 1) {
            int sz = osz(&op[0]);
            int64_t s = sx(get(x, &op[0]), sz);
            if (sz == 8) {
                uint64_t hi, lo = muls64_128((int64_t)c->rax, s, &hi);
                c->rax = lo; c->rdx = hi;
                c->cf = c->of = (hi != (((int64_t)lo < 0) ? ~0ull : 0));
            } else {
                int64_t r = sx(c->rax, sz) * s;
                if (sz == 1) { SET16(c->rax, (uint64_t)r); c->cf = c->of = (r != (int8_t)r); }
                else if (sz == 2) { SET16(c->rax, (uint64_t)r); SET16(c->rdx, (uint64_t)r >> 16); c->cf = c->of = (r != (int16_t)r); }
                else { SET32(c->rax, (uint64_t)r); SET32(c->rdx, (uint64_t)r >> 32); c->cf = c->of = (r != (int32_t)r); }
            }
            return GO_ON;
        }
        int sz = osz(&op[0]);
        int64_t a = sx(nvis == 3 ? get(x, &op[1]) : get(x, &op[0]), sz);
        int64_t b = sx(get_sx(x, nvis == 3 ? &op[2] : &op[1], sz), sz);
        uint64_t hi, lo = muls64_128(a, b, &hi);
        if (sz == 8) c->cf = c->of = (hi != (((int64_t)lo < 0) ? ~0ull : 0));
        else c->cf = c->of = ((int64_t)lo != sx(lo, sz));
        set(x, &op[0], lo);
        return GO_ON; }
    case ZYDIS_MNEMONIC_MUL: {
        int sz = osz(&op[0]);
        uint64_t s = get(x, &op[0]);
        if (sz == 8) { uint64_t hi, lo = mulu64_128(c->rax, s, &hi); c->rax = lo; c->rdx = hi; c->cf = c->of = hi != 0; }
        else {
            uint64_t r = (c->rax & mask(sz)) * s;
            if (sz == 1) { SET16(c->rax, r); c->cf = c->of = (r >> 8) != 0; }
            else if (sz == 2) { SET16(c->rax, r); SET16(c->rdx, r >> 16); c->cf = c->of = (r >> 16) != 0; }
            else { SET32(c->rax, r); SET32(c->rdx, r >> 32); c->cf = c->of = (r >> 32) != 0; }
        }
        return GO_ON; }
    case ZYDIS_MNEMONIC_DIV: case ZYDIS_MNEMONIC_IDIV: {
        int sz = osz(&op[0]);
        uint64_t d = get(x, &op[0]);
        if (d == 0) fail(in, x->rip, "divide by zero");
        if (sz == 8) { if (m == ZYDIS_MNEMONIC_DIV) op_div64(c, d, x->rip); else op_idiv64(c, (int64_t)d, x->rip); return GO_ON; }
        if (m == ZYDIS_MNEMONIC_DIV) {
            uint64_t n = sz == 1 ? (c->rax & 0xFFFF) : sz == 2 ? (((c->rdx & 0xFFFF) << 16) | (c->rax & 0xFFFF)) : (((c->rdx & 0xFFFFFFFF) << 32) | (c->rax & 0xFFFFFFFF));
            uint64_t q = n / d, r = n % d;
            if (q > mask(sz)) fail(in, x->rip, "divide overflow");
            if (sz == 1) { SET8L(c->rax, q); SET8H(c->rax, r); }
            else if (sz == 2) { SET16(c->rax, q); SET16(c->rdx, r); }
            else { SET32(c->rax, q); SET32(c->rdx, r); }
        } else {
            int64_t n = sz == 1 ? (int16_t)c->rax : sz == 2 ? (int32_t)(((c->rdx & 0xFFFF) << 16) | (c->rax & 0xFFFF))
                                                            : (int64_t)(((c->rdx & 0xFFFFFFFF) << 32) | (c->rax & 0xFFFFFFFF));
            int64_t ds = sx(d, sz), q = n / ds, r = n % ds;
            if (q != sx((uint64_t)q, sz)) fail(in, x->rip, "divide overflow");
            if (sz == 1) { SET8L(c->rax, q); SET8H(c->rax, r); }
            else if (sz == 2) { SET16(c->rax, q); SET16(c->rdx, r); }
            else { SET32(c->rax, q); SET32(c->rdx, r); }
        }
        return GO_ON; }

    /* ---- shifts and bits */
    case ZYDIS_MNEMONIC_SHL: case ZYDIS_MNEMONIC_SHR: case ZYDIS_MNEMONIC_SAR:
    case ZYDIS_MNEMONIC_ROL: case ZYDIS_MNEMONIC_ROR: case ZYDIS_MNEMONIC_RCL: case ZYDIS_MNEMONIC_RCR: {
        int sz = osz(&op[0]);
        uint64_t v = get(x, &op[0]), n = nvis > 1 ? get(x, &op[1]) : 1, r;
        switch (m) {
        case ZYDIS_MNEMONIC_SHL: r = op_shl(c, v, n, sz); break;
        case ZYDIS_MNEMONIC_SHR: r = op_shr(c, v, n, sz); break;
        case ZYDIS_MNEMONIC_SAR: r = op_sar(c, v, n, sz); break;
        case ZYDIS_MNEMONIC_ROL: r = op_rol(c, v, n, sz); break;
        case ZYDIS_MNEMONIC_ROR: r = op_ror(c, v, n, sz); break;
        case ZYDIS_MNEMONIC_RCL: r = op_rcl(c, v, n, sz); break;
        default: r = op_rcr(c, v, n, sz); break;
        }
        set(x, &op[0], r);
        return GO_ON; }
    case ZYDIS_MNEMONIC_SHLD: case ZYDIS_MNEMONIC_SHRD: {
        int sz = osz(&op[0]);
        uint64_t d = get(x, &op[0]), s = get(x, &op[1]), n = get(x, &op[2]);
        set(x, &op[0], m == ZYDIS_MNEMONIC_SHLD ? op_shld(c, d, s, n, sz) : op_shrd(c, d, s, n, sz));
        return GO_ON; }
    case ZYDIS_MNEMONIC_BT: case ZYDIS_MNEMONIC_BTS: case ZYDIS_MNEMONIC_BTR: case ZYDIS_MNEMONIC_BTC: {
        int sz = osz(&op[0]);
        uint64_t n = get(x, &op[1]);
        if (op[0].type == ZYDIS_OPERAND_TYPE_MEMORY && op[1].type == ZYDIS_OPERAND_TYPE_REGISTER) {
            int64_t off = sx(n, osz(&op[1]));
            int bits = sz * 8;
            int64_t word = off >= 0 ? off / bits : -((-off + bits - 1) / bits);
            uint64_t a = addr(x, &op[0]) + (uint64_t)(word * sz);
            uint64_t v = rdm(a, sz), b = (uint64_t)(off - word * bits);
            uint64_t r = m == ZYDIS_MNEMONIC_BT ? op_bt(c, v, b, sz) : m == ZYDIS_MNEMONIC_BTS ? op_bts(c, v, b, sz)
                       : m == ZYDIS_MNEMONIC_BTR ? op_btr(c, v, b, sz) : op_btc(c, v, b, sz);
            if (m != ZYDIS_MNEMONIC_BT) wrm(a, r, sz);
            return GO_ON;
        }
        uint64_t v = get(x, &op[0]);
        uint64_t r = m == ZYDIS_MNEMONIC_BT ? op_bt(c, v, n, sz) : m == ZYDIS_MNEMONIC_BTS ? op_bts(c, v, n, sz)
                   : m == ZYDIS_MNEMONIC_BTR ? op_btr(c, v, n, sz) : op_btc(c, v, n, sz);
        if (m != ZYDIS_MNEMONIC_BT) set(x, &op[0], r);
        return GO_ON; }
    case ZYDIS_MNEMONIC_BSF: case ZYDIS_MNEMONIC_BSR: {
        int sz = osz(&op[0]);
        uint64_t old = get(x, &op[0]), v = get(x, &op[1]);
        set(x, &op[0], m == ZYDIS_MNEMONIC_BSF ? op_bsf(c, old, v, sz) : op_bsr(c, old, v, sz));
        return GO_ON; }
    case ZYDIS_MNEMONIC_TZCNT: case ZYDIS_MNEMONIC_LZCNT: {
        int sz = osz(&op[0]), bits = sz * 8;
        uint64_t v = get(x, &op[1]) & mask(sz), r;
        if (!v) r = (uint64_t)bits;
        else if (m == ZYDIS_MNEMONIC_TZCNT) r = (uint64_t)__builtin_ctzll(v);
        else r = (uint64_t)(__builtin_clzll(v) - (64 - bits));
        c->cf = v == 0; c->zf = r == 0;
        set(x, &op[0], r);
        return GO_ON; }
    case ZYDIS_MNEMONIC_POPCNT:
        set(x, &op[0], op_popcnt(c, get(x, &op[1])));
        return GO_ON;

    /* ---- sign extension of rax */
    case ZYDIS_MNEMONIC_CBW: SET16(c->rax, (uint64_t)(int8_t)c->rax); return GO_ON;
    case ZYDIS_MNEMONIC_CWDE: SET32(c->rax, (uint64_t)(int16_t)c->rax); return GO_ON;
    case ZYDIS_MNEMONIC_CDQE: c->rax = (uint64_t)(int32_t)c->rax; return GO_ON;
    case ZYDIS_MNEMONIC_CWD: SET16(c->rdx, ((int16_t)c->rax < 0) ? 0xFFFF : 0); return GO_ON;
    case ZYDIS_MNEMONIC_CDQ: SET32(c->rdx, ((int32_t)c->rax < 0) ? 0xFFFFFFFFu : 0); return GO_ON;
    case ZYDIS_MNEMONIC_CQO: c->rdx = ((int64_t)c->rax < 0) ? ~0ull : 0; return GO_ON;

    /* ---- stack */
    case ZYDIS_MNEMONIC_PUSH: {
        uint64_t v = get_sx(x, &op[0], 8);
        if (osz(&op[0]) == 2) { c->rsp -= 2; wr16(c->rsp, (uint16_t)v); }
        else push64(c, v);
        return GO_ON; }
    case ZYDIS_MNEMONIC_POP: {
        uint64_t v = pop64(c);
        set(x, &op[0], v);
        return GO_ON; }
    case ZYDIS_MNEMONIC_PUSHFQ: push64(c, eflags_pack(c)); return GO_ON;
    case ZYDIS_MNEMONIC_POPFQ: eflags_unpack(c, pop64(c)); return GO_ON;
    case ZYDIS_MNEMONIC_LAHF: SET8H(c->rax, eflags_pack(c)); return GO_ON;
    case ZYDIS_MNEMONIC_SAHF: eflags_unpack(c, (eflags_pack(c) & ~0xFFull) | ((c->rax >> 8) & 0xFF)); return GO_ON;
    case ZYDIS_MNEMONIC_LEAVE: c->rsp = c->rbp; c->rbp = pop64(c); return GO_ON;

    /* ---- control flow */
    case ZYDIS_MNEMONIC_CALL: {
        uint64_t t = op[0].type == ZYDIS_OPERAND_TYPE_IMMEDIATE ? x->next + (uint64_t)op[0].imm.value.s : get(x, &op[0]);
        push64(c, x->next);
        dispatch(c, t);
        c->rip = x->next;
        return GO_ON; }
    case ZYDIS_MNEMONIC_RET: {
        uint64_t extra = nvis ? get(x, &op[0]) : 0;
        if (c->rsp == entry_rsp) { c->rsp += 8 + extra; return GO_RETURN; }
        c->rip = pop64(c);       /* push/ret used as a jump */
        c->rsp += extra;
        return GO_ON; }
    case ZYDIS_MNEMONIC_JMP: {
        uint64_t t = op[0].type == ZYDIS_OPERAND_TYPE_IMMEDIATE ? x->next + (uint64_t)op[0].imm.value.s : get(x, &op[0]);
        int k = x2_rt_classify(t);
        if (k == 2) { c->rip = t; return GO_ON; }
        /* lifted function or host/HLE address: a tail call */
        if (c->rsp != entry_rsp) fail(in, x->rip, "tail call with a changed stack");
        dispatch(c, t);
        return GO_RETURN; }
    case ZYDIS_MNEMONIC_JCXZ: case ZYDIS_MNEMONIC_JECXZ: case ZYDIS_MNEMONIC_JRCXZ: {
        uint64_t v = m == ZYDIS_MNEMONIC_JRCXZ ? c->rcx : m == ZYDIS_MNEMONIC_JECXZ ? (uint32_t)c->rcx : (uint16_t)c->rcx;
        if (!v) c->rip = x->next + (uint64_t)op[0].imm.value.s;
        return GO_ON; }
    case ZYDIS_MNEMONIC_LOOP: case ZYDIS_MNEMONIC_LOOPE: case ZYDIS_MNEMONIC_LOOPNE: {
        c->rcx--;
        int take = c->rcx != 0 && (m == ZYDIS_MNEMONIC_LOOP || (m == ZYDIS_MNEMONIC_LOOPE ? c->zf : !c->zf));
        if (take) c->rip = x->next + (uint64_t)op[0].imm.value.s;
        return GO_ON; }

    /* ---- strings */
    case ZYDIS_MNEMONIC_MOVSB: case ZYDIS_MNEMONIC_MOVSW: case ZYDIS_MNEMONIC_MOVSQ:
    case ZYDIS_MNEMONIC_STOSB: case ZYDIS_MNEMONIC_STOSW: case ZYDIS_MNEMONIC_STOSD: case ZYDIS_MNEMONIC_STOSQ:
    case ZYDIS_MNEMONIC_LODSB: case ZYDIS_MNEMONIC_LODSW: case ZYDIS_MNEMONIC_LODSD: case ZYDIS_MNEMONIC_LODSQ:
    case ZYDIS_MNEMONIC_CMPSB: case ZYDIS_MNEMONIC_CMPSW: case ZYDIS_MNEMONIC_CMPSQ:
    case ZYDIS_MNEMONIC_SCASB: case ZYDIS_MNEMONIC_SCASW: case ZYDIS_MNEMONIC_SCASD: case ZYDIS_MNEMONIC_SCASQ:
        return string_op(x);
    case ZYDIS_MNEMONIC_MOVSD: case ZYDIS_MNEMONIC_CMPSD:
        if (nvis == 0 || !(is_xmm_op(&op[0]) || is_xmm_op(&op[1]))) return string_op(x);
        return vector_op(x);
    case ZYDIS_MNEMONIC_CLD: t_df = 0; return GO_ON;
    case ZYDIS_MNEMONIC_STD: t_df = 1; return GO_ON;

    /* ---- flags */
    case ZYDIS_MNEMONIC_CLC: c->cf = 0; return GO_ON;
    case ZYDIS_MNEMONIC_STC: c->cf = 1; return GO_ON;
    case ZYDIS_MNEMONIC_CMC: c->cf = !c->cf; return GO_ON;

    /* ---- misc */
    case ZYDIS_MNEMONIC_NOP: case ZYDIS_MNEMONIC_PAUSE: case ZYDIS_MNEMONIC_ENDBR64: case ZYDIS_MNEMONIC_PREFETCHT0:
    case ZYDIS_MNEMONIC_PREFETCHT1: case ZYDIS_MNEMONIC_PREFETCHT2: case ZYDIS_MNEMONIC_PREFETCHNTA: case ZYDIS_MNEMONIC_PREFETCHW:
    case ZYDIS_MNEMONIC_LFENCE: case ZYDIS_MNEMONIC_SFENCE:
        return GO_ON;
    case ZYDIS_MNEMONIC_MFENCE: __atomic_thread_fence(__ATOMIC_SEQ_CST); return GO_ON;
    case ZYDIS_MNEMONIC_CPUID: do_cpuid(c); return GO_ON;
    case ZYDIS_MNEMONIC_RDTSC: {
        struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
        uint64_t t = (uint64_t)ts.tv_sec * 3000000000ull + (uint64_t)ts.tv_nsec * 3;
        SET32(c->rax, t); SET32(c->rdx, t >> 32);
        return GO_ON; }
    case ZYDIS_MNEMONIC_INT3: case ZYDIS_MNEMONIC_UD2: case ZYDIS_MNEMONIC_HLT:
        fail(in, x->rip, "trap instruction");
    default: break;
    }
    if (cc >= 0) {
        switch (m) {
        case ZYDIS_MNEMONIC_SETO: case ZYDIS_MNEMONIC_SETNO: case ZYDIS_MNEMONIC_SETB: case ZYDIS_MNEMONIC_SETNB:
        case ZYDIS_MNEMONIC_SETZ: case ZYDIS_MNEMONIC_SETNZ: case ZYDIS_MNEMONIC_SETBE: case ZYDIS_MNEMONIC_SETNBE:
        case ZYDIS_MNEMONIC_SETS: case ZYDIS_MNEMONIC_SETNS: case ZYDIS_MNEMONIC_SETP: case ZYDIS_MNEMONIC_SETNP:
        case ZYDIS_MNEMONIC_SETL: case ZYDIS_MNEMONIC_SETNL: case ZYDIS_MNEMONIC_SETLE: case ZYDIS_MNEMONIC_SETNLE:
            set(x, &op[0], (uint64_t)cc);
            return GO_ON;
        case ZYDIS_MNEMONIC_CMOVO: case ZYDIS_MNEMONIC_CMOVNO: case ZYDIS_MNEMONIC_CMOVB: case ZYDIS_MNEMONIC_CMOVNB:
        case ZYDIS_MNEMONIC_CMOVZ: case ZYDIS_MNEMONIC_CMOVNZ: case ZYDIS_MNEMONIC_CMOVBE: case ZYDIS_MNEMONIC_CMOVNBE:
        case ZYDIS_MNEMONIC_CMOVS: case ZYDIS_MNEMONIC_CMOVNS: case ZYDIS_MNEMONIC_CMOVP: case ZYDIS_MNEMONIC_CMOVNP:
        case ZYDIS_MNEMONIC_CMOVL: case ZYDIS_MNEMONIC_CMOVNL: case ZYDIS_MNEMONIC_CMOVLE: case ZYDIS_MNEMONIC_CMOVNLE:
            /* a 32-bit cmov zero-extends even when the move is not taken */
            set(x, &op[0], cc ? get(x, &op[1]) : get(x, &op[0]));
            return GO_ON;
        default: /* jcc */
            if (cc) c->rip = x->next + (uint64_t)op[0].imm.value.s;
            return GO_ON;
        }
    }
    return vector_op(x);
}

/* ---------------------------------------------------------------- SSE */
#define LANES(n, expr) do { for (int i = 0; i < (n); i++) { expr; } } while (0)

static void interleave(XMM *d, const XMM *s, int esz, int high)
{
    XMM a = *d, r;
    int n = 16 / esz / 2, base = high ? n : 0;
    for (int i = 0; i < n; i++) {
        memcpy(&r.u8[(2 * i) * esz], &a.u8[(base + i) * esz], esz);
        memcpy(&r.u8[(2 * i + 1) * esz], &s->u8[(base + i) * esz], esz);
    }
    *d = r;
}

static int vector_op(Ctx *x)
{
    CPU *c = x->c;
    const ZydisDecodedInstruction *in = x->in;
    const ZydisDecodedOperand *op = x->op;
    ZydisMnemonic m = in->mnemonic;
    int nvis = in->operand_count_visible;
    uint8_t imm = 0;
    for (int i = 0; i < nvis; i++) if (op[i].type == ZYDIS_OPERAND_TYPE_IMMEDIATE) imm = (uint8_t)op[i].imm.value.u;

    switch (m) {
    /* ---- moves */
    case ZYDIS_MNEMONIC_MOVAPS: case ZYDIS_MNEMONIC_MOVUPS: case ZYDIS_MNEMONIC_MOVAPD: case ZYDIS_MNEMONIC_MOVUPD:
    case ZYDIS_MNEMONIC_MOVDQA: case ZYDIS_MNEMONIC_MOVDQU: case ZYDIS_MNEMONIC_LDDQU: case ZYDIS_MNEMONIC_MOVNTDQ:
    case ZYDIS_MNEMONIC_MOVNTPS: case ZYDIS_MNEMONIC_MOVNTPD: case ZYDIS_MNEMONIC_MOVNTDQA: {
        XMM s = getx(x, &op[1]);
        if (op[0].type == ZYDIS_OPERAND_TYPE_MEMORY) wr128(addr(x, &op[0]), &s);
        else *dstx(x, &op[0]) = s;
        return GO_ON; }
    case ZYDIS_MNEMONIC_MOVSS: case ZYDIS_MNEMONIC_MOVSD: {
        int n = m == ZYDIS_MNEMONIC_MOVSS ? 4 : 8;
        if (op[0].type == ZYDIS_OPERAND_TYPE_MEMORY) { wrm(addr(x, &op[0]), getx(x, &op[1]).u64[0], n); return GO_ON; }
        XMM *d = dstx(x, &op[0]);
        XMM s = getx(x, &op[1]);
        if (op[1].type == ZYDIS_OPERAND_TYPE_MEMORY) { memset(d, 0, 16); memcpy(d, &s, n); }
        else memcpy(d, &s, n);
        return GO_ON; }
    case ZYDIS_MNEMONIC_MOVD: case ZYDIS_MNEMONIC_MOVQ: {
        int n = m == ZYDIS_MNEMONIC_MOVD ? 4 : 8;
        if (is_xmm_op(&op[0])) {
            XMM s = getx(x, &op[1]);
            XMM *d = dstx(x, &op[0]);
            memset(d, 0, 16); memcpy(d, &s, n);
        } else {
            XMM s = getx(x, &op[1]);
            uint64_t v = n == 4 ? s.u32[0] : s.u64[0];
            if (op[0].type == ZYDIS_OPERAND_TYPE_MEMORY) wrm(addr(x, &op[0]), v, n);
            else set(x, &op[0], v);
        }
        return GO_ON; }
    case ZYDIS_MNEMONIC_MOVHPS: case ZYDIS_MNEMONIC_MOVHPD:
        if (op[0].type == ZYDIS_OPERAND_TYPE_MEMORY) wr64(addr(x, &op[0]), getx(x, &op[1]).u64[1]);
        else dstx(x, &op[0])->u64[1] = getx(x, &op[1]).u64[0];
        return GO_ON;
    case ZYDIS_MNEMONIC_MOVLPS: case ZYDIS_MNEMONIC_MOVLPD:
        if (op[0].type == ZYDIS_OPERAND_TYPE_MEMORY) wr64(addr(x, &op[0]), getx(x, &op[1]).u64[0]);
        else dstx(x, &op[0])->u64[0] = getx(x, &op[1]).u64[0];
        return GO_ON;
    case ZYDIS_MNEMONIC_MOVHLPS: dstx(x, &op[0])->u64[0] = getx(x, &op[1]).u64[1]; return GO_ON;
    case ZYDIS_MNEMONIC_MOVLHPS: dstx(x, &op[0])->u64[1] = getx(x, &op[1]).u64[0]; return GO_ON;
    case ZYDIS_MNEMONIC_MOVMSKPS: { XMM s = getx(x, &op[1]); set(x, &op[0], sse_movmskps(&s)); return GO_ON; }
    case ZYDIS_MNEMONIC_MOVMSKPD: { XMM s = getx(x, &op[1]); set(x, &op[0], sse_movmskpd(&s)); return GO_ON; }
    case ZYDIS_MNEMONIC_PMOVMSKB: {
        XMM s = getx(x, &op[1]); uint32_t r = 0;
        LANES(16, r |= (uint32_t)(s.u8[i] >> 7) << i);
        set(x, &op[0], r);
        return GO_ON; }
    default: break;
    }

    if (!is_xmm_op(&op[0])) {
        /* conversions to integer registers */
        XMM s = getx(x, &op[1]);
        int sz = osz(&op[0]);
        switch (m) {
        case ZYDIS_MNEMONIC_CVTTSS2SI: set(x, &op[0], sz == 8 ? (uint64_t)sse_cvtt_i64(s.f32[0]) : (uint32_t)sse_cvtt_i32(s.f32[0])); return GO_ON;
        case ZYDIS_MNEMONIC_CVTTSD2SI: set(x, &op[0], sz == 8 ? (uint64_t)sse_cvtt_i64(s.f64[0]) : (uint32_t)sse_cvtt_i32(s.f64[0])); return GO_ON;
        case ZYDIS_MNEMONIC_CVTSS2SI: set(x, &op[0], sz == 8 ? (uint64_t)cvt_i64(s.f32[0]) : (uint32_t)cvt_i32(s.f32[0])); return GO_ON;
        case ZYDIS_MNEMONIC_CVTSD2SI: set(x, &op[0], sz == 8 ? (uint64_t)cvt_i64(s.f64[0]) : (uint32_t)cvt_i32(s.f64[0])); return GO_ON;
        case ZYDIS_MNEMONIC_PEXTRW: set(x, &op[0], s.u16[imm & 7]); return GO_ON;
        case ZYDIS_MNEMONIC_PEXTRB: set(x, &op[0], s.u8[imm & 15]); return GO_ON;
        case ZYDIS_MNEMONIC_PEXTRD: set(x, &op[0], s.u32[imm & 3]); return GO_ON;
        case ZYDIS_MNEMONIC_PEXTRQ: set(x, &op[0], s.u64[imm & 1]); return GO_ON;
        case ZYDIS_MNEMONIC_EXTRACTPS: set(x, &op[0], s.u32[imm & 3]); return GO_ON;
        default: fail(in, x->rip, "instruction not supported");
        }
    }

    XMM *d = dstx(x, &op[0]);
    XMM s = nvis > 1 && op[1].type != ZYDIS_OPERAND_TYPE_IMMEDIATE ? getx(x, &op[1]) : *d;
    XMM a = *d;
    switch (m) {
    /* ---- scalar float */
    case ZYDIS_MNEMONIC_ADDSS: d->f32[0] = a.f32[0] + s.f32[0]; return GO_ON;
    case ZYDIS_MNEMONIC_SUBSS: d->f32[0] = a.f32[0] - s.f32[0]; return GO_ON;
    case ZYDIS_MNEMONIC_MULSS: d->f32[0] = a.f32[0] * s.f32[0]; return GO_ON;
    case ZYDIS_MNEMONIC_DIVSS: d->f32[0] = a.f32[0] / s.f32[0]; return GO_ON;
    case ZYDIS_MNEMONIC_MINSS: d->f32[0] = sse_minf(a.f32[0], s.f32[0]); return GO_ON;
    case ZYDIS_MNEMONIC_MAXSS: d->f32[0] = sse_maxf(a.f32[0], s.f32[0]); return GO_ON;
    case ZYDIS_MNEMONIC_SQRTSS: d->f32[0] = sqrtf(s.f32[0]); return GO_ON;
    case ZYDIS_MNEMONIC_RCPSS: d->f32[0] = sse_rcp(s.f32[0]); return GO_ON;
    case ZYDIS_MNEMONIC_RSQRTSS: d->f32[0] = sse_rsqrt(s.f32[0]); return GO_ON;
    case ZYDIS_MNEMONIC_ADDSD: d->f64[0] = a.f64[0] + s.f64[0]; return GO_ON;
    case ZYDIS_MNEMONIC_SUBSD: d->f64[0] = a.f64[0] - s.f64[0]; return GO_ON;
    case ZYDIS_MNEMONIC_MULSD: d->f64[0] = a.f64[0] * s.f64[0]; return GO_ON;
    case ZYDIS_MNEMONIC_DIVSD: d->f64[0] = a.f64[0] / s.f64[0]; return GO_ON;
    case ZYDIS_MNEMONIC_MINSD: d->f64[0] = sse_mind(a.f64[0], s.f64[0]); return GO_ON;
    case ZYDIS_MNEMONIC_MAXSD: d->f64[0] = sse_maxd(a.f64[0], s.f64[0]); return GO_ON;
    case ZYDIS_MNEMONIC_SQRTSD: d->f64[0] = sqrt(s.f64[0]); return GO_ON;
    case ZYDIS_MNEMONIC_ROUNDSS: d->f32[0] = (float)round_mode(s.f32[0], imm); return GO_ON;
    case ZYDIS_MNEMONIC_ROUNDSD: d->f64[0] = round_mode(s.f64[0], imm); return GO_ON;
    case ZYDIS_MNEMONIC_COMISS: case ZYDIS_MNEMONIC_UCOMISS: sse_compare(c, a.f32[0], s.f32[0]); return GO_ON;
    case ZYDIS_MNEMONIC_COMISD: case ZYDIS_MNEMONIC_UCOMISD: sse_compare(c, a.f64[0], s.f64[0]); return GO_ON;
    case ZYDIS_MNEMONIC_CMPSS: d->u32[0] = cmp_pred(a.f32[0], s.f32[0], imm) ? ~0u : 0; return GO_ON;
    case ZYDIS_MNEMONIC_CMPSD: d->u64[0] = cmp_pred(a.f64[0], s.f64[0], imm) ? ~0ull : 0; return GO_ON;

    /* ---- conversions */
    case ZYDIS_MNEMONIC_CVTSI2SS: d->f32[0] = osz(&op[1]) == 8 ? (float)(int64_t)s.u64[0] : (float)(int32_t)s.u32[0]; return GO_ON;
    case ZYDIS_MNEMONIC_CVTSI2SD: d->f64[0] = osz(&op[1]) == 8 ? (double)(int64_t)s.u64[0] : (double)(int32_t)s.u32[0]; return GO_ON;
    case ZYDIS_MNEMONIC_CVTSS2SD: d->f64[0] = (double)s.f32[0]; return GO_ON;
    case ZYDIS_MNEMONIC_CVTSD2SS: d->f32[0] = (float)s.f64[0]; return GO_ON;
    case ZYDIS_MNEMONIC_CVTPS2PD: { XMM r; r.f64[0] = s.f32[0]; r.f64[1] = s.f32[1]; *d = r; return GO_ON; }
    case ZYDIS_MNEMONIC_CVTPD2PS: { XMM r; memset(&r, 0, 16); r.f32[0] = (float)s.f64[0]; r.f32[1] = (float)s.f64[1]; *d = r; return GO_ON; }
    case ZYDIS_MNEMONIC_CVTDQ2PS: LANES(4, d->f32[i] = (float)s.i32[i]); return GO_ON;
    case ZYDIS_MNEMONIC_CVTDQ2PD: { XMM r; r.f64[0] = s.i32[0]; r.f64[1] = s.i32[1]; *d = r; return GO_ON; }
    case ZYDIS_MNEMONIC_CVTTPS2DQ: LANES(4, d->i32[i] = sse_cvtt_i32(s.f32[i])); return GO_ON;
    case ZYDIS_MNEMONIC_CVTPS2DQ: LANES(4, d->i32[i] = cvt_i32(s.f32[i])); return GO_ON;
    case ZYDIS_MNEMONIC_CVTTPD2DQ: { XMM r; memset(&r, 0, 16); r.i32[0] = sse_cvtt_i32(s.f64[0]); r.i32[1] = sse_cvtt_i32(s.f64[1]); *d = r; return GO_ON; }
    case ZYDIS_MNEMONIC_CVTPD2DQ: { XMM r; memset(&r, 0, 16); r.i32[0] = cvt_i32(s.f64[0]); r.i32[1] = cvt_i32(s.f64[1]); *d = r; return GO_ON; }

    /* ---- packed float */
    case ZYDIS_MNEMONIC_ADDPS: LANES(4, d->f32[i] = a.f32[i] + s.f32[i]); return GO_ON;
    case ZYDIS_MNEMONIC_SUBPS: LANES(4, d->f32[i] = a.f32[i] - s.f32[i]); return GO_ON;
    case ZYDIS_MNEMONIC_MULPS: LANES(4, d->f32[i] = a.f32[i] * s.f32[i]); return GO_ON;
    case ZYDIS_MNEMONIC_DIVPS: LANES(4, d->f32[i] = a.f32[i] / s.f32[i]); return GO_ON;
    case ZYDIS_MNEMONIC_MINPS: LANES(4, d->f32[i] = sse_minf(a.f32[i], s.f32[i])); return GO_ON;
    case ZYDIS_MNEMONIC_MAXPS: LANES(4, d->f32[i] = sse_maxf(a.f32[i], s.f32[i])); return GO_ON;
    case ZYDIS_MNEMONIC_SQRTPS: LANES(4, d->f32[i] = sqrtf(s.f32[i])); return GO_ON;
    case ZYDIS_MNEMONIC_RCPPS: LANES(4, d->f32[i] = sse_rcp(s.f32[i])); return GO_ON;
    case ZYDIS_MNEMONIC_RSQRTPS: LANES(4, d->f32[i] = sse_rsqrt(s.f32[i])); return GO_ON;
    case ZYDIS_MNEMONIC_ROUNDPS: LANES(4, d->f32[i] = (float)round_mode(s.f32[i], imm)); return GO_ON;
    case ZYDIS_MNEMONIC_CMPPS: LANES(4, d->u32[i] = cmp_pred(a.f32[i], s.f32[i], imm) ? ~0u : 0); return GO_ON;
    case ZYDIS_MNEMONIC_ADDPD: LANES(2, d->f64[i] = a.f64[i] + s.f64[i]); return GO_ON;
    case ZYDIS_MNEMONIC_SUBPD: LANES(2, d->f64[i] = a.f64[i] - s.f64[i]); return GO_ON;
    case ZYDIS_MNEMONIC_MULPD: LANES(2, d->f64[i] = a.f64[i] * s.f64[i]); return GO_ON;
    case ZYDIS_MNEMONIC_DIVPD: LANES(2, d->f64[i] = a.f64[i] / s.f64[i]); return GO_ON;
    case ZYDIS_MNEMONIC_MINPD: LANES(2, d->f64[i] = sse_mind(a.f64[i], s.f64[i])); return GO_ON;
    case ZYDIS_MNEMONIC_MAXPD: LANES(2, d->f64[i] = sse_maxd(a.f64[i], s.f64[i])); return GO_ON;
    case ZYDIS_MNEMONIC_SQRTPD: LANES(2, d->f64[i] = sqrt(s.f64[i])); return GO_ON;
    case ZYDIS_MNEMONIC_ROUNDPD: LANES(2, d->f64[i] = round_mode(s.f64[i], imm)); return GO_ON;
    case ZYDIS_MNEMONIC_CMPPD: LANES(2, d->u64[i] = cmp_pred(a.f64[i], s.f64[i], imm) ? ~0ull : 0); return GO_ON;
    case ZYDIS_MNEMONIC_HADDPS: { XMM r; r.f32[0] = a.f32[0] + a.f32[1]; r.f32[1] = a.f32[2] + a.f32[3]; r.f32[2] = s.f32[0] + s.f32[1]; r.f32[3] = s.f32[2] + s.f32[3]; *d = r; return GO_ON; }
    case ZYDIS_MNEMONIC_DPPS: {
        float sum = 0; LANES(4, if (imm & (0x10 << i)) sum += a.f32[i] * s.f32[i]);
        LANES(4, d->f32[i] = (imm & (1 << i)) ? sum : 0.0f);
        return GO_ON; }

    /* ---- logic */
    case ZYDIS_MNEMONIC_ANDPS: case ZYDIS_MNEMONIC_ANDPD: case ZYDIS_MNEMONIC_PAND: LANES(2, d->u64[i] = a.u64[i] & s.u64[i]); return GO_ON;
    case ZYDIS_MNEMONIC_ANDNPS: case ZYDIS_MNEMONIC_ANDNPD: case ZYDIS_MNEMONIC_PANDN: LANES(2, d->u64[i] = ~a.u64[i] & s.u64[i]); return GO_ON;
    case ZYDIS_MNEMONIC_ORPS: case ZYDIS_MNEMONIC_ORPD: case ZYDIS_MNEMONIC_POR: LANES(2, d->u64[i] = a.u64[i] | s.u64[i]); return GO_ON;
    case ZYDIS_MNEMONIC_XORPS: case ZYDIS_MNEMONIC_XORPD: case ZYDIS_MNEMONIC_PXOR: LANES(2, d->u64[i] = a.u64[i] ^ s.u64[i]); return GO_ON;

    /* ---- shuffles */
    case ZYDIS_MNEMONIC_SHUFPS: { XMM r; r.u32[0] = a.u32[imm & 3]; r.u32[1] = a.u32[(imm >> 2) & 3]; r.u32[2] = s.u32[(imm >> 4) & 3]; r.u32[3] = s.u32[(imm >> 6) & 3]; *d = r; return GO_ON; }
    case ZYDIS_MNEMONIC_SHUFPD: { XMM r; r.u64[0] = a.u64[imm & 1]; r.u64[1] = s.u64[(imm >> 1) & 1]; *d = r; return GO_ON; }
    case ZYDIS_MNEMONIC_PSHUFD: { XMM r; LANES(4, r.u32[i] = s.u32[(imm >> (2 * i)) & 3]); *d = r; return GO_ON; }
    case ZYDIS_MNEMONIC_PSHUFLW: { XMM r = s; LANES(4, r.u16[i] = s.u16[(imm >> (2 * i)) & 3]); *d = r; return GO_ON; }
    case ZYDIS_MNEMONIC_PSHUFHW: { XMM r = s; LANES(4, r.u16[4 + i] = s.u16[4 + ((imm >> (2 * i)) & 3)]); *d = r; return GO_ON; }
    case ZYDIS_MNEMONIC_PSHUFB: { XMM r; LANES(16, r.u8[i] = (s.u8[i] & 0x80) ? 0 : a.u8[s.u8[i] & 15]); *d = r; return GO_ON; }
    case ZYDIS_MNEMONIC_PALIGNR: {
        uint8_t buf[32]; memcpy(buf, &s, 16); memcpy(buf + 16, &a, 16);
        XMM r; LANES(16, r.u8[i] = (i + imm) < 32 ? buf[i + imm] : 0); *d = r; return GO_ON; }
    case ZYDIS_MNEMONIC_UNPCKLPS: case ZYDIS_MNEMONIC_PUNPCKLDQ: interleave(d, &s, 4, 0); return GO_ON;
    case ZYDIS_MNEMONIC_UNPCKHPS: case ZYDIS_MNEMONIC_PUNPCKHDQ: interleave(d, &s, 4, 1); return GO_ON;
    case ZYDIS_MNEMONIC_UNPCKLPD: case ZYDIS_MNEMONIC_PUNPCKLQDQ: interleave(d, &s, 8, 0); return GO_ON;
    case ZYDIS_MNEMONIC_UNPCKHPD: case ZYDIS_MNEMONIC_PUNPCKHQDQ: interleave(d, &s, 8, 1); return GO_ON;
    case ZYDIS_MNEMONIC_PUNPCKLBW: interleave(d, &s, 1, 0); return GO_ON;
    case ZYDIS_MNEMONIC_PUNPCKHBW: interleave(d, &s, 1, 1); return GO_ON;
    case ZYDIS_MNEMONIC_PUNPCKLWD: interleave(d, &s, 2, 0); return GO_ON;
    case ZYDIS_MNEMONIC_PUNPCKHWD: interleave(d, &s, 2, 1); return GO_ON;
    case ZYDIS_MNEMONIC_PACKSSWB: { XMM r; LANES(8, r.i8[i] = sat8(a.i16[i]); r.i8[8 + i] = sat8(s.i16[i])); *d = r; return GO_ON; }
    case ZYDIS_MNEMONIC_PACKUSWB: { XMM r; LANES(8, r.u8[i] = satu8(a.i16[i]); r.u8[8 + i] = satu8(s.i16[i])); *d = r; return GO_ON; }
    case ZYDIS_MNEMONIC_PACKSSDW: { XMM r; LANES(4, r.i16[i] = sat16(a.i32[i]); r.i16[4 + i] = sat16(s.i32[i])); *d = r; return GO_ON; }
    case ZYDIS_MNEMONIC_PACKUSDW: { XMM r; LANES(4, r.u16[i] = satu16(a.i32[i]); r.u16[4 + i] = satu16(s.i32[i])); *d = r; return GO_ON; }
    case ZYDIS_MNEMONIC_PINSRW: d->u16[imm & 7] = (uint16_t)s.u64[0]; return GO_ON;
    case ZYDIS_MNEMONIC_PINSRB: d->u8[imm & 15] = (uint8_t)s.u64[0]; return GO_ON;
    case ZYDIS_MNEMONIC_PINSRD: d->u32[imm & 3] = (uint32_t)s.u64[0]; return GO_ON;
    case ZYDIS_MNEMONIC_PINSRQ: d->u64[imm & 1] = s.u64[0]; return GO_ON;
    case ZYDIS_MNEMONIC_BLENDPS: LANES(4, if (imm & (1 << i)) d->u32[i] = s.u32[i]); return GO_ON;
    case ZYDIS_MNEMONIC_BLENDPD: LANES(2, if (imm & (1 << i)) d->u64[i] = s.u64[i]); return GO_ON;
    case ZYDIS_MNEMONIC_PBLENDW: LANES(8, if (imm & (1 << i)) d->u16[i] = s.u16[i]); return GO_ON;
    case ZYDIS_MNEMONIC_INSERTPS: {
        uint32_t v = op[1].type == ZYDIS_OPERAND_TYPE_MEMORY ? s.u32[0] : s.u32[(imm >> 6) & 3];
        d->u32[(imm >> 4) & 3] = v;
        LANES(4, if (imm & (1 << i)) d->u32[i] = 0);
        return GO_ON; }

    /* ---- packed integer */
    case ZYDIS_MNEMONIC_PADDB: LANES(16, d->u8[i] = a.u8[i] + s.u8[i]); return GO_ON;
    case ZYDIS_MNEMONIC_PADDW: LANES(8, d->u16[i] = a.u16[i] + s.u16[i]); return GO_ON;
    case ZYDIS_MNEMONIC_PADDD: LANES(4, d->u32[i] = a.u32[i] + s.u32[i]); return GO_ON;
    case ZYDIS_MNEMONIC_PADDQ: LANES(2, d->u64[i] = a.u64[i] + s.u64[i]); return GO_ON;
    case ZYDIS_MNEMONIC_PSUBB: LANES(16, d->u8[i] = a.u8[i] - s.u8[i]); return GO_ON;
    case ZYDIS_MNEMONIC_PSUBW: LANES(8, d->u16[i] = a.u16[i] - s.u16[i]); return GO_ON;
    case ZYDIS_MNEMONIC_PSUBD: LANES(4, d->u32[i] = a.u32[i] - s.u32[i]); return GO_ON;
    case ZYDIS_MNEMONIC_PSUBQ: LANES(2, d->u64[i] = a.u64[i] - s.u64[i]); return GO_ON;
    case ZYDIS_MNEMONIC_PADDSB: LANES(16, d->i8[i] = sat8(a.i8[i] + s.i8[i])); return GO_ON;
    case ZYDIS_MNEMONIC_PADDSW: LANES(8, d->i16[i] = sat16(a.i16[i] + s.i16[i])); return GO_ON;
    case ZYDIS_MNEMONIC_PADDUSB: LANES(16, d->u8[i] = satu8(a.u8[i] + s.u8[i])); return GO_ON;
    case ZYDIS_MNEMONIC_PADDUSW: LANES(8, d->u16[i] = satu16(a.u16[i] + s.u16[i])); return GO_ON;
    case ZYDIS_MNEMONIC_PSUBSB: LANES(16, d->i8[i] = sat8(a.i8[i] - s.i8[i])); return GO_ON;
    case ZYDIS_MNEMONIC_PSUBSW: LANES(8, d->i16[i] = sat16(a.i16[i] - s.i16[i])); return GO_ON;
    case ZYDIS_MNEMONIC_PSUBUSB: LANES(16, d->u8[i] = satu8(a.u8[i] - s.u8[i])); return GO_ON;
    case ZYDIS_MNEMONIC_PSUBUSW: LANES(8, d->u16[i] = satu16(a.u16[i] - s.u16[i])); return GO_ON;
    case ZYDIS_MNEMONIC_PMULLW: LANES(8, d->u16[i] = (uint16_t)(a.i16[i] * s.i16[i])); return GO_ON;
    case ZYDIS_MNEMONIC_PMULHW: LANES(8, d->i16[i] = (int16_t)((a.i16[i] * s.i16[i]) >> 16)); return GO_ON;
    case ZYDIS_MNEMONIC_PMULHUW: LANES(8, d->u16[i] = (uint16_t)(((uint32_t)a.u16[i] * s.u16[i]) >> 16)); return GO_ON;
    case ZYDIS_MNEMONIC_PMULLD: LANES(4, d->u32[i] = a.u32[i] * s.u32[i]); return GO_ON;
    case ZYDIS_MNEMONIC_PMULUDQ: LANES(2, d->u64[i] = (uint64_t)a.u32[2 * i] * s.u32[2 * i]); return GO_ON;
    case ZYDIS_MNEMONIC_PMULDQ: LANES(2, d->i64[i] = (int64_t)a.i32[2 * i] * s.i32[2 * i]); return GO_ON;
    case ZYDIS_MNEMONIC_PMADDWD: LANES(4, d->i32[i] = a.i16[2 * i] * s.i16[2 * i] + a.i16[2 * i + 1] * s.i16[2 * i + 1]); return GO_ON;
    case ZYDIS_MNEMONIC_PCMPEQB: LANES(16, d->u8[i] = a.u8[i] == s.u8[i] ? 0xFF : 0); return GO_ON;
    case ZYDIS_MNEMONIC_PCMPEQW: LANES(8, d->u16[i] = a.u16[i] == s.u16[i] ? 0xFFFF : 0); return GO_ON;
    case ZYDIS_MNEMONIC_PCMPEQD: LANES(4, d->u32[i] = a.u32[i] == s.u32[i] ? ~0u : 0); return GO_ON;
    case ZYDIS_MNEMONIC_PCMPEQQ: LANES(2, d->u64[i] = a.u64[i] == s.u64[i] ? ~0ull : 0); return GO_ON;
    case ZYDIS_MNEMONIC_PCMPGTB: LANES(16, d->u8[i] = a.i8[i] > s.i8[i] ? 0xFF : 0); return GO_ON;
    case ZYDIS_MNEMONIC_PCMPGTW: LANES(8, d->u16[i] = a.i16[i] > s.i16[i] ? 0xFFFF : 0); return GO_ON;
    case ZYDIS_MNEMONIC_PCMPGTD: LANES(4, d->u32[i] = a.i32[i] > s.i32[i] ? ~0u : 0); return GO_ON;
    case ZYDIS_MNEMONIC_PCMPGTQ: LANES(2, d->u64[i] = a.i64[i] > s.i64[i] ? ~0ull : 0); return GO_ON;
    case ZYDIS_MNEMONIC_PMINUB: LANES(16, d->u8[i] = a.u8[i] < s.u8[i] ? a.u8[i] : s.u8[i]); return GO_ON;
    case ZYDIS_MNEMONIC_PMAXUB: LANES(16, d->u8[i] = a.u8[i] > s.u8[i] ? a.u8[i] : s.u8[i]); return GO_ON;
    case ZYDIS_MNEMONIC_PMINSW: LANES(8, d->i16[i] = a.i16[i] < s.i16[i] ? a.i16[i] : s.i16[i]); return GO_ON;
    case ZYDIS_MNEMONIC_PMAXSW: LANES(8, d->i16[i] = a.i16[i] > s.i16[i] ? a.i16[i] : s.i16[i]); return GO_ON;
    case ZYDIS_MNEMONIC_PMINSD: LANES(4, d->i32[i] = a.i32[i] < s.i32[i] ? a.i32[i] : s.i32[i]); return GO_ON;
    case ZYDIS_MNEMONIC_PMAXSD: LANES(4, d->i32[i] = a.i32[i] > s.i32[i] ? a.i32[i] : s.i32[i]); return GO_ON;
    case ZYDIS_MNEMONIC_PMINUD: LANES(4, d->u32[i] = a.u32[i] < s.u32[i] ? a.u32[i] : s.u32[i]); return GO_ON;
    case ZYDIS_MNEMONIC_PMAXUD: LANES(4, d->u32[i] = a.u32[i] > s.u32[i] ? a.u32[i] : s.u32[i]); return GO_ON;
    case ZYDIS_MNEMONIC_PAVGB: LANES(16, d->u8[i] = (uint8_t)((a.u8[i] + s.u8[i] + 1) >> 1)); return GO_ON;
    case ZYDIS_MNEMONIC_PAVGW: LANES(8, d->u16[i] = (uint16_t)((a.u16[i] + s.u16[i] + 1) >> 1)); return GO_ON;
    case ZYDIS_MNEMONIC_PABSB: LANES(16, d->u8[i] = (uint8_t)(s.i8[i] < 0 ? -s.i8[i] : s.i8[i])); return GO_ON;
    case ZYDIS_MNEMONIC_PABSW: LANES(8, d->u16[i] = (uint16_t)(s.i16[i] < 0 ? -s.i16[i] : s.i16[i])); return GO_ON;
    case ZYDIS_MNEMONIC_PABSD: LANES(4, d->u32[i] = (uint32_t)(s.i32[i] < 0 ? -(int64_t)s.i32[i] : s.i32[i])); return GO_ON;
    case ZYDIS_MNEMONIC_PSADBW: {
        XMM r; memset(&r, 0, 16);
        for (int h = 0; h < 2; h++) { uint32_t t = 0; LANES(8, t += (uint32_t)abs(a.u8[h * 8 + i] - s.u8[h * 8 + i])); r.u64[h] = t; }
        *d = r; return GO_ON; }
    case ZYDIS_MNEMONIC_PMOVZXBW: { XMM r; LANES(8, r.u16[i] = s.u8[i]); *d = r; return GO_ON; }
    case ZYDIS_MNEMONIC_PMOVZXWD: { XMM r; LANES(4, r.u32[i] = s.u16[i]); *d = r; return GO_ON; }
    case ZYDIS_MNEMONIC_PMOVZXDQ: { XMM r; LANES(2, r.u64[i] = s.u32[i]); *d = r; return GO_ON; }
    case ZYDIS_MNEMONIC_PMOVSXBW: { XMM r; LANES(8, r.i16[i] = s.i8[i]); *d = r; return GO_ON; }
    case ZYDIS_MNEMONIC_PMOVSXWD: { XMM r; LANES(4, r.i32[i] = s.i16[i]); *d = r; return GO_ON; }
    case ZYDIS_MNEMONIC_PMOVSXDQ: { XMM r; LANES(2, r.i64[i] = s.i32[i]); *d = r; return GO_ON; }
    case ZYDIS_MNEMONIC_PTEST:
        c->zf = ((a.u64[0] & s.u64[0]) | (a.u64[1] & s.u64[1])) == 0;
        c->cf = ((~a.u64[0] & s.u64[0]) | (~a.u64[1] & s.u64[1])) == 0;
        c->of = c->sf = c->af = c->pf = 0;
        return GO_ON;

    /* ---- packed shifts: count from an immediate or the low 64 bits of an xmm/m128 */
    case ZYDIS_MNEMONIC_PSLLW: case ZYDIS_MNEMONIC_PSLLD: case ZYDIS_MNEMONIC_PSLLQ:
    case ZYDIS_MNEMONIC_PSRLW: case ZYDIS_MNEMONIC_PSRLD: case ZYDIS_MNEMONIC_PSRLQ:
    case ZYDIS_MNEMONIC_PSRAW: case ZYDIS_MNEMONIC_PSRAD: {
        uint64_t n = op[1].type == ZYDIS_OPERAND_TYPE_IMMEDIATE ? imm : s.u64[0];
        switch (m) {
        case ZYDIS_MNEMONIC_PSLLW: LANES(8, d->u16[i] = n > 15 ? 0 : (uint16_t)(a.u16[i] << n)); break;
        case ZYDIS_MNEMONIC_PSLLD: LANES(4, d->u32[i] = n > 31 ? 0 : a.u32[i] << n); break;
        case ZYDIS_MNEMONIC_PSLLQ: LANES(2, d->u64[i] = n > 63 ? 0 : a.u64[i] << n); break;
        case ZYDIS_MNEMONIC_PSRLW: LANES(8, d->u16[i] = n > 15 ? 0 : (uint16_t)(a.u16[i] >> n)); break;
        case ZYDIS_MNEMONIC_PSRLD: LANES(4, d->u32[i] = n > 31 ? 0 : a.u32[i] >> n); break;
        case ZYDIS_MNEMONIC_PSRLQ: LANES(2, d->u64[i] = n > 63 ? 0 : a.u64[i] >> n); break;
        case ZYDIS_MNEMONIC_PSRAW: LANES(8, d->i16[i] = (int16_t)(a.i16[i] >> (n > 15 ? 15 : n))); break;
        default: LANES(4, d->i32[i] = a.i32[i] >> (n > 31 ? 31 : n)); break;
        }
        return GO_ON; }
    case ZYDIS_MNEMONIC_PSLLDQ: { XMM r; memset(&r, 0, 16); if (imm < 16) memcpy(&r.u8[imm], &a.u8[0], 16 - imm); *d = r; return GO_ON; }
    case ZYDIS_MNEMONIC_PSRLDQ: { XMM r; memset(&r, 0, 16); if (imm < 16) memcpy(&r.u8[0], &a.u8[imm], 16 - imm); *d = r; return GO_ON; }
    default: break;
    }
    fail(in, x->rip, "instruction not supported");
}

/* ---------------------------------------------------------------- entry */
static ZydisDecoder g_dec;
static pthread_once_t g_dec_once = PTHREAD_ONCE_INIT;
static void dec_init(void) { ZydisDecoderInit(&g_dec, ZYDIS_MACHINE_MODE_LONG_64, ZYDIS_STACK_WIDTH_64); }

static void run_from(CPU *c, uint64_t rip, uint64_t entry_rsp)
{
    ZydisDecodedInstruction in;
    ZydisDecodedOperand ops[ZYDIS_MAX_OPERAND_COUNT];
    for (;;) {
        if (ZYAN_FAILED(ZydisDecoderDecodeFull(&g_dec, (const void *)(uintptr_t)rip, 15, &in, ops)))
            fail(NULL, rip, "cannot decode");
        Ctx x = { c, &in, ops, rip, rip + in.length };
        g_insns++;
        if (step(&x, entry_rsp) == GO_RETURN) return;
        rip = c->rip;
    }
}

void x2_interp_run(CPU *c, uint64_t target)
{
    pthread_once(&g_dec_once, dec_init);
    note_target(target);
    /* A catch frame, as the lifter's ES3_EH_ENTER gives every function with
     * try/catch: es3_eh_throw longjmps here with the catch block's
     * continuation in f.resume and the stack already at the frame. */
    jmp_buf jb;
    es3_ehframe_t f;
    volatile uint64_t entry_rsp = c->rsp, start = target;
    es3_eh_push(&f, target, &jb);
    if (setjmp(jb)) start = f.resume;
    run_from(c, start, entry_rsp);
    es3_eh_pop(&f);
}

static void hook(CPU *c, uint64_t target)
{
    if (x2_rt_classify(target) == 0) {
        fprintf(stderr, "x2: no executable target %#llx (rip %#llx), outside every module\n",
                (unsigned long long)target, (unsigned long long)c->rip);
        abort();
    }
    x2_interp_run(c, target);
}

__attribute__((constructor)) static void x2_interp_install(void)
{
    const char *e = getenv("X2_INTERP");
    if (e && e[0] == '0') return;
    x2_unresolved_hook = hook;
    const char *f = getenv("X2_INTERP_FORCE");
    if (f && f[0] == '1') x2_interp_force = 1;
}
