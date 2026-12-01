/* Generic Win64 AOT console host. The guest image is embedded as data at build time;
 * arguments: host working directory, guest module path, guest arguments. Game information comes from the profile.
 * The read-only input directory is given by the environment variable X2_ASSET_ROOT. */
#include "win64.h"
#include "x2_gfx.h"
#include "x2_audio.h"

#include <stdio.h>
#include <stdlib.h>
#ifdef _WIN32
#include <windows.h>
#include <fcntl.h>
#include <io.h>
#else
#include <pthread.h>
#include <time.h>
#include <unistd.h>
#endif

extern const unsigned char x2_guest_image[];
extern const size_t x2_guest_image_len;

#ifndef X2_EXTRA_MODULES
#define X2_EXTRA_MODULES 0
#endif
#if X2_EXTRA_MODULES
extern const x2_aot_module *const x2_extra_modules[];
static x2_image g_extra_images[X2_EXTRA_MODULES];
#endif

static x2_image g_image;
static int g_code;

#if !defined(_WIN32)
/* Reserve the preferred ranges of every guest image at the very start of the process; see runtime/include/x2/pe64.h.
 * On iPad, start-up allocations made after the main module loaded and before the extra modules did once landed on an extra module's preferred address. */
__attribute__((constructor)) static void reserve_guest_images(void)
{
    if (x2_pe64_reserve(x2_guest_image, x2_guest_image_len))
        fprintf(stderr, "x2: reserving the main image range failed: %s\n", x2_pe64_error());
#if X2_EXTRA_MODULES
    for (size_t i = 0; i < X2_EXTRA_MODULES; i++)
        if (x2_pe64_reserve(x2_extra_modules[i]->pe, x2_extra_modules[i]->pe_len))
            fprintf(stderr, "x2: reserving the range of %s failed: %s\n", x2_extra_modules[i]->name, x2_pe64_error());
#endif
}
#endif

static void std_write(int fd, const char *buf, size_t n)
{
    FILE *f = fd == 2 ? stderr : stdout;
    fwrite(buf, 1, n, f);
    fflush(f);
}

/* ExitProcess must end the whole host process, including exits started from guest worker threads. */
static void exit_process(uint32_t code)
{
    CPU *c = x2_rt_current_cpu();
    fprintf(stderr, "x2: guest ExitProcess(%u) at rip %#llx\n", code,
            (unsigned long long)(c ? c->rip : 0));
    if (c) x2_win64_process_detach(c, 1);
    exit((int)code);
}

/* X2_INPUT_SELFTEST=1: synthetic raw input for checking the WM_INPUT path without
 * hardware. After 20 s, once per second: a mouse move, a left click and a W tap. */
/* Synthetic pad in slot 0: A held and the left stick pushed on odd seconds. */
static int selftest_pad(uint32_t index, x2_gamepad *out)
{
    extern uint64_t x2_win64_monotonic_ns(void);
    if (index) return 0;
    int on = (x2_win64_monotonic_ns() / 1000000000ull) & 1;
    out->buttons = on ? 0x1000 : 0; out->thumb_ly = on ? 20000 : 0;
    return 1;
}

static void input_selftest(void)
{
    extern uint64_t x2_win64_monotonic_ns(void);
    uint64_t start = x2_win64_monotonic_ns();
    while (x2_win64_monotonic_ns() - start < 20000000000ull) {
#ifdef _WIN32
        Sleep(100);
#else
        struct timespec t = { 0, 100000000 }; nanosleep(&t, NULL);
#endif
    }
    for (;;) {
        x2_win64_raw_mouse(40, 0, 0, 0);
        x2_win64_raw_mouse(0, 0, 0x1, 0); x2_win64_raw_mouse(0, 0, 0x2, 0);
        x2_win64_raw_key('W', 0x11, 0, 1); x2_win64_raw_key('W', 0x11, 0, 0);
#ifdef _WIN32
        Sleep(1000);
#else
        struct timespec t = { 1, 0 }; nanosleep(&t, NULL);
#endif
    }
}
#ifdef _WIN32
static DWORD WINAPI input_selftest_thread(void *unused) { (void)unused; input_selftest(); return 0; }
#else
static void *input_selftest_thread(void *unused) { (void)unused; input_selftest(); return NULL; }
#endif

static void run_guest(void *unused)
{
    (void)unused;
    CPU *c = calloc(1, sizeof *c);
    size_t stack_size = 8u << 20;
    uint8_t *stack = malloc(stack_size);
    if (!c || !stack) {
        fprintf(stderr, "x2: guest stack allocation failed\n");
        free(c);
        free(stack);
        g_code = 125;
        return;
    }
    x2_rt_init_cpu(c, stack, stack_size);
    if (x2_win64_process_attach(c, &g_image)) {
        fprintf(stderr, "x2: process initialization failed\n");
        free(stack);
        free(c);
        g_code = 125;
        return;
    }
    uint64_t entry = (uint64_t)(uintptr_t)g_image.base + g_image.entry_rva;
    fprintf(stderr, "x2: guest entry %#llx\n", (unsigned long long)entry);
    x2_win64_mark_entry();
    g_code = (int)(uint32_t)x2_guest_call(c, entry, 0, NULL);
    x2_win64_process_detach(c, 1);
    free(stack);
    free(c);
}

/* Console host body; the iOS app shell compiles it with X2_NO_MAIN and calls it directly */
int x2_console_main(int argc, char **argv)
{
#ifdef _WIN32
    /* The guest CRT has already translated line endings; the host must forward bytes as they are, or CR CR LF results. */
    _setmode(_fileno(stdout), _O_BINARY);
    _setmode(_fileno(stderr), _O_BINARY);
#endif
    static const x2_hle_entry *const tables[] = {
        x2_win64_hle_files, x2_win64_hle_base, x2_win64_hle_shell,
        x2_win64_hle_winsock, x2_win64_hle_winmm, x2_win64_hle_ole, x2_win64_hle_misc,
        x2_win64_hle_xinput, x2_win64_hle_sync,
        x2_win64_hle_steam, x2_win64_hle_dwm, x2_win64_hle_user32, x2_win64_hle_gdi32, x2_win64_hle_hid, x2_gfx_hle_dxgi, x2_gfx_hle_d3d11, x2_audio_hle_dsound, x2_win64_hle, NULL
    };
    if (argc < 3) {
        fprintf(stderr, "usage: %s <host-workdir> <guest-module-path> [guest-args...]\n", argv[0]);
        return 125;
    }
    extern int g_eh_trace;
    g_eh_trace = getenv("X2_EH_TRACE") != NULL;
    x2_rt_install_crash_handler();
    if (x2_rt_load(x2_guest_image, x2_guest_image_len, tables, &g_image)) {
        fprintf(stderr, "x2: load failed: %s\n", x2_pe64_error());
        return 125;
    }
    x2_win64_process p = { 0 };
    p.argc = argc - 2;
    p.argv = (const char *const *)(argv + 2);
    p.workdir = argv[1];
    p.module_path = argv[2];
    p.std_write = std_write;
    p.exit_process = exit_process;
    p.image_base = (uint64_t)(uintptr_t)g_image.base;
    p.asset_root = getenv("X2_ASSET_ROOT");
    x2_win64_begin_process(&p);
    const char *audio_dump = getenv("X2_AUDIO_DUMP");
    const char *selftest = getenv("X2_INPUT_SELFTEST");
    if (selftest && selftest[0] == '1') {
        x2_win64_set_gamepad_source(selftest_pad);
#ifdef _WIN32
        CreateThread(NULL, 0, input_selftest_thread, NULL, 0, NULL);
#else
        pthread_t t; if (!pthread_create(&t, NULL, input_selftest_thread, NULL)) pthread_detach(t);
#endif
    }
    if (audio_dump && audio_dump[0]) x2_audio_dump_start(audio_dump);
    x2_win64_input_script_start(getenv("X2_INPUT_SCRIPT"));
#if X2_EXTRA_MODULES
    for (size_t i = 0; i < X2_EXTRA_MODULES; i++) {
        if (x2_rt_load_aot(x2_extra_modules[i], tables, &g_extra_images[i])) {
            fprintf(stderr, "x2: module load failed %s: %s\n", x2_extra_modules[i]->name, x2_pe64_error());
            x2_rt_unload(&g_image);
            return 125;
        }
    }
#endif
    void *thread = x2_host_thread_start(run_guest, NULL, 64u << 20);
    if (!thread) {
        fprintf(stderr, "x2: host thread creation failed\n");
        x2_rt_unload(&g_image);
        return 125;
    }
    x2_host_thread_join(thread);
    x2_rt_unload(&g_image);
    return g_code;
}

#ifndef X2_NO_MAIN
int main(int argc, char **argv) { return x2_console_main(argc, argv); }
#endif
