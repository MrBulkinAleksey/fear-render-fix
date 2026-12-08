#include "..\..\..\sdk\basedefs.fxh"
#include "..\..\..\sdk\transforms.fxh"
#include "..\..\..\sdk\screencoords.fxh"
#include "..\..\..\sdk\depthencode.fxh"

struct MaterialVertex {
    float3 Position : POSITION;
    float4 Color    : COLOR0;
    float4 LightPos : TEXCOORD0;
};

DECLARE_VERTEX_FORMAT( MaterialVertex );
DECLARE_DESCRIPTION( "Depth-aware bilateral upsample and composite for volumetric light shells." );

MIPARAM_TEXTURE( tSliceMap, 0, 1, "", false, "Slice texture" );
MIPARAM_FLOAT( fSliceResX, 512, "Slice X resolution" );
MIPARAM_FLOAT( fSliceResY, 384, "Slice Y resolution" );
MIPARAM_FLOAT( fAlphaBlend, 1.0, "Alpha blending" );

SAMPLER_CLAMP_LINEAR_NOMIP( sSliceMapSampler, tSliceMap );

struct PSData_VolShell {
    float4 P  : POSITION;
    float4 UV : TEXCOORD0;
    float4 C  : TEXCOORD1;
};

PSData_VolShell VolShell_VS( MaterialVertex IN ) {
    PSData_VolShell O;
    O.P  = TransformToClipSpace( IN.Position );
    O.UV = GetScreenTexCoords( O.P );
    O.C  = IN.Color;
    return O;
}

float4 VolShell_PS( PSData_VolShell IN ) : COLOR {
    float2 uv = IN.UV.xy / max( IN.UV.w, 1e-4 );
    float baseDepth = DecodeDepth( tex2Dlod( sDepthMapSampler, float4( uv, 0.0, 0.0 ) ).rgb );
    float4 baseSample = tex2Dlod( sSliceMapSampler, float4( uv, 0.0, 0.0 ) );
    float baseVal = dot( baseSample, float4( 0.25, 0.25, 0.25, 0.25 ) );

    float2 texel = 1.0 / max( float2( fSliceResX, fSliceResY ), float2( 1.0, 1.0 ) );
    float2 pixelPos = floor( uv * vScene_ScreenRes );
    // IGN formula matches temporal_noise::Link so FSR rotates the volumetric filter pattern per frame.
    float angle = frac( 52.9829189 * frac( dot( pixelPos, float2( 0.06711056, 0.00583715 ) ) ) ) * 6.2831853;
    float depthEps = max( baseDepth * 0.06, 8.0 );

    float sum = baseVal;
    float weightSum = 1.0;

    static const int TAPS = 12;
    [unroll]
    for ( int i = 0; i < TAPS; ++i ) {
        float r = sqrt( ( i + 0.5 ) / TAPS ) * 2.5;
        float theta = angle + i * 2.39996323;
        float2 off = float2( cos( theta ), sin( theta ) ) * ( r * texel );
        float d = DecodeDepth( tex2Dlod( sDepthMapSampler, float4( uv + off, 0.0, 0.0 ) ).rgb );
        float4 s = tex2Dlod( sSliceMapSampler, float4( uv + off, 0.0, 0.0 ) );
        float v = dot( s, float4( 0.25, 0.25, 0.25, 0.25 ) );
        float w = saturate( 1.0 - abs( d - baseDepth ) / depthEps );
        sum += v * w;
        weightSum += w;
    }

    float intensity = saturate( ( sum / max( weightSum, 1e-4 ) ) * IN.C.w );
    return float4( IN.C.rgb * intensity, 1.0 - intensity * fAlphaBlend );
}

technique Translucent {
    pass p0 {
        CullMode         = CW;
        ZFunc            = Always;
        AlphaBlendEnable = True;
        SrcBlend         = One;
        DestBlend        = SrcAlpha;
        FogEnable        = False;
        VertexShader     = compile vs_3_0 VolShell_VS();
        PixelShader      = compile ps_3_0 VolShell_PS();
    }
}
