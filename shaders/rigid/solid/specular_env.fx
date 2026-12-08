#include "..\..\sdk\basedefs.fxh"
#include "..\..\sdk\skeletal.fxh"
#include "..\..\sdk\transforms.fxh"
#include "..\..\sdk\lighting.fxh"
#include "..\..\sdk\depthencode.fxh"

struct MaterialVertex {
    float3 Position : POSITION;
    float3 Normal   : NORMAL;
    float3 Tangent  : TANGENT;
    float3 Binormal : BINORMAL;
    float2 TexCoord : TEXCOORD0;
    DECLARE_SKELETAL_WEIGHTS
};

DECLARE_VERTEX_FORMAT( MaterialVertex );
DECLARE_DESCRIPTION( "PBR specular material with environment map fallback." );

MIPARAM_SURFACEFLAGS;
MIPARAM_FLOAT( fMaxSpecularPower, 64, "Maximum specular power" );
MIPARAM_TEXTURE( tDiffuseMap,         0, 0, "", true,  "Diffuse map" );
MIPARAM_TEXTURE( tEmissiveMap,        0, 1, "", false, "Emissive map" );
MIPARAM_TEXTURE( tSpecularMap,        0, 2, "", false, "Specular map" );
MIPARAM_TEXTURE( tNormalMap,          0, 3, "", false, "Normal map" );
MIPARAM_TEXTURE( tEnvironmentMap,     0, 4, "", false, "Cubic environment map" );
MIPARAM_TEXTURE( tEnvironmentMapMask, 0, 5, "", false, "Environment map mask" );

SAMPLER_WRAP_SRGB(   sDiffuseMapSampler,         tDiffuseMap );
SAMPLER_WRAP_SRGB(   sEmissiveMapSampler,        tEmissiveMap );
SAMPLER_WRAP(        sSpecularMapSampler,        tSpecularMap );
SAMPLER_WRAP_LINEAR( sNormalMapSampler,          tNormalMap );
SAMPLER_WRAP_SRGB(   sEnvironmentMapSampler,     tEnvironmentMap );
SAMPLER_WRAP_SRGB(   sEnvironmentMapMaskSampler, tEnvironmentMapMask );

#define MAT_ENV
#include "..\..\sdk\standard_material.fxh"
