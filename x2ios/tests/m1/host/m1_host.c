/* M1 host: loads the embedded guest image, implements x2host.dll and the Win64 layer with HLE, and runs the recompiled code from the entry on a large-stack host thread.
 * The Windows console and the iOS app share x2_m1_run, which hands output to sink line by line. */
#include "win64.h"

#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern const unsigned char x2_guest_image[];
extern const size_t x2_guest_image_len;

static void (*g_sink)(const char *line);
static jmp_buf g_exit;
static int g_code;

static void out_line(const char *tag, uint64_t v)
{
    char buf[128];
    snprintf(buf, sizeof buf, "%s=%016llx", tag, (unsigned long long)v);
    g_sink(buf);
}

static void h_out_u64(CPU *c) { out_line((const char *)(uintptr_t)c->rcx, c->rdx); x2_hle_return(c, 0); }
static void h_out_f64(CPU *c) { out_line((const char *)(uintptr_t)c->rcx, c->xmm[1].u64[0]); x2_hle_return(c, 0); }

static void h_callback(CPU *c)
{
    uint64_t args[2] = { c->rdx, c->r8 };
    uint64_t r = x2_guest_call(c, c->rcx, 2, args);
    x2_hle_return(c, r ^ 0x5a5a5a5a5a5a5a5aull);
}

static void h_exit(CPU *c) { longjmp(g_exit, (int)(uint32_t)c->rcx + 1); }

static const x2_hle_entry g_hle[] = {
    { "x2host.dll", "x2_out_u64", h_out_u64 },
    { "x2host.dll", "x2_out_f64", h_out_f64 },
    { "x2host.dll", "x2_callback", h_callback },
    { "x2host.dll", "x2_exit", h_exit },
    { 0, 0, 0 },
};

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
        g_sink("guest returned without x2_exit");
        g_code = 1000;
    } else {
        g_code = code - 1;
    }
    free(stack);
}

int x2_m1_run(void (*sink)(const char *line))
{
    static const x2_hle_entry *const tables[] = { g_hle, x2_win64_hle, NULL };
    static x2_image im;
    g_sink = sink;
    if (x2_rt_load(x2_guest_image, x2_guest_image_len, tables, &im)) {
        char buf[200];
        snprintf(buf, sizeof buf, "load failed: %s", x2_pe64_error());
        sink(buf);
        return -1;
    }
    void *t = x2_host_thread_start(run_guest, &im, 64u << 20);
    if (!t) {
        sink("host thread start failed");
        return -1;
    }
    x2_host_thread_join(t);
    return g_code;
}

#ifndef X2_M1_NO_MAIN
static void print_line(const char *line)
{
    printf("%s\n", line);
    fflush(stdout);
}

int main(void)
{
    extern int g_eh_trace;
    g_eh_trace = getenv("X2_EH_TRACE") != NULL;
    return x2_m1_run(print_line);
}
#endif
