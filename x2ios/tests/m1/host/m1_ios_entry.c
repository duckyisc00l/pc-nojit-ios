/* M1's on-device payload: runs the recompiled code, compares it line by line with the embedded native oracle, and reports PASS/FAIL. */
#include <stdio.h>
#include <string.h>

extern int x2_m1_run(void (*sink)(const char *line));
extern const char x2_m1_expected[];

static void (*g_out)(const char *);
static char g_got[64][128];
static int g_n;

static void collect(const char *line)
{
    if (g_n < 64) snprintf(g_got[g_n++], sizeof g_got[0], "%s", line);
    g_out(line);
}

int x2_app_entry(void (*sink)(const char *line))
{
    char buf[256];
    g_out = sink;
#if defined(__arm64e__)
    sink("X2IOS M1  arch=arm64e (pointer authentication)");
#elif defined(__aarch64__)
    sink("X2IOS M1  arch=arm64");
#else
    sink("X2IOS M1  arch=other");
#endif
    int rc = x2_m1_run(collect);
    int i = 0, bad = 0;
    for (const char *p = x2_m1_expected; *p; i++) {
        const char *e = strchr(p, '\n');
        size_t n = e ? (size_t)(e - p) : strlen(p);
        if (i >= g_n || strlen(g_got[i]) != n || strncmp(g_got[i], p, n) != 0) {
            snprintf(buf, sizeof buf, "MISMATCH #%d expected %.*s", i, (int)n, p);
            sink(buf);
            bad++;
        }
        p += n + (e != NULL);
    }
    if (g_n != i) bad++;
    snprintf(buf, sizeof buf, "%s  %d/%d match, guest exit %d", bad ? "M1 FAIL" : "M1 PASS", i - bad, i, rc);
    sink(buf);
    return bad;
}
