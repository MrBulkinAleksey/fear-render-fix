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
DECLARE_DESCRIPTION( "Alpha-tested PBR hair material." );

MIPARAM_SURFACEFLAGS;
MIPARAM_FLOAT( fMaxSpecularPower, 64, "Maximum specular power" );
MIPARAM_TEXTURE( tDiffuseMap,    0, 0, "", true,  "Diffuse map" );
MIPARAM_TEXTURE( tEmissiveMap,   0, 1, "", false, "Emissive map" );
MIPARAM_TEXTURE( tSpecularMap,   0, 2, "", false, "Specular map" );
MIPARAM_TEXTURE( tNormalMap,     0, 3, "", false, "Normal map" );
MIPARAM_TEXTURE( tAnisotropyMap, 0, 4, "", false, "Anisotropy map" );

SAMPLER_WRAP_SRGB(   sDiffuseMapSampler,    tDiffuseMap );
SAMPLER_WRAP_SRGB(   sEmissiveMapSampler,   tEmissiveMap );
SAMPLER_WRAP(        sSpecularMapSampler,   tSpecularMap );
SAMPLER_WRAP_LINEAR( sNormalMapSampler,     tNormalMap );
SAMPLER_WRAP(        sAnisotropyMapSampler, tAnisotropyMap );

#define MAT_ALPHATEST
#include "..\..\sdk\standard_material.fxh"
