/* Guest memory accesses for lifted code.
 *
 * The lifter emits ordinary guest loads/stores as rd8/rd16/rd32/rd64 and
 * wr8/wr16/wr32/wr64.  Two models, chosen per program at build time:
 *
 * Ordered (default).  Every access gets a compiler barrier and, on hosts with
 * a weak memory model, an acquire (load) / release (store) fence, giving x86's
 * load-load, store-store and load-store order.  On arm64 that is a dmb after
 * each load and before each store; the fences are also full compiler
 * barriers, so lifted register state (CPU fields) is stored and reloaded
 * around every guest access.
 *
 * TSO (X2_MEMORY_TSO).  x86's order exactly, without fences: a naturally
 * aligned load is a load-acquire (arm64 LDAPR, RCpc: a later load may not pass
 * it, but it may pass an earlier store-release to another address, which is
 * the one reordering x86 allows) and a naturally aligned store is a
 * store-release (STLR).  Misaligned accesses fall back to the ordered form.
 * This is how x86-on-arm64 translators that keep TSO emulate it.
 *
 * Relaxed (X2_MEMORY_RELAXED).  Accesses are C11 relaxed atomics: single
 * plain ldr/str, never merged, split, hoisted out of a loop or removed, so a
 * guest spin on a flag still sees the other thread's write; but the hardware
 * may reorder them against each other.  Locked instructions, xchg and the
 * Interlocked/critical-section/event paths remain full barriers.  This is the
 * trade most x86-on-ARM translators make by default; programs that publish
 * data to another thread through plain stores (no lock prefix, no OS sync)
 * need the ordered model.
 *
 * Unaligned accesses are byte-exact in both: arm64 ldr/str on normal memory
 * accept any alignment (relaxed atomics compile to them; LDXR/LDAR are never
 * used here).  Atomicity is not claimed for ordinary x86 accesses.
 *
 * MSVC on x86-64: _ReadWriteBarrier is the compiler barrier and the hardware
 * already orders loads and stores.  The locked read-modify-write path is
 * separate and uses CAS in the generated code.
 */
#ifndef X2_MEMORY_H
#define X2_MEMORY_H

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(_MSC_VER) && !defined(__clang__)
#define X2_UNLIKELY(x) (x)
#else
#define X2_UNLIKELY(x) __builtin_expect(!!(x), 0)
#endif
#ifndef X2_LIKELY
#if defined(_MSC_VER) && !defined(__clang__)
#define X2_LIKELY(x) (x)
#else
#define X2_LIKELY(x) __builtin_expect(!!(x), 1)
#endif
#endif

/* Guest-rip of the thread currently executing lifted code; used by the NULL
 * access diagnostic below. */
extern uint64_t x2_rt_current_rip(void);
extern uint64_t x2_rt_current_rbp(void);
extern unsigned long x2_rt_current_tid(void);
extern uint64_t x2_rt_watch_addr;

/* Every guest access inlines to a few instructions: the diagnostics live out
 * of line (x2_pcrecomp.c), so neither their code nor their calls are copied
 * into each access, and the accessors are forced inline -- left to the
 * inliner, large lifted functions ran out of budget and called rd64/wr64 as
 * real functions. */
#if defined(_MSC_VER) && !defined(__clang__)
#define X2_MEM_INLINE static __forceinline
#define X2_MEM_COLD __declspec(noinline)
#else
#define X2_MEM_INLINE static inline __attribute__((always_inline))
/* preserve_all: the caller keeps every register across the call, so the cold
 * paths of the thousands of inlined accesses in a lifted function do not force
 * its live values into callee-saved registers or onto the stack. */
#define X2_MEM_COLD __attribute__((cold, noinline, preserve_all))
#endif
/* A guest access to address 0: logged with X2_TRACE_MEM; reads give 0. */
X2_MEM_COLD void x2_mem_null(const char *what);
/* X2_WATCH=<hex> reports 32/64-bit writes to one guest address.  The check
 * costs a load and a compare per store, so it exists only in builds with
 * -DX2_MEMORY_WATCH. */
X2_MEM_COLD void x2_watch_hit(uint64_t a, uint64_t v, int bytes);
#ifdef X2_MEMORY_WATCH
#define x2_watch_report(a, v, bytes) do { \
        if (X2_UNLIKELY(x2_rt_watch_addr != 0) && (a) == x2_rt_watch_addr) x2_watch_hit((a), (v), (bytes)); \
    } while (0)
#else
#define x2_watch_report(a, v, bytes) ((void)0)
#endif

#if defined(_MSC_VER) && !defined(__clang__)
#include <intrin.h>
#define X2_MEMORY_READ_FENCE()  _ReadWriteBarrier()
#define X2_MEMORY_WRITE_FENCE() _ReadWriteBarrier()
#elif defined(X2_MEMORY_RELAXED)
#define X2_MEMORY_READ_FENCE()  ((void)0)
#define X2_MEMORY_WRITE_FENCE() ((void)0)
#elif defined(X2_MEMORY_TSO)
#include <stdatomic.h>
#define X2_MEMORY_READ_FENCE()  atomic_thread_fence(memory_order_acquire)
#define X2_MEMORY_WRITE_FENCE() atomic_thread_fence(memory_order_release)
#else
#include <stdatomic.h>
#define X2_MEMORY_READ_FENCE()  atomic_thread_fence(memory_order_acquire)
#define X2_MEMORY_WRITE_FENCE() atomic_thread_fence(memory_order_release)
#endif

#define X2_NULL_READ(what) x2_mem_null(what)

#if defined(X2_MEMORY_TSO) && !(defined(_MSC_VER) && !defined(__clang__))
/* TSO accesses that are not naturally aligned (x2_pcrecomp.c): the ordered
 * form, out of line.  Inlined, the second path doubled every access and the
 * branches on alignment split the lifted code into many small blocks. */
X2_MEM_COLD uint16_t x2_rd16_misaligned(uint64_t a);
X2_MEM_COLD uint32_t x2_rd32_misaligned(uint64_t a);
X2_MEM_COLD uint64_t x2_rd64_misaligned(uint64_t a);
X2_MEM_COLD void x2_wr16_misaligned(uint64_t a, uint16_t v);
X2_MEM_COLD void x2_wr32_misaligned(uint64_t a, uint32_t v);
X2_MEM_COLD void x2_wr64_misaligned(uint64_t a, uint64_t v);
#endif

X2_MEM_INLINE uint8_t rd8(uint64_t a)
{
    if (X2_UNLIKELY(!a)) { X2_NULL_READ("rd8"); return 0; }
#ifdef X2_MEMORY_RELAXED
    return __atomic_load_n((uint8_t *)(uintptr_t)a, __ATOMIC_RELAXED);
#else
#ifdef X2_MEMORY_TSO
    if (1) return __atomic_load_n((uint8_t *)(uintptr_t)a, __ATOMIC_ACQUIRE);
#endif
    uint8_t v;
    memcpy(&v, (const void *)(uintptr_t)a, sizeof v);
    X2_MEMORY_READ_FENCE();
    return v;
#endif
}

X2_MEM_INLINE uint16_t rd16(uint64_t a)
{
    if (X2_UNLIKELY(!a)) { X2_NULL_READ("rd16"); return 0; }
#ifdef X2_MEMORY_RELAXED
    return __atomic_load_n((uint16_t *)(uintptr_t)a, __ATOMIC_RELAXED);
#else
#ifdef X2_MEMORY_TSO
    if (X2_LIKELY(!(a & 1))) return __atomic_load_n((uint16_t *)(uintptr_t)a, __ATOMIC_ACQUIRE);
    return x2_rd16_misaligned(a);
#endif
    uint16_t v;
    memcpy(&v, (const void *)(uintptr_t)a, sizeof v);
    X2_MEMORY_READ_FENCE();
    return v;
#endif
}

X2_MEM_INLINE uint32_t rd32(uint64_t a)
{
    if (X2_UNLIKELY(!a)) { X2_NULL_READ("rd32"); return 0; }
#ifdef X2_MEMORY_RELAXED
    return __atomic_load_n((uint32_t *)(uintptr_t)a, __ATOMIC_RELAXED);
#else
#ifdef X2_MEMORY_TSO
    if (X2_LIKELY(!(a & 3))) return __atomic_load_n((uint32_t *)(uintptr_t)a, __ATOMIC_ACQUIRE);
    return x2_rd32_misaligned(a);
#endif
    uint32_t v;
    memcpy(&v, (const void *)(uintptr_t)a, sizeof v);
    X2_MEMORY_READ_FENCE();
    return v;
#endif
}

X2_MEM_INLINE uint64_t rd64(uint64_t a)
{
    if (X2_UNLIKELY(!a)) { X2_NULL_READ("rd64"); return 0; }
#ifdef X2_MEMORY_RELAXED
    return __atomic_load_n((uint64_t *)(uintptr_t)a, __ATOMIC_RELAXED);
#else
#ifdef X2_MEMORY_TSO
    if (X2_LIKELY(!(a & 7))) return __atomic_load_n((uint64_t *)(uintptr_t)a, __ATOMIC_ACQUIRE);
    return x2_rd64_misaligned(a);
#endif
    uint64_t v;
    memcpy(&v, (const void *)(uintptr_t)a, sizeof v);
    X2_MEMORY_READ_FENCE();
    return v;
#endif
}

#define X2_NULL_WRITE(what) x2_mem_null(what)

X2_MEM_INLINE void wr8(uint64_t a, uint8_t v)
{
    if (X2_UNLIKELY(!a)) { X2_NULL_WRITE("wr8"); return; }
#ifdef X2_MEMORY_RELAXED
    __atomic_store_n((uint8_t *)(uintptr_t)a, v, __ATOMIC_RELAXED);
#else
#ifdef X2_MEMORY_TSO
    if (1) { __atomic_store_n((uint8_t *)(uintptr_t)a, v, __ATOMIC_RELEASE); return; }
#endif
    X2_MEMORY_WRITE_FENCE();
    memcpy((void *)(uintptr_t)a, &v, sizeof v);
#endif
}

X2_MEM_INLINE void wr16(uint64_t a, uint16_t v)
{
    if (X2_UNLIKELY(!a)) { X2_NULL_WRITE("wr16"); return; }
#ifdef X2_MEMORY_RELAXED
    __atomic_store_n((uint16_t *)(uintptr_t)a, v, __ATOMIC_RELAXED);
#else
#ifdef X2_MEMORY_TSO
    if (X2_LIKELY(!(a & 1))) { __atomic_store_n((uint16_t *)(uintptr_t)a, v, __ATOMIC_RELEASE); return; }
    x2_wr16_misaligned(a, v); return;
#endif
    X2_MEMORY_WRITE_FENCE();
    memcpy((void *)(uintptr_t)a, &v, sizeof v);
#endif
}

X2_MEM_INLINE void wr32(uint64_t a, uint32_t v)
{
    if (X2_UNLIKELY(!a)) { X2_NULL_WRITE("wr32"); return; }
    x2_watch_report(a, v, 32);
#ifdef X2_MEMORY_RELAXED
    __atomic_store_n((uint32_t *)(uintptr_t)a, v, __ATOMIC_RELAXED);
#else
#ifdef X2_MEMORY_TSO
    if (X2_LIKELY(!(a & 3))) { __atomic_store_n((uint32_t *)(uintptr_t)a, v, __ATOMIC_RELEASE); return; }
    x2_wr32_misaligned(a, v); return;
#endif
    X2_MEMORY_WRITE_FENCE();
    memcpy((void *)(uintptr_t)a, &v, sizeof v);
#endif
}

X2_MEM_INLINE void wr64(uint64_t a, uint64_t v)
{
    if (X2_UNLIKELY(!a)) { X2_NULL_WRITE("wr64"); return; }
    x2_watch_report(a, v, 64);
#ifdef X2_MEMORY_RELAXED
    __atomic_store_n((uint64_t *)(uintptr_t)a, v, __ATOMIC_RELAXED);
#else
#ifdef X2_MEMORY_TSO
    if (X2_LIKELY(!(a & 7))) { __atomic_store_n((uint64_t *)(uintptr_t)a, v, __ATOMIC_RELEASE); return; }
    x2_wr64_misaligned(a, v); return;
#endif
    X2_MEMORY_WRITE_FENCE();
    memcpy((void *)(uintptr_t)a, &v, sizeof v);
#endif
}

#endif /* X2_MEMORY_H */
