/* Win64 synchronization objects: events, semaphores and their waits.
 *
 * The recovered tree lost the original dispatcher; this layer keeps the same
 * contract: guest handles are tagged integers, host objects never enter guest
 * memory, and a successful wait is committed under the lock.  Thread handles
 * remain owned by kernel32.c, which asks this layer first and falls back to
 * its thread table.
 *
 * Wakeups are per object: a waiting thread links one node per handle into
 * the objects' waiter lists and sleeps on its own condition variable; a
 * signal wakes only the threads linked to that object.  (One process-wide
 * condition variable woke every waiting guest thread on every SetEvent; with
 * dozens of engine threads parked on their own events, each signal cost a
 * round of wakeups, lock handoffs and re-sleeps.)
 */
#include "win64.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <windows.h>
static SRWLOCK g_lock = SRWLOCK_INIT;
typedef struct { CONDITION_VARIABLE cond; int ready; } wait_cond;
static void lock(void) { AcquireSRWLockExclusive(&g_lock); }
static void unlock(void) { ReleaseSRWLockExclusive(&g_lock); }
static void cond_ready(wait_cond *w) { if (!w->ready) { InitializeConditionVariable(&w->cond); w->ready = 1; } }
static void cond_wake(wait_cond *w) { WakeConditionVariable(&w->cond); }
static void cond_wait_locked(wait_cond *w, uint32_t ms)
{
    SleepConditionVariableSRW(&w->cond, &g_lock, ms == 0xffffffffu ? INFINITE : (DWORD)ms, 0);
}
#else
#include <errno.h>
#include <pthread.h>
#include <time.h>
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
typedef struct { pthread_cond_t cond; int ready; } wait_cond;
static void lock(void) { pthread_mutex_lock(&g_lock); }
static void unlock(void) { pthread_mutex_unlock(&g_lock); }
static void cond_ready(wait_cond *w) { if (!w->ready) { pthread_cond_init(&w->cond, NULL); w->ready = 1; } }
static void cond_wake(wait_cond *w) { pthread_cond_signal(&w->cond); }
static void cond_wait_locked(wait_cond *w, uint32_t ms)
{
    if (ms == 0xffffffffu) { pthread_cond_wait(&w->cond, &g_lock); return; }
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    uint64_t ns = (uint64_t)ts.tv_nsec + (uint64_t)ms * 1000000ull;
    ts.tv_sec += (time_t)(ns / 1000000000ull);
    ts.tv_nsec = (long)(ns % 1000000000ull);
    pthread_cond_timedwait(&w->cond, &g_lock, &ts);
}
#endif

/* The calling thread's wait condition (one per thread, never freed). */
static wait_cond *my_cond(void)
{
#ifdef _MSC_VER
    static __declspec(thread) wait_cond w;
#else
    static _Thread_local wait_cond w;
#endif
    cond_ready(&w);
    return &w;
}

#define SYNC_BASE 0x100000ull
/* Objects live in fixed chunks that are allocated on demand and never move,
 * so decode() can read a slot without the lock.  Windows allows millions of
 * handles per process; engines keep tens of thousands of events and mutexes
 * alive while loading. */
#define SYNC_SLOT_BITS 20u
#define SYNC_CHUNK 4096u
#define SYNC_MAX (1u << SYNC_SLOT_BITS)                 /* 1,048,576 slots */
#define SYNC_CHUNKS (SYNC_MAX / SYNC_CHUNK)
/* Win64 kernel handles have 32 significant bits (programs may keep them in
 * 32-bit fields).  The generation that tells reused slots apart therefore
 * wraps within SYNC_GENS so every handle value stays below 2^31. */
#define SYNC_GENS 510u
#define WAIT_TIMEOUT 258u
#define WAIT_FAILED 0xffffffffu

void x2_sync_SetThreadAffinityMask(CPU *c);   /* defined below; referenced by the table */

enum { SYNC_EVENT, SYNC_SEMAPHORE, SYNC_MUTEX };
struct sync_obj;
/* One waiting thread's link into one object's waiter list (on its stack). */
typedef struct wait_node {
    struct wait_node *next, *prev;
    struct sync_obj *obj;       /* NULL once unlinked (also by CloseHandle) */
    wait_cond *cond;
    int pulsed;                 /* released by PulseEvent while waiting */
} wait_node;
typedef struct sync_obj {
    int kind, manual, signaled;
    int32_t count, limit;
    uint32_t owner;             /* mutex owner guest thread id, 0 = unowned */
    int recursion;              /* recursive WaitForSingleObject count */
    wait_node *waiters;
} sync_obj;

/* All three run with the lock held. */
static void link_waiter(wait_node *n, sync_obj *o, wait_cond *w)
{
    n->obj = o; n->cond = w; n->prev = NULL; n->next = o->waiters;
    if (o->waiters) o->waiters->prev = n;
    o->waiters = n;
}
static void unlink_waiter(wait_node *n)
{
    if (!n->obj) return;
    if (n->prev) n->prev->next = n->next; else n->obj->waiters = n->next;
    if (n->next) n->next->prev = n->prev;
    n->obj = NULL;
}
/* Wake the threads waiting on o; each rechecks its own condition. */
static void wake(sync_obj *o)
{
    for (wait_node *n = o->waiters; n; n = n->next) cond_wake(n->cond);
}

typedef struct { sync_obj *obj[SYNC_CHUNK]; uint32_t gen[SYNC_CHUNK]; } sync_chunk;
static sync_chunk *volatile g_chunks[SYNC_CHUNKS];
static uint32_t g_used;                 /* slots handed out so far (high-water mark) */
static uint32_t *g_free, g_nfree, g_free_cap;   /* closed slots, reused first */
#define g_objs_at(i) (g_chunks[(i) / SYNC_CHUNK]->obj[(i) % SYNC_CHUNK])
#define g_gen_at(i) (g_chunks[(i) / SYNC_CHUNK]->gen[(i) % SYNC_CHUNK])
static uint64_t g_next_gen = 1;

/* Called with the lock held when slot i becomes free. */
static void push_free(uint32_t i)
{
    if (g_nfree == g_free_cap) {
        uint32_t cap = g_free_cap ? g_free_cap * 2 : 1024;
        uint32_t *grown = realloc(g_free, cap * sizeof *grown);
        if (!grown) return;                     /* the slot stays unused; harmless */
        g_free = grown; g_free_cap = cap;
    }
    g_free[g_nfree++] = i;
}

/* Next generation in 1..SYNC_GENS (0 is never used). */
static uint32_t next_gen(void)
{
    g_next_gen = g_next_gen % SYNC_GENS + 1;
    return (uint32_t)g_next_gen;
}

static uint64_t make_handle(uint32_t i, uint32_t gen)
{
    return SYNC_BASE + (((uint64_t)gen << SYNC_SLOT_BITS) | i) * 4ull;
}

static int decode(uint64_t h, uint32_t *i, uint32_t *gen)
{
    if (h < SYNC_BASE || (h - SYNC_BASE) % 4) return 0;
    uint64_t q = (h - SYNC_BASE) / 4;
    uint32_t slot = (uint32_t)(q & (SYNC_MAX - 1)), g = (uint32_t)(q >> SYNC_SLOT_BITS);
    if (!g || g > SYNC_GENS || !g_chunks[slot / SYNC_CHUNK]) return 0;
    if (!g_objs_at(slot) || g_gen_at(slot) != g) return 0;
    *i = slot; *gen = g;
    return 1;
}

/* Slot search and publication happen under the dispatcher lock: threads
 * creating objects at the same time must not claim the same slot. */
static uint64_t new_object(int kind, int manual, int32_t count, int32_t limit)
{
    sync_obj *o = calloc(1, sizeof *o);
    if (!o) return 0;
    o->kind = kind; o->manual = manual;
    o->count = count; o->limit = limit;
    o->signaled = kind == SYNC_SEMAPHORE ? count > 0 : count != 0;
    lock();
    uint32_t i = SYNC_MAX;
    if (g_nfree) i = g_free[--g_nfree];
    else if (g_used < SYNC_MAX) {
        uint32_t c = g_used / SYNC_CHUNK;
        if (!g_chunks[c]) g_chunks[c] = calloc(1, sizeof(sync_chunk));
        if (g_chunks[c]) i = g_used++;
    }
    if (i < SYNC_MAX) {
        uint32_t g = next_gen();
        g_objs_at(i) = o; g_gen_at(i) = g;
        unlock();
        return make_handle(i, g);
    }
    uint32_t live[3] = { 0, 0, 0 };
    for (uint32_t k = 0; k < g_used; k++) if (g_objs_at(k)) live[g_objs_at(k)->kind]++;
    unlock();
    free(o);
    static int shown;
    if (shown++ < 4)
        fprintf(stderr, "x2 sync: synchronization object table full (%u entries: events %u, semaphores %u, mutexes %u)\n",
                SYNC_MAX, live[SYNC_EVENT], live[SYNC_SEMAPHORE], live[SYNC_MUTEX]);
    x2_win64_set_last_error(8);                 /* ERROR_NOT_ENOUGH_MEMORY */
    return 0;
}

static void consume(sync_obj *o)
{
    if (o->kind == SYNC_MUTEX) {
        uint32_t tid = x2_win64_thread_id();
        if (o->owner == 0) { o->owner = tid; o->recursion = 1; o->signaled = 0; }
        else if (o->owner == tid) o->recursion++;
    } else if (o->kind == SYNC_SEMAPHORE) {
        if (o->count > 0) o->count--;
        o->signaled = o->count > 0;
    } else if (!o->manual) {
        o->signaled = 0;
    }
}

/* X2_TRACE_SYNC=1: who signals and who waits on which object.  Aggregated per
 * (handle, operation, guest thread, the first three values on the guest
 * stack that point into a loaded module -- return addresses, give or take a
 * saved pointer) and printed every 10 s, largest wait time first. */
typedef struct {
    uint64_t handle, ra[3], count, ns;
    uint32_t tid;
    char op;
} trace_row;
enum { TRACE_ROWS = 512 };
static trace_row g_trace[TRACE_ROWS];
static uint64_t g_trace_next;
#ifdef _WIN32
static SRWLOCK g_trace_lock = SRWLOCK_INIT;
#define TRACE_LOCK() AcquireSRWLockExclusive(&g_trace_lock)
#define TRACE_UNLOCK() ReleaseSRWLockExclusive(&g_trace_lock)
#else
static pthread_mutex_t g_trace_lock = PTHREAD_MUTEX_INITIALIZER;
#define TRACE_LOCK() pthread_mutex_lock(&g_trace_lock)
#define TRACE_UNLOCK() pthread_mutex_unlock(&g_trace_lock)
#endif

static int trace_on(void)
{
    static int on = -1;
    if (on < 0) on = getenv("X2_TRACE_SYNC") != NULL;
    return on;
}

static int trace_cmp(const void *a, const void *b)
{
    const trace_row *x = a, *y = b;
    if (x->ns != y->ns) return x->ns < y->ns ? 1 : -1;
    return x->count < y->count ? 1 : x->count > y->count ? -1 : 0;
}

static void trace_sync(char op, uint64_t handle, uint64_t ns)
{
    CPU *c = x2_rt_current_cpu();
    uint64_t ra[3] = {0, 0, 0};
    for (int k = 0, n = 0; c && k < 48 && n < 3; k++) {
        uint64_t v = rd64(c->rsp + 8ull * k);
        if (x2_rt_module_base(v)) ra[n++] = v;
    }
    uint32_t tid = x2_win64_thread_id();
    uint64_t now = x2_win64_monotonic_ns();
    TRACE_LOCK();
    trace_row *r = NULL;
    for (int k = 0; k < TRACE_ROWS; k++) {
        trace_row *t = &g_trace[k];
        if (!t->count) { r = t; break; }
        if (t->handle == handle && t->op == op && t->tid == tid && !memcmp(t->ra, ra, sizeof ra)) { r = t; break; }
    }
    if (r) {
        if (!r->count) { r->handle = handle; r->op = op; r->tid = tid; memcpy(r->ra, ra, sizeof ra); }
        r->count++;
        r->ns += ns;
    }
    if (!g_trace_next) g_trace_next = now + 10000000000ull;
    if (now >= g_trace_next) {
        int n = 0;
        while (n < TRACE_ROWS && g_trace[n].count) n++;
        qsort(g_trace, (size_t)n, sizeof g_trace[0], trace_cmp);
        fprintf(stderr, "x2 sync trace (10 s): op handle tid count wait_ms ra...\n");
        /* The 64 longest waits, then whoever signalled those objects. */
        int top = n < 64 ? n : 64;
        for (int k = 0; k < n; k++) {
            trace_row *t = &g_trace[k];
            int show = k < top;
            for (int j = 0; !show && j < top; j++)
                show = (t->op == 'S' || t->op == 'R') && g_trace[j].handle == t->handle;
            if (!show) continue;
            fprintf(stderr, "x2 sync  %c %#llx t%u %llu %.1f %#llx %#llx %#llx\n", t->op,
                    (unsigned long long)t->handle, t->tid, (unsigned long long)t->count, t->ns / 1e6,
                    (unsigned long long)t->ra[0], (unsigned long long)t->ra[1], (unsigned long long)t->ra[2]);
        }
        memset(g_trace, 0, sizeof g_trace);
        g_trace_next = now + 10000000000ull;
    }
    TRACE_UNLOCK();
}

static int wait_single(uint64_t handle, uint32_t timeout, uint64_t *result);

/* Returns 1 when handle belongs to this layer and *result is the Win32 wait
 * value; 0 lets kernel32.c handle a thread handle. */
int x2_sync_wait_single(uint64_t handle, uint32_t timeout, uint64_t *result)
{
    if (!trace_on()) return wait_single(handle, timeout, result);
    uint64_t t0 = x2_win64_monotonic_ns();
    int r = wait_single(handle, timeout, result);
    if (r) trace_sync('W', handle, x2_win64_monotonic_ns() - t0);
    return r;
}

static int wait_single(uint64_t handle, uint32_t timeout, uint64_t *result)
{
    uint32_t i, gen;
    if (!decode(handle, &i, &gen)) return 0;
    uint64_t deadline = timeout == 0xffffffffu ? 0 :
                        x2_win64_monotonic_ns() + (uint64_t)timeout * 1000000ull;
    wait_cond *w = my_cond();
    wait_node node = {0};
    lock();
    for (;;) {
        sync_obj *o = g_objs_at(i);
        if (!o || g_gen_at(i) != gen) { unlink_waiter(&node); unlock(); *result = WAIT_FAILED; return 1; }
        if (node.pulsed) { unlink_waiter(&node); unlock(); *result = 0; return 1; }
        if (o->kind == SYNC_MUTEX) {
            uint32_t tid = x2_win64_thread_id();
            if (o->owner == tid) { o->recursion++; unlink_waiter(&node); unlock(); *result = 0; return 1; }
            if (o->owner == 0) {
                o->owner = tid; o->recursion = 1; o->signaled = 0;
                unlink_waiter(&node); unlock(); *result = 0; return 1;
            }
        } else if (o->signaled) {
            consume(o);
            unlink_waiter(&node); unlock(); *result = 0; return 1;          /* WAIT_OBJECT_0 */
        }
        if (timeout == 0) { unlink_waiter(&node); unlock(); *result = WAIT_TIMEOUT; return 1; }
        uint32_t ms = 0xffffffffu;
        if (deadline) {
            uint64_t now = x2_win64_monotonic_ns();
            if (now >= deadline) { unlink_waiter(&node); unlock(); *result = WAIT_TIMEOUT; return 1; }
            uint64_t left = (deadline - now + 999999ull) / 1000000ull;
            ms = left > 0xfffffffeull ? 0xfffffffeu : (uint32_t)left;
        }
        if (!node.obj) link_waiter(&node, o, w);
        cond_wait_locked(w, ms);
    }
}

static int wait_multiple(uint32_t count, uint64_t handles, int wait_all,
                         uint32_t timeout, uint64_t *result);

int x2_sync_wait_multiple(uint32_t count, uint64_t handles, int wait_all,
                          uint32_t timeout, uint64_t *result)
{
    if (!trace_on() || !count) return wait_multiple(count, handles, wait_all, timeout, result);
    uint64_t t0 = x2_win64_monotonic_ns();
    int r = wait_multiple(count, handles, wait_all, timeout, result);
    if (r) trace_sync(wait_all ? 'A' : 'M', rd64(handles), x2_win64_monotonic_ns() - t0);
    return r;
}

static int wait_multiple(uint32_t count, uint64_t handles, int wait_all,
                         uint32_t timeout, uint64_t *result)
{
    uint32_t i, gen;
    int any_sync = 0, all_sync = 1;
    for (uint32_t k = 0; k < count; k++) {
        if (decode(rd64(handles + k * 8ull), &i, &gen)) any_sync = 1;
        else all_sync = 0;
    }
    if (!any_sync || !all_sync) return 0;    /* let kernel32.c wait on threads */
    if (count == 0 || count > 64) { *result = WAIT_FAILED; return 1; }
    uint64_t deadline = timeout == 0xffffffffu ? 0 :
                        x2_win64_monotonic_ns() + (uint64_t)timeout * 1000000ull;
    wait_cond *w = my_cond();
    wait_node nodes[64];
    memset(nodes, 0, sizeof nodes);
#define UNLINK_ALL() for (uint32_t u = 0; u < count; u++) unlink_waiter(&nodes[u])
    lock();
    for (;;) {
        int all = 1, first = -1;
        for (uint32_t k = 0; k < count; k++) {
            uint64_t h = rd64(handles + k * 8ull);
            if (!decode(h, &i, &gen)) { all = 0; continue; }
            sync_obj *o = g_objs_at(i);
            if (!o || g_gen_at(i) != gen) { UNLINK_ALL(); unlock(); *result = WAIT_FAILED; return 1; }
            if (!o->signaled && !nodes[k].pulsed) all = 0;
            else if (first < 0) first = (int)k;
        }
        if ((wait_all && all) || (!wait_all && first >= 0)) {
            if (wait_all) {
                for (uint32_t k = 0; k < count; k++) {
                    uint64_t h = rd64(handles + k * 8ull);
                    if (decode(h, &i, &gen) && g_objs_at(i)) consume(g_objs_at(i));
                }
                *result = 0;
            } else {
                *result = (uint64_t)first;      /* WAIT_OBJECT_0 + index */
            }
            UNLINK_ALL(); unlock(); return 1;
        }
        if (timeout == 0) { UNLINK_ALL(); unlock(); *result = WAIT_TIMEOUT; return 1; }
        uint32_t ms = 0xffffffffu;
        if (deadline) {
            uint64_t now = x2_win64_monotonic_ns();
            if (now >= deadline) { UNLINK_ALL(); unlock(); *result = WAIT_TIMEOUT; return 1; }
            uint64_t left = (deadline - now + 999999ull) / 1000000ull;
            ms = left > 0xfffffffeull ? 0xfffffffeu : (uint32_t)left;
        }
        for (uint32_t k = 0; k < count; k++)
            if (!nodes[k].obj && decode(rd64(handles + k * 8ull), &i, &gen)) link_waiter(&nodes[k], g_objs_at(i), w);
        cond_wait_locked(w, ms);
    }
#undef UNLINK_ALL
}

int x2_sync_close(uint64_t handle)
{
    uint32_t i, gen;
    if (!decode(handle, &i, &gen)) return 0;
    lock();
    if (g_objs_at(i) && g_gen_at(i) == gen) {
        sync_obj *o = g_objs_at(i);
        /* Waiters find the handle gone and return WAIT_FAILED. */
        while (o->waiters) { wait_cond *w = o->waiters->cond; unlink_waiter(o->waiters); cond_wake(w); }
        free(o);
        g_objs_at(i) = NULL;
        g_gen_at(i) = next_gen();
        push_free(i);
    }
    unlock();
    return 1;
}

static void h_CreateEventW(CPU *c)
{
    uint64_t h = new_object(SYNC_EVENT, (int)(uint32_t)c->rdx, (int32_t)(uint32_t)c->r8, 0);
    x2_hle_return(c, h);
}
static void h_CreateEventA(CPU *c) { h_CreateEventW(c); }

static void h_SetEvent(CPU *c)
{
    uint32_t i, gen;
    int ok = 0;
    if (decode(c->rcx, &i, &gen)) {
        lock();
        if (g_objs_at(i) && g_gen_at(i) == gen) {
            g_objs_at(i)->signaled = 1;
            wake(g_objs_at(i));
            ok = 1;
        }
        unlock();
    }
    if (!ok) x2_win64_set_last_error(6);
    if (trace_on()) trace_sync('S', c->rcx, 0);
    x2_hle_return(c, ok);
}

/* PulseEvent: release the threads waiting right now -- all of them for a
 * manual-reset event, one for an auto-reset event -- and leave the event
 * unsignaled.  With nobody waiting the pulse is lost.  It used to be SetEvent,
 * which left the event signaled: a later wait returned at once, and a
 * manual-reset event stayed signaled until someone reset it, so its waiters
 * kept running (engines wake worker threads with PulseEvent). */
static void h_PulseEvent(CPU *c)
{
    uint32_t i, gen;
    int ok = 0;
    if (decode(c->rcx, &i, &gen)) {
        lock();
        sync_obj *o = g_objs_at(i);
        if (o && g_gen_at(i) == gen && o->kind == SYNC_EVENT) {
            wait_node *pick = NULL;
            for (wait_node *n = o->waiters; n; n = n->next) {
                if (n->pulsed) continue;
                if (o->manual) { n->pulsed = 1; cond_wake(n->cond); }
                else pick = n;                  /* list is newest first: keep the oldest */
            }
            if (pick) { pick->pulsed = 1; cond_wake(pick->cond); }
            o->signaled = 0;
            ok = 1;
        }
        unlock();
    }
    if (!ok) x2_win64_set_last_error(6);
    if (trace_on()) trace_sync('P', c->rcx, 0);
    x2_hle_return(c, ok);
}

static void h_ResetEvent(CPU *c)
{
    uint32_t i, gen;
    int ok = 0;
    if (decode(c->rcx, &i, &gen)) {
        lock();
        if (g_objs_at(i) && g_gen_at(i) == gen) { g_objs_at(i)->signaled = 0; ok = 1; }
        unlock();
    }
    if (!ok) x2_win64_set_last_error(6);
    x2_hle_return(c, ok);
}

static void h_CreateMutexW(CPU *c)
{
    int initial_owner = (int)(uint32_t)c->rdx;
    uint64_t h = new_object(SYNC_MUTEX, 0, 0, 0);
    if (h) {
        uint32_t i, gen;
        if (decode(h, &i, &gen)) {
            lock();
            sync_obj *o = g_objs_at(i);
            if (initial_owner) {
                o->owner = x2_win64_thread_id();
                o->recursion = 1;
                o->signaled = 0;
            } else {
                o->owner = 0;
                o->signaled = 1;
            }
            unlock();
        }
    } else {
        x2_win64_set_last_error(8);
    }
    x2_hle_return(c, h);
}
static void h_CreateMutexA(CPU *c) { h_CreateMutexW(c); }

static void h_ReleaseMutex(CPU *c)
{
    uint32_t i, gen;
    int ok = 0;
    if (decode(c->rcx, &i, &gen)) {
        lock();
        sync_obj *o = g_objs_at(i);
        uint32_t tid = x2_win64_thread_id();
        if (o && g_gen_at(i) == gen && o->kind == SYNC_MUTEX && o->owner == tid) {
            if (o->recursion > 0 && --o->recursion == 0) {
                o->owner = 0;
                o->signaled = 1;
                wake(o);
            }
            ok = 1;
        }
        unlock();
    }
    if (!ok) x2_win64_set_last_error(288);   /* ERROR_NOT_OWNER */
    x2_hle_return(c, ok);
}

static void h_CreateSemaphoreW(CPU *c)
{
    int32_t initial = (int32_t)(uint32_t)c->rdx, limit = (int32_t)(uint32_t)c->r8;
    uint64_t h = 0;
    if (initial >= 0 && limit > 0 && initial <= limit)
        h = new_object(SYNC_SEMAPHORE, 0, initial, limit);
    if (!h) x2_win64_set_last_error(87);
    x2_hle_return(c, h);
}
static void h_CreateSemaphoreA(CPU *c) { h_CreateSemaphoreW(c); }

static void h_ReleaseSemaphore(CPU *c)
{
    uint32_t i, gen;
    int ok = 0;
    int32_t release = (int32_t)(uint32_t)c->rdx;
    if (decode(c->rcx, &i, &gen)) {
        lock();
        sync_obj *o = g_objs_at(i);
        if (o && g_gen_at(i) == gen && o->kind == SYNC_SEMAPHORE &&
            release > 0 && o->count + release <= o->limit) {
            if (c->r8) wr32(c->r8, (uint32_t)o->count);
            o->count += release;
            o->signaled = 1;
            wake(o);
            ok = 1;
        }
        unlock();
        if (trace_on()) trace_sync('R', c->rcx, 0);
    }
    if (!ok) x2_win64_set_last_error(ok ? 0 : 6);
    x2_hle_return(c, ok);
}

static void h_OpenFail(CPU *c) { x2_win64_set_last_error(2); x2_hle_return(c, 0); }

const x2_hle_entry x2_win64_hle_sync[] = {
    { "kernel32.dll", "CreateEventW", h_CreateEventW },
    { "kernel32.dll", "CreateEventA", h_CreateEventA },
    { "kernel32.dll", "SetEvent", h_SetEvent },
    { "kernel32.dll", "PulseEvent", h_PulseEvent },
    { "kernel32.dll", "ResetEvent", h_ResetEvent },
    { "kernel32.dll", "CreateMutexW", h_CreateMutexW },
    { "kernel32.dll", "CreateMutexA", h_CreateMutexA },
    { "kernel32.dll", "ReleaseMutex", h_ReleaseMutex },
    { "kernel32.dll", "SetThreadAffinityMask", x2_sync_SetThreadAffinityMask },
    { "kernel32.dll", "OpenMutexW", h_OpenFail },
    { "kernel32.dll", "OpenMutexA", h_OpenFail },
    { "kernel32.dll", "CreateSemaphoreW", h_CreateSemaphoreW },
    { "kernel32.dll", "CreateSemaphoreA", h_CreateSemaphoreA },
    { "kernel32.dll", "ReleaseSemaphore", h_ReleaseSemaphore },
    { "kernel32.dll", "OpenEventW", h_OpenFail },
    { "kernel32.dll", "OpenEventA", h_OpenFail },
    { "kernel32.dll", "OpenSemaphoreW", h_OpenFail },
    { "kernel32.dll", "OpenSemaphoreA", h_OpenFail },
    { 0, 0, 0 },
};

/* Called by files.c for CloseHandle on a non-file handle. */
int x2_win64_close_sync_handle(uint64_t value)
{
    x2_sync_close(value);
    return 1;
}

void x2_win64_sync_reset(void)
{
    lock();
    g_nfree = 0;
    for (uint32_t i = 0; i < g_used; i++) {
        if (g_objs_at(i)) {
            sync_obj *o = g_objs_at(i);
            while (o->waiters) { wait_cond *w = o->waiters->cond; unlink_waiter(o->waiters); cond_wake(w); }
            free(g_objs_at(i));
            g_objs_at(i) = NULL;
            g_gen_at(i) = next_gen();
        }
        push_free(i);
    }
    unlock();
}

/* The dispatcher model still keeps thread state in kernel32.c. */
void x2_sync_GetExitCodeThread(CPU *c)
{
    if (c->rdx) wr32(c->rdx, 259);
    x2_hle_return(c, 1);
}
void x2_sync_ResumeThread(CPU *c) { (void)c; x2_hle_return(c, 1); }
void x2_sync_SetThreadAffinityMask(CPU *c) { (void)c; x2_hle_return(c, 1); }
