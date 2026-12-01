Texture2D<float4> null_image : register(t20);
Texture2DArray<uint4> null_layers : register(t21);
Texture3D<float4> null_volume : register(t22);
TextureCube<float4> null_cube : register(t23);
float4 NullPS() : SV_Target
{
    return null_image.Load(int3(0,0,0))+float4(null_layers.Load(int4(0,0,0,0)))+null_volume.Load(int4(0,0,0,0))+
           null_cube.SampleLevel(image_sampler,float3(1,0,0),0)+float4(0,128.0/255.0,0,0);
}
cbuffer NullConstants : register(b12) { float4 null_value; };
Texture2D<float4> ramp_image : register(t24);
SamplerState null_sampler : register(s5);
float4 NullStatePS() : SV_Target
{
    return float4(ramp_image.SampleLevel(null_sampler,float2(0.375,0.5),0).r,null_value.x+128.0/255.0,null_value.y,null_value.w);
}
struct VaryingOutput { float4 position : SV_Position; float2 a : TEXCOORD0; float b : TEXCOORD1; float4 c : TEXCOORD2; };
VaryingOutput VaryingVS(uint id : SV_VertexID)
{
    VaryingOutput result; result.position=FullscreenVS(id);
    result.a=float2(64.0/255.0,128.0/255.0); result.b=192.0/255.0; result.c=float4(1,0.5,0.25,0); return result;
}
struct VaryingInput { float4 position : SV_Position; float2 a : TEXCOORD0; float b : TEXCOORD1; float2 c : TEXCOORD2; };
float4 VaryingPS(VaryingInput input) : SV_Target { return float4(input.a,input.b,input.c.x); }

struct DualOutput { float4 color : SV_Target0; float4 factor : SV_Target1; };
DualOutput DualPS() { DualOutput o; o.color=float4(0,1,0,1); o.factor=float4(1,0.5,0,0.5); return o; }

float4 BiasVS(uint id : SV_VertexID) : SV_Position { float4 p=FullscreenVS(id); p.z=0.5; return p; }
float4 BiasPS() : SV_Target { return float4(0,1,0,1); }

struct MrtOutput { float4 a : SV_Target0; float4 b : SV_Target1; float4 c : SV_Target2; };
MrtOutput MrtPS() { MrtOutput o; o.a=float4(1,0,0,1); o.b=float4(1,1,1,1); o.c=float4(0,0,1,1); return o; }
