/* kernel32's base: process and command line, heaps, error codes, time, FLS/TLS, critical sections, SLists, code pages, modules.
 * Only what a static CRT start-up and ordinary programs reach is implemented; argument combinations we are unsure of stop with an error rather than guess. */
#include "win64.h"
#include "x2/env.h"
#include "x2_eh.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#ifdef _WIN32
#include <windows.h>
#include <malloc.h>
#else
#include <pthread.h>
#include <sys/mman.h>
#include <sys/time.h>
#include <unistd.h>
#ifndef MAP_FIXED_NOREPLACE
#define MAP_FIXED_NOREPLACE MAP_FIXED
#endif
#endif

#define HEAP_HANDLE 0x100u
#define HEAP_ZERO_MEMORY 0x8u
#define ERROR_INVALID_PARAMETER 87u
#define ERROR_NO_MORE_ITEMS 259u
#define ERROR_MOD_NOT_FOUND 126u
#define ERROR_PROC_NOT_FOUND 127u
#define ERROR_INSUFFICIENT_BUFFER 122u
#define MAX_SLOTS 128

static x2_win64_process g_proc;
static uint16_t *g_cmdline_w;
static char *g_cmdline_a;
static uint16_t *g_env_w;

static _Thread_local uint32_t t_last_error;
static _Thread_local uint64_t t_fls[MAX_SLOTS], t_tls[MAX_SLOTS];
static volatile uint8_t g_fls_used[MAX_SLOTS], g_tls_used[MAX_SLOTS];
static uint64_t g_fls_callback[MAX_SLOTS];

static void die(const char *what)
{
    fprintf(stderr, "x2 kernel32: unsupported %s\n", what);
    abort();
}

void x2_win64_set_last_error(uint32_t e) { t_last_error = e; }
uint32_t x2_win64_last_error(void) { return t_last_error; }
const x2_win64_process *x2_win64_proc(void) { return &g_proc; }

/* ---- UTF-16 / UTF-8 ---- */
/* A NULL string pointer is a caller error the APIs must survive (and report),
 * not a host fault inside memcpy. */
static uint16_t gw(uint64_t p)
{
    uint16_t v = 0;
    if (p) memcpy(&v, (const void *)(uintptr_t)p, 2);
    return v;
}
static void pw(uint64_t p, uint16_t v)
{
    if (p) memcpy((void *)(uintptr_t)p, &v, 2);
}

size_t x2_utf16_to_utf8(uint64_t src, int64_t n, char *dst, size_t cap)
{
    size_t o = 0;
    for (int64_t i = 0; n < 0 || i < n; i++) {
        uint32_t c = gw(src + 2 * (uint64_t)i);
        if (n < 0 && c == 0) break;
        if (c >= 0xd800 && c < 0xdc00 && (n < 0 || i + 1 < n)) {
            uint32_t lo = gw(src + 2 * (uint64_t)(i + 1));
            if (lo >= 0xdc00 && lo < 0xe000) { c = 0x10000 + ((c - 0xd800) << 10) + (lo - 0xdc00); i++; }
        }
        char b[4];
        int k;
        if (c < 0x80) { b[0] = (char)c; k = 1; }
        else if (c < 0x800) { b[0] = (char)(0xc0 | c >> 6); b[1] = (char)(0x80 | (c & 0x3f)); k = 2; }
        else if (c < 0x10000) { b[0] = (char)(0xe0 | c >> 12); b[1] = (char)(0x80 | (c >> 6 & 0x3f)); b[2] = (char)(0x80 | (c & 0x3f)); k = 3; }
        else { b[0] = (char)(0xf0 | c >> 18); b[1] = (char)(0x80 | (c >> 12 & 0x3f)); b[2] = (char)(0x80 | (c >> 6 & 0x3f)); b[3] = (char)(0x80 | (c & 0x3f)); k = 4; }
        for (int j = 0; j < k; j++) {
            if (dst && o < cap) dst[o] = b[j];
            o++;
        }
    }
    if (n < 0) {
        if (dst && o < cap) dst[o] = 0;
        o++;
    }
    return o;
}

size_t x2_utf8_to_utf16(const char *s, int64_t n, uint64_t dst, size_t cap)
{
    size_t o = 0;
    const unsigned char *p = (const unsigned char *)s;
    int64_t i = 0;
    while (n < 0 ? p[i] != 0 : i < n) {
        uint32_t c = p[i++];
        int extra = c >= 0xf0 ? 3 : c >= 0xe0 ? 2 : c >= 0xc0 ? 1 : 0;
        if (extra) c &= 0x3f >> extra;
        while (extra-- > 0 && (n < 0 || i < n)) c = c << 6 | (p[i++] & 0x3f);
        if (c >= 0x10000) {
            c -= 0x10000;
            if (dst && o < cap) pw(dst + 2 * o, (uint16_t)(0xd800 + (c >> 10)));
            o++;
            c = 0xdc00 + (c & 0x3ff);
        }
        if (dst && o < cap) pw(dst + 2 * o, (uint16_t)c);
        o++;
    }
    if (n < 0) {
        if (dst && o < cap) pw(dst + 2 * o, 0);
        o++;
    }
    return o;
}

/* ---- Process ---- */
static void append_arg(char **buf, size_t *len, size_t *cap, const char *a)
{
    int quote = !*a || strpbrk(a, " \t\"") != NULL;
    size_t need = *len + strlen(a) * 2 + 4;
    if (need > *cap) {
        *cap = need * 2;
        *buf = realloc(*buf, *cap);
    }
    char *o = *buf + *len;
    if (*len) *o++ = ' ';
    if (quote) *o++ = '"';
    for (const char *p = a; *p; p++) {
        if (*p == '"') *o++ = '\\';
        *o++ = *p;
    }
    if (quote) *o++ = '"';
    *o = 0;
    *len = (size_t)(o - *buf);
}

static uint16_t *to_utf16_heap(const char *s, int64_t n)
{
    size_t units = x2_utf8_to_utf16(s, n, 0, 0);
    uint16_t *w = calloc(units + 1, 2);
    x2_utf8_to_utf16(s, n, (uint64_t)(uintptr_t)w, units);
    return w;
}

/* Process environment: a fixed minimal set (ANSI and UTF-16 copies) */
static const char g_env_a[] = "X2IOS=1\0PATH=C:\\x2\0";
static uint32_t g_error_mode;

void x2_win64_begin_process(const x2_win64_process *p)
{
    extern void x2_win64_files_reset(void);
    extern void x2_win64_winsock_reset(void);
    extern void x2_win64_winmm_reset(void);
    g_proc = *p;
    free(g_cmdline_w);
    free(g_cmdline_a);
    free(g_env_w);
    char *buf = NULL;
    size_t len = 0, cap = 0;
    for (int i = 0; i < p->argc; i++) append_arg(&buf, &len, &cap, p->argv[i]);
    g_cmdline_a = buf ? buf : calloc(1, 1);
    g_cmdline_w = to_utf16_heap(g_cmdline_a, -1);
    g_env_w = to_utf16_heap(g_env_a, sizeof g_env_a);   /* with both terminating zeros */
    memset((void *)g_fls_used, 0, sizeof g_fls_used);
    memset((void *)g_tls_used, 0, sizeof g_tls_used);
    memset(g_fls_callback, 0, sizeof g_fls_callback);
    memset(t_fls, 0, sizeof t_fls);
    memset(t_tls, 0, sizeof t_tls);
    t_last_error = 0;
    g_error_mode = 0;
    x2_win64_sync_reset();
    x2_win64_files_reset();
    x2_win64_winsock_reset();
    x2_win64_winmm_reset();
}

static void h_GetCommandLineW(CPU *c) { x2_hle_return(c, (uint64_t)(uintptr_t)g_cmdline_w); }
static void h_GetCommandLineA(CPU *c) { x2_hle_return(c, (uint64_t)(uintptr_t)g_cmdline_a); }
static void h_GetEnvironmentStringsW(CPU *c) { x2_hle_return(c, (uint64_t)(uintptr_t)g_env_w); }
static void h_FreeEnvironmentStringsW(CPU *c) { x2_hle_return(c, 1); }

static void h_SetEnvironmentVariableW(CPU *c) { x2_hle_return(c, 1); }
static void h_GetEnvironmentStringsA(CPU *c) { x2_hle_return(c, (uint64_t)(uintptr_t)g_env_a); }
static void h_FreeEnvironmentStringsA(CPU *c) { x2_hle_return(c, 1); }

/* GetEnvironmentVariableA(name, buf, size): returns the length (without the 0) when it fits, else the size needed (with the 0) */
static void h_GetEnvironmentVariableA(CPU *c)
{
    const char *name = (const char *)(uintptr_t)c->rcx;
    size_t n = strlen(name);
    for (const char *e = g_env_a; *e; e += strlen(e) + 1) {
        if (strlen(e) <= n || e[n] != '=') continue;
        size_t k = 0;
        while (k < n && (e[k] | 0x20) == (name[k] | 0x20)) k++;
        if (k != n) continue;
        const char *v = e + n + 1;
        uint32_t len = (uint32_t)strlen(v), cap = (uint32_t)c->r8;
        if (c->rdx && cap > len) {
            memcpy((void *)(uintptr_t)c->rdx, v, len + 1);
            x2_hle_return(c, len);
        } else x2_hle_return(c, len + 1);
        return;
    }
    t_last_error = 203;                         /* ERROR_ENVVAR_NOT_FOUND */
    x2_hle_return(c, 0);
}

static void h_SetErrorMode(CPU *c)
{
    uint32_t old = g_error_mode;
    g_error_mode = (uint32_t)c->rcx;
    x2_hle_return(c, old);
}

static void h_SetHandleCount(CPU *c) { x2_hle_return(c, (uint32_t)c->rcx); }

static void h_GetTickCount(CPU *c) { x2_hle_return(c, (uint32_t)(x2_win64_monotonic_ns() / 1000000)); }

/* OutputDebugStringA: there is no debugger; goes to standard error */
static void h_OutputDebugStringA(CPU *c)
{
    const char *s = c->rcx ? (const char *)(uintptr_t)c->rcx : "";
    size_t n = strlen(s);
    g_proc.std_write(2, "x2 debug: ", 10);
    g_proc.std_write(2, s, n);
    if (!n || s[n - 1] != '\n') g_proc.std_write(2, "\n", 1);
    x2_hle_return(c, 0);
}

static uint64_t pdata_for(uint64_t pc, uint64_t *module);

static void h_ExitProcess(CPU *c)
{
    if (getenv("X2_TRACE_EXIT")) {
        fprintf(stderr, "x2 exit: code=%u rsp=%#llx\n", (uint32_t)c->rcx,
                (unsigned long long)c->rsp);
        for (int k = 0; k < 64; k++) {
            uint64_t v = rd64(c->rsp + 8ull * k);
            if (!x2_rt_module_base(v)) continue;
            uint64_t mod = 0, row = pdata_for(v, &mod);
            fprintf(stderr, "  [%02d] %#llx in %#llx\n", k, (unsigned long long)v,
                    (unsigned long long)(row ? mod + rd32(row) : 0));
        }
    }
    g_proc.exit_process((uint32_t)c->rcx);
}

static void h_TerminateProcess(CPU *c)
{
    if (c->rcx != (uint64_t)-1) die("TerminateProcess(another process)");
    if (getenv("X2_TRACE_EXIT")) {
        fprintf(stderr, "x2 terminate: code=%u rsp=%#llx\n", (uint32_t)c->rdx,
                (unsigned long long)c->rsp);
        for (int k = 0; k < 64; k++) {
            uint64_t v = rd64(c->rsp + 8ull * k);
            if (!x2_rt_module_base(v)) continue;
            fprintf(stderr, "  [%02d] %#llx\n", k, (unsigned long long)v);
        }
    }
    g_proc.exit_process((uint32_t)c->rdx);
}

static void h_GetCurrentProcess(CPU *c) { x2_hle_return(c, (uint64_t)-1); }
static void h_GetCurrentThread(CPU *c) { x2_hle_return(c, (uint64_t)-2); }
uint32_t x2_win64_process_id(void) { return 0x1234; }
static void h_GetCurrentProcessId(CPU *c) { x2_hle_return(c, x2_win64_process_id()); }

static _Thread_local uint32_t t_tid;
static volatile long g_next_tid = 0x100;

uint32_t x2_win64_allocate_thread_id(void)
{
#ifdef _WIN32
    return (uint32_t)InterlockedAdd(&g_next_tid, 4);
#else
    return (uint32_t)__atomic_add_fetch(&g_next_tid, 4, __ATOMIC_SEQ_CST);
#endif
}
void x2_win64_set_thread_id(uint32_t id) { t_tid = id; }

uint32_t x2_win64_thread_id(void)
{
    if (!t_tid) t_tid = x2_win64_allocate_thread_id();
    return t_tid;
}
static void h_GetCurrentThreadId(CPU *c)
{
    if (!t_tid) t_tid = x2_win64_allocate_thread_id();
    x2_hle_return(c, t_tid);
}

/* STARTUPINFOW is 104 bytes: only cb is set, the rest is 0; dwFlags has no STARTF_USESTDHANDLES */
static void h_GetStartupInfoW(CPU *c)
{
    memset((void *)(uintptr_t)c->rcx, 0, 104);
    wr32(c->rcx, 104);
    x2_hle_return(c, 0);
}

static void h_GetStartupInfoA(CPU *c) { h_GetStartupInfoW(c); }   /* STARTUPINFOA is 104 bytes too */

/* X2_CPU_COUNT=<n> (diagnostic): report n logical processors to the guest,
 * so a game sizes its worker pool smaller.  Separates concurrency effects
 * from single-threaded results. */
static uint32_t cpu_count_override(uint32_t host)
{
    const char *e = getenv("X2_CPU_COUNT");
    unsigned long n = e ? strtoul(e, NULL, 10) : 0;
    return n >= 1 && n <= 64 ? (uint32_t)n : host;
}

static void h_GetSystemInfo(CPU *c)
{
    uint32_t count;
    uint64_t active;
#ifdef _WIN32
    SYSTEM_INFO host;
    GetSystemInfo(&host);
    count = host.dwNumberOfProcessors;
    active = (uint64_t)host.dwActiveProcessorMask;
#else
    long n = sysconf(_SC_NPROCESSORS_ONLN);
    count = n > 0 ? (n > 64 ? 64 : (uint32_t)n) : 1;
    count = cpu_count_override(count);
    active = count == 64 ? UINT64_MAX : (1ull << count) - 1;
#endif
    extern void x2_cpuid(int r[4], uint32_t leaf, uint32_t subleaf);
    int r[4];
    x2_cpuid(r, 1, 0);
    uint32_t signature = (uint32_t)r[0], family = signature >> 8 & 15, model = signature >> 4 & 15;
    if (family == 6 || family == 15) model |= signature >> 12 & 0xf0;
    if (family == 15) family += signature >> 20 & 255;
    memset((void *)(uintptr_t)c->rcx, 0, 48);    /* Win64 layout of SYSTEM_INFO */
    wr16(c->rcx, 9);                           /* PROCESSOR_ARCHITECTURE_AMD64 */
    wr32(c->rcx + 4, 4096);                    /* guest logical page size */
    wr64(c->rcx + 8, 0x10000);
    wr64(c->rcx + 16, 0x7ffffffeffffull);
    wr64(c->rcx + 24, active);
    wr32(c->rcx + 32, count);
    wr32(c->rcx + 36, 8664);                   /* PROCESSOR_AMD_X8664 */
    wr32(c->rcx + 40, 65536);                  /* Win64 allocation granularity */
    wr16(c->rcx + 44, (uint16_t)family);
    wr16(c->rcx + 46, (uint16_t)(model << 8 | (signature & 15)));
    x2_hle_return(c, 0);
}

/* GlobalMemoryStatusEx(MEMORYSTATUSEX *): dwLength@0 dwMemoryLoad@4 TotalPhys@8 AvailPhys@16 TotalPageFile@24
 * AvailPageFile@32 TotalVirtual@40 AvailVirtual@48 AvailExtendedVirtual@56. Physical memory takes the host's values;
 * the virtual address space is Win64 user mode's 128 TB */
static void h_GlobalMemoryStatusEx(CPU *c)
{
    uint64_t m = c->rcx;
    if (!m || rd32(m) != 64) { t_last_error = 87; x2_hle_return(c, 0); return; }
    uint64_t total = 0, avail = 0;
#ifdef _WIN32
    MEMORYSTATUSEX ms = { sizeof ms };
    if (GlobalMemoryStatusEx(&ms)) { total = ms.ullTotalPhys; avail = ms.ullAvailPhys; }
#else
    long pages = sysconf(_SC_PHYS_PAGES), size = sysconf(_SC_PAGESIZE);
    if (pages > 0 && size > 0) total = avail = (uint64_t)pages * (uint64_t)size;
#ifdef _SC_AVPHYS_PAGES
    long av = sysconf(_SC_AVPHYS_PAGES);
    if (av > 0 && size > 0) avail = (uint64_t)av * (uint64_t)size;
#endif
#endif
    if (!total) total = avail = 8ull << 30;
    wr32(m + 4, (uint32_t)(total ? 100 - avail * 100 / total : 0));
    wr64(m + 8, total);
    wr64(m + 16, avail);
    wr64(m + 24, total * 2);
    wr64(m + 32, avail + total);
    wr64(m + 40, 0x7ffffffe0000ull);
    wr64(m + 48, 0x7ffffffe0000ull - (4ull << 30));
    wr64(m + 56, 0);
    x2_hle_return(c, 1);
}

static uint64_t host_active_mask(void)
{
#ifdef _WIN32
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    return (uint64_t)si.dwActiveProcessorMask;
#else
    long n = sysconf(_SC_NPROCESSORS_ONLN);
    unsigned c = n > 0 ? (n > 64 ? 64 : (unsigned)n) : 1;
    c = cpu_count_override(c);
    return c == 64 ? UINT64_MAX : (1ull << c) - 1;
#endif
}

/* Processor-group/topology entry points obtained dynamically by ConcRT. */
static void h_SetThreadGroupAffinity(CPU *c)
{
    uint64_t prev = c->r8;
    if (prev) {
        wr64(prev, host_active_mask());
        wr16(prev + 8, 0);
        wr16(prev + 10, 0); wr16(prev + 12, 0); wr16(prev + 14, 0);
    }
    x2_hle_return(c, 1);
}
static void h_GetThreadGroupAffinity(CPU *c)
{
    uint64_t out = c->rdx;
    if (out) {
        wr64(out, host_active_mask());
        wr16(out + 8, 0);
        wr16(out + 10, 0); wr16(out + 12, 0); wr16(out + 14, 0);
    }
    x2_hle_return(c, 1);
}
static void h_GetCurrentProcessorNumberEx(CPU *c)
{
    if (c->rcx) wr32(c->rcx, 0);
    x2_hle_return(c, 0);
}
static void h_GetActiveProcessorCount(CPU *c)
{
    (void)c;
    long n = host_active_mask();
    uint32_t count = 0;
    while (count < 64 && (n & (1ull << count))) count++;
    x2_hle_return(c, count ? count : 1);
}
static void h_GetActiveProcessorGroupCount(CPU *c) { (void)c; x2_hle_return(c, 1); }
static void h_GetNumaHighestNodeNumber(CPU *c)
{
    if (c->rcx) wr32(c->rcx, 0);
    x2_hle_return(c, 1);
}
static void h_GetLogicalProcessorInformation(CPU *c)
{
    uint64_t buf = c->rcx, lenp = c->rdx;
    if (!lenp) { x2_win64_set_last_error(87); x2_hle_return(c, 0); return; }
    uint32_t need = 32;
    if (!buf || rd32(lenp) < need) {
        wr32(lenp, need);
        x2_win64_set_last_error(122);          /* ERROR_INSUFFICIENT_BUFFER */
        x2_hle_return(c, 0);
        return;
    }
    memset((void *)(uintptr_t)buf, 0, need);
    wr64(buf, host_active_mask());
    wr32(buf + 8, 0);                          /* RelationProcessorCore */
    wr32(lenp, need);
    x2_hle_return(c, 1);
}
/* One SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX entry of 48 bytes: header,
 * relation-specific body and one GROUP_AFFINITY.  ConcRT asks for RelationAll
 * and walks the list; it needs at least a core entry and a NUMA node. */
static uint32_t lpi_entry(uint64_t p, uint32_t relation)
{
    uint64_t mask = host_active_mask();
    uint32_t size = relation == 4 ? 80 : 48;
    memset((void *)(uintptr_t)p, 0, size);
    wr32(p, relation);
    wr32(p + 4, size);
    switch (relation) {
    case 0:  /* ProcessorCore */
    case 3:  /* ProcessorPackage */
        wr16(p + 0x1e, 1);
        wr64(p + 0x20, mask);
        break;
    case 1:  /* NumaNode */
        wr32(p + 8, 0);                    /* NodeNumber */
        wr16(p + 0x1e, 1);
        wr64(p + 0x20, mask);
        break;
    case 4: { /* Group: one group of the host's active processors */
        unsigned count = 0;
        for (unsigned i = 0; i < 64; i++) count += (mask >> i) & 1u;
        wr16(p + 8, 64);                   /* MaximumGroupCount */
        wr16(p + 10, 1);                   /* ActiveGroupCount */
        wr8(p + 0x20, 64);                 /* MaximumProcessorCount */
        wr8(p + 0x21, (uint8_t)count);     /* ActiveProcessorCount */
        wr64(p + 0x48, mask);              /* ActiveProcessorMask */
        break;
    }
    default:
        return 0;
    }
    return size;
}

static void h_GetLogicalProcessorInformationEx(CPU *c)
{
    uint64_t buf = c->rdx, lenp = c->r8;
    uint32_t rel = (uint32_t)c->rcx;
    if (getenv("X2_TRACE_PROC"))
        fprintf(stderr, "x2: LPIEx rel=%u buf=%#llx len=%u mask=%#llx\n", rel,
                (unsigned long long)buf, lenp ? rd32(lenp) : 0,
                (unsigned long long)host_active_mask());
    if (rel > 4 && rel != 0xffffu) {
        x2_win64_set_last_error(87);
        x2_hle_return(c, 0);
        return;
    }
    if (!lenp) { x2_win64_set_last_error(87); x2_hle_return(c, 0); return; }
    uint32_t need = rel == 0xffffu ? 224 : (rel == 4 ? 80 : 48);
    if (!buf || rd32(lenp) < need) {
        wr32(lenp, need);
        x2_win64_set_last_error(122);          /* ERROR_INSUFFICIENT_BUFFER */
        x2_hle_return(c, 0);
        return;
    }
    if (rel == 0xffffu) {
        uint64_t p = buf;
        p += lpi_entry(p, 0);                  /* ProcessorCore */
        p += lpi_entry(p, 1);                  /* NumaNode */
        p += lpi_entry(p, 3);                  /* ProcessorPackage */
        lpi_entry(p, 4);                       /* Group */
    } else {
        lpi_entry(buf, rel);
    }
    wr32(lenp, need);
    x2_win64_set_last_error(0);
    x2_hle_return(c, 1);
}

/* UMS and proc-thread attributes complete ConcRT's kernel32 function table.
 * The game uses the thread scheduler, never UMS; the pointer just has to be
 * non-NULL.  The UMS entry points report "not implemented" if called. */
static void h_ums_fail(CPU *c)
{
    uint64_t out = c->rcx;
    if (out) wr64(out, 0);
    x2_win64_set_last_error(120);              /* ERROR_CALL_NOT_IMPLEMENTED */
    x2_hle_return(c, 0);
}
static void h_ums_event(CPU *c)
{
    if (c->rdx) wr64(c->rdx, 0);
    x2_win64_set_last_error(120);
    x2_hle_return(c, 0);
}
static void h_ums_query(CPU *c)
{
    uint64_t retlen = x2_arg(c, 4);
    if (retlen) wr32(retlen, 0);
    x2_win64_set_last_error(120);
    x2_hle_return(c, 0);
}
static void h_ums_ok(CPU *c) { (void)c; x2_hle_return(c, 1); }
static void h_ums_void(CPU *c) { (void)c; x2_hle_return(c, 0); }

/* InitializeProcThreadAttributeList: sizing semantics, then a zeroed list. */
static void h_InitializeProcThreadAttributeList(CPU *c)
{
    uint64_t list = c->rcx, size = c->r9;
    uint32_t count = (uint32_t)c->rdx;
    if (!size) { x2_win64_set_last_error(87); x2_hle_return(c, 0); return; }
    uint32_t need = count * 0x40u;
    if (!list || rd32(size) < need) {
        wr32(size, need);
        x2_win64_set_last_error(122);          /* ERROR_INSUFFICIENT_BUFFER */
        x2_hle_return(c, 0);
        return;
    }
    memset((void *)(uintptr_t)list, 0, need);
    x2_hle_return(c, 1);
}
static void h_UpdateProcThreadAttribute(CPU *c) { (void)c; x2_hle_return(c, 1); }

/* Thread-pool objects. ConcRT resolves the thread-pool API through
 * GetProcAddress during scheduler construction; without it, it throws
 * scheduler_resource_allocation_error. Timers are represented by opaque
 * handles and never fire - the scheduler only uses them for timeouts, and a
 * callback that never arrives is preferable to a blocking wait here. */
static uint64_t g_tp_next = 0x00C60000ull;
static void h_tp_create(CPU *c)
{
    g_tp_next += 0x10;
    x2_hle_return(c, g_tp_next);
}
static void h_tp_void(CPU *c) { (void)c; x2_hle_return(c, 0); }
static void h_tp_true(CPU *c) { (void)c; x2_hle_return(c, 1); }
static void h_tp_false(CPU *c) { (void)c; x2_hle_return(c, 0); }

/* DuplicateHandle: the source and target process are always this guest, so a
 * duplicate is the same pseudo handle. */
static void h_DuplicateHandle(CPU *c)
{
    if (c->r9) wr64(c->r9, c->rdx);
    x2_hle_return(c, 1);
}

/* Thread-pool wait registration. ConcRT only needs the registration to
 * succeed; the wait callback is a timer hint, not a scheduling primitive, so
 * hand out a stable pseudo handle and let unregistration succeed. */
static void h_RegisterWaitForSingleObject(CPU *c)
{
    if (c->rcx) wr64(c->rcx, 0x00C40000ull);
    x2_hle_return(c, 1);
}
static void h_UnregisterWait(CPU *c) { (void)c; x2_hle_return(c, 1); }
static void h_UnregisterWaitEx(CPU *c) { (void)c; x2_hle_return(c, 1); }

static void h_GetProcessAffinityMask(CPU *c)
{
    if (c->rcx != UINT64_MAX) {
        t_last_error = 6;                       /* ERROR_INVALID_HANDLE */
        x2_hle_return(c, 0);
        return;
    }
    uint64_t process, system;
#ifdef _WIN32
    DWORD_PTR p, s;
    if (!GetProcessAffinityMask(GetCurrentProcess(), &p, &s)) {
        t_last_error = GetLastError();
        x2_hle_return(c, 0);
        return;
    }
    process = (uint64_t)p; system = (uint64_t)s;
#else
    long n = sysconf(_SC_NPROCESSORS_ONLN);
    unsigned count = n > 0 ? (n > 64 ? 64 : (unsigned)n) : 1;
    process = system = count == 64 ? UINT64_MAX : (1ull << count) - 1;
#endif
    wr64(c->rdx, process);
    wr64(c->r8, system);
    x2_hle_return(c, 1);
}

static void h_IsDebuggerPresent(CPU *c) { x2_hle_return(c, 0); }
static void h_IsThreadAFiber(CPU *c) { x2_hle_return(c, 0); }
static void h_SetUnhandledExceptionFilter(CPU *c) { x2_hle_return(c, 0); }
static void h_UnhandledExceptionFilter(CPU *c) { x2_hle_return(c, 0); }
static void h_SetConsoleCtrlHandler(CPU *c) { x2_hle_return(c, 1); }
static void h_OutputDebugStringW(CPU *c) { x2_hle_return(c, 0); }

/* These PF_* follow from the same processor description x2_cpuid gives: SSE/SSE2/SSE3/NX, no fastfail */
static void h_IsProcessorFeaturePresent(CPU *c)
{
    uint32_t f = (uint32_t)c->rcx;
    x2_hle_return(c, f == 6 || f == 10 || f == 13 || f == 12);
}

/* EncodePointer/DecodePointer follow Windows semantics: XOR with the process
 * cookie, then rotate right by its low 6 bits (decode reverses both steps).
 * Windows takes the 32-bit cookie (zero-extended) from the kernel at random;
 * a fixed nonzero value keeps runs reproducible.  Checked against the host's
 * own EncodePointer with NtQueryInformationProcess(ProcessCookie).  Programs may only rely on Encode/Decode being
 * inverse and on EncodePointer(NULL) being a stable sentinel.  Encoded values
 * must not equal the raw pointer: a mismatch between two encoders in the
 * guest (for example a module's own XOR key against EncodePointer(NULL)) then
 * shows up here the same way it would on Windows instead of being hidden. */
#define X2_PROCESS_COOKIE 0x5a3c96e5ull
static uint64_t rotr64(uint64_t v, unsigned n) { n &= 63; return n ? v >> n | v << (64 - n) : v; }
static uint64_t rotl64(uint64_t v, unsigned n) { n &= 63; return n ? v << n | v >> (64 - n) : v; }
static void h_EncodePointer(CPU *c)
{
    x2_hle_return(c, rotr64(c->rcx ^ X2_PROCESS_COOKIE, (unsigned)X2_PROCESS_COOKIE));
}
static void h_DecodePointer(CPU *c)
{
    x2_hle_return(c, rotl64(c->rcx, (unsigned)X2_PROCESS_COOKIE) ^ X2_PROCESS_COOKIE);
}

static void h_GetLastError(CPU *c)
{
    X2_ENV_ONCE(trace_proc, "X2_TRACE_PROC");
    if (trace_proc && t_last_error)
        fprintf(stderr, "x2: GetLastError -> %u (rip %#llx)\n", t_last_error,
                (unsigned long long)c->rip);
    x2_hle_return(c, t_last_error);
}
static void h_SetLastError(CPU *c) { t_last_error = (uint32_t)c->rcx; x2_hle_return(c, 0); }

static void h_RaiseException(CPU *c)
{
    uint32_t code = (uint32_t)c->rcx, flags = (uint32_t)c->rdx, count = (uint32_t)c->r8;
    uint64_t arguments = c->r9;
    /* MSVC thread-name convention: a debugger-only continuable exception.  The
     * game calls this from its thread setup; there is no debugger to catch it. */
    if (code == 0x406d1388u) { x2_hle_return(c, 0); return; }
    /* MSVC static C++ runtime: exception object + ThrowInfo travel in the
     * RaiseException argument array.  Route it through the same guest-EH
     * engine used by _CxxThrowException. */
    if (code == 0xe06d7363u && arguments && count >= 3) {
        uint64_t obj = rd64(arguments + 8), info = rd64(arguments + 16);
        if (obj) {
            uint64_t vt = rd64(obj), base = vt ? x2_rt_module_base(vt) : 0;
            if (vt && base) {
                uint64_t col = rd64(vt - 8);
                uint64_t mod = col ? x2_rt_module_base(col) : 0;
                uint32_t td = col && mod ? rd32(col + 0xc) : 0;
                if (td) {
                    char name[128];
                    size_t i = 0;
                    while (i + 1 < sizeof name) {
                        char ch = (char)rd8(mod + td + 0x10 + i);
                        if (!ch) break;
                        name[i++] = ch;
                    }
                    name[i] = 0;
                    fprintf(stderr, "x2 win64: C++ exception type %s (object %#llx, throwinfo %#llx)\n",
                            name, (unsigned long long)obj, (unsigned long long)info);
                    if (strstr(name, "scheduler_resource_allocation_error"))
                        fprintf(stderr, "x2 win64: scheduler error=%#x\n",
                                (unsigned)rd32(obj + 0x18));
                }
            }
        }
        if (getenv("X2_TRACE_EXIT")) {
            fprintf(stderr, "x2 throw: rsp=%#llx\n", (unsigned long long)c->rsp);
            for (int k = 0; k < 64; k++) {
                uint64_t v = rd64(c->rsp + 8ull * k);
                if (!x2_rt_module_base(v)) continue;
                uint64_t mod = 0, row = pdata_for(v, &mod);
                fprintf(stderr, "  [%02d] %#llx in %#llx\n", k, (unsigned long long)v,
                        (unsigned long long)(row ? mod + rd32(row) : 0));
            }
        }
        uint64_t ret = rd64(c->rsp);
        c->rsp += 8;
        extern int es3_eh_throw(CPU *c, uint64_t ret_pc, uint64_t obj, uint64_t throw_info);
        es3_eh_throw(c, ret, obj, info);
        fprintf(stderr, "x2 win64: uncaught C++ exception (RaiseException, thrown at %#llx)\n",
                (unsigned long long)ret);
        abort();
    }
    c->rip = rd64(c->rsp); c->rsp += 8;
    if (x2_seh_raise(c, code, flags, count, arguments)) return;
    fprintf(stderr, "x2 kernel32: unhandled RaiseException(code %#x) at %#llx\n", code,
            (unsigned long long)c->rip);
    abort();
}

/* ---- Heaps: the 16 bytes before a block hold a magic number and the length; on a wrong magic the free is refused, so that free() of a
 * pointer not from HeapAlloc does not corrupt the host heap ---- */
#define HEAP_MAGIC 0x3148414550325858ull
typedef struct { uint64_t magic, size; } heap_hdr;

static heap_hdr *heap_hdr_of(uint64_t p, const char *who)
{
    if (!p) return NULL;
    heap_hdr *h = (heap_hdr *)(uintptr_t)p - 1;
    if (h->magic != HEAP_MAGIC) {
        static int shown;
        if (shown++ < 8)
            fprintf(stderr, "x2: %s got pointer %#llx not from HeapAlloc; ignored\n", who,
                    (unsigned long long)p);
        return NULL;
    }
    return h;
}

static void *heap_alloc(uint64_t n, int zero)
{
    uint8_t *p = zero ? calloc(1, (size_t)n + sizeof(heap_hdr))
                      : malloc((size_t)n + sizeof(heap_hdr));
    if (!p) return NULL;
    heap_hdr *h = (heap_hdr *)p;
    h->magic = HEAP_MAGIC;
    h->size = n;
    return p + sizeof(heap_hdr);
}

static void h_GetProcessHeap(CPU *c) { x2_hle_return(c, HEAP_HANDLE); }

static void h_HeapAlloc(CPU *c)
{
    void *p = heap_alloc(c->r8, (c->rdx & HEAP_ZERO_MEMORY) != 0);
    if (!p || c->r8 > (64u << 20))
        fprintf(stderr, "x2: HeapAlloc(heap %#llx, flags %#x, size %#llx) -> %p\n",
                (unsigned long long)c->rcx, (unsigned)c->rdx,
                (unsigned long long)c->r8, p);
    x2_hle_return(c, (uint64_t)(uintptr_t)p);
}

static void h_HeapFree(CPU *c)
{
    heap_hdr *h = heap_hdr_of(c->r8, "HeapFree");
    if (h) free(h);
    x2_hle_return(c, 1);
}

static void h_HeapSize(CPU *c)
{
    heap_hdr *h = heap_hdr_of(c->r8, "HeapSize");
    x2_hle_return(c, h ? h->size : 0);
}

static void h_HeapReAlloc(CPU *c)
{
    uint64_t n = c->r9, on = 0;
    if (c->rdx & 0x10) die("HeapReAlloc(HEAP_REALLOC_IN_PLACE_ONLY)");
    heap_hdr *h = heap_hdr_of(c->r8, "HeapReAlloc");
    if (!h) { x2_hle_return(c, 0); return; }
    on = h->size;
    uint8_t *p = realloc(h, (size_t)n + sizeof(heap_hdr));
    if (!p) {
        x2_hle_return(c, 0);
        return;
    }
    h = (heap_hdr *)p;
    h->magic = HEAP_MAGIC;
    h->size = n;
    if ((c->rdx & HEAP_ZERO_MEMORY) && n > on) memset(p + 16 + on, 0, (size_t)(n - on));
    x2_hle_return(c, (uint64_t)(uintptr_t)(p + 16));
}

/* Private heaps share the process heap's allocator; HeapDestroy does not reclaim blocks still allocated (a leak, harmless to correctness) */
static volatile long g_next_heap = 1;
static void h_HeapCreate(CPU *c)
{
#ifdef _WIN32
    long n = InterlockedAdd(&g_next_heap, 1);
#else
    long n = __atomic_add_fetch(&g_next_heap, 1, __ATOMIC_SEQ_CST);
#endif
    x2_hle_return(c, HEAP_HANDLE + 0x10ull * (uint64_t)n);
}
static void h_HeapDestroy(CPU *c) { x2_hle_return(c, c->rcx != HEAP_HANDLE); }
static void h_HeapSetInformation(CPU *c) { x2_hle_return(c, 1); }

/* LocalAlloc(flags, n): fixed memory only; LMEM_ZEROINIT 0x40 */
static void h_LocalAlloc(CPU *c)
{
    if ((uint32_t)c->rcx & 0x2) die("LocalAlloc(LMEM_MOVEABLE)");
    x2_hle_return(c, (uint64_t)(uintptr_t)heap_alloc(c->rdx, ((uint32_t)c->rcx & 0x40) != 0));
}
static void h_LocalFree(CPU *c)
{
    heap_hdr *h = heap_hdr_of(c->rcx, "LocalFree");
    if (h) free(h);
    x2_hle_return(c, 0);
}

/* FormatMessageA(flags, source, id, lang, buffer, size, args): FORMAT_MESSAGE_FROM_SYSTEM only.
 * System message texts are taken from English Windows; numbers not in the table fail as on Windows (ERROR_MR_MID_NOT_FOUND) */
static const struct { uint32_t code; const char *text; } SYSTEM_MESSAGES[] = {
    { 0, "The operation completed successfully." },
    { 2, "The system cannot find the file specified." },
    { 3, "The system cannot find the path specified." },
    { 4, "The system cannot open the file." },
    { 5, "Access is denied." },
    { 6, "The handle is invalid." },
    { 8, "Not enough memory resources are available to process this command." },
    { 18, "There are no more files." },
    { 32, "The process cannot access the file because it is being used by another process." },
    { 80, "The file exists." },
    { 87, "The parameter is incorrect." },
    { 122, "The data area passed to a system call is too small." },
    { 126, "The specified module could not be found." },
    { 127, "The specified procedure could not be found." },
    { 183, "Cannot create a file when that file already exists." },
    { 203, "The system could not find the environment option that was entered." },
    { 259, "No more data is available." },
    { 997, "Overlapped I/O operation is in progress." },
};

static void h_FormatMessageA(CPU *c)
{
    uint32_t flags = (uint32_t)c->rcx, id = (uint32_t)c->r8, size = (uint32_t)x2_arg(c, 5);
    uint64_t out = x2_arg(c, 4);
    if (!(flags & 0x1000) || (flags & (0x400 | 0x800))) die("FormatMessageA (FROM_SYSTEM only)");
    const char *text = NULL;
    for (size_t i = 0; i < sizeof SYSTEM_MESSAGES / sizeof SYSTEM_MESSAGES[0]; i++)
        if (SYSTEM_MESSAGES[i].code == id) text = SYSTEM_MESSAGES[i].text;
    if (!text) { t_last_error = 317; x2_hle_return(c, 0); return; }     /* ERROR_MR_MID_NOT_FOUND */
    char msg[256];
    uint32_t n = (uint32_t)snprintf(msg, sizeof msg, (flags & 0xFF) ? "%s" : "%s\r\n", text);
    if (flags & 0x100) {                                                  /* ALLOCATE_BUFFER: allocated with LocalAlloc */
        char *p = heap_alloc(n + 1 > size ? n + 1 : size, 0);
        if (!p) { t_last_error = 8; x2_hle_return(c, 0); return; }
        memcpy(p, msg, n + 1);
        wr64(out, (uint64_t)(uintptr_t)p);
    } else {
        if (!out || size < n + 1) { t_last_error = 122; x2_hle_return(c, 0); return; }
        memcpy((void *)(uintptr_t)out, msg, n + 1);
    }
    x2_hle_return(c, n);
}

/* FormatMessageW: same lookup as A, but the message is written as UTF-16. */
static void h_FormatMessageW(CPU *c)
{
    uint32_t flags = (uint32_t)c->rcx, id = (uint32_t)c->r8, size = (uint32_t)x2_arg(c, 5);
    uint64_t out = x2_arg(c, 4);
    if (!(flags & 0x1000) || (flags & (0x400 | 0x800))) die("FormatMessageW (FROM_SYSTEM only)");
    const char *text = NULL;
    for (size_t i = 0; i < sizeof SYSTEM_MESSAGES / sizeof SYSTEM_MESSAGES[0]; i++)
        if (SYSTEM_MESSAGES[i].code == id) text = SYSTEM_MESSAGES[i].text;
    if (!text) { t_last_error = 317; x2_hle_return(c, 0); return; }
    char msg[256];
    uint32_t n = (uint32_t)snprintf(msg, sizeof msg, (flags & 0xFF) ? "%s" : "%s\r\n", text);
    size_t units = x2_utf8_to_utf16(msg, -1, 0, 0);
    if (flags & 0x100) {                                                  /* ALLOCATE_BUFFER */
        uint64_t cap = (size_t)size > units ? (size_t)size : units;
        uint16_t *p = heap_alloc(cap * 2, 0);
        if (!p) { t_last_error = 8; x2_hle_return(c, 0); return; }
        x2_utf8_to_utf16(msg, -1, (uint64_t)(uintptr_t)p, cap);
        wr64(out, (uint64_t)(uintptr_t)p);
    } else {
        if (!out || size < units) { t_last_error = 122; x2_hle_return(c, 0); return; }
        x2_utf8_to_utf16(msg, -1, out, size);
    }
    x2_hle_return(c, n);
}

/* ---- Time ---- */
static uint64_t now_100ns_since_1601(void)
{
#ifdef _WIN32
    FILETIME ft;
    GetSystemTimeAsFileTime(&ft);
    return (uint64_t)ft.dwHighDateTime << 32 | ft.dwLowDateTime;
#else
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return ((uint64_t)tv.tv_sec + 11644473600ull) * 10000000ull + (uint64_t)tv.tv_usec * 10;
#endif
}

static uint64_t mono_ns(void)
{
    return x2_win64_monotonic_ns();
}

static void h_GetSystemTimeAsFileTime(CPU *c) { wr64(c->rcx, now_100ns_since_1601()); x2_hle_return(c, 0); }
static void h_QueryPerformanceCounter(CPU *c) { wr64(c->rcx, mono_ns()); x2_hle_return(c, 1); }
/* X2_QPC_SCALE=<n> (diagnostic): report n times the frequency, so the guest
 * sees time pass n times slower through QueryPerformanceCounter.  Tells
 * frame-time or time-budget driven behaviour apart from computed results. */
static void h_QueryPerformanceFrequency(CPU *c)
{
    const char *e = getenv("X2_QPC_SCALE");
    uint64_t n = e ? strtoull(e, NULL, 10) : 1;
    wr64(c->rcx, 1000000000ull * (n ? n : 1));
    x2_hle_return(c, 1);
}

/* FILETIME (100 ns since 1601) -> SYSTEMTIME (8 uint16); the Gregorian conversion is the inverse of days_from_civil */
static void filetime_to_systemtime(uint64_t t, uint64_t dst)
{
    uint64_t ms = t / 10000, secs = ms / 1000;
    int64_t days = (int64_t)(secs / 86400) - 134774;   /* 1601-01-01 → 1970-01-01 */
    uint32_t sod = (uint32_t)(secs % 86400);
    int64_t z = days + 719468, era = (z >= 0 ? z : z - 146096) / 146097;
    uint32_t doe = (uint32_t)(z - era * 146097);
    uint32_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    uint32_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100), mp = (5 * doy + 2) / 153;
    uint32_t d = doy - (153 * mp + 2) / 5 + 1, m = mp < 10 ? mp + 3 : mp - 9;
    int64_t y = (int64_t)yoe + era * 400 + (m <= 2);
    uint16_t st[8] = { (uint16_t)y, (uint16_t)m, (uint16_t)((days % 7 + 11) % 7), (uint16_t)d,
                       (uint16_t)(sod / 3600), (uint16_t)(sod / 60 % 60), (uint16_t)(sod % 60), (uint16_t)(ms % 1000) };
    memcpy((void *)(uintptr_t)dst, st, sizeof st);
}

static void h_FileTimeToSystemTime(CPU *c)
{
    filetime_to_systemtime(rd64(c->rcx), c->rdx);
    x2_hle_return(c, 1);
}

static void h_GetSystemTime(CPU *c)
{
    filetime_to_systemtime(now_100ns_since_1601(), c->rcx);
    x2_hle_return(c, 0);
}

static void h_GetLocalTime(CPU *c)
{
#ifdef _WIN32
    SYSTEMTIME st;
    GetLocalTime(&st);
    memcpy((void *)(uintptr_t)c->rcx, &st, sizeof st);
#else
    time_t t = time(NULL);
    struct tm lt;
    localtime_r(&t, &lt);
    uint16_t st[8] = { (uint16_t)(lt.tm_year + 1900), (uint16_t)(lt.tm_mon + 1),
                       (uint16_t)lt.tm_wday, (uint16_t)lt.tm_mday, (uint16_t)lt.tm_hour,
                       (uint16_t)lt.tm_min, (uint16_t)lt.tm_sec, 0 };
    memcpy((void *)(uintptr_t)c->rcx, st, sizeof st);
#endif
    x2_hle_return(c, 0);
}

/* Gregorian date and time -> FILETIME (100 ns since 1601). Returns 0 for fields out of range. */
static int civil_to_filetime(uint32_t y, uint32_t m, uint32_t d, uint32_t hh, uint32_t mm,
                             uint32_t ss, uint32_t ms, uint64_t *out)
{
    static const uint16_t before_month[] = { 0, 31, 59, 90, 120, 151, 181, 212, 243, 273, 304, 334 };
    static const uint8_t month_days[] = { 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31 };
    int leap = y % 4 == 0 && (y % 100 != 0 || y % 400 == 0);
    if (y < 1601 || y > 30827 || m < 1 || m > 12 || d < 1 ||
        d > month_days[m - 1] + (m == 2 && leap) || hh >= 24 || mm >= 60 || ss >= 60 || ms >= 1000)
        return 0;
    uint64_t prior = y - 1;
    uint64_t days = prior * 365 + prior / 4 - prior / 100 + prior / 400 - 584388;
    days += before_month[m - 1] + (m > 2 && leap) + d - 1;
    uint64_t secs = days * 86400 + hh * 3600u + mm * 60u + ss;
    *out = secs * 10000000ull + ms * 10000ull;
    return 1;
}

static void h_SystemTimeToFileTime(CPU *c)
{
    uint16_t st[8];
    uint64_t ft;
    memcpy(st, (const void *)(uintptr_t)c->rcx, sizeof st);
    if (!civil_to_filetime(st[0], st[1], st[3], st[4], st[5], st[6], st[7], &ft)) {
        t_last_error = ERROR_INVALID_PARAMETER;
        x2_hle_return(c, 0);
        return;
    }
    wr64(c->rdx, ft);
    x2_hle_return(c, 1);
}

/* DosDateTimeToFileTime(fatDate, fatTime, *ft): no time-zone conversion of the result (as on Windows) */
static void h_DosDateTimeToFileTime(CPU *c)
{
    uint32_t date = (uint16_t)c->rcx, time = (uint16_t)c->rdx;
    uint64_t ft;
    if (!civil_to_filetime(1980 + (date >> 9), (date >> 5) & 0xf, date & 0x1f,
                           time >> 11, (time >> 5) & 0x3f, (time & 0x1f) * 2, 0, &ft)) {
        t_last_error = ERROR_INVALID_PARAMETER;
        x2_hle_return(c, 0);
        return;
    }
    wr64(c->r8, ft);
    x2_hle_return(c, 1);
}

/* GetVersionEx{A,W}: the same version the PEB reports (Windows 10.0.19045, NT platform).
 * dwOSVersionInfoSize selects the plain or the EX structure; an unknown size returns a parameter error, as on Windows. */
static void get_version(CPU *c, int wide)
{
    uint64_t v = c->rcx;
    uint32_t size = rd32(v);
    uint32_t plain = wide ? 276u : 148u, ex = wide ? 284u : 156u;
    if (size != plain && size != ex) {
        t_last_error = 122u;   /* ERROR_INSUFFICIENT_BUFFER, as Windows returns for a wrong size */
        x2_hle_return(c, 0);
        return;
    }
    memset((void *)(uintptr_t)(v + 4), 0, size - 4);
    wr32(v + 4, 10);           /* dwMajorVersion */
    wr32(v + 8, 0);            /* dwMinorVersion */
    wr32(v + 12, 19045);       /* dwBuildNumber */
    wr32(v + 16, 2);           /* dwPlatformId = VER_PLATFORM_WIN32_NT */
    if (size == ex) {
        uint64_t tail = v + (wide ? 276u : 148u);
        wr16(tail + 4, 0x0100); /* wSuiteMask = VER_SUITE_SINGLEUSERTS */
        wr8(tail + 6, 1);       /* wProductType = VER_NT_WORKSTATION */
    }
    x2_hle_return(c, 1);
}

static void h_GetVersionExA(CPU *c) { get_version(c, 0); }
static void h_GetVersionExW(CPU *c) { get_version(c, 1); }

/* The time zone is always UTC: local time equals UTC */
static void h_LocalFileTimeToFileTime(CPU *c) { wr64(c->rdx, rd64(c->rcx)); x2_hle_return(c, 1); }
static void h_FileTimeToLocalFileTime(CPU *c) { wr64(c->rdx, rd64(c->rcx)); x2_hle_return(c, 1); }

/* Time zone: always UTC. TIME_ZONE_INFORMATION is 172 bytes */
static void h_GetTimeZoneInformation(CPU *c)
{
    memset((void *)(uintptr_t)c->rcx, 0, 172);
    x2_hle_return(c, 0);   /* TIME_ZONE_ID_UNKNOWN */
}

static void h_SystemTimeToTzSpecificLocalTime(CPU *c)
{
    memcpy((void *)(uintptr_t)c->r8, (const void *)(uintptr_t)c->rdx, 16);
    x2_hle_return(c, 1);
}

/* ---- FLS / TLS slots ---- */
static int slot_alloc(volatile uint8_t *used)
{
    for (int i = 0; i < MAX_SLOTS; i++)
        if (!used[i]) {
            used[i] = 1;
            return i;
        }
    return -1;
}

static void h_FlsAlloc(CPU *c)
{
    int i = slot_alloc(g_fls_used);
    if (i >= 0) g_fls_callback[i] = c->rcx;
    x2_hle_return(c, i < 0 ? 0xffffffffu : (uint32_t)i);
}

static void h_FlsFree(CPU *c) { g_fls_used[(uint32_t)c->rcx % MAX_SLOTS] = 0; x2_hle_return(c, 1); }
static void h_FlsGetValue(CPU *c) { t_last_error = 0; x2_hle_return(c, t_fls[(uint32_t)c->rcx % MAX_SLOTS]); }
static void h_FlsSetValue(CPU *c) { t_fls[(uint32_t)c->rcx % MAX_SLOTS] = c->rdx; x2_hle_return(c, 1); }

static void h_TlsAlloc(CPU *c)
{
    int i = slot_alloc(g_tls_used);
    x2_hle_return(c, i < 0 ? 0xffffffffu : (uint32_t)i);
}

static void h_TlsFree(CPU *c) { g_tls_used[(uint32_t)c->rcx % MAX_SLOTS] = 0; x2_hle_return(c, 1); }
static void h_TlsGetValue(CPU *c) { t_last_error = 0; x2_hle_return(c, t_tls[(uint32_t)c->rcx % MAX_SLOTS]); }
static void h_TlsSetValue(CPU *c) { t_tls[(uint32_t)c->rcx % MAX_SLOTS] = c->rdx; x2_hle_return(c, 1); }

/* ---- Critical sections: the first 8 bytes of the guest's CRITICAL_SECTION hold the host recursive lock pointer ---- */
static void *mutex_new(void)
{
#ifdef _WIN32
    CRITICAL_SECTION *m = malloc(sizeof *m);
    InitializeCriticalSection(m);
#else
    pthread_mutex_t *m = malloc(sizeof *m);
    pthread_mutexattr_t a;
    pthread_mutexattr_init(&a);
    pthread_mutexattr_settype(&a, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(m, &a);
    pthread_mutexattr_destroy(&a);
#endif
    return m;
}

static void *cs_mutex(uint64_t cs) { return (void *)(uintptr_t)rd64(cs); }

static void h_InitializeCriticalSectionEx(CPU *c)
{
    memset((void *)(uintptr_t)c->rcx, 0, 40);
    wr64(c->rcx, (uint64_t)(uintptr_t)mutex_new());
    x2_hle_return(c, 1);
}

/* InitializeCriticalSection returns nothing; it shares the recursive lock and the guest layout with the Ex version. */
static void h_InitializeCriticalSection(CPU *c) { h_InitializeCriticalSectionEx(c); }

static void h_EnterCriticalSection(CPU *c)
{
#ifdef _WIN32
    EnterCriticalSection(cs_mutex(c->rcx));
#else
    pthread_mutex_lock(cs_mutex(c->rcx));
#endif
    x2_hle_return(c, 0);
}

static void h_LeaveCriticalSection(CPU *c)
{
#ifdef _WIN32
    LeaveCriticalSection(cs_mutex(c->rcx));
#else
    pthread_mutex_unlock(cs_mutex(c->rcx));
#endif
    x2_hle_return(c, 0);
}

static void h_DeleteCriticalSection(CPU *c) { x2_hle_return(c, 0); }

/* ---- SLists: the first 8 bytes of SLIST_HEADER serve as the list head pointer, guarded by one global lock ---- */
static void *g_slist_lock;

static void slist_lock(int on)
{
    if (!g_slist_lock) g_slist_lock = mutex_new();
#ifdef _WIN32
    if (on) EnterCriticalSection(g_slist_lock); else LeaveCriticalSection(g_slist_lock);
#else
    if (on) pthread_mutex_lock(g_slist_lock); else pthread_mutex_unlock(g_slist_lock);
#endif
}

static void h_InitializeSListHead(CPU *c) { memset((void *)(uintptr_t)c->rcx, 0, 16); x2_hle_return(c, 0); }

static void h_InterlockedPushEntrySList(CPU *c)
{
    slist_lock(1);
    uint64_t old = rd64(c->rcx);
    wr64(c->rdx, old);
    wr64(c->rcx, c->rdx);
    slist_lock(0);
    x2_hle_return(c, old);
}

static void h_InterlockedPopEntrySList(CPU *c)
{
    slist_lock(1);
    uint64_t head = rd64(c->rcx);
    if (head) wr64(c->rcx, rd64(head));       /* SLIST_ENTRY.Next */
    slist_lock(0);
    x2_hle_return(c, head);
}

static void h_QueryDepthSList(CPU *c)
{
    uint32_t depth = 0;
    slist_lock(1);
    uint64_t p = rd64(c->rcx);
    while (p && depth < 0x10000u) { depth++; p = rd64(p); }
    slist_lock(0);
    x2_hle_return(c, depth);
}

static void h_InterlockedFlushSList(CPU *c)
{
    slist_lock(1);
    uint64_t old = rd64(c->rcx);
    wr64(c->rcx, 0);
    slist_lock(0);
    x2_hle_return(c, old);
}

/* ---- Code pages: ACP/OEMCP are both treated as UTF-8 ---- */
#define CP_UTF8 65001u

static int cp_ok(uint32_t cp) { return cp == 0 || cp == 1 || cp == 3 || cp == CP_UTF8 || cp == 20127; }

static void h_GetACP(CPU *c) { x2_hle_return(c, CP_UTF8); }
static void h_GetOEMCP(CPU *c) { x2_hle_return(c, CP_UTF8); }
static void h_GetConsoleOutputCP(CPU *c) { x2_hle_return(c, CP_UTF8); }
static void h_IsValidCodePage(CPU *c) { x2_hle_return(c, cp_ok((uint32_t)c->rcx)); }

/* CPINFO: MaxCharSize(4) DefaultChar[2] LeadByte[12] */
static void h_GetCPInfo(CPU *c)
{
    if (!cp_ok((uint32_t)c->rcx)) {
        t_last_error = ERROR_INVALID_PARAMETER;
        x2_hle_return(c, 0);
        return;
    }
    uint8_t info[20] = { 4, 0, 0, 0, '?', 0 };
    memcpy((void *)(uintptr_t)c->rdx, info, sizeof info);
    x2_hle_return(c, 1);
}

/* MultiByteToWideChar(cp, flags, mb, mblen, wide, widelen) */
static void h_MultiByteToWideChar(CPU *c)
{
    if (!cp_ok((uint32_t)c->rcx)) die("code page of MultiByteToWideChar");
    int64_t n = (int32_t)c->r9;
    uint64_t dst = x2_arg(c, 4);
    size_t cap = (uint32_t)x2_arg(c, 5);
    size_t need = x2_utf8_to_utf16((const char *)(uintptr_t)c->r8, n, 0, 0);
    if (cap && need > cap) {
        t_last_error = ERROR_INSUFFICIENT_BUFFER;
        x2_hle_return(c, 0);
        return;
    }
    if (cap) x2_utf8_to_utf16((const char *)(uintptr_t)c->r8, n, dst, cap);
    x2_hle_return(c, need);
}

/* WideCharToMultiByte(cp, flags, wide, widelen, mb, mblen, defchar, useddef) */
static void h_WideCharToMultiByte(CPU *c)
{
    if (!cp_ok((uint32_t)c->rcx)) die("code page of WideCharToMultiByte");
    int64_t n = (int32_t)c->r9;
    char *dst = (char *)(uintptr_t)x2_arg(c, 4);
    size_t cap = (uint32_t)x2_arg(c, 5);
    uint64_t used = x2_arg(c, 7);
    size_t need = x2_utf16_to_utf8(c->r8, n, 0, 0);
    if (used) wr32(used, 0);
    if (cap && need > cap) {
        t_last_error = ERROR_INSUFFICIENT_BUFFER;
        x2_hle_return(c, 0);
        return;
    }
    if (cap) x2_utf16_to_utf8(c->r8, n, dst, cap);
    x2_hle_return(c, need);
}

/* GetStringTypeW(CT_CTYPE1, src, n, out): classification in the ASCII range; other characters count as letters */
static void h_GetStringTypeW(CPU *c)
{
    if ((uint32_t)c->rcx != 1) die("CT_CTYPE2/3 in GetStringTypeW");
    int64_t n = (int32_t)c->r8;
    if (n < 0) for (n = 0; gw(c->rdx + 2 * (uint64_t)n); n++) {}
    for (int64_t i = 0; i < n; i++) {
        uint32_t ch = gw(c->rdx + 2 * (uint64_t)i);
        uint16_t t = 0;
        if (ch < 0x80) {
            if (ch >= 'A' && ch <= 'Z') t |= 0x1 | 0x100;               /* C1_UPPER | C1_ALPHA */
            if (ch >= 'a' && ch <= 'z') t |= 0x2 | 0x100;               /* C1_LOWER */
            if (ch >= '0' && ch <= '9') t |= 0x4;                       /* C1_DIGIT */
            if (ch == ' ' || (ch >= 9 && ch <= 13)) t |= 0x8;           /* C1_SPACE */
            if (ch == ' ' || ch == '\t') t |= 0x40;                     /* C1_BLANK */
            if (ch < 32 || ch == 127) t |= 0x20;                        /* C1_CNTRL */
            if (ch > 32 && ch < 127 && !(t & 0x104)) t |= 0x10;         /* C1_PUNCT */
            if ((ch >= '0' && ch <= '9') || ((ch | 32) >= 'a' && (ch | 32) <= 'f')) t |= 0x80; /* C1_XDIGIT */
            if (ch >= 32 && ch < 127) t |= 0x200;                       /* C1_DEFINED */
        } else {
            t = 0x100 | 0x200;
        }
        pw(c->r9 + 2 * (uint64_t)i, t);
    }
    x2_hle_return(c, 1);
}

/* LCMapStringW(lcid, flags, src, srclen, dst, dstlen): ASCII case mapping only */
static void h_LCMapStringW(CPU *c)
{
    uint32_t flags = (uint32_t)c->rdx;
    int64_t n = (int32_t)c->r9;
    uint64_t dst = x2_arg(c, 4);
    int64_t cap = (int32_t)x2_arg(c, 5);
    if (flags & ~0x300u) die("mappings other than case in LCMapStringW");
    if (n < 0) for (n = 0; gw(c->r8 + 2 * (uint64_t)n); n++) {}
    if (cap == 0) {
        x2_hle_return(c, (uint64_t)n);
        return;
    }
    for (int64_t i = 0; i < n && i < cap; i++) {
        uint16_t ch = gw(c->r8 + 2 * (uint64_t)i);
        if ((flags & 0x100) && ch >= 'A' && ch <= 'Z') ch += 32;       /* LCMAP_LOWERCASE */
        if ((flags & 0x200) && ch >= 'a' && ch <= 'z') ch -= 32;       /* LCMAP_UPPERCASE */
        pw(dst + 2 * (uint64_t)i, ch);
    }
    x2_hle_return(c, (uint64_t)(n < cap ? n : cap));
}

/* CompareStringW(lcid, flags, s1, n1, s2, n2): compares code points, returns 1/2/3 */
static void h_CompareStringW(CPU *c)
{
    int64_t n1 = (int32_t)c->r9, n2 = (int32_t)x2_arg(c, 5);
    uint64_t s1 = c->r8, s2 = x2_arg(c, 4);
    if (n1 < 0) for (n1 = 0; gw(s1 + 2 * (uint64_t)n1); n1++) {}
    if (n2 < 0) for (n2 = 0; gw(s2 + 2 * (uint64_t)n2); n2++) {}
    int r = 2;
    for (int64_t i = 0; i < n1 && i < n2 && r == 2; i++) {
        uint16_t a = gw(s1 + 2 * (uint64_t)i), b = gw(s2 + 2 * (uint64_t)i);
        if (a != b) r = a < b ? 1 : 3;
    }
    if (r == 2 && n1 != n2) r = n1 < n2 ? 1 : 3;
    x2_hle_return(c, (uint64_t)r);
}

static void h_GetUserDefaultLCID(CPU *c) { x2_hle_return(c, 0x0409); }
static void h_IsValidLocale(CPU *c) { x2_hle_return(c, 1); }

/* ---- Linked AOT modules: handles and function addresses belong to the guest image ---- */
static const char *module_basename(const char *name)
{
    const char *base = name;
    for (const char *p = name; *p; p++) if (*p == '/' || *p == '\\') base = p + 1;
    return base;
}

static int module_name_equal(const char *a, const char *b)
{
    for (; *a && *b; a++, b++) {
        unsigned char x = (unsigned char)*a, y = (unsigned char)*b;
        if (x >= 'A' && x <= 'Z') x += 'a' - 'A';
        if (y >= 'A' && y <= 'Z') y += 'a' - 'A';
        if (x != y) return 0;
    }
    return *a == *b;
}

static uint64_t module_from_text(const char *text)
{
    if (!text) return g_proc.image_base;
    uint64_t base = x2_rt_module_handle(text);
    if (base) return base;
    if (g_proc.module_path && module_name_equal(module_basename(text), module_basename(g_proc.module_path)))
        return g_proc.image_base;
    return x2_rt_hle_module(text, 1);
}

static uint64_t module_from_wide(uint64_t name)
{
    if (!name) return g_proc.image_base;
    char text[1200];
    if (x2_utf16_to_utf8(name, -1, text, sizeof text) > sizeof text) return 0;
    return module_from_text(text);
}

static const char *module_path(uint64_t module, char *buffer, size_t cap)
{
    const char *main_path = g_proc.module_path ? g_proc.module_path : "C:\\x2\\guest.exe";
    if (!module || module == g_proc.image_base) return main_path;
    const char *name = x2_rt_module_name(module);
    if (!name) return NULL;
    size_t prefix = (size_t)(module_basename(main_path) - main_path);
    int n = snprintf(buffer, cap, "%.*s%s", (int)prefix, main_path, name);
    return n >= 0 && (size_t)n < cap ? buffer : NULL;
}

static void h_GetModuleHandleW(CPU *c)
{
    uint64_t base = module_from_wide(c->rcx);
    if (!base) t_last_error = ERROR_MOD_NOT_FOUND;
    x2_hle_return(c, base);
}

static void h_GetModuleHandleA(CPU *c)
{
    uint64_t base = module_from_text((const char *)(uintptr_t)c->rcx);
    if (!base) t_last_error = ERROR_MOD_NOT_FOUND;
    x2_hle_return(c, base);
}

/* GetModuleHandleExW(flags, name, *module) */
static void h_GetModuleHandleExW(CPU *c)
{
    uint64_t out = c->r8;
    uint64_t base = c->rcx & 0x4 ? x2_rt_module_base(c->rdx) : module_from_wide(c->rdx);
    if (!base) t_last_error = ERROR_MOD_NOT_FOUND;
    wr64(out, base);
    x2_hle_return(c, base != 0);
}

static void h_LoadLibraryExW(CPU *c)
{
    if (c->r8 & (0x2 | 0x20 | 0x40)) die("data-file mapping modes of LoadLibraryExW");
    uint64_t base = module_from_wide(c->rcx);
    if (!base) t_last_error = ERROR_MOD_NOT_FOUND;
    x2_hle_return(c, base);
}

/* LoadLibraryA: only modules linked in at build time can be obtained; other names fail with "module not found" */
static void h_LoadLibraryA(CPU *c)
{
    if (!c->rcx) { t_last_error = 87; x2_hle_return(c, 0); return; }
    uint64_t base = module_from_text((const char *)(uintptr_t)c->rcx);
    if (!base) t_last_error = ERROR_MOD_NOT_FOUND;
    x2_hle_return(c, base);
}

static void h_LoadLibraryW(CPU *c)
{
    uint64_t base = module_from_wide(c->rcx);
    if (!base) t_last_error = ERROR_MOD_NOT_FOUND;
    x2_hle_return(c, base);
}

static void h_FreeLibrary(CPU *c) { x2_hle_return(c, 1); }

static void h_GetProcAddress(CPU *c)
{
    char ordinal[24];
    const char *name = (const char *)(uintptr_t)c->rdx;
    if (c->rdx <= 0xffff) {
        snprintf(ordinal, sizeof ordinal, "#%u", (unsigned)c->rdx);
        name = ordinal;
    }
    uint64_t address = x2_rt_export(c->rcx, name);
    if (!address) address = x2_rt_hle_export(c->rcx, name);
    if (!address) t_last_error = ERROR_PROC_NOT_FOUND;
    if (getenv("X2_TRACE_PROC"))
        fprintf(stderr, "x2: GetProcAddress(%llx, %s) -> %llx\n",
                (unsigned long long)c->rcx, name, (unsigned long long)address);
    x2_hle_return(c, address);
}

/* GetModuleFileNameA: the ACP is UTF-8 (as GetACP says), capacity in bytes; a truncated result includes the terminating 0. */
static void h_GetModuleFileNameA(CPU *c)
{
    char buffer[1200];
    const char *path = module_path(c->rcx, buffer, sizeof buffer);
    size_t cap = (uint32_t)c->r8;
    if (!cap) {
        t_last_error = ERROR_INSUFFICIENT_BUFFER;
        x2_hle_return(c, 0);
        return;
    }
    if (!path) {
        t_last_error = ERROR_MOD_NOT_FOUND;
        x2_hle_return(c, 0);
        return;
    }
    size_t len = strlen(path);
    size_t n = len < cap ? len : cap - 1;
    memcpy((void *)(uintptr_t)c->rdx, path, n);
    ((char *)(uintptr_t)c->rdx)[n] = 0;
    t_last_error = len >= cap ? ERROR_INSUFFICIENT_BUFFER : 0;
    x2_hle_return(c, len >= cap ? cap : len);
}

/* GetModuleFileNameW(module, buf, size) */
static void h_GetModuleFileNameW(CPU *c)
{
    char buffer[1200];
    const char *path = module_path(c->rcx, buffer, sizeof buffer);
    size_t cap = (uint32_t)c->r8;
    if (!cap) {
        x2_hle_return(c, 0);
        return;
    }
    if (!path) {
        t_last_error = ERROR_MOD_NOT_FOUND;
        x2_hle_return(c, 0);
        return;
    }
    size_t need = x2_utf8_to_utf16(path, -1, 0, 0);
    x2_utf8_to_utf16(path, -1, c->rdx, cap);
    if (need > cap) {
        pw(c->rdx + 2 * (cap - 1), 0);
        t_last_error = ERROR_INSUFFICIENT_BUFFER;
        x2_hle_return(c, cap);
        return;
    }
    x2_hle_return(c, need - 1);
}

/* SetProcessAffinityMask(handle, mask): the host does not pin cores; reports success. */
static void h_SetProcessAffinityMask(CPU *c) { (void)c; x2_hle_return(c, 1); }

/* SetThreadIdealProcessor(thread, processor): report processor 0 as previous. */
static void h_SetThreadIdealProcessor(CPU *c) { (void)c; x2_hle_return(c, 0); }

/* Locale selection: English (United States). */
static void h_GetSystemDefaultLangID(CPU *c) { x2_hle_return(c, 0x0409u); }
static void h_GetUserDefaultLangID(CPU *c) { x2_hle_return(c, 0x0409u); }
static void h_GetSystemDefaultLCID(CPU *c) { x2_hle_return(c, 0x0409u); }
static void h_GetSystemDefaultUILanguage(CPU *c) { x2_hle_return(c, 0x0409u); }
static void h_GetUserDefaultUILanguage(CPU *c) { x2_hle_return(c, 0x0409u); }
static void h_GetThreadLocale(CPU *c) { x2_hle_return(c, 0x0409u); }

static const char *locale_value(uint32_t type)
{
    switch (type) {
    case 0x0002: return "English_United States.1252";  /* LOCALE_SLANGUAGE */
    case 0x0003: return "ENU";                          /* LOCALE_SABBREVLANGNAME */
    case 0x0004: return "English_United States.1252";  /* LOCALE_SNATIVELANGNAME */
    case 0x0059: return "en";                           /* LOCALE_SISO639LANGNAME */
    case 0x005a: return "US";                           /* LOCALE_SISO3166CTRYNAME */
    case 0x1001: return "English";                      /* LOCALE_SENGLANGUAGE */
    case 0x1002: return "United States";                /* LOCALE_SENGCOUNTRY */
    case 0x1004: return "1252";                         /* LOCALE_IDEFAULTANSICODEPAGE */
    case 0x1005: return "437";                          /* LOCALE_IDEFAULTOEMCODEPAGE */
    default: return "en-US";
    }
}

static void h_GetLocaleInfoW(CPU *c)
{
    const char *v = locale_value((uint32_t)c->rdx);
    uint64_t buf = c->r8;
    int cap = (int32_t)(uint32_t)c->r9;
    size_t need = strlen(v) + 1;
    if (cap == 0) { x2_hle_return(c, need); return; }
    if (!buf || (size_t)cap < need) { t_last_error = ERROR_INSUFFICIENT_BUFFER; x2_hle_return(c, 0); return; }
    for (size_t i = 0; i < need; i++)
        wr16(buf + 2 * i, (uint16_t)(i + 1 < need ? (unsigned char)v[i] : 0));
    x2_hle_return(c, need);
}

static void h_GetLocaleInfoA(CPU *c)
{
    const char *v = locale_value((uint32_t)c->rdx);
    uint64_t buf = c->r8;
    int cap = (int32_t)(uint32_t)c->r9;
    size_t need = strlen(v) + 1;
    if (cap == 0) { x2_hle_return(c, need); return; }
    if (!buf || (size_t)cap < need) { t_last_error = ERROR_INSUFFICIENT_BUFFER; x2_hle_return(c, 0); return; }
    memcpy((void *)(uintptr_t)buf, v, need);
    x2_hle_return(c, need);
}

static void h_EnumSystemLocalesW(CPU *c)
{
    uint64_t proc = c->rcx;
    if (!proc) { x2_hle_return(c, 0); return; }
    /* LOCALE_ENUMPROCW receives a locale identifier as eight hex digits
     * ("00000409" = en-US), not a locale name.  (The old code copied seven
     * characters out of the six-byte "en-US": undefined behaviour that an
     * instrumented build compiled into an endless loop.) */
    static const char id[] = "00000409";
    uint16_t *name = malloc(sizeof id * sizeof *name);
    if (!name) { x2_hle_return(c, 0); return; }
    for (unsigned i = 0; i < sizeof id; i++) name[i] = (uint16_t)(unsigned char)id[i];
    uint64_t arg = (uint64_t)(uintptr_t)name;
    x2_guest_call(c, proc, 1, &arg);
    free(name);
    x2_hle_return(c, 1);
}

/* VirtualAlloc / VirtualFree / VirtualQuery on top of host memory.
 *
 * Guest code dereferences guest addresses directly, so an allocation is just a
 * host allocation handed back as a 64-bit address.  Blocks are kept in a small
 * table for VirtualFree and VirtualQuery; base addresses follow the Windows
 * 64 KiB allocation granularity. */
#define VALLOC_MAX 4096
#define VALLOC_GRAN 0x10000ull
#define VALLOC_PAGE 0x1000ull
#define VSTATE_COMMIT 0x1000u
#define VSTATE_RESERVE 0x2000u
#define VSTATE_FREE 0x10000u
#define VTYPE_PRIVATE 0x20000u
#define VPROT_READWRITE 0x04u
#define VPROT_NOACCESS 0x01u

typedef struct {
    uint64_t base, size;
    int used, host, committed;
} valloc_rec;

static valloc_rec g_valloc[VALLOC_MAX];
#ifdef _WIN32
static SRWLOCK g_valloc_lock = SRWLOCK_INIT;
#define valloc_lock() AcquireSRWLockExclusive(&g_valloc_lock)
#define valloc_unlock() ReleaseSRWLockExclusive(&g_valloc_lock)
#else
static pthread_mutex_t g_valloc_lock = PTHREAD_MUTEX_INITIALIZER;
#define valloc_lock() pthread_mutex_lock(&g_valloc_lock)
#define valloc_unlock() pthread_mutex_unlock(&g_valloc_lock)
#endif

static uint64_t valloc_round(uint64_t n)
{
    return n ? (n + VALLOC_GRAN - 1) & ~(VALLOC_GRAN - 1) : 0;
}

/* Reserve/commit with host virtual memory so huge regions stay lazy: ConcRT
 * reserves gigabytes and would otherwise force malloc+memset to touch every
 * page. */
static void *valloc_host(uint64_t addr, size_t size, int commit)
{
#ifdef _WIN32
    DWORD type = commit ? (MEM_COMMIT | MEM_RESERVE) : MEM_RESERVE;
    DWORD prot = commit ? PAGE_READWRITE : PAGE_NOACCESS;
    return VirtualAlloc(addr ? (void *)(uintptr_t)addr : NULL, size, type, prot);
#else
    int prot = commit ? (PROT_READ | PROT_WRITE) : PROT_NONE;
    void *p;
    if (addr) {
        p = mmap((void *)(uintptr_t)addr, size, prot,
                 MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
        if (p == MAP_FAILED) return NULL;
#ifdef __APPLE__
        if ((uintptr_t)p != addr) { munmap(p, size); return NULL; }
#endif
    } else {
        p = mmap(NULL, size, prot, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (p == MAP_FAILED) return NULL;
    }
    return p;
#endif
}

static int valloc_commit(uint64_t base, size_t size)
{
#ifdef _WIN32
    return VirtualAlloc((void *)(uintptr_t)base, size, MEM_COMMIT, PAGE_READWRITE) != NULL;
#else
    return mprotect((void *)(uintptr_t)base, size, PROT_READ | PROT_WRITE) == 0;
#endif
}

static void valloc_free_record(valloc_rec *r)
{
    if (!r->used) return;
#ifdef _WIN32
    if (r->host) VirtualFree((void *)(uintptr_t)r->base, 0, MEM_RELEASE);
    else _aligned_free((void *)(uintptr_t)r->base);
#else
    if (r->host) munmap((void *)(uintptr_t)r->base, (size_t)r->size);
    else free((void *)(uintptr_t)r->base);
#endif
    r->used = 0;
}

static valloc_rec *valloc_find(uint64_t addr)
{
    for (int i = 0; i < VALLOC_MAX; i++)
        if (g_valloc[i].used && addr >= g_valloc[i].base &&
            addr - g_valloc[i].base < g_valloc[i].size)
            return &g_valloc[i];
    return NULL;
}

static void h_VirtualAlloc(CPU *c)
{
    uint64_t addr = c->rcx, size = c->rdx;
    uint32_t type = (uint32_t)c->r8, prot = (uint32_t)c->r9;
    uint64_t want = valloc_round(size);
    if (size > (16u << 20))
        fprintf(stderr, "x2 VirtualAlloc: addr=%#llx size=%#llx type=%#x prot=%#x\n",
                (unsigned long long)addr, (unsigned long long)size, type, prot);
    if (!want || (type & ~(0x1000u | 0x2000u | 0x100000u | 0x80000u))) {
        x2_win64_set_last_error(87);       /* ERROR_INVALID_PARAMETER */
        x2_hle_return(c, 0);
        return;
    }
    if (type & 0x80000u) {                 /* MEM_RESET: existing block */
        valloc_lock();
        valloc_rec *r = addr ? valloc_find(addr) : NULL;
        uint64_t base = r ? r->base : 0;
        valloc_unlock();
        if (base) { x2_hle_return(c, base); return; }
    }
    if (addr) {
        valloc_lock();
        valloc_rec *r = valloc_find(addr);
        int commit = (type & 0x1000u) != 0;
        int ok = 1;
        if (r && commit && !r->committed) {
            ok = valloc_commit(r->base, (size_t)r->size);
            if (ok) r->committed = 1;
        }
        uint64_t base = r ? addr : 0;
        valloc_unlock();
        if (base) {
            if (!ok) x2_win64_set_last_error(8);
            x2_hle_return(c, ok ? base : 0);
            return;
        }
    }
    int host = 1;                          /* every mapping is host virtual memory */
    int commit = (type & 0x1000u) != 0;
    void *p = valloc_host(addr, (size_t)want, commit);
    if (!p) {
        fprintf(stderr, "x2 VirtualAlloc failed: addr=%#llx size=%#llx type=%#x\n",
                (unsigned long long)addr, (unsigned long long)size, type);
        x2_win64_set_last_error(8);        /* ERROR_NOT_ENOUGH_MEMORY */
        x2_hle_return(c, 0);
        return;
    }
    valloc_lock();
    int slot = -1;
    for (int i = 0; i < VALLOC_MAX; i++)
        if (!g_valloc[i].used) { slot = i; break; }
    if (slot >= 0) {
        g_valloc[slot].base = (uint64_t)(uintptr_t)p;
        g_valloc[slot].size = want;
        g_valloc[slot].used = 1;
        g_valloc[slot].host = host;
        g_valloc[slot].committed = commit;
    }
    valloc_unlock();
    if (slot < 0) {
        valloc_rec tmp = { (uint64_t)(uintptr_t)p, want, 1, host, commit };
        valloc_free_record(&tmp);
        x2_win64_set_last_error(8);
        x2_hle_return(c, 0);
        return;
    }
    (void)prot;
    x2_hle_return(c, (uint64_t)(uintptr_t)p);
}

static void h_VirtualFree(CPU *c)
{
    uint64_t addr = c->rcx, size = c->rdx;
    uint32_t type = (uint32_t)c->r8;
    if (type & 0x8000u) {                  /* MEM_RELEASE */
        if (size) { x2_win64_set_last_error(87); x2_hle_return(c, 0); return; }
        valloc_lock();
        valloc_rec *r = valloc_find(addr);
        int ok = r && r->base == addr;
        if (ok) valloc_free_record(r);
        valloc_unlock();
        if (!ok) x2_win64_set_last_error(487);   /* ERROR_INVALID_ADDRESS */
        x2_hle_return(c, ok);
        return;
    }
    if (type & 0x4000u) {                  /* MEM_DECOMMIT */
        /* Windows returns decommitted pages to the system: a later commit of
         * the same pages reads zeros, and allocators built on reserve/commit
         * rely on that instead of clearing.  Keeping the old bytes handed
         * the guest stale data on recommit.  The range is replaced by fresh
         * anonymous pages (zero, and the old memory is released); it stays
         * readable, since per-page reserve state is not modelled. */
        valloc_lock();
        valloc_rec *r = valloc_find(addr);
        uint64_t lo = 0, hi = 0;
        if (r) {
            lo = size ? addr & ~(VALLOC_PAGE - 1) : r->base;
            hi = size ? (addr + size + VALLOC_PAGE - 1) & ~(VALLOC_PAGE - 1) : r->base + r->size;
            if (!size && addr != r->base) lo = hi = 0;
            if (hi > r->base + r->size) hi = r->base + r->size;
        }
        int ok = lo < hi;
        if (ok && r->committed) {
#ifdef _WIN32
            ok = VirtualFree((void *)(uintptr_t)lo, (SIZE_T)(hi - lo), MEM_DECOMMIT) &&
                 VirtualAlloc((void *)(uintptr_t)lo, (SIZE_T)(hi - lo), MEM_COMMIT, PAGE_READWRITE) != NULL;
#else
            ok = mmap((void *)(uintptr_t)lo, (size_t)(hi - lo), PROT_READ | PROT_WRITE,
                      MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) != MAP_FAILED;
#endif
        }
        valloc_unlock();
        static uint64_t n_decommit;
        if (n_decommit++ < 4 || n_decommit % 1000 == 0)
            fprintf(stderr, "x2 VirtualFree: decommit #%llu %#llx+%#llx%s\n", (unsigned long long)n_decommit,
                    (unsigned long long)lo, (unsigned long long)(hi - lo), ok ? "" : " failed");
        if (!ok) x2_win64_set_last_error(487);
        x2_hle_return(c, ok);
        return;
    }
    x2_win64_set_last_error(87);
    x2_hle_return(c, 0);
}

static void h_VirtualQuery(CPU *c)
{
    uint64_t addr = c->rcx, buf = c->rdx;
    uint64_t len = c->r8;
    if (!buf || len < 48) { x2_win64_set_last_error(87); x2_hle_return(c, 0); return; }
    uint64_t base = 0, alloc_base = 0, region = 0, state = VSTATE_FREE, prot = VPROT_NOACCESS, type = 0;
    valloc_lock();
    valloc_rec *r = valloc_find(addr);
    if (r) {
        base = addr & ~(VALLOC_PAGE - 1);
        alloc_base = r->base;
        region = r->base + r->size - base;
        state = r->committed ? VSTATE_COMMIT : VSTATE_RESERVE;
        prot = r->committed ? VPROT_READWRITE : VPROT_NOACCESS;
        type = VTYPE_PRIVATE;
    } else if (x2_rt_module_base(addr)) {
        uint64_t img = x2_rt_module_base(addr);
        base = addr & ~(VALLOC_PAGE - 1);
        alloc_base = img;
        region = VALLOC_GRAN - (addr & (VALLOC_GRAN - 1));
        state = VSTATE_COMMIT;
        prot = VPROT_READWRITE;
        type = 0x1000000u;                 /* MEM_IMAGE */
    } else {
        base = addr & ~(VALLOC_PAGE - 1);
        region = VALLOC_GRAN - (addr & (VALLOC_GRAN - 1));
    }
    valloc_unlock();
    memset((void *)(uintptr_t)buf, 0, 48);
    wr64(buf, base);
    wr64(buf + 8, alloc_base);
    wr32(buf + 16, (uint32_t)prot);
    wr16(buf + 20, 0);
    wr64(buf + 24, region);
    wr32(buf + 32, (uint32_t)state);
    wr32(buf + 36, (uint32_t)prot);
    wr32(buf + 40, (uint32_t)type);
    x2_hle_return(c, 48);
}

/* VirtualProtect(addr, size, new, *old): guest memory is always readable and writable data; only the old protection is reported */
static void h_VirtualProtect(CPU *c)
{
    if (c->r9) wr32(c->r9, 0x04);   /* PAGE_READWRITE */
    x2_hle_return(c, 1);
}

/* ---- x64 SEH helpers ---------------------------------------------------- */
/* The exception directory row that covers pc, or 0.  module receives the base
 * of the image containing pc even when no row matches. */
static uint64_t pdata_for(uint64_t pc, uint64_t *module)
{
    uint64_t base = x2_rt_module_base(pc);
    *module = base;
    if (!base) return 0;
    uint32_t pe = rd32(base + 0x3c), opt = pe + 24;
    uint32_t dd = opt + 112 + 3 * 8;
    uint32_t rva = rd32(base + dd), size = rd32(base + dd + 4);
    if (!rva || size < 12 || (uint64_t)rva + size > 0x7fffffffull) return 0;
    uint32_t lo = 0, hi = size / 12, target = (uint32_t)(pc - base);
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2;
        uint64_t row = base + rva + mid * 12ull;
        uint32_t begin = rd32(row), end = rd32(row + 4);
        if (target < begin) hi = mid;
        else if (target >= end) lo = mid + 1;
        else return row;
    }
    return 0;
}

/* RtlLookupFunctionEntry(ControlPc, *ImageBase, HistoryTable) */
static void h_RtlLookupFunctionEntry(CPU *c)
{
    uint64_t module = 0;
    uint64_t row = pdata_for(c->rcx, &module);
    if (c->rdx) wr64(c->rdx, module);
    x2_hle_return(c, row);
}

/* RtlPcToFileHeader(ControlPc, *ImageBase) */
static void h_RtlPcToFileHeader(CPU *c)
{
    uint64_t base = x2_rt_module_base(c->rcx);
    if (c->rdx) wr64(c->rdx, base);
    x2_hle_return(c, base);
}

/* RtlCaptureContext(CONTEXT *): the guest CONTEXT is the x64 layout.  Only the
 * integer/control state and XMM registers are filled; the CRT's stack walk
 * reads Rip/Rsp and the GPRs. */
static void h_RtlCaptureContext(CPU *c)
{
    uint64_t ctx = c->rcx;
    if (!ctx) { x2_hle_return(c, 0); return; }
    memset((void *)(uintptr_t)ctx, 0, 0x4d0);
    uint32_t eflags = 0x202;            /* IF + reserved bit 1 */
    if (c->cf) eflags |= 0x001;
    if (c->pf) eflags |= 0x004;
    if (c->af) eflags |= 0x010;
    if (c->zf) eflags |= 0x040;
    if (c->sf) eflags |= 0x080;
    if (c->of) eflags |= 0x800;
    wr32(ctx + 0x30, 0x0010001fu);       /* CONTEXT_AMD64 | CONTROL|INTEGER|SEGMENTS|FLOATING */
    wr32(ctx + 0x34, c->mxcsr ? c->mxcsr : 0x1f80);
    wr16(ctx + 0x38, 0x33);              /* SegCs */
    wr16(ctx + 0x42, 0x2b);              /* SegSs */
    wr32(ctx + 0x44, eflags);
    wr64(ctx + 0x78, c->rax); wr64(ctx + 0x80, c->rcx); wr64(ctx + 0x88, c->rdx);
    wr64(ctx + 0x90, c->rbx); wr64(ctx + 0x98, c->rsp + 8); wr64(ctx + 0xa0, c->rbp);
    wr64(ctx + 0xa8, c->rsi); wr64(ctx + 0xb0, c->rdi); wr64(ctx + 0xb8, c->r8);
    wr64(ctx + 0xc0, c->r9); wr64(ctx + 0xc8, c->r10); wr64(ctx + 0xd0, c->r11);
    wr64(ctx + 0xd8, c->r12); wr64(ctx + 0xe0, c->r13); wr64(ctx + 0xe8, c->r14);
    wr64(ctx + 0xf0, c->r15); wr64(ctx + 0xf8, rd64(c->rsp));
    for (unsigned i = 0; i < 16; i++) {
        wr64(ctx + 0x1a0 + i * 16ull, c->xmm[i].u64[0]);
        wr64(ctx + 0x1a8 + i * 16ull, c->xmm[i].u64[1]);
    }
    x2_hle_return(c, 0);
}

/* CONTEXT register offsets (x64). */
static uint64_t unw_reg_off(unsigned r)
{
    static const uint16_t off[16] = {
        0x78, 0x80, 0x88, 0x90, 0x98, 0xa0, 0xa8, 0xb0,
        0xb8, 0xc0, 0xc8, 0xd0, 0xd8, 0xe0, 0xe8, 0xf0
    };
    return off[r & 15];
}

/* RtlUnwindEx(TargetFrame, TargetIp, ExceptionRecord, ReturnValue, ContextRecord,
 * HistoryTable).  The CRT's longjmp calls it with STATUS_LONGJUMP when the
 * jump buffer recorded a frame: ExceptionInformation[0] is the _JUMP_BUFFER,
 * and the unwind ends by restoring the registers saved there and continuing
 * at its Rip with ReturnValue in rax.
 *
 * Unresolved: before returning to the target frame Windows calls the unwind handlers of the frames in between (__finally, C++ frames
 * with objects to destroy); here the context is restored directly and those handlers do not run. Why: the frame-by-frame virtual unwind for C SEH was lost
 * when the repository was recovered (see x2_seh_raise in x2_eh.c) and has not been rebuilt. RtlUnwindEx for other uses (exception unwinding) is not implemented either. */
static void h_RtlUnwindEx(CPU *c)
{
    uint64_t record = c->r8, value = c->r9;
    if (!record || rd32(record) != 0x80000026u || rd32(record + 0x18) < 1)
        die("RtlUnwindEx: only longjmp (STATUS_LONGJUMP) unwinding is implemented");
    uint64_t jb = rd64(record + 0x20);
    c->rbx = rd64(jb + 0x08); c->rsp = rd64(jb + 0x10); c->rbp = rd64(jb + 0x18);
    c->rsi = rd64(jb + 0x20); c->rdi = rd64(jb + 0x28);
    c->r12 = rd64(jb + 0x30); c->r13 = rd64(jb + 0x38); c->r14 = rd64(jb + 0x40); c->r15 = rd64(jb + 0x48);
    c->mxcsr = rd32(jb + 0x58);
    x2_fpu_set_cw(rd16(jb + 0x5c));
    for (int i = 0; i < 10; i++) memcpy(&c->xmm[6 + i], (const void *)(uintptr_t)(jb + 0x60 + 16 * i), 16);
    c->rax = value;
    uint64_t target = rd64(jb + 0x50);
    if (!x2_eh_nonlocal_jump(c, target)) {
        fprintf(stderr, "x2: longjmp target %#llx has no live landing frame\n", (unsigned long long)target);
        abort();
    }
}

/* RtlVirtualUnwind(HandlerType, ImageBase, ControlPc, FunctionEntry,
 *                  ContextRecord, *HandlerData, *EstablisherFrame,
 *                  ContextPointers).  Implements the MSVC x64 unwind codes
 * needed by the CRT's nested-frame walk. */
static void h_RtlVirtualUnwind(CPU *c)
{
    uint64_t image = c->rdx, pc = c->r8, fe = c->r9;
    uint64_t ctx = x2_arg(c, 4), hdata_pp = x2_arg(c, 5);
    uint64_t ef_pp = x2_arg(c, 6), ctxptr = x2_arg(c, 7);
    if (!fe || !ctx) { x2_hle_return(c, 0); return; }
    uint32_t begin = rd32(fe), ui_rva = rd32(fe + 8);
    uint64_t ui = image + ui_rva;
    uint8_t vf = rd8(ui), prolog = rd8(ui + 1), count = rd8(ui + 2), fi = rd8(ui + 3);
    unsigned frame_reg = fi & 15, frame_off = fi >> 4;
    uint64_t rsp = rd64(ctx + 0x98);
    uint64_t pc_off = pc - (image + begin);
    int in_prolog = pc_off < prolog;

    uint32_t i = 0;
    while (i < count) {
        uint64_t code = ui + 4 + 2ull * i;
        uint8_t off = rd8(code), info = rd8(code + 1);
        unsigned op = info & 15, opinfo = info >> 4;
        unsigned extra = 0;
        if (op == 1) extra = opinfo == 0 ? 1 : 2;
        else if (op == 4 || op == 8) extra = 1;
        else if (op == 5 || op == 9) extra = 2;
        if (in_prolog && off > pc_off) { i += 1 + extra; continue; }
        switch (op) {
        case 0:                                             /* PUSH_NONVOL */
            wr64(ctx + unw_reg_off(opinfo), rd64(rsp));
            rsp += 8;
            break;
        case 1:                                             /* ALLOC_LARGE */
            if (opinfo == 0) { rsp += (uint64_t)rd16(code + 2) * 8; }
            else { rsp += rd32(code + 2); }
            break;
        case 2:                                             /* ALLOC_SMALL */
            rsp += (uint64_t)opinfo * 8 + 8;
            break;
        case 3:                                             /* SET_FPREG */
            rsp = rd64(ctx + unw_reg_off(frame_reg)) - (uint64_t)frame_off * 16;
            break;
        case 4:                                             /* SAVE_NONVOL */
            wr64(ctx + unw_reg_off(opinfo), rd64(rsp + (uint64_t)rd16(code + 2) * 8));
            break;
        case 5:                                             /* SAVE_NONVOL_FAR */
            wr64(ctx + unw_reg_off(opinfo), rd64(rsp + (uint64_t)rd32(code + 2) * 8));
            break;
        case 8:                                             /* SAVE_XMM128 */
            memcpy((void *)(uintptr_t)(ctx + 0x1a0 + (uint64_t)(opinfo & 15) * 16),
                   (const void *)(uintptr_t)(rsp + (uint64_t)rd16(code + 2) * 16), 16);
            break;
        case 9:                                             /* SAVE_XMM128_FAR */
            memcpy((void *)(uintptr_t)(ctx + 0x1a0 + (uint64_t)(opinfo & 15) * 16),
                   (const void *)(uintptr_t)(rsp + (uint64_t)rd32(code + 2) * 16), 16);
            break;
        case 10: {                                          /* PUSH_MACHFRAME */
            uint64_t fr = rsp + (opinfo ? 8 : 0);
            wr64(ctx + 0xf8, rd64(fr));
            wr64(ctx + 0xc0, rd64(fr + 8));                 /* Cs/Rip area: keep best effort */
            wr64(ctx + 0x98, rd64(fr + 0x18));
            rsp = rd64(fr + 0x18);
            break;
        }
        default:
            break;
        }
        i += 1 + extra;
    }

    if (ef_pp) wr64(ef_pp, rsp);
    uint64_t rip = rd64(rsp);
    rsp += 8;
    wr64(ctx + 0x98, rsp);
    wr64(ctx + 0xf8, rip);
    if (ctxptr) memset((void *)(uintptr_t)ctxptr, 0, 0x100);

    uint8_t flags = (uint8_t)(vf >> 3);
    uint64_t handler = 0;
    if (!(flags & 4) && (flags & 3)) {
        uint64_t hd = ui + 4 + 2ull * count;
        uint32_t handler_rva = rd32(hd);
        if (hdata_pp) wr64(hdata_pp, hd + 4);
        if (handler_rva) handler = image + handler_rva;
    } else if (hdata_pp) {
        wr64(hdata_pp, 0);
    }
    x2_hle_return(c, handler);
}

const x2_hle_entry x2_win64_hle_base[] = {
    { "kernel32.dll", "RtlLookupFunctionEntry", h_RtlLookupFunctionEntry },
    { "kernel32.dll", "RtlPcToFileHeader", h_RtlPcToFileHeader },
    { "kernel32.dll", "RtlCaptureContext", h_RtlCaptureContext },
    { "kernel32.dll", "RtlVirtualUnwind", h_RtlVirtualUnwind },
    { "kernel32.dll", "RtlUnwindEx", h_RtlUnwindEx },
    { "kernel32.dll", "VirtualProtect", h_VirtualProtect },
    { "kernel32.dll", "VirtualAlloc", h_VirtualAlloc },
    { "kernel32.dll", "VirtualFree", h_VirtualFree },
    { "kernel32.dll", "VirtualQuery", h_VirtualQuery },
    { "kernel32.dll", "SetProcessAffinityMask", h_SetProcessAffinityMask },
    { "kernel32.dll", "SetThreadIdealProcessor", h_SetThreadIdealProcessor },
    { "kernel32.dll", "DuplicateHandle", h_DuplicateHandle },
    { "kernel32.dll", "RegisterWaitForSingleObject", h_RegisterWaitForSingleObject },
    { "kernel32.dll", "CreateThreadpool", h_tp_create },
    { "kernel32.dll", "SetThreadpoolThreadMaximum", h_tp_void },
    { "kernel32.dll", "SetThreadpoolThreadMinimum", h_tp_true },
    { "kernel32.dll", "CloseThreadpool", h_tp_void },
    { "kernel32.dll", "CreateThreadpoolTimer", h_tp_create },
    { "kernel32.dll", "SetThreadpoolTimer", h_tp_void },
    { "kernel32.dll", "SetThreadpoolTimerEx", h_tp_false },
    { "kernel32.dll", "IsThreadpoolTimerSet", h_tp_false },
    { "kernel32.dll", "WaitForThreadpoolTimerCallbacks", h_tp_void },
    { "kernel32.dll", "CloseThreadpoolTimer", h_tp_void },
    { "kernel32.dll", "CreateThreadpoolWait", h_tp_create },
    { "kernel32.dll", "SetThreadpoolWait", h_tp_void },
    { "kernel32.dll", "SetThreadpoolWaitEx", h_tp_false },
    { "kernel32.dll", "WaitForThreadpoolWaitCallbacks", h_tp_void },
    { "kernel32.dll", "CloseThreadpoolWait", h_tp_void },
    { "kernel32.dll", "CreateThreadpoolWork", h_tp_create },
    { "kernel32.dll", "SubmitThreadpoolWork", h_tp_void },
    { "kernel32.dll", "WaitForThreadpoolWorkCallbacks", h_tp_void },
    { "kernel32.dll", "CloseThreadpoolWork", h_tp_void },
    { "kernel32.dll", "CreateThreadpoolIo", h_tp_create },
    { "kernel32.dll", "StartThreadpoolIo", h_tp_void },
    { "kernel32.dll", "CancelThreadpoolIo", h_tp_void },
    { "kernel32.dll", "CloseThreadpoolIo", h_tp_void },
    { "kernel32.dll", "CallbackMayRunLong", h_tp_false },
    { "kernel32.dll", "DisassociateCurrentThreadFromCallback", h_tp_void },
    { "kernel32.dll", "FreeLibraryWhenCallbackReturns", h_tp_void },
    { "kernel32.dll", "SetEventWhenCallbackReturns", h_tp_void },
    { "kernel32.dll", "ReleaseSemaphoreWhenCallbackReturns", h_tp_void },
    { "kernel32.dll", "ReleaseMutexWhenCallbackReturns", h_tp_void },
    { "kernel32.dll", "LeaveCriticalSectionWhenCallbackReturns", h_tp_void },
    { "kernel32.dll", "UnregisterWait", h_UnregisterWait },
    { "kernel32.dll", "UnregisterWaitEx", h_UnregisterWaitEx },
    { "kernel32.dll", "GetSystemDefaultLangID", h_GetSystemDefaultLangID },
    { "kernel32.dll", "GetUserDefaultLangID", h_GetUserDefaultLangID },
    { "kernel32.dll", "GetSystemDefaultLCID", h_GetSystemDefaultLCID },
    { "kernel32.dll", "GetSystemDefaultUILanguage", h_GetSystemDefaultUILanguage },
    { "kernel32.dll", "GetUserDefaultUILanguage", h_GetUserDefaultUILanguage },
    { "kernel32.dll", "GetThreadLocale", h_GetThreadLocale },
    { "kernel32.dll", "GetLocaleInfoW", h_GetLocaleInfoW },
    { "kernel32.dll", "GetLocaleInfoA", h_GetLocaleInfoA },
    { "kernel32.dll", "EnumSystemLocalesW", h_EnumSystemLocalesW },
    { "kernel32.dll", "GetCommandLineW", h_GetCommandLineW },
    { "kernel32.dll", "GetCommandLineA", h_GetCommandLineA },
    { "kernel32.dll", "GetEnvironmentStringsW", h_GetEnvironmentStringsW },
    { "kernel32.dll", "FreeEnvironmentStringsW", h_FreeEnvironmentStringsW },
    { "kernel32.dll", "SetEnvironmentVariableW", h_SetEnvironmentVariableW },
    { "kernel32.dll", "ExitProcess", h_ExitProcess },
    { "kernel32.dll", "TerminateProcess", h_TerminateProcess },
    { "kernel32.dll", "GetCurrentProcess", h_GetCurrentProcess },
    { "kernel32.dll", "GetCurrentThread", h_GetCurrentThread },
    { "kernel32.dll", "GetCurrentProcessId", h_GetCurrentProcessId },
    { "kernel32.dll", "GetCurrentThreadId", h_GetCurrentThreadId },
    { "kernel32.dll", "GetStartupInfoW", h_GetStartupInfoW },
    { "kernel32.dll", "GetStartupInfoA", h_GetStartupInfoA },
    { "kernel32.dll", "LoadLibraryA", h_LoadLibraryA },
    { "kernel32.dll", "LoadLibraryW", h_LoadLibraryW },
    { "kernel32.dll", "FormatMessageA", h_FormatMessageA },
    { "kernel32.dll", "FormatMessageW", h_FormatMessageW },
    { "kernel32.dll", "GetEnvironmentStrings", h_GetEnvironmentStringsA },
    { "kernel32.dll", "GetEnvironmentStringsA", h_GetEnvironmentStringsA },
    { "kernel32.dll", "FreeEnvironmentStringsA", h_FreeEnvironmentStringsA },
    { "kernel32.dll", "GetEnvironmentVariableA", h_GetEnvironmentVariableA },
    { "kernel32.dll", "SetErrorMode", h_SetErrorMode },
    { "kernel32.dll", "SetHandleCount", h_SetHandleCount },
    { "kernel32.dll", "GetTickCount", h_GetTickCount },
    { "kernel32.dll", "OutputDebugStringA", h_OutputDebugStringA },
    { "kernel32.dll", "HeapCreate", h_HeapCreate },
    { "kernel32.dll", "HeapDestroy", h_HeapDestroy },
    { "kernel32.dll", "HeapSetInformation", h_HeapSetInformation },
    { "kernel32.dll", "LocalAlloc", h_LocalAlloc },
    { "kernel32.dll", "LocalFree", h_LocalFree },
    { "kernel32.dll", "GetSystemInfo", h_GetSystemInfo },
    { "kernel32.dll", "SetThreadGroupAffinity", h_SetThreadGroupAffinity },
    { "kernel32.dll", "GetThreadGroupAffinity", h_GetThreadGroupAffinity },
    { "kernel32.dll", "GetCurrentProcessorNumberEx", h_GetCurrentProcessorNumberEx },
    { "kernel32.dll", "GetActiveProcessorCount", h_GetActiveProcessorCount },
    { "kernel32.dll", "GetActiveProcessorGroupCount", h_GetActiveProcessorGroupCount },
    { "kernel32.dll", "GetNumaHighestNodeNumber", h_GetNumaHighestNodeNumber },
    { "kernel32.dll", "GetLogicalProcessorInformation", h_GetLogicalProcessorInformation },
    { "kernel32.dll", "GetLogicalProcessorInformationEx", h_GetLogicalProcessorInformationEx },
    { "kernel32.dll", "CreateUmsCompletionList", h_ums_fail },
    { "kernel32.dll", "CreateUmsThreadContext", h_ums_fail },
    { "kernel32.dll", "DeleteUmsCompletionList", h_ums_ok },
    { "kernel32.dll", "DeleteUmsThreadContext", h_ums_ok },
    { "kernel32.dll", "DequeueUmsCompletionListItems", h_ums_void },
    { "kernel32.dll", "EnterUmsSchedulingMode", h_ums_void },
    { "kernel32.dll", "ExecuteUmsThread", h_ums_void },
    { "kernel32.dll", "GetCurrentUmsThread", h_ums_void },
    { "kernel32.dll", "GetNextUmsListItem", h_ums_void },
    { "kernel32.dll", "GetUmsCompletionListEvent", h_ums_event },
    { "kernel32.dll", "QueryUmsThreadInformation", h_ums_query },
    { "kernel32.dll", "SetUmsThreadInformation", h_ums_void },
    { "kernel32.dll", "UmsThreadYield", h_ums_void },
    { "kernel32.dll", "InitializeProcThreadAttributeList", h_InitializeProcThreadAttributeList },
    { "kernel32.dll", "UpdateProcThreadAttribute", h_UpdateProcThreadAttribute },
    { "kernel32.dll", "DeleteProcThreadAttributeList", h_ums_void },
    { "kernel32.dll", "GlobalMemoryStatusEx", h_GlobalMemoryStatusEx },
    { "kernel32.dll", "GetProcessAffinityMask", h_GetProcessAffinityMask },
    { "kernel32.dll", "IsDebuggerPresent", h_IsDebuggerPresent },
    { "kernel32.dll", "IsThreadAFiber", h_IsThreadAFiber },
    { "kernel32.dll", "SetUnhandledExceptionFilter", h_SetUnhandledExceptionFilter },
    { "kernel32.dll", "UnhandledExceptionFilter", h_UnhandledExceptionFilter },
    { "kernel32.dll", "SetConsoleCtrlHandler", h_SetConsoleCtrlHandler },
    { "kernel32.dll", "OutputDebugStringW", h_OutputDebugStringW },
    { "kernel32.dll", "IsProcessorFeaturePresent", h_IsProcessorFeaturePresent },
    { "kernel32.dll", "EncodePointer", h_EncodePointer },
    { "kernel32.dll", "DecodePointer", h_DecodePointer },
    { "kernel32.dll", "GetLastError", h_GetLastError },
    { "kernel32.dll", "SetLastError", h_SetLastError },
    { "kernel32.dll", "RaiseException", h_RaiseException },
    { "kernel32.dll", "GetProcessHeap", h_GetProcessHeap },
    { "kernel32.dll", "HeapAlloc", h_HeapAlloc },
    { "kernel32.dll", "HeapFree", h_HeapFree },
    { "kernel32.dll", "HeapSize", h_HeapSize },
    { "kernel32.dll", "HeapReAlloc", h_HeapReAlloc },
    { "kernel32.dll", "GetSystemTimeAsFileTime", h_GetSystemTimeAsFileTime },
    { "kernel32.dll", "GetSystemTime", h_GetSystemTime },
    { "kernel32.dll", "GetLocalTime", h_GetLocalTime },
    { "kernel32.dll", "SystemTimeToFileTime", h_SystemTimeToFileTime },
    { "kernel32.dll", "GetVersionExA", h_GetVersionExA },
    { "kernel32.dll", "GetVersionExW", h_GetVersionExW },
    { "kernel32.dll", "DosDateTimeToFileTime", h_DosDateTimeToFileTime },
    { "kernel32.dll", "LocalFileTimeToFileTime", h_LocalFileTimeToFileTime },
    { "kernel32.dll", "FileTimeToLocalFileTime", h_FileTimeToLocalFileTime },
    { "kernel32.dll", "QueryPerformanceCounter", h_QueryPerformanceCounter },
    { "kernel32.dll", "QueryPerformanceFrequency", h_QueryPerformanceFrequency },
    { "kernel32.dll", "FileTimeToSystemTime", h_FileTimeToSystemTime },
    { "kernel32.dll", "GetTimeZoneInformation", h_GetTimeZoneInformation },
    { "kernel32.dll", "SystemTimeToTzSpecificLocalTime", h_SystemTimeToTzSpecificLocalTime },
    { "kernel32.dll", "FlsAlloc", h_FlsAlloc },
    { "kernel32.dll", "FlsFree", h_FlsFree },
    { "kernel32.dll", "FlsGetValue", h_FlsGetValue },
    { "kernel32.dll", "FlsSetValue", h_FlsSetValue },
    { "kernel32.dll", "TlsAlloc", h_TlsAlloc },
    { "kernel32.dll", "TlsFree", h_TlsFree },
    { "kernel32.dll", "TlsGetValue", h_TlsGetValue },
    { "kernel32.dll", "TlsSetValue", h_TlsSetValue },
    { "kernel32.dll", "InitializeCriticalSectionEx", h_InitializeCriticalSectionEx },
    { "kernel32.dll", "InitializeCriticalSection", h_InitializeCriticalSection },
    { "kernel32.dll", "InitializeCriticalSectionAndSpinCount", h_InitializeCriticalSectionEx },
    { "kernel32.dll", "EnterCriticalSection", h_EnterCriticalSection },
    { "kernel32.dll", "LeaveCriticalSection", h_LeaveCriticalSection },
    { "kernel32.dll", "DeleteCriticalSection", h_DeleteCriticalSection },
    { "kernel32.dll", "InitializeSListHead", h_InitializeSListHead },
    { "kernel32.dll", "InterlockedPushEntrySList", h_InterlockedPushEntrySList },
    { "kernel32.dll", "InterlockedPopEntrySList", h_InterlockedPopEntrySList },
    { "kernel32.dll", "InterlockedFlushSList", h_InterlockedFlushSList },
    { "kernel32.dll", "QueryDepthSList", h_QueryDepthSList },
    { "kernel32.dll", "GetACP", h_GetACP },
    { "kernel32.dll", "GetOEMCP", h_GetOEMCP },
    { "kernel32.dll", "GetConsoleOutputCP", h_GetConsoleOutputCP },
    { "kernel32.dll", "IsValidCodePage", h_IsValidCodePage },
    { "kernel32.dll", "GetCPInfo", h_GetCPInfo },
    { "kernel32.dll", "MultiByteToWideChar", h_MultiByteToWideChar },
    { "kernel32.dll", "WideCharToMultiByte", h_WideCharToMultiByte },
    { "kernel32.dll", "GetStringTypeW", h_GetStringTypeW },
    { "kernel32.dll", "LCMapStringW", h_LCMapStringW },
    { "kernel32.dll", "CompareStringW", h_CompareStringW },
    { "kernel32.dll", "GetUserDefaultLCID", h_GetUserDefaultLCID },
    { "kernel32.dll", "IsValidLocale", h_IsValidLocale },
    { "kernel32.dll", "GetModuleHandleW", h_GetModuleHandleW },
    { "kernel32.dll", "GetModuleHandleA", h_GetModuleHandleA },
    { "kernel32.dll", "GetModuleHandleExW", h_GetModuleHandleExW },
    { "kernel32.dll", "LoadLibraryExW", h_LoadLibraryExW },
    { "kernel32.dll", "FreeLibrary", h_FreeLibrary },
    { "kernel32.dll", "GetProcAddress", h_GetProcAddress },
    { "kernel32.dll", "GetModuleFileNameA", h_GetModuleFileNameA },
    { "kernel32.dll", "GetModuleFileNameW", h_GetModuleFileNameW },
    { 0, 0, 0 },
};
