/* x2host.dll: the imports of the M1 test program when it runs natively on Windows; its output is the oracle. */
#define X2HOST_BUILD
#include "x2host.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void x2_out_u64(const char *tag, uint64_t v) { printf("%s=%016llx\n", tag, (unsigned long long)v); }

void x2_out_f64(const char *tag, double v)
{
    uint64_t bits;
    memcpy(&bits, &v, 8);
    printf("%s=%016llx\n", tag, (unsigned long long)bits);
}

uint64_t x2_callback(x2_cb_fn fn, uint64_t a, uint64_t b) { return fn(a, b) ^ 0x5a5a5a5a5a5a5a5aull; }

void x2_exit(uint32_t code)
{
    fflush(stdout);
    exit((int)code);
}
