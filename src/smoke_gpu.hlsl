#define PLUME_ATLAS 1
#include "smoke_plume.hlsl"

// Render the same compact cubic density kernel as Deposit, additive in FP16.
float4 SmokeDeposit(float3 local : TEXCOORD0,float4 energy : TEXCOORD1) : COLOR0
{
    float f = saturate(1.0-dot(local,local));
    return energy * (f*f*f);
}

float4 SmokeIlluminate(float2 pixel : VPOS) : COLOR0
{
    float2 tile = floor(pixel/32.0);
    float3 uvw = (float3(pixel-tile*32.0,tile.y*8.0+tile.x)+0.5)/32.0;
    float4 field = tex2Dlod(Atlas,float4((pixel+0.5)/float2(256,128),0,0));
    if (field.a<0.0001) return 0.0;
    float progress = saturate(dot(Axis.xyz,uvw*Extent.xyz)+Axis.w);
    float radius = lerp(Origin.w,Extent.w,progress);
    float3 light = field.rgb/max(field.a,0.0001);
    float sky = Transmission(uvw,float3(0,1,0),radius);
    float lamp = Transmission(uvw,Lamp.xyz,radius);
    // A voxel has one view direction. Apply the phase function to
    // incident lamp energy only, leaving overhead light isotropic.
    float3 delta = uvw*Extent.xyz-Eye.xyz;
    float3 dir = delta*rsqrt(max(dot(delta,delta),0.00001));
    float3 value = PlumeLighting(sky,lamp,min(light,2.0),dir);
    return float4(value,saturate(field.a*8.0));
}

sampler2D HalfGuide : register(s4);
float4 SmokeResolve(float2 pixel : VPOS, out float hardwareZ : DEPTH) : COLOR0
{
    float2 uv = (pixel+0.5)*DepthParams.xy;
    float3 packedZ = tex2Dlod(SceneDepth,float4(uv,0,0)).rgb;
    float z = dot(packedZ,float3(1,1.0/256,1.0/65536))*(255.0/256.0)*DepthParams.z;
    float2 halfCoord = pixel*0.5-0.25;
    float2 f = frac(halfCoord);
    float4 accum = 0.0;
    float total = 0.0;
    float first = 0.0;
    [unroll] for (int i=0;i<4;++i)
    {
        float2 offset=float2(i%2,i/2);
        float2 tap=(floor(halfCoord)+offset+0.5)*DepthParams.xy*2.0;
        float4 g=tex2Dlod(HalfGuide,float4(tap,0,0));
        float2 b=lerp(1.0-f,f,offset);
        float w=b.x*b.y;
        // A cleared texel is a transparent neighbour, not an opaque surface.
        if (g.w>0.5) w*=saturate(1.0-abs(z-g.y)/max(4.0,0.06*z));
        float4 c=tex2Dlod(Atlas,float4(tap,0,0));
        accum+=float4(c.rgb,1.0)*c.a*w;
        first+=g.x*c.a*w;
        total+=w;
    }
    clip(accum.a-0.001);
    hardwareZ=saturate(View.w+DepthParams.w*accum.a/max(first,0.001));
    return float4(accum.rgb/accum.a,saturate(accum.a/max(0.001,total)));
}
