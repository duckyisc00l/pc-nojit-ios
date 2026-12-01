/* Fullscreen blit used by the Metal presenter when the drawable and the
 * guest backbuffer use different pixel formats. */
#include <metal_stdlib>
using namespace metal;

struct x2_present_out {
    float4 position [[position]];
    float2 uv;
};

vertex x2_present_out x2_present_vs(uint vid [[vertex_id]])
{
    float2 p = float2((vid << 1) & 2, vid & 2);
    x2_present_out o;
    o.position = float4(p * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);
    o.uv = p;
    return o;
}

fragment float4 x2_present_ps(x2_present_out in [[stage_in]],
                              texture2d<float> source [[texture(0)]])
{
    constexpr sampler s(coord::normalized, filter::nearest, address::clamp_to_edge);
    return source.sample(s, in.uv);
}
