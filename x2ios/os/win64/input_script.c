/* X2_INPUT_SCRIPT: injects host keyboard and mouse input on a timetable, through the same entries as a physical keyboard and mouse
 * (x2_win64_raw_key / x2_win64_raw_mouse) into raw input and classic messages, to walk through a fixed sequence on a device
 * nobody is operating. The script's content belongs to a particular game and lives in the profile or on the command line.
 *
 * Syntax: steps separated by ';', each "<seconds> <action> <arguments>", seconds counted from when the script starts:
 *   <t> key <key> <seconds held>    key: a single letter or digit, a VK starting with 0x, or
 *                              up/down/left/right/space/enter/esc/shift/ctrl/alt/tab
 *   <t> move <dx> <dy>         one relative move
 *   <t> click [left|right]     press and release
 *   <t> pad <key> <seconds held>     injects an XInput button: a/b/x/y/lb/rb/lt/rt/l3/r3/
 *                              up/down/left/right/start/back (lt/rt are the triggers)
 * Example: "20 key W 15; 36 move 300 0; 37 click; 60 pad a 0.2" */
#include "win64.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <windows.h>
#else
#include <pthread.h>
#include <time.h>
#endif

typedef struct { uint64_t at_ns; int kind; int32_t a, b; } step;   /* kind 0 key, 1 move, 2 button */

static step *g_steps;
static size_t g_count;

static int parse_key(const char *name, uint32_t *vk)
{
    static const struct { const char *name; uint32_t vk; } names[] = {
        { "up", 0x26 }, { "down", 0x28 }, { "left", 0x25 }, { "right", 0x27 }, { "space", 0x20 },
        { "enter", 0x0D }, { "esc", 0x1B }, { "shift", 0x10 }, { "ctrl", 0x11 }, { "alt", 0x12 }, { "tab", 0x09 },
    };
    if (name[0] && !name[1] && ((name[0] >= 'A' && name[0] <= 'Z') || (name[0] >= '0' && name[0] <= '9'))) {
        *vk = (uint32_t)name[0]; return 1;
    }
    if (name[0] && !name[1] && name[0] >= 'a' && name[0] <= 'z') { *vk = (uint32_t)(name[0] - 'a' + 'A'); return 1; }
    if (!strncmp(name, "0x", 2)) { char *end; unsigned long v = strtoul(name + 2, &end, 16); *vk = (uint32_t)v; return !*end && v && v < 256; }
    for (size_t i = 0; i < sizeof names / sizeof *names; i++)
        if (!strcmp(name, names[i].name)) { *vk = names[i].vk; return 1; }
    return 0;
}

/* XInput button bits; LT/RT use pseudo bits and go through a separate trigger channel. */
static int parse_pad(const char *name, uint32_t *bit)
{
    static const struct { const char *name; uint32_t bit; } names[] = {
        { "a", 0x1000 }, { "b", 0x2000 }, { "x", 0x4000 }, { "y", 0x8000 },
        { "lb", 0x0100 }, { "rb", 0x0200 }, { "l3", 0x0040 }, { "r3", 0x0080 },
        { "start", 0x0010 }, { "back", 0x0020 }, { "menu", 0x0010 },
        { "up", 0x0001 }, { "down", 0x0002 }, { "left", 0x0004 }, { "right", 0x0008 },
        { "lt", 0x10000 }, { "rt", 0x20000 },
    };
    for (size_t i = 0; i < sizeof names / sizeof *names; i++)
        if (!strcmp(name, names[i].name)) { *bit = names[i].bit; return 1; }
    return 0;
}

static void add(uint64_t at_ns, int kind, int32_t a, int32_t b)
{
    step *grown = realloc(g_steps, (g_count + 1) * sizeof *g_steps);
    if (!grown) { fprintf(stderr, "x2 input script: out of memory\n"); abort(); }
    g_steps = grown; g_steps[g_count++] = (step){ at_ns, kind, a, b };
}

static int by_time(const void *x, const void *y)
{
    const step *p = x, *q = y;
    return p->at_ns < q->at_ns ? -1 : p->at_ns > q->at_ns;
}

static int parse(const char *script)
{
    size_t length = strlen(script);
    char *copy = malloc(length + 1);
    if (!copy) return 0;
    memcpy(copy, script, length + 1);
    for (char *item = copy, *next; item; item = next) {
        next = strchr(item, ';');
        if (next) *next++ = 0;
        double at, hold = 0; char verb[16] = "", arg[16] = ""; int dx = 0, dy = 0, n;
        while (*item == ' ' || *item == '\t' || *item == '\n') item++;
        if (!*item) continue;
        if (sscanf(item, "%lf %15s%n", &at, verb, &n) < 2 || at < 0) goto bad;
        const char *rest = item + n;
        uint64_t t = (uint64_t)(at * 1e9);
        if (!strcmp(verb, "key")) {
            uint32_t vk;
            if (sscanf(rest, "%15s %lf", arg, &hold) != 2 || hold < 0 || !parse_key(arg, &vk)) goto bad;
            add(t, 0, (int32_t)vk, 1); add(t + (uint64_t)(hold * 1e9), 0, (int32_t)vk, 0);
        } else if (!strcmp(verb, "move")) {
            if (sscanf(rest, "%d %d", &dx, &dy) != 2) goto bad;
            add(t, 1, dx, dy);
        } else if (!strcmp(verb, "click")) {
            int right = sscanf(rest, "%15s", arg) == 1 && !strcmp(arg, "right");
            if (sscanf(rest, "%15s", arg) == 1 && strcmp(arg, "left") && !right) goto bad;
            add(t, 2, right ? 0x4 : 0x1, 1); add(t + 50000000ull, 2, right ? 0x8 : 0x2, 0);
        } else if (!strcmp(verb, "pad")) {
            uint32_t bit;
            if (sscanf(rest, "%15s %lf", arg, &hold) != 2 || hold < 0 || !parse_pad(arg, &bit)) goto bad;
            if (bit & 0x10000) { add(t, 5, 255, 0); add(t + (uint64_t)(hold * 1e9), 5, 0, 0); }
            else if (bit & 0x20000) { add(t, 6, 255, 0); add(t + (uint64_t)(hold * 1e9), 6, 0, 0); }
            else { add(t, 3, (int32_t)bit, 1); add(t + (uint64_t)(hold * 1e9), 3, (int32_t)bit, 0); }
        } else goto bad;
        continue;
    bad:
        fprintf(stderr, "x2 input script: cannot parse step \"%s\"\n", item);
        free(copy); return 0;
    }
    free(copy);
    qsort(g_steps, g_count, sizeof *g_steps, by_time);
    return 1;
}

static void sleep_until(uint64_t deadline)
{
    for (;;) {
        uint64_t now = x2_win64_monotonic_ns();
        if (now >= deadline) return;
        uint64_t left = deadline - now;
#ifdef _WIN32
        Sleep((DWORD)(left / 1000000 + 1));
#else
        struct timespec t = { (time_t)(left / 1000000000ull), (long)(left % 1000000000ull) };
        nanosleep(&t, NULL);
#endif
    }
}

static void run(void)
{
    uint64_t start = x2_win64_monotonic_ns();
    for (size_t i = 0; i < g_count; i++) {
        const step *s = &g_steps[i];
        sleep_until(start + s->at_ns);
        if (s->kind == 0) {
            int extended; uint16_t scan = x2_win64_vk_scan((uint32_t)s->a, &extended);
            x2_win64_raw_key((uint16_t)s->a, scan, extended, s->b);
        } else if (s->kind == 1) x2_win64_raw_mouse(s->a, s->b, 0, 0);
        else if (s->kind == 2) x2_win64_raw_mouse(0, 0, (uint16_t)s->a, 0);
        else if (s->kind == 3)
            x2_win64_script_pad((uint16_t)(s->b ? s->a : 0), (uint16_t)(s->b ? 0 : s->a), -1, -1);
        else if (s->kind == 5) x2_win64_script_pad(0, 0, s->a, -1);
        else x2_win64_script_pad(0, 0, -1, s->a);
        fprintf(stderr, "x2 input script: t=%.2f %s 0x%x %d\n", s->at_ns / 1e9,
                s->kind == 0 ? "key" : s->kind == 1 ? "move" : s->kind == 2 ? "button" :
                s->kind == 3 ? "pad" : s->kind == 5 ? "lt" : "rt", (unsigned)s->a, (int)s->b);
    }
}

#ifdef _WIN32
static DWORD WINAPI script_thread(void *unused) { (void)unused; run(); return 0; }
#else
static void *script_thread(void *unused) { (void)unused; run(); return NULL; }
#endif

int x2_win64_input_script_start(const char *script)
{
    if (!script || !*script || g_steps) return 0;
    if (!parse(script)) return 0;
    fprintf(stderr, "x2 input script: %zu events\n", g_count);
#ifdef _WIN32
    HANDLE t = CreateThread(NULL, 0, script_thread, NULL, 0, NULL);
    if (!t) return 0;
    CloseHandle(t);
#else
    pthread_t t;
    if (pthread_create(&t, NULL, script_thread, NULL)) return 0;
    pthread_detach(t);
#endif
    return 1;
}
