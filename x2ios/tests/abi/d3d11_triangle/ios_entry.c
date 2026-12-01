/* iPad entry for the D3D11 triangle: run the lifted guest (Metal backend is
 * already installed by the app shell) and compare stdout to the WARP oracle. */
#include <stdio.h>
#include <string.h>

extern int x2_d3d11_run(void (*sink)(const char *line));
extern const char x2_d3d11_expected[];

static void (*g_out)(const char *);
static char g_got[16][128];
static int g_n;

static void collect(const char *line)
{
    char clean[128];
    snprintf(clean, sizeof clean, "%s", line);
    size_t n = strlen(clean);
    while (n && (clean[n - 1] == '\r' || clean[n - 1] == '\n')) clean[--n] = 0;
    if (g_n < 16) snprintf(g_got[g_n++], sizeof g_got[0], "%s", clean);
    g_out(clean);
}

int x2_app_entry(void (*sink)(const char *line))
{
    char buf[256];
    g_out = sink;
    sink("X2IOS D3D11 triangle");
    int rc = x2_d3d11_run(collect);
    int i = 0, bad = 0;
    for (const char *p = x2_d3d11_expected; *p; i++) {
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
    snprintf(buf, sizeof buf, "%s  %d/%d match, guest exit %d",
             bad ? "D3D11 FAIL" : "D3D11 PASS", i - bad, i, rc);
    sink(buf);
    return bad;
}
