#include "..\sdk\basedefs.fxh"
#include "..\sdk\screencoords.fxh"
#include "..\sdk\depthencode.fxh"

struct MaterialVertex {
    float3 Position : POSITION;
};

DECLARE_VERTEX_FORMAT( MaterialVertex );
DECLARE_DESCRIPTION( "Depth-aware bilateral blur for soft stencil shadows." );

struct VSOut {
    float4 Position : POSITION;
    float2 UV       : TEXCOORD0;
};

VSOut Blur_VS( MaterialVertex IN ) {
    VSOut O;
    O.Position = float4( IN.Position, 1.0 );
    O.UV = GetScreenTexCoords( O.Position ).xy;
    return O;
}

// 12-tap Vogel disk bilateral blur over stencil alpha in sDepthMapSampler.
// Exposes sDepthMapSampler, vScene_ScreenRes and fScene_FarZ in CTAB so the plugin
// captures the packed depth texture and clipDepthScale (fScene_FarZ * 4) directly.
float4 Blur_PS( VSOut IN ) : COLOR {
    float4 center = tex2Dlod( sDepthMapSampler, float4( IN.UV, 0.0, 0.0 ) );
    float  baseDepth = DecodeDepth( center.rgb );
    float  baseVal   = center.a;

    float2 texel = 1.0 / max( vScene_ScreenRes, float2( 1.0, 1.0 ) );
    // Gentle world-scaled kernel radius (clamped in pixels) to keep contact edges crisp.
    float radiusPx = clamp( 4.5 * ( 120.0 / max( baseDepth, 32.0 ) ), 1.25, 4.5 );
    float depthEps = max( baseDepth * 0.025, 2.0 );

    float2 pixelPos = floor( IN.UV * vScene_ScreenRes );
    float angle = frac( 52.9829189 * frac( dot( pixelPos, float2( 0.06711056, 0.00583715 ) ) ) ) * 6.2831853;

    float sum = baseVal;
    float weightSum = 1.0;

    static const int TAPS = 12;
    [unroll]
    for ( int i = 0; i < TAPS; ++i ) {
        float r = sqrt( ( i + 0.5 ) / TAPS ) * radiusPx;
        float theta = angle + i * 2.39996323;
        float2 offset = float2( cos( theta ), sin( theta ) ) * ( r * texel );
        float4 s = tex2Dlod( sDepthMapSampler, float4( IN.UV + offset, 0.0, 0.0 ) );
        float d = DecodeDepth( s.rgb );
        float w = saturate( 1.0 - abs( d - baseDepth ) / depthEps );
        sum += s.a * w;
        weightSum += w;
    }

    float blurred = sum / max( weightSum, 1e-4 );
    return float4( blurred, blurred, blurred, blurred );
}

technique Translucent {
    pass Draw {
        VertexShader = compile vs_3_0 Blur_VS();
        PixelShader  = compile ps_3_0 Blur_PS();
    }
}
