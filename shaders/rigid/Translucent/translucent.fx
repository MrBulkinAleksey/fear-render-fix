#include "..\..\sdk\basedefs.fxh"
#include "..\..\sdk\transforms.fxh"
#include "..\..\sdk\screencoords.fxh"
#include "..\..\sdk\depthencode.fxh"
#include "..\..\sdk\lights.fxh"

struct MaterialVertex {
    float3 Position : POSITION;
    float2 TexCoord : TEXCOORD0;
    float4 Color    : COLOR0;
};

DECLARE_VERTEX_FORMAT( MaterialVertex );
DECLARE_DESCRIPTION( "Alpha-blended translucent material with soft particle depth fade." );

MIPARAM_SURFACEFLAGS;
MIPARAM_TEXTURE( tDiffuseMap, 0, 0, "", true, "Diffuse map" );
SAMPLER_WRAP_SRGB( sDiffuseMapSampler, tDiffuseMap );

struct VSOut {
    float4 P        : POSITION;
    float2 TC       : TEXCOORD0;
    float4 ScreenTC : TEXCOORD1;
    float4 Color    : COLOR0;
};

VSOut Translucent_VS( MaterialVertex IN ) {
    VSOut O;
    O.P        = TransformToClipSpace( IN.Position );
    O.TC       = IN.TexCoord;
    O.ScreenTC = GetScreenTexCoords( O.P );
    O.Color    = IN.Color;
    return O;
}

float4 Translucent_PS( VSOut IN ) : COLOR {
    float4 tex = tex2D( sDiffuseMapSampler, IN.TC );
    float3 vcol = DecodeSrgbApprox( IN.Color.rgb );
    float2 uv = IN.ScreenTC.xy / max( IN.ScreenTC.w, 1e-4 );
    float sceneZ = DecodeDepth( tex2Dlod( sDepthMapSampler, float4( uv, 0.0, 0.0 ) ).rgb );
    float softFade = saturate( ( sceneZ - IN.ScreenTC.z ) * ( 1.0 / 24.0 ) );
    // Keep sprites visible if depth buffer is empty/far.
    if ( sceneZ <= 0.01 ) softFade = 1.0;
    return float4( tex.rgb * vcol, tex.a * IN.Color.a * softFade );
}

technique Translucent {
    pass p0 {
        CullMode        = CCW;
        SrcBlend        = SrcAlpha;
        DestBlend       = InvSrcAlpha;
        VertexShader    = compile vs_3_0 Translucent_VS();
        PixelShader     = compile ps_3_0 Translucent_PS();
        SRGBWriteEnable = true;
    }
}
