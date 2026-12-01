/* Fragment function for draws that bind no pixel shader (shadow maps,
 * z-prepass, depth-only clears). Metal requires a fragment function for every
 * render pipeline; a void one performs no color writes, matching D3D11 with a
 * NULL pixel shader. The hardware still writes interpolated depth. */
#include <metal_stdlib>
using namespace metal;

fragment void x2_depth_only()
{
}

/* Draws an occlusion query counts, when they have no pixel shader.  Metal's
 * counting visibility results stay zero for these draws on Apple GPUs once a
 * real depth test is enabled (measured: thousands of fragments pass the test,
 * the visibility result reads 0; with ALWAYS it counts), while D3D11 counts
 * the samples that pass depth/stencil.  So the backend counts them here:
 * early fragment tests run this only for samples that passed, and each
 * simdgroup adds its total once to the draw's counter. */
[[early_fragment_tests]] fragment void x2_occlusion_count(uint coverage [[sample_mask]],
                                                          device atomic_uint *count [[buffer(0)]])
{
    uint n = simd_sum(simd_is_helper_thread() ? 0u : popcount(coverage));
    if (simd_is_first())
        atomic_fetch_add_explicit(count, n, memory_order_relaxed);
}
