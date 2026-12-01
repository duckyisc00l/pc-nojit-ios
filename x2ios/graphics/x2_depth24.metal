

/* info[0].xy: viewport depth range; info[1]: depth bias as (constant,
 * slope scale, lower bound, upper bound) of the total bias. */
fragment X2Depth24Result x2_depth24_passthrough(float4 position [[position]],constant float4* info [[buffer(0)]])
{
    X2Depth24Result result;
    float4 bias=info[1];
    float slope=max(abs(dfdx(position.z)),abs(dfdy(position.z)));
    float z=position.z+clamp(fma(bias.y,slope,bias.x),bias.z,bias.w);
    result.depth=x2_depth24_float(x2_depth24_encode(clamp(z,info[0].x,info[0].y)));
    return result;
}