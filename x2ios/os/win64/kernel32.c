/* kernel32's thread subset. Handles are small integers, not host pointers.
 * Unsupported arguments (suspended creation, finite timeouts) stop with an error rather than behave differently in silence. */
#include "win64.h"

#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>

#ifdef _WIN32
#include <windows.h>
#else
#include <pthread.h>
#include <sched.h>
#include <time.h>
#include <unistd.h>
#endif

#ifdef _MSC_VER
#define LOAD_ACQ(p) InterlockedCompareExchange((volatile long *)(p), 0, 0)
#define STORE_REL(p, v) InterlockedExchange((volatile long *)(p), (long)(v))
#else
#define LOAD_ACQ(p) __atomic_load_n((p), __ATOMIC_ACQUIRE)
#define STORE_REL(p, v) __atomic_store_n((p), (v), __ATOMIC_RELEASE)
#endif

#define MAX_THREADS 256
#define HANDLE_BASE 0x1000u
#define STILL_ACTIVE 259u
#define GUEST_STACK (1u << 20)
#define HOST_STACK (16u << 20)

typedef struct {
    void *host;
    uint64_t start, param;
    volatile uint32_t exit_code;
    volatile int done;
    volatile long suspend;          /* suspensions ResumeThread has not yet undone */
    uint32_t tid;
    int priority;                   /* the SetThreadPriority value */
} thread_rec;

static thread_rec g_threads[MAX_THREADS];
static volatile long g_nthreads;


/* ---- Host threads ---- */
typedef struct { x2_thread_fn fn; void *arg; } trampoline;

#ifdef _WIN32
static DWORD WINAPI host_entry(LPVOID p)
{
    trampoline t = *(trampoline *)p;
    free(p);
    t.fn(t.arg);
    return 0;
}

void *x2_host_thread_start(x2_thread_fn fn, void *arg, size_t stack_size)
{
    trampoline *t = malloc(sizeof *t);
    t->fn = fn;
    t->arg = arg;
    return CreateThread(NULL, stack_size, host_entry, t, STACK_SIZE_PARAM_IS_A_RESERVATION, NULL);
}

void x2_host_thread_join(void *t)
{
    WaitForSingleObject((HANDLE)t, INFINITE);
    CloseHandle((HANDLE)t);
}

static long next_slot(void) { return InterlockedIncrement(&g_nthreads) - 1; }
#else
static void *host_entry(void *p)
{
    trampoline t = *(trampoline *)p;
    free(p);
    t.fn(t.arg);
    return NULL;
}

void *x2_host_thread_start(x2_thread_fn fn, void *arg, size_t stack_size)
{
    pthread_attr_t a;
    pthread_t th;
    trampoline *t = malloc(sizeof *t);
    t->fn = fn;
    t->arg = arg;
    pthread_attr_init(&a);
    pthread_attr_setstacksize(&a, stack_size);
#ifdef __APPLE__
    /* Guest threads run game code.  Without a QoS class the scheduler may
     * put them on efficiency cores at any time (a frame-time spread of
     * several ms between runs of the same build); the game lowers the ones
     * that do not matter through SetThreadPriority. */
    pthread_attr_set_qos_class_np(&a, QOS_CLASS_USER_INTERACTIVE, 0);
#endif
    int rc = pthread_create(&th, &a, host_entry, t);
    pthread_attr_destroy(&a);
    return rc ? NULL : (void *)th;
}

void x2_host_thread_join(void *t) { pthread_join((pthread_t)t, NULL); }

static long next_slot(void) { return __atomic_fetch_add(&g_nthreads, 1, __ATOMIC_SEQ_CST); }
#endif

/* ---- Guest threads ---- */
#ifdef _MSC_VER
static __declspec(thread) jmp_buf *t_exit_jb;
static __declspec(thread) uint32_t t_exit_code;
#else
static _Thread_local jmp_buf *t_exit_jb;
static _Thread_local uint32_t t_exit_code;
#endif

/* ExitThread / FreeLibraryAndExitThread: unwind the guest call back to
 * guest_thread so the thread record, TLS and host stack are released.  The main
 * thread has no landing frame and exits the whole process, as Windows does when
 * the last thread exits. */
void x2_win64_exit_thread(CPU *c, uint32_t code)
{
    if (getenv("X2_TRACE_EXIT")) {
        fprintf(stderr, "x2 exitthread: code=%u landing=%p rsp=%#llx\n", code,
                (void *)t_exit_jb, (unsigned long long)c->rsp);
        for (int k = 0; k < 64; k++) {
            uint64_t v = rd64(c->rsp + 8ull * k);
            if (!x2_rt_module_base(v)) continue;
            fprintf(stderr, "  [%02d] %#llx\n", k, (unsigned long long)v);
        }
    }
    if (t_exit_jb) {
        t_exit_code = code;
        longjmp(*t_exit_jb, 1);
    }
    const x2_win64_process *p = x2_win64_proc();
    if (p && p->exit_process) p->exit_process(code);
#ifdef _WIN32
    ExitThread(code);
#else
    pthread_exit(NULL);
#endif
}

static void guest_thread(void *arg)
{
    thread_rec *r = arg;
#ifdef _MSC_VER
    while (InterlockedCompareExchange(&r->suspend, 0, 0) > 0) Sleep(1);
#else
    while (__atomic_load_n(&r->suspend, __ATOMIC_ACQUIRE) > 0) {
        struct timespec ts = {0, 1000000};
        nanosleep(&ts, NULL);
    }
#endif
    /* Win32: the id CreateThread hands back is the one GetCurrentThreadId reports inside the thread. */
    x2_win64_set_thread_id(r->tid);
    CPU *c = calloc(1, sizeof *c);
    uint8_t *stack = malloc(GUEST_STACK);
    x2_rt_init_cpu(c, stack, GUEST_STACK);
    x2_win64_thread_attach(c, X2_DLL_THREAD_ATTACH);
    jmp_buf jb;
    t_exit_jb = &jb;
    t_exit_code = 0;
    uint32_t result;
    uint64_t a = r->param;
    if (setjmp(jb) == 0) result = (uint32_t)x2_guest_call(c, r->start, 1, &a);
    else result = t_exit_code;
    t_exit_jb = NULL;
    x2_win64_thread_detach(c);
    free(stack);
    free(c);
    r->exit_code = result;
    STORE_REL(&r->done, 1);
}

static thread_rec *rec_of(uint64_t h)
{
    uint64_t i = (h - HANDLE_BASE) / 4;
    if (h < HANDLE_BASE || (h - HANDLE_BASE) % 4 || i >= (uint64_t)g_nthreads) return NULL;
    return &g_threads[i];
}

static void unsupported(const char *what)
{
    fprintf(stderr, "x2 win64: unsupported %s\n", what);
    abort();
}

/* CreateThread(attr, stack, start, param, flags, *tid): arguments 5 and 6 are on the caller's stack */
static void h_CreateThread(CPU *c)
{
    uint32_t flags = (uint32_t)rd64(c->rsp + 0x28);
    uint64_t tid_ptr = rd64(c->rsp + 0x30);
    if (flags & ~0x10004u) unsupported("CreateThread flags");
    long i = next_slot();
    if (i >= MAX_THREADS) unsupported("more than 256 threads");
    thread_rec *r = &g_threads[i];
    r->start = c->r8;
    r->param = c->r9;
    r->tid = x2_win64_allocate_thread_id();
    r->suspend = (flags & 0x4) ? 1 : 0;
    r->host = x2_host_thread_start(guest_thread, r, HOST_STACK);
    if (!r->host) unsupported("host thread creation failed");
    if (tid_ptr) wr32(tid_ptr, r->tid);
    x2_hle_return(c, HANDLE_BASE + (uint64_t)i * 4);
}

/* CreateRemoteThreadEx(process, attr, stack, start, param, flags, attrs, *tid).
 * There is exactly one guest process, so this is CreateThread with the fifth
 * and later arguments read from the caller's stack. */
static void h_CreateRemoteThreadEx(CPU *c)
{
    uint32_t flags = (uint32_t)rd64(c->rsp + 0x30);
    uint64_t tid_ptr = rd64(c->rsp + 0x40);
    if (flags & ~0x10004u) unsupported("CreateRemoteThreadEx flags");
    long i = next_slot();
    if (i >= MAX_THREADS) unsupported("more than 256 threads");
    thread_rec *r = &g_threads[i];
    r->start = c->r9;
    r->param = rd64(c->rsp + 0x28);
    r->tid = x2_win64_allocate_thread_id();
    r->suspend = (flags & 0x4) ? 1 : 0;
    r->host = x2_host_thread_start(guest_thread, r, HOST_STACK);
    if (!r->host) unsupported("host thread creation failed");
    if (tid_ptr) wr32(tid_ptr, r->tid);
    x2_hle_return(c, HANDLE_BASE + (uint64_t)i * 4);
}

static void join(thread_rec *r)
{
    if (r->host) {
        x2_host_thread_join(r->host);
        r->host = NULL;
    }
}

static void h_WaitForSingleObject(CPU *c)
{
    uint64_t result;
    if (x2_sync_wait_single(c->rcx, (uint32_t)c->rdx, &result)) {
        x2_hle_return(c, result);
        return;
    }
    thread_rec *r = rec_of(c->rcx);
    if (!r) unsupported("waiting on a handle that is not a thread");
    if ((uint32_t)c->rdx != 0xffffffffu) unsupported("a wait with a finite timeout");
    join(r);
    x2_hle_return(c, 0);
}

/* WaitForSingleObjectEx: the fifth (alertable) argument does not change the
 * wait itself in this personality; APC delivery is not modelled. */
static void h_WaitForSingleObjectEx(CPU *c) { h_WaitForSingleObject(c); }

static void h_WaitForMultipleObjects(CPU *c)
{
    uint64_t result;
    if (x2_sync_wait_multiple((uint32_t)c->rcx, c->rdx, (int)(uint32_t)c->r8,
                              (uint32_t)c->r9, &result)) {
        x2_hle_return(c, result);
        return;
    }
    uint32_t n = (uint32_t)c->rcx;
    if (!(uint32_t)c->r8) unsupported("WaitForMultipleObjects(waitAll = FALSE)");
    if ((uint32_t)c->r9 != 0xffffffffu) unsupported("a wait with a finite timeout");
    for (uint32_t i = 0; i < n; i++) {
        thread_rec *r = rec_of(rd64(c->rdx + 8ull * i));
        if (!r) unsupported("waiting on a handle that is not a thread");
        join(r);
    }
    x2_hle_return(c, 0);
}

/* WaitForMultipleObjectsEx: same wait; the alertable flag is the fifth arg. */
static void h_WaitForMultipleObjectsEx(CPU *c) { h_WaitForMultipleObjects(c); }

static void h_GetExitCodeThread(CPU *c)
{
    thread_rec *r = rec_of(c->rcx);
    if (!r) {
        x2_hle_return(c, 0);
        return;
    }
    wr32(c->rdx, LOAD_ACQ(&r->done) ? r->exit_code : STILL_ACTIVE);
    x2_hle_return(c, 1);
}

static void h_CloseHandle(CPU *c) { x2_sync_close(c->rcx); x2_hle_return(c, 1); }

/* ResumeThread(h): returns the previous suspend count; when it reaches 0 the suspended thread starts running. */
static void h_ResumeThread(CPU *c)
{
    thread_rec *r = rec_of(c->rcx);
    if (!r) { x2_win64_set_last_error(6); x2_hle_return(c, 0xffffffffu); return; }
#ifdef _MSC_VER
    long previous = InterlockedCompareExchange(&r->suspend, 0, 0);
    if (previous > 0) InterlockedDecrement(&r->suspend);
#else
    long previous = __atomic_load_n(&r->suspend, __ATOMIC_ACQUIRE);
    if (previous > 0) __atomic_sub_fetch(&r->suspend, 1, __ATOMIC_RELEASE);
#endif
    x2_hle_return(c, (uint64_t)previous);
}

/* SetThreadPriority(h, priority) / GetThreadPriority(h).  The priority is
 * remembered per thread.  On Apple hosts a thread setting its own priority
 * also gets a QoS class: TIME_CRITICAL down to BELOW_NORMAL stay
 * user-interactive (performance cores), LOWEST is user-initiated, IDLE and
 * below utility.  Darwin only lets a thread change its own QoS, so a
 * priority set on another thread is only remembered. */
static _Thread_local int t_priority;
static void h_SetThreadPriority(CPU *c)
{
    uint64_t h = c->rcx;
    int prio = (int)(int32_t)(uint32_t)c->rdx;
    thread_rec *r = rec_of(h);
    int self = h == (uint64_t)-2 || (r && r->tid == x2_win64_thread_id());
    if (!self && !r) { x2_hle_return(c, 0); return; }
    if (r) r->priority = prio;
    if (self) {
        t_priority = prio;
#ifdef __APPLE__
        qos_class_t q = prio >= -1 ? QOS_CLASS_USER_INTERACTIVE : prio >= -2 ? QOS_CLASS_USER_INITIATED : QOS_CLASS_UTILITY;
        pthread_set_qos_class_self_np(q, 0);
#endif
    }
    x2_hle_return(c, 1);
}
static void h_GetThreadPriority(CPU *c)
{
    thread_rec *r = rec_of(c->rcx);
    x2_hle_return(c, (uint64_t)(uint32_t)(c->rcx == (uint64_t)-2 ? t_priority : r ? r->priority : 0));
}

/* GetThreadTimes: zero FILETIMEs; timing-sensitive callers only need success. */
static void h_GetThreadTimes(CPU *c)
{
    uint64_t user = x2_arg(c, 4);
    if (c->rdx) { wr32(c->rdx, 0); wr32(c->rdx + 4, 0); }
    if (c->r8)  { wr32(c->r8, 0);  wr32(c->r8 + 4, 0); }
    if (c->r9)  { wr32(c->r9, 0);  wr32(c->r9 + 4, 0); }
    if (user)   { wr32(user, 0);   wr32(user + 4, 0); }
    x2_hle_return(c, 1);
}

static void h_ExitThread(CPU *c) { x2_win64_exit_thread(c, (uint32_t)c->rcx); }
static void h_FreeLibraryAndExitThread(CPU *c) { x2_win64_exit_thread(c, (uint32_t)c->rdx); }

/* OpenThread(access, inherit, tid): affinity/priority calls only here. */
static void h_OpenThread(CPU *c)
{
    uint32_t tid = (uint32_t)c->r8;
    if (!tid) { x2_win64_set_last_error(87); x2_hle_return(c, 0); return; }
    for (long i = 0; i < g_nthreads; i++)
        if (g_threads[i].host && g_threads[i].tid == tid) {
            x2_hle_return(c, HANDLE_BASE + (uint64_t)i * 4);
            return;
        }
    x2_hle_return(c, 0x30000000ull + tid);
}

/* ---- vcruntime: C++ exceptions ---- */
extern int es3_eh_throw(CPU *c, uint64_t ret_pc, uint64_t obj, uint64_t throw_info);

static _Thread_local uint64_t g_cur_obj, g_cur_info;

static void h_CxxThrowException(CPU *c)
{
    uint64_t obj = c->rcx, info = c->rdx, ret = rd64(c->rsp);
    c->rsp += 8;
    if (!obj) {         /* throw; rethrows the current exception */
        obj = g_cur_obj;
        info = g_cur_info;
    }
    g_cur_obj = obj;
    g_cur_info = info;
    es3_eh_throw(c, ret, obj, info);
    fprintf(stderr, "x2 win64: uncaught C++ exception (thrown at %#llx)\n", (unsigned long long)ret);
    abort();
}

static void h_CxxFrameHandler3(CPU *c)
{
    (void)c;
    unsupported("a direct call to __CxxFrameHandler3 (only .xdata should refer to it)");
}

/* Sleep(ms): 0 only yields the time slice; INFINITE never returns */
static void h_Sleep(CPU *c)
{
    uint32_t ms = (uint32_t)c->rcx;
#ifdef _WIN32
    Sleep(ms);
#else
    if (!ms) sched_yield();
    else if (ms == 0xFFFFFFFFu) for (;;) pause();
    else {
        struct timespec ts = { ms / 1000, (long)(ms % 1000) * 1000000L };
        while (nanosleep(&ts, &ts) != 0) {}
    }
#endif
    x2_hle_return(c, 0);
}

const x2_hle_entry x2_win64_hle[] = {
    { "kernel32.dll", "Sleep", h_Sleep },
    { "kernel32.dll", "CreateThread", h_CreateThread },
    { "kernel32.dll", "CreateRemoteThreadEx", h_CreateRemoteThreadEx },
    { "kernel32.dll", "WaitForSingleObject", h_WaitForSingleObject },
    { "kernel32.dll", "WaitForSingleObjectEx", h_WaitForSingleObjectEx },
    { "kernel32.dll", "WaitForMultipleObjects", h_WaitForMultipleObjects },
    { "kernel32.dll", "WaitForMultipleObjectsEx", h_WaitForMultipleObjectsEx },
    { "kernel32.dll", "GetExitCodeThread", h_GetExitCodeThread },
    { "kernel32.dll", "CloseHandle", h_CloseHandle },
    { "kernel32.dll", "ResumeThread", h_ResumeThread },
    { "kernel32.dll", "OpenThread", h_OpenThread },
    { "kernel32.dll", "ExitThread", h_ExitThread },
    { "kernel32.dll", "FreeLibraryAndExitThread", h_FreeLibraryAndExitThread },
    { "kernel32.dll", "SetThreadPriority", h_SetThreadPriority },
    { "kernel32.dll", "GetThreadPriority", h_GetThreadPriority },
    { "kernel32.dll", "GetThreadTimes", h_GetThreadTimes },
    { "vcruntime140.dll", "_CxxThrowException", h_CxxThrowException },
    { "vcruntime140.dll", "__CxxFrameHandler3", h_CxxFrameHandler3 },
    { 0, 0, 0 },
};

