/* The only import surface of the M1 test program. On Windows it is implemented natively by x2host.dll (the oracle);
 * after recompilation, HLE implements it by taking arguments from the CPU state under the Win64 calling convention. */
#ifndef X2HOST_H
#define X2HOST_H
#include <stdint.h>

#ifdef X2HOST_BUILD
#define X2HOST_API __declspec(dllexport)
#else
#define X2HOST_API __declspec(dllimport)
#endif

#ifdef __cplusplus
extern "C" {
#endif

typedef uint64_t (*x2_cb_fn)(uint64_t a, uint64_t b);

X2HOST_API void x2_out_u64(const char *tag, uint64_t v);
/* The double goes in xmm1: checks that HLE takes floating-point arguments by the Win64 convention */
X2HOST_API void x2_out_f64(const char *tag, double v);
/* The host calls back a guest function: guest -> host -> guest */
X2HOST_API uint64_t x2_callback(x2_cb_fn fn, uint64_t a, uint64_t b);
X2HOST_API void x2_exit(uint32_t code);

#ifdef __cplusplus
}
#endif

#endif
