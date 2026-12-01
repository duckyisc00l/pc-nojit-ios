// M1 second-batch guest: TLS, C++ exceptions (FH3), multithreading and memory order. No CRT; imports only kernel32, vcruntime140 and x2host.
#include <windows.h>
#include <intrin.h>
#include <stdint.h>
#include "x2host.h"

extern "C" volatile LONG g_tls_cb_count[4];
extern "C" int _fltused = 0;

// Under /MD, type_info's vftable is a DLL data import, yet exception type descriptors must refer to it statically;
// eh64 matches catch clauses by type name and never reads this pointer, so pointing it at a placeholder is enough.
extern "C" const void *x2_type_info_vftable[4] = {};
#pragma comment(linker, "/ALTERNATENAME:??_7type_info@@6B@=x2_type_info_vftable")

// ---- TLS ----
static __declspec(thread) uint64_t t_counter = 7;      // initialized: from the TLS template
static __declspec(thread) uint64_t t_zero;             // the zero-initialized part

__declspec(noinline) static uint64_t tls_work(uint64_t seed)
{
    for (int i = 0; i < 100; i++) {
        t_counter = t_counter * 31 + seed + (uint64_t)i;
        t_zero += t_counter >> 7;
    }
    return t_counter ^ t_zero;
}

// ---- C++ exceptions ----
struct Err { int code; uint64_t payload; };
static volatile long g_dtor;
struct Guard {
    long id;
    explicit Guard(long i) : id(i) {}
    ~Guard() { g_dtor += id; }
};

__declspec(noinline) static void thrower(int n)
{
    Guard g(n + 1);
    if (n > 3) throw Err{ n, 0xabcull * (uint64_t)n };
}

__declspec(noinline) static uint64_t middle(int n)
{
    Guard g(100);
    thrower(n);
    return 1;
}

__declspec(noinline) static uint64_t eh_basic()
{
    uint64_t r = 0;
    for (int i = 0; i < 8; i++) {
        try { r += middle(i); }
        catch (const Err &e) { r += (uint64_t)e.code * 1000 + e.payload; }   // by reference
    }
    return r;
}

__declspec(noinline) static uint64_t eh_value()
{
    uint64_t r = 0;
    try { throw 42; } catch (int v) { r += (uint64_t)v; }                        // by value
    try { try { throw Err{ 7, 7 }; } catch (int) { r += 999999; } }            // inner handler does not match
    catch (Err e) { r += e.payload * 3; }
    try { throw 3.5; } catch (...) { r += 17; }                                // catch(...)
    return r;
}

__declspec(noinline) static uint64_t eh_rethrow()
{
    uint64_t r = 0;
    try {
        try { throw Err{ 5, 55 }; }
        catch (Err &e) { e.payload += 1; r += 1; throw; }                       // rethrow the same object
    } catch (const Err &e) { r += e.payload * 11; }
    return r;
}

// ---- Multithreading: atomic counter + per-thread TLS ----
static volatile LONG64 g_atomic;
static uint64_t g_thread_result[4];

static DWORD WINAPI worker(LPVOID arg)
{
    uint64_t id = (uint64_t)arg;
    for (int i = 0; i < 20000; i++) _InterlockedIncrement64(&g_atomic);
    g_thread_result[id] = tls_work(id + 1);
    return (DWORD)id + 10;
}

// ---- Memory order: the producer writes data, then a sequence number (plain stores); the consumer reads the data after seeing the number ----
// x86 TSO guarantees the data is written when the consumer sees the number; under ARM's weak memory order, lifted code without barriers may read stale data here.
enum { MP_ROUNDS = 20000, MP_WORDS = 16 };
static volatile uint64_t g_mp_data[MP_WORDS];
static volatile uint32_t g_mp_seq, g_mp_ack;
static uint64_t g_mp_bad;

static DWORD WINAPI producer(LPVOID)
{
    for (uint32_t r = 1; r <= MP_ROUNDS; r++) {
        for (int i = 0; i < MP_WORDS; i++) g_mp_data[i] = (uint64_t)r * 0x9e3779b97f4a7c15ull + (uint64_t)i;
        g_mp_seq = r;
        while (g_mp_ack != r) _mm_pause();
    }
    return 0;
}

__declspec(noinline) static uint64_t message_passing()
{
    HANDLE h = CreateThread(nullptr, 0, producer, nullptr, 0, nullptr);
    for (uint32_t r = 1; r <= MP_ROUNDS; r++) {
        while (g_mp_seq != r) _mm_pause();
        for (int i = 0; i < MP_WORDS; i++)
            if (g_mp_data[i] != (uint64_t)r * 0x9e3779b97f4a7c15ull + (uint64_t)i) g_mp_bad++;
        g_mp_ack = r;
    }
    WaitForSingleObject(h, INFINITE);
    CloseHandle(h);
    return g_mp_bad;
}

extern "C" void x2_entry(void)
{
    x2_out_u64("tls_cb_attach", (uint64_t)g_tls_cb_count[DLL_PROCESS_ATTACH]);
    x2_out_u64("tls_main", tls_work(99));
    x2_out_u64("eh_basic", eh_basic());
    x2_out_u64("eh_dtor", (uint64_t)g_dtor);
    x2_out_u64("eh_value", eh_value());
    x2_out_u64("eh_rethrow", eh_rethrow());

    HANDLE th[4];
    for (uint64_t i = 0; i < 4; i++) th[i] = CreateThread(nullptr, 0, worker, (LPVOID)i, 0, nullptr);
    WaitForMultipleObjects(4, th, TRUE, INFINITE);
    uint64_t codes = 0;
    for (int i = 0; i < 4; i++) {
        DWORD code = 0;
        GetExitCodeThread(th[i], &code);
        codes = codes * 100 + code;
        CloseHandle(th[i]);
    }
    x2_out_u64("thread_atomic", (uint64_t)g_atomic);
    x2_out_u64("thread_exit_codes", codes);
    for (int i = 0; i < 4; i++) x2_out_u64("thread_tls", g_thread_result[i]);
    x2_out_u64("tls_main_after", t_counter);                 // other threads must not affect the main thread's TLS
    x2_out_u64("tls_cb_thread_attach", (uint64_t)g_tls_cb_count[DLL_THREAD_ATTACH]);
    x2_out_u64("tls_cb_thread_detach", (uint64_t)g_tls_cb_count[DLL_THREAD_DETACH]);
    x2_out_u64("mp_stale_reads", message_passing());
    x2_exit(0);
}
