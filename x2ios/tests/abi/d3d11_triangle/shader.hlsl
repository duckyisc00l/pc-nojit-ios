/* Fullscreen triangle with no vertex buffer.  The pixel shader returns a
 * constant color, so WARP and Metal must agree on every texel. */
float4 VSMain(uint id : SV_VertexID) : SV_Position
{
    float2 p = id == 0 ? float2(-1.0, -1.0)
             : id == 1 ? float2( 3.0, -1.0)
                       : float2(-1.0,  3.0);
    return float4(p, 0.0, 1.0);
}

float4 PSMain() : SV_Target
{
    return float4(1.0, 0.0, 0.0, 1.0);
}
