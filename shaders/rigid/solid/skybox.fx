#include "..\..\sdk\basedefs.fxh"
#include "..\..\sdk\skeletal.fxh"
#include "..\..\sdk\transforms.fxh"
#include "..\..\sdk\lights.fxh"

shared float4 vObjectColor;

struct MaterialVertex {
    float3 Position : POSITION;
    float3 Normal   : NORMAL;
    float2 TexCoord : TEXCOORD0;
    DECLARE_SKELETAL_WEIGHTS
};

DECLARE_VERTEX_FORMAT( MaterialVertex );
DECLARE_DESCRIPTION( "Cubemap skybox material." );

MIPARAM_SURFACEFLAGS;
MIPARAM_TEXTURE( tDiffuseMap, 0, 0, "", true, "Skybox cubemap texture" );
MIPARAM_VECTOR( vTintColor, 1.0f, 1.0f, 1.0f, "Skybox tint color" );
// Distinct sampler name lets the plugin recognize our skybox shader without hardcoded bytecode hashes.
SAMPLER_WRAP_SRGB( sSkyboxMapSampler, tDiffuseMap );

struct PSData_Skybox {
    float4 P     : POSITION;
    float3 TC    : TEXCOORD0;
    float3 cTint : COLOR0;
    float3 cObj  : COLOR1;
};

PSData_Skybox Skybox_VS( MaterialVertex IN ) {
    PSData_Skybox O;
    O.P     = TransformToClipSpace( SKIN_POINT( IN.Position, IN ) );
    O.TC    = -IN.Normal;
    O.cTint = DecodeSrgbApprox( vTintColor.rgb );
    O.cObj  = DecodeSrgbApprox( vObjectColor.rgb );
    return O;
}

float4 Skybox_PS( PSData_Skybox IN ) : COLOR {
    float3 col = texCUBE( sSkyboxMapSampler, IN.TC ).rgb * IN.cTint * IN.cObj;
    return float4( col, 1.0 );
}

technique Ambient {
    pass Draw {
        AlphaTestEnable = False;
        SrcBlend        = One;
        DestBlend       = Zero;
        VertexShader    = compile vs_3_0 Skybox_VS();
        PixelShader     = compile ps_3_0 Skybox_PS();
        SRGBWriteEnable = true;
    }
}
