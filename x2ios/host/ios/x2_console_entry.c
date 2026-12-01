/* Generic Win64 host entry inside the iOS app shell:
 *   working directory   Documents/work (writable; the guest's C:\x2\work)
 *   read-only input     Documents/assets (game data, put there with tools/ipad.py push)
 *   stdout/stderr       Documents/x2_stdout.txt, x2_stderr.txt
 * The guest module name comes from X2_GUEST_MODULE at build time (the profile's main_module). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#ifndef X2_GUEST_MODULE
#error "X2_GUEST_MODULE is not defined"
#endif
/* The build passes the module name unquoted; stringify it here. */
#define X2_STR_(x) #x
#define X2_STR(x) X2_STR_(x)

int x2_console_main(int argc, char **argv);

/* Optional debug environment: Documents/x2_env.txt with KEY=VALUE lines.
 * The app shell loads it before it picks a graphics backend, and the console
 * entry loads it again for the guest process. */
void x2_load_env_file(const char *docs)
{
    char path[1200], line[512];
    snprintf(path, sizeof path, "%s/x2_env.txt", docs);
    FILE *f = fopen(path, "r");
    if (!f) return;
    while (fgets(line, sizeof line, f)) {
        char *eq = strchr(line, '=');
        if (!eq) continue;
        *eq = 0;
        char *v = eq + 1;
        v[strcspn(v, "\r\n")] = 0;
        if (*line) setenv(line, v, 1);
    }
    fclose(f);
}

int x2_app_entry(void (*sink)(const char *line))
{
    const char *home = getenv("HOME");
    char docs[1024], work[1100], assets[1100], out[1100], err[1100];
    snprintf(docs, sizeof docs, "%s/Documents", home ? home : ".");
    snprintf(work, sizeof work, "%s/work", docs);
    snprintf(assets, sizeof assets, "%s/assets", docs);
    snprintf(out, sizeof out, "%s/x2_stdout.txt", docs);
    snprintf(err, sizeof err, "%s/x2_stderr.txt", docs);
    mkdir(work, 0755);
    setenv("X2_ASSET_ROOT", assets, 1);
#ifdef X2_PERMISSIVE_DEFAULT
    /* Bring-up only: a profile that is still filling in imports opts in from its
     * build script, so unimplemented imports return 0 instead of aborting.
     * Every such call is still logged as an unimplemented import; finished titles leave it
     * off and stop at the first missing import. */
    setenv("X2_PERMISSIVE", "1", 1);
#endif
    x2_load_env_file(docs);
    if (!freopen(out, "w", stdout) || !freopen(err, "w", stderr)) {
        sink("x2: cannot redirect standard output");
        return 125;
    }
    setvbuf(stderr, NULL, _IONBF, 0);
#if defined(__arm64e__)
    sink("X2IOS " X2_STR(X2_GUEST_MODULE) "  arch=arm64e");
#else
    sink("X2IOS " X2_STR(X2_GUEST_MODULE) "  arch=arm64");
#endif
    sink("stderr -> Documents/x2_stderr.txt");
    char where[128];                            /* the region the host shared library lies in, to check the guest image layout */
    snprintf(where, sizeof where, "host libc strlen at %p", (void *)strlen);
    sink(where);
    char *argv[] = { "x2", work, "C:\\x2\\work\\" X2_STR(X2_GUEST_MODULE), NULL };
    return x2_console_main(3, argv);
}
