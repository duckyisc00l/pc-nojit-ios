/* M2's on-device payload: the test files live under Documents/work in the app sandbox. */
#include <stdio.h>
#include <stdlib.h>

extern int x2_m2_run(const char *workdir, void (*log)(const char *));

int x2_app_entry(void (*sink)(const char *line))
{
    char dir[1024];
    const char *home = getenv("HOME");
    snprintf(dir, sizeof dir, "%s/Documents/work", home ? home : ".");
#if defined(__arm64e__)
    sink("X2IOS M2 xxhsum  arch=arm64e");
#else
    sink("X2IOS M2 xxhsum  arch=arm64");
#endif
    return x2_m2_run(dir, sink);
}
