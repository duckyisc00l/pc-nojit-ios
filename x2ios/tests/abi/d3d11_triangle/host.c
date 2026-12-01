/* Host harness for the offscreen D3D11 triangle: load the lifted image, bind
 * the full Win64 HLE, run the guest on a large host stack and hand stdout
 * lines to the caller. */
#include "win64.h"
#include "x2_gfx.h"
#include "x2_audio.h"

#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern const unsigned char x2_guest_image[];
extern const size_t x2_guest_image_len;

static void (*g_sink)(const char *line);
static jmp_buf g_exit;
static int g_code;
static char g_partial[512];
static size_t g_partial_len;

static void std_write(int fd, const char *buf, size_t n)
{
    (void)fd;
    for (size_t i = 0; i < n; i++) {
        char ch = buf[i];
        if (ch == '\n') {
            g_partial[g_partial_len] = 0;
            if (g_sink) g_sink(g_partial);
            g_partial_len = 0;
        } else if (g_partial_len + 1 < sizeof g_partial) {
            g_partial[g_partial_len++] = ch;
        }
    }
}

static void exit_process(uint32_t code)
{
    g_partial[g_partial_len] = 0;
    if (g_sink && g_partial_len) g_sink(g_partial);
    longjmp(g_exit, (int)(code & 0x7fffffffu) + 1);
}

static void run_guest(void *arg)
{
    static CPU c;
    const x2_image *im = arg;
    size_t stack_size = 1 << 20;
    uint8_t *stack = malloc(stack_size);
    x2_rt_init_cpu(&c, stack, stack_size);
    int code = setjmp(g_exit);
    if (code == 0) {
        x2_win64_process_attach(&c, im);
        push64(&c, 0);
        dispatch(&c, GVA(im->pref_base + im->entry_rva));
        g_sink("guest returned without ExitProcess");
        g_code = 1000;
    } else {
        g_code = code - 1;
    }
    free(stack);
}

int x2_d3d11_run(void (*sink)(const char *line))
{
    static const x2_hle_entry *const tables[] = {
        x2_win64_hle_files, x2_win64_hle_base, x2_win64_hle_shell,
        x2_win64_hle_winsock, x2_win64_hle_winmm, x2_win64_hle_ole, x2_win64_hle_misc,
        x2_win64_hle_xinput, x2_win64_hle_sync, x2_win64_hle_steam,
        x2_win64_hle_dwm, x2_win64_hle_user32, x2_win64_hle_gdi32, x2_win64_hle_hid,
        x2_gfx_hle_dxgi, x2_gfx_hle_d3d11, x2_audio_hle_dsound, x2_win64_hle, NULL
    };
    static x2_image im;
    g_sink = sink;
    g_partial_len = 0;
    if (x2_rt_load(x2_guest_image, x2_guest_image_len, tables, &im)) {
        char buf[200];
        snprintf(buf, sizeof buf, "load failed: %s", x2_pe64_error());
        if (sink) sink(buf);
        return -1;
    }
    static const char *const argv[] = {"C:\\x2\\work\\d3d11_guest.exe"};
    x2_win64_process p = {0};
    p.argc = 1; p.argv = argv;
    p.workdir = "work";
    p.module_path = argv[0];
    p.std_write = std_write;
    p.exit_process = exit_process;
    p.image_base = (uint64_t)(uintptr_t)im.base;
    x2_win64_begin_process(&p);
    void *t = x2_host_thread_start(run_guest, &im, 64u << 20);
    if (!t) { if (sink) sink("host thread start failed"); return -1; }
    x2_host_thread_join(t);
    return g_code;
}

#ifndef X2_D3D11_NO_MAIN
static void print_line(const char *line) { printf("%s\n", line); fflush(stdout); }
int main(void) { return x2_d3d11_run(print_line); }
#endif
