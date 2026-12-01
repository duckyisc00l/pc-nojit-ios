/* Debug switches read once per call site.
 *
 * getenv walks the whole environment on every call, and the paths that test a
 * switch run per D3D11 call, per host-function dispatch or per GetLastError.
 * The environment is complete before guest code starts (Documents/x2_env.txt
 * is applied in main), so the first value read is the value.  Threads racing
 * on the first read store the same pointer; one that sees the flag before the
 * value only misses a trace line. */
#ifndef X2_ENV_H
#define X2_ENV_H

#include <stdlib.h>

#define X2_ENV_ONCE(var, name)                                               \
    static const char *var##_value;                                          \
    static int var##_read;                                                   \
    const char *var = var##_read ? var##_value                               \
                                 : (var##_value = getenv(name), var##_read = 1, var##_value)

#endif /* X2_ENV_H */
