#include <metal_stdlib>
using namespace metal;

#define X2_CLEAR(T, V) \
kernel void x2_clear_buf_##T(texture_buffer<T, access::write> t [[texture(0)]], \
                            constant V &v [[buffer(0)]], uint i [[thread_position_in_grid]]) \
{ \
    if (i < t.get_width()) t.write(v, i); \
} \
kernel void x2_clear_1d_##T(texture1d_array<T, access::write> t [[texture(0)]], \
                           constant V &v [[buffer(0)]], uint2 i [[thread_position_in_grid]]) \
{ \
    if (i.x < t.get_width() && i.y < t.get_array_size()) t.write(v, i.x, i.y); \
} \
kernel void x2_clear_2d_##T(texture2d_array<T, access::write> t [[texture(0)]], \
                           constant V &v [[buffer(0)]], uint3 i [[thread_position_in_grid]]) \
{ \
    if (i.x < t.get_width() && i.y < t.get_height() && i.z < t.get_array_size()) t.write(v, i.xy, i.z); \
} \
kernel void x2_clear_3d_##T(texture3d<T, access::write> t [[texture(0)]], \
                           constant V &v [[buffer(0)]], uint3 i [[thread_position_in_grid]]) \
{ \
    if (i.x < t.get_width() && i.y < t.get_height() && i.z < t.get_depth()) t.write(v, i); \
}

X2_CLEAR(float, float4)
X2_CLEAR(uint, uint4)
X2_CLEAR(int, int4)
