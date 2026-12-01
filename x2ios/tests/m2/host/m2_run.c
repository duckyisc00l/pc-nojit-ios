/* M2 test harness: generates the test files; for each command reloads the xxhsum image and runs one guest process,
 * then compares the raw stdout/stderr bytes and the exit code with the native oracle. Shared by host and iOS. */
#include "win64.h"
#include "m2_spec.h"

#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <direct.h>
#define make_dir(p) _mkdir(p)
#else
#include <sys/stat.h>
#define make_dir(p) mkdir((p), 0755)
#endif

extern const unsigned char x2_guest_image[];
extern const size_t x2_guest_image_len;

typedef struct { unsigned char *p; size_t n, cap; } buf_t;

static buf_t g_out, g_err;
static jmp_buf g_exit;
static int g_exit_code;
static char g_workdir[1024];

static void buf_add(buf_t *b, const char *s, size_t n)
{
    if (b->n + n > b->cap) {
        b->cap = (b->n + n) * 2 + 256;
        b->p = realloc(b->p, b->cap);
    }
    memcpy(b->p + b->n, s, n);
    b->n += n;
}

static void std_write(int fd, const char *s, size_t n) { buf_add(fd == 2 ? &g_err : &g_out, s, n); }
static void exit_process(uint32_t code) { longjmp(g_exit, (int)code + 1); }

static int write_file(const char *name, const unsigned char *data, size_t n)
{
    char path[1200];
    snprintf(path, sizeof path, "%s/%s", g_workdir, name);
    FILE *f = fopen(path, "wb");
    if (!f) return -1;
    size_t w = fwrite(data, 1, n, f);
    fclose(f);
    return w == n ? 0 : -1;
}

/* The same as gen_bytes in tests/m2/build_m2.py */
static int gen_file(int i, uint32_t n)
{
    unsigned char *d = malloc(n ? n : 1);
    uint64_t x = 0x9E3779B97F4A7C15ull * (uint64_t)(i + 1);
    for (uint32_t k = 0; k < n; k++) {
        x ^= x << 13;
        x ^= x >> 7;
        x ^= x << 17;
        d[k] = (unsigned char)(x >> 56);
    }
    int rc = write_file(x2_m2_names[i], d, n);
    free(d);
    return rc;
}

static x2_image g_im;

static void run_guest(void *arg)
{
    (void)arg;
    static CPU c;
    size_t stack_size = 8u << 20;
    uint8_t *stack = malloc(stack_size);
    x2_rt_init_cpu(&c, stack, stack_size);
    int code = setjmp(g_exit);
    if (code == 0) {
        x2_win64_process_attach(&c, &g_im);
        push64(&c, 0);
        dispatch(&c, GVA(g_im.pref_base + g_im.entry_rva));
        g_exit_code = (int)(uint32_t)c.rax;    /* the entry returned directly: by Windows semantics, the thread exit code */
    } else {
        g_exit_code = code - 1;
    }
    free(stack);
}

static int run_cmd(const m2_cmd *cmd)
{
    static const x2_hle_entry *const tables[] = { x2_win64_hle_files, x2_win64_hle_base, x2_win64_hle, NULL };
    x2_win64_process p = { 0 };
    g_out.n = g_err.n = 0;
    p.argc = cmd->argc;
    p.argv = cmd->argv;
    p.workdir = g_workdir;
    p.module_path = "C:\\x2\\work\\xxhsum.exe";
    p.std_write = std_write;
    p.exit_process = exit_process;
    p.image_base = 0x140000000ull;
    x2_win64_begin_process(&p);
    if (x2_rt_load(x2_guest_image, x2_guest_image_len, tables, &g_im)) return -1000;
    void *t = x2_host_thread_start(run_guest, NULL, 64u << 20);
    x2_host_thread_join(t);
    x2_rt_unload(&g_im);
    return g_exit_code;
}

static size_t first_diff(const unsigned char *a, size_t an, const unsigned char *b, size_t bn)
{
    size_t i = 0;
    while (i < an && i < bn && a[i] == b[i]) i++;
    return i;
}

static void show_line(void (*log)(const char *), const char *what, const unsigned char *s, size_t n, size_t at)
{
    char line[220];
    size_t st = at, en = at;
    while (st > 0 && s[st - 1] != '\n') st--;
    while (en < n && s[en] != '\n' && en - st < 150) en++;
    snprintf(line, sizeof line, "    %s: %.*s", what, (int)(en - st), (const char *)s + st);
    for (char *q = line; *q; q++)
        if (*q == '\r') *q = ' ';
    log(line);
}

int x2_m2_run(const char *workdir, void (*log)(const char *))
{
    char line[300];
    int bad = 0;
    snprintf(g_workdir, sizeof g_workdir, "%s", workdir);
    make_dir(g_workdir);
    for (int i = 0; i < x2_m2_nfiles; i++)
        if (gen_file(i, x2_m2_sizes[i])) {
            log("cannot generate the test files");
            return -1;
        }
    for (int k = 0; k < x2_m2_ncmds; k++) {
        const m2_cmd *cmd = &x2_m2_cmds[k];
        if (k > x2_m2_sums_from && !strcmp(cmd->argv[1], "-c")) {
            const m2_cmd *src = &x2_m2_cmds[x2_m2_sums_from];
            write_file("sums_h1.xxh", src->out, src->out_len);
        }
        int code = run_cmd(cmd);
        int ok_out = g_out.n == cmd->out_len && !memcmp(g_out.p, cmd->out, cmd->out_len);
        int ok_err = g_err.n == cmd->err_len && !memcmp(g_err.p, cmd->err, cmd->err_len);
        int ok = ok_out && ok_err && code == cmd->code;
        snprintf(line, sizeof line, "%s #%d %s %s  stdout %zuB stderr %zuB exit %d", ok ? "ok  " : "FAIL", k,
                 cmd->argv[1], cmd->argc > 2 ? cmd->argv[2] : "", g_out.n, g_err.n, code);
        log(line);
        if (!ok_out) {
            size_t at = first_diff(g_out.p, g_out.n, cmd->out, cmd->out_len);
            show_line(log, "expected stdout", cmd->out, cmd->out_len, at);
            show_line(log, "actual stdout", g_out.p ? g_out.p : (const unsigned char *)"", g_out.n, at);
        }
        if (!ok_err) {
            size_t at = first_diff(g_err.p, g_err.n, cmd->err, cmd->err_len);
            show_line(log, "expected stderr", cmd->err, cmd->err_len, at);
            show_line(log, "actual stderr", g_err.p ? g_err.p : (const unsigned char *)"", g_err.n, at);
        }
        if (code != cmd->code) {
            snprintf(line, sizeof line, "    expected exit code %d", cmd->code);
            log(line);
        }
        bad += !ok;
    }
    snprintf(line, sizeof line, "%s  %d/%d commands match native xxhsum byte for byte", bad ? "M2 FAIL" : "M2 PASS",
             x2_m2_ncmds - bad, x2_m2_ncmds);
    log(line);
    return bad;
}

#ifndef X2_M2_NO_MAIN
static void print_line(const char *s)
{
    printf("%s\n", s);
    fflush(stdout);
}

int main(void)
{
    extern int g_eh_trace;
    g_eh_trace = getenv("X2_EH_TRACE") != NULL;
    x2_rt_install_crash_handler();
    return x2_m2_run("host_work", print_line) ? 1 : 0;
}
#endif
