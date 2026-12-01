/* Win64 module life cycle: per-module TLS templates/indexes, DLLs initialized by dependency, detached in reverse order.
 * Guest TLS slots and callback arrays hold guest addresses only; DllMain is called by the AOT dispatcher. */
#include "win64.h"
#include "x2_eh.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <windows.h>
static CRITICAL_SECTION g_loader_lock;
#else
#include <pthread.h>
static pthread_mutex_t g_loader_lock;
#endif
static int g_loader_lock_ready;

static void init_loader_lock(void)
{
    if (g_loader_lock_ready) return;       /* the main thread calls this before any guest thread starts */
#ifdef _WIN32
    InitializeCriticalSection(&g_loader_lock);
#else
    pthread_mutexattr_t attr;
    pthread_mutexattr_init(&attr);
    pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(&g_loader_lock, &attr);
    pthread_mutexattr_destroy(&attr);
#endif
    g_loader_lock_ready = 1;
}

static void loader_lock(int acquire)
{
#ifdef _WIN32
    if (acquire) EnterCriticalSection(&g_loader_lock); else LeaveCriticalSection(&g_loader_lock);
#else
    if (acquire) pthread_mutex_lock(&g_loader_lock); else pthread_mutex_unlock(&g_loader_lock);
#endif
}

#define TEB_TLS_POINTER 0x58
#define MAX_MODULES 64

typedef struct {
    uint64_t base, start, end, callbacks, entry;
    uint32_t zero_fill, tls_index;
    int has_tls;
} module_state;

static module_state g_modules[MAX_MODULES];
static uint32_t g_count, g_tls_count, g_dll_order[MAX_MODULES], g_dll_count;
static uint8_t g_init[MAX_MODULES];
static int g_detaching;
static int g_main_tls_attached;

extern uint8_t *x2_guest_teb(void);

static uint32_t u32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static uint64_t u64(const uint8_t *p) { uint64_t v; memcpy(&v, p, 8); return v; }

static void run_callbacks(CPU *c, uint32_t module, uint32_t reason, int reserved)
{
    const module_state *m = &g_modules[module];
    if (!m->callbacks) return;
    for (uint64_t p = m->callbacks; rd64(p); p += 8) {
        uint64_t args[3] = {m->base, reason, reserved ? 1 : 0};
        x2_guest_call(c, rd64(p), 3, args);
    }
}

static int dll_entry(CPU *c, uint32_t module, uint32_t reason, int terminating)
{
    const module_state *m = &g_modules[module];
    if (!m->entry) return 1;
    uint64_t args[3] = {m->base, reason, terminating ? 1 : 0};
    return (uint32_t)x2_guest_call(c, m->entry, 3, args) != 0;
}

static void allocate_thread_tls(void)
{
    uint8_t *teb = x2_guest_teb();
    uint64_t *slots = g_tls_count ? calloc(g_tls_count, sizeof *slots) : NULL;
    if (g_tls_count && !slots) abort();
    for (uint32_t i = 0; i < g_count; i++) {
        const module_state *m = &g_modules[i];
        if (!m->has_tls) continue;
        size_t raw = (size_t)(m->end - m->start);
        uint8_t *block = calloc(1, raw + m->zero_fill + 16);
        if (!block) abort();
        if (raw) memcpy(block, (const void *)(uintptr_t)m->start, raw);
        slots[m->tls_index] = (uint64_t)(uintptr_t)block;
    }
    uint64_t pointer = (uint64_t)(uintptr_t)slots;
    memcpy(teb + TEB_TLS_POINTER, &pointer, 8);
}

static void free_thread_tls(void)
{
    uint8_t *teb = x2_guest_teb();
    uint64_t *slots = (uint64_t *)(uintptr_t)u64(teb + TEB_TLS_POINTER);
    if (slots) {
        for (uint32_t i = 0; i < g_tls_count; i++) free((void *)(uintptr_t)slots[i]);
        free(slots);
    }
    memset(teb + TEB_TLS_POINTER, 0, 8);
}

static int attach_dll(CPU *c, uint32_t i)
{
    if (g_init[i]) return 0;  /* done, or inside a dependency cycle */
    g_init[i] = 1;
    for (uint32_t dep = 1; dep < g_count; dep++)
        if (dep != i && x2_rt_module_depends(i, dep) && attach_dll(c, dep)) return -1;
    run_callbacks(c, i, X2_DLL_PROCESS_ATTACH, 0);
    if (!dll_entry(c, i, X2_DLL_PROCESS_ATTACH, 1)) {
        fprintf(stderr, "x2 win64: DLL initialization failed: %s\n", x2_rt_module_name(g_modules[i].base));
        run_callbacks(c, i, X2_DLL_PROCESS_DETACH, 0);
        dll_entry(c, i, X2_DLL_PROCESS_DETACH, 0);
        return -1;
    }
    g_dll_order[g_dll_count++] = i;
    g_init[i] = 2;
    return 0;
}

void x2_win64_thread_attach(CPU *c, uint32_t reason)
{
    x2_eh_reset();
    loader_lock(1);
    allocate_thread_tls();
    /* Windows sends thread notifications in load-list order, independent of the dependency order of process initialization. */
    for (uint32_t module = 1; module < g_count; module++) {
        if (g_init[module] != 2) continue;
        run_callbacks(c, module, reason, 0);
        dll_entry(c, module, reason, 0);
    }
    if (g_count) run_callbacks(c, 0, reason, 0);
    loader_lock(0);
}

void x2_win64_thread_detach(CPU *c)
{
    loader_lock(1);
    for (uint32_t module = 1; module < g_count; module++) {
        if (g_init[module] != 2) continue;
        run_callbacks(c, module, X2_DLL_THREAD_DETACH, 0);
        dll_entry(c, module, X2_DLL_THREAD_DETACH, 0);
    }
    if (g_count) run_callbacks(c, 0, X2_DLL_THREAD_DETACH, 0);
    free_thread_tls();
    loader_lock(0);
    x2_eh_reset();
}

void x2_win64_process_detach(CPU *c, int terminating)
{
    loader_lock(1);
    if (g_detaching) { loader_lock(0); return; }
    g_detaching = 1;
    for (uint32_t i = g_dll_count; i > 0; i--) {
        uint32_t module = g_dll_order[i - 1];
        run_callbacks(c, module, X2_DLL_PROCESS_DETACH, 0);
        dll_entry(c, module, X2_DLL_PROCESS_DETACH, terminating);
    }
    if (g_main_tls_attached) run_callbacks(c, 0, X2_DLL_PROCESS_DETACH, 0);
    g_main_tls_attached = 0;
    free_thread_tls();
    loader_lock(0);
    x2_eh_reset();
}

int x2_win64_process_attach(CPU *c, const x2_image *im)
{
    x2_eh_reset();
    init_loader_lock();
    loader_lock(1);
    extern void x2_guest_peb_set_image(uint64_t base);
    x2_guest_peb_set_image((uint64_t)(uintptr_t)im->base);
    memset(g_modules, 0, sizeof g_modules);
    memset(g_init, 0, sizeof g_init);
    g_count = x2_rt_module_count();
    g_tls_count = g_dll_count = 0;
    g_detaching = 0;
    g_main_tls_attached = 0;
    if (!g_count || g_count > MAX_MODULES) { loader_lock(0); return -1; }
    for (uint32_t i = 0; i < g_count; i++) {
        const x2_image *image = x2_rt_module_image(i);
        module_state *m = &g_modules[i];
        const uint8_t *b = image->base, *opt = b + u32(b + 0x3c) + 24;
        m->base = (uint64_t)(uintptr_t)b;
        m->entry = image->entry_rva ? m->base + image->entry_rva : 0;
        uint32_t rva = u32(opt + 112 + 9 * 8), size = u32(opt + 112 + 9 * 8 + 4);
        if (rva && size >= 40) {
            if (rva > image->size || size > image->size - rva) { loader_lock(0); return -1; }
            const uint8_t *d = b + rva;
            m->start = u64(d); m->end = u64(d + 8);
            m->callbacks = u64(d + 24); m->zero_fill = u32(d + 32);
            if (m->end < m->start || m->end - m->start > SIZE_MAX - m->zero_fill - 16) {
                loader_lock(0); return -1;
            }
            m->tls_index = g_tls_count++;
            m->has_tls = 1;
            if (u64(d + 16)) wr32(u64(d + 16), m->tls_index);
        }
    }
    allocate_thread_tls();
    for (uint32_t i = 1; i < g_count; i++)
        if (attach_dll(c, i)) {
            x2_win64_process_detach(c, 0);
            loader_lock(0);
            return -1;
        }
    run_callbacks(c, 0, X2_DLL_PROCESS_ATTACH, 0);
    g_main_tls_attached = 1;
    loader_lock(0);
    return 0;
}
