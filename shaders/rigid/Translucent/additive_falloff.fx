#include "..\..\sdk\basedefs.fxh"
#include "..\..\sdk\skeletal.fxh"
#include "..\..\sdk\transforms.fxh"
#include "..\..\sdk\lights.fxh"

shared float4 vObjectColor;

struct MaterialVertex {
    float3 Position : POSITION;
    float2 TexCoord : TEXCOORD0;
    float3 Normal   : NORMAL;
    DECLARE_SKELETAL_WEIGHTS
};

DECLARE_VERTEX_FORMAT( MaterialVertex );
DECLARE_DESCRIPTION( "Additive glow material with view-angle falloff." );

MIPARAM_SURFACEFLAGS;
MIPARAM_TEXTURE( tDiffuseMap, 0, 0, "", true, "Diffuse glow map" );
SAMPLER_WRAP_SRGB( sDiffuseMapSampler, tDiffuseMap );

struct PSData_Falloff {
    float4 P  : POSITION;
    float2 TC : TEXCOORD0;
    float3 V  : TEXCOORD1;
    float3 N  : TEXCOORD2;
    float4 C  : TEXCOORD3;
};

PSData_Falloff Translucent_VS( MaterialVertex IN ) {
    PSData_Falloff O;
    float3 P = SKIN_POINT( IN.Position, IN );
    O.P  = TransformToClipSpace( P );
    O.TC = IN.TexCoord;
    O.V  = vObjectSpaceEyePos - P;
    O.N  = SKIN_VECTOR( IN.Normal, IN );
    O.C  = float4( DecodeSrgbApprox( vObjectColor.rgb ), vObjectColor.a );
    return O;
}

float4 Translucent_PS( PSData_Falloff IN ) : COLOR {
    float4 diff = tex2D( sDiffuseMapSampler, IN.TC );
    float falloff = abs( dot( normalize( IN.V ), normalize( IN.N ) ) );
    float alpha = diff.a * IN.C.a * falloff;
    return float4( diff.rgb * IN.C.rgb * alpha, alpha );
}

technique Translucent {
    pass Draw {
        AlphaBlendEnable = True;
        SrcBlend         = One;
        DestBlend        = One;
        ZWriteEnable     = False;
        VertexShader     = compile vs_3_0 Translucent_VS();
        PixelShader      = compile ps_3_0 Translucent_PS();
        SRGBWriteEnable  = true;
    }
}
