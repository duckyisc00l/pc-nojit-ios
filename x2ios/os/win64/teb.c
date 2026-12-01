/* On hosts without a gs segment, each guest thread gets a block of TEB memory; gs:[0x30] points at itself, as on Windows.
 * cpuid gives a fixed processor description with only the instruction sets the lifter supports (SSE2/SSE3/POPCNT). */
#include <stdint.h>
#include <string.h>
#include <time.h>
#ifdef _MSC_VER
#include <intrin.h>
#endif
#ifdef _WIN32
#include <windows.h>
#endif
#ifdef __APPLE__
#include <mach/mach_time.h>
#endif

#define X2_TEB_SIZE 0x2000

static _Thread_local uint8_t g_teb[X2_TEB_SIZE];
static _Thread_local int g_teb_init;

/* PEB and RTL_USER_PROCESS_PARAMETERS: the CRT reads a few fields directly (NtGlobalFlag, ProcessParameters->Flags and others) */
static uint8_t g_peb[0x1000], g_params[0x800];
static volatile long g_tid_seed = 0x200;

static void put64(uint8_t *p, uint64_t v) { memcpy(p, &v, 8); }
static void put32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }

uint8_t *x2_guest_peb(void)
{
    put64(g_peb + 0x20, (uint64_t)(uintptr_t)g_params);   /* ProcessParameters */
    put64(g_peb + 0x30, 0x100);                           /* ProcessHeap: the same handle as GetProcessHeap */
    put32(g_peb + 0x118, 10);                             /* OSMajorVersion */
    put32(g_peb + 0x11c, 0);                              /* OSMinorVersion */
    put32(g_peb + 0x120, 19045);                          /* OSBuildNumber */
    put32(g_peb + 0x124, 2);                              /* OSPlatformId = VER_PLATFORM_WIN32_NT */
    put32(g_params, (uint32_t)sizeof g_params);           /* MaximumLength */
    put32(g_params + 4, (uint32_t)sizeof g_params);       /* Length */
    return g_peb;
}

void x2_guest_peb_set_image(uint64_t base) { put64(x2_guest_peb() + 0x10, base); }   /* ImageBaseAddress */

uint8_t *x2_guest_teb(void)
{
    if (!g_teb_init) {
        put64(g_teb + 0x30, (uint64_t)(uintptr_t)g_teb);              /* NtTib.Self */
        put64(g_teb + 0x40, 0x1234);                                  /* ClientId.UniqueProcess */
#ifdef _MSC_VER
        put64(g_teb + 0x48, (uint64_t)_InterlockedExchangeAdd(&g_tid_seed, 4));
#else
        put64(g_teb + 0x48, (uint64_t)__atomic_fetch_add(&g_tid_seed, 4, __ATOMIC_SEQ_CST));
#endif
        put64(g_teb + 0x60, (uint64_t)(uintptr_t)x2_guest_peb());     /* ProcessEnvironmentBlock */
        g_teb_init = 1;
    }
    return g_teb;
}

void x2_cpuid(int r[4], uint32_t leaf, uint32_t subleaf)
{
    (void)subleaf;
    memset(r, 0, 4 * sizeof r[0]);
    if (leaf == 0) {
        r[0] = 1;
        memcpy(&r[1], "Genu", 4);  /* ebx edx ecx = "GenuineIntel" */
        memcpy(&r[3], "ineI", 4);
        memcpy(&r[2], "ntel", 4);
    } else if (leaf == 1) {
        r[0] = 0x000306a9;                           /* family 6 */
        r[3] = (1 << 25) | (1 << 26) | (1 << 15);    /* SSE SSE2 CMOV */
        /* Report only instruction sets the lifter implements: the CRT's memcpy/strlen and others choose paths by cpuid,
         * and reporting SSE4.x that was not lifted would lead into RECOMP_TODO */
        r[2] = (1 << 0) | (1 << 13) | (1 << 23);   /* SSE3 CX16 POPCNT */
    }
}

/* rdtsc: nanoseconds of the host monotonic clock, like an invariant 1 GHz TSC */
uint64_t x2_win64_monotonic_ns(void)
{
#ifdef _WIN32
    LARGE_INTEGER count, freq;
    QueryPerformanceCounter(&count);
    QueryPerformanceFrequency(&freq);
    uint64_t value = (uint64_t)count.QuadPart, hz = (uint64_t)freq.QuadPart;
    return value / hz * 1000000000ull + value % hz * 1000000000ull / hz;
#elif defined(__APPLE__)
    /* Games read the clock thousands of times per frame (QueryPerformanceCounter,
     * rdtsc).  mach_absolute_time is a counter read; clock_gettime(CLOCK_MONOTONIC)
     * goes through gettimeofday and several calls around it. */
    static mach_timebase_info_data_t tb;
    if (!tb.denom) mach_timebase_info(&tb);
    uint64_t t = mach_absolute_time();
    return tb.numer == tb.denom ? t : t / tb.denom * tb.numer + t % tb.denom * tb.numer / tb.denom;
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
#endif
}

uint64_t x2_rdtsc(void) { return x2_win64_monotonic_ns(); }

/* For logs: seconds since the guest entry (the host calls x2_win64_mark_entry before jumping to the entry) */
static uint64_t g_entry_ns;
void x2_win64_mark_entry(void) { g_entry_ns = x2_win64_monotonic_ns(); }
double x2_win64_since_entry(void)
{
    return g_entry_ns ? (double)(x2_win64_monotonic_ns() - g_entry_ns) / 1e9 : 0.0;
}
