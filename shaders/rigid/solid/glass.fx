#include "..\..\sdk\basedefs.fxh"
#include "..\..\sdk\skeletal.fxh"
#include "..\..\sdk\transforms.fxh"
#include "..\..\sdk\lighting.fxh"

struct MaterialVertex {
    float3 Position : POSITION;
    float3 Normal   : NORMAL;
    float3 Tangent  : TANGENT;
    float3 Binormal : BINORMAL;
    float2 TexCoord : TEXCOORD0;
    DECLARE_SKELETAL_WEIGHTS
};

DECLARE_VERTEX_FORMAT( MaterialVertex );
DECLARE_DESCRIPTION( "PBR translucent glass material." );

MIPARAM_SURFACEFLAGS;
MIPARAM_FLOAT( fMaxSpecularPower, 64, "Maximum specular power" );
MIPARAM_TEXTURE( tDiffuseMap,  0, 0, "", true,  "Diffuse map" );
MIPARAM_TEXTURE( tSpecularMap, 0, 1, "", false, "Specular map" );
MIPARAM_TEXTURE( tNormalMap,   0, 2, "", false, "Normal map" );

SAMPLER_WRAP_SRGB(   sDiffuseMapSampler,  tDiffuseMap );
SAMPLER_WRAP(        sSpecularMapSampler, tSpecularMap );
SAMPLER_WRAP_LINEAR( sNormalMapSampler,   tNormalMap );

#include "..\..\sdk\glass_material.fxh"
