/* Shared D24 quantization for the C host and the offline Metal shaders.
 *
 * D24 is stored in a Depth32Float_Stencil8 attachment, so every write must
 * first land on a value D24 can represent: clamp to the viewport range, round
 * to the nearest UNORM24 code, then map that code back with an exact float
 * division.  The multiplication residual from FMA decides the half-integer
 * boundary; a reciprocal multiply would merge 0xfffffe with 1.0.
 *
 * Build this file (and shaders including it) without fast math.
 */
#ifndef X2_DEPTH24_H
#define X2_DEPTH24_H

#if defined(__METAL_VERSION__)
#define X2_D24_U32 uint
#define X2_D24_FMA fma
#define X2_D24_FLOOR floor
#else
#include <math.h>
#include <stdint.h>
#define X2_D24_U32 uint32_t
#define X2_D24_FMA fmaf
#define X2_D24_FLOOR floorf
#endif

#define X2_D24_MAX 16777215u   /* 2^24 - 1 */

static inline X2_D24_U32 x2_depth24_encode(float z)
{
    if (!(z > 0.0f)) return 0;              /* also catches NaN */
    if (z >= 1.0f) return X2_D24_MAX;
    float p = z * 16777215.0f;
    float e = X2_D24_FMA(z, 16777215.0f, -p);   /* exact product residual */
    float k = X2_D24_FLOOR(p);
    float frac = p - k;
    float half_delta = (frac - 0.5f) + e;
    X2_D24_U32 n = (X2_D24_U32)k;
    /* Nearest; an exact half rounds to even. */
    if (half_delta > 0.0f || (half_delta == 0.0f && (n & 1u))) n++;
    return n > X2_D24_MAX ? X2_D24_MAX : n;
}

static inline float x2_depth24_float(X2_D24_U32 n)
{
    if (n > X2_D24_MAX) n = X2_D24_MAX;
    return (float)n / 16777215.0f;          /* exact division, no reciprocal */
}

#endif /* X2_DEPTH24_H */
