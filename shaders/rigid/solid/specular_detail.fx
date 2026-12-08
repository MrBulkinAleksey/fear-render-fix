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
DECLARE_DESCRIPTION( "PBR specular material with detail normal and specular maps." );

MIPARAM_SURFACEFLAGS;
MIPARAM_FLOAT( fMaxSpecularPower, 64, "Maximum specular power" );
MIPARAM_TEXTURE( tDiffuseMap,  0, 0, "", true,  "Diffuse map" );
MIPARAM_TEXTURE( tEmissiveMap, 0, 1, "tex/flat_black_noAlpha.dds", false, "Emissive map" );
MIPARAM_TEXTURE( tSpecularMap, 0, 2, "", false, "Specular map" );
MIPARAM_TEXTURE( tNormalMap,   0, 3, "", false, "Normal map" );
MIPARAM_FLOAT( fBrightness, 0, "Diffuse brightness" );
MIPARAM_FLOAT( fContrast,   0, "Diffuse contrast" );
MIPARAM_TEXTURE( tSpecularMapDetail, 0, 4, "fx-xp/Noise/DropletNoise_S.dds", false, "Detail specular map" );
MIPARAM_TEXTURE( tNormalMapDetail,   0, 5, "fx-xp/Noise/DropletNoise_N.dds", false, "Detail normal map" );
MIPARAM_FLOAT( fDetailTiling,        16.0, "Detail tiling scale" );
MIPARAM_FLOAT( fDetailDepth,         1.0,  "Detail normal depth" );
MIPARAM_FLOAT( fSpecularBaseBlend,   0.5,  "Base specular blend" );
MIPARAM_FLOAT( fSpecularDetailBlend, 0.5,  "Detail specular blend" );

SAMPLER_WRAP_SRGB(   sDiffuseMapSampler,        tDiffuseMap );
SAMPLER_WRAP_SRGB(   sEmissiveMapSampler,       tEmissiveMap );
SAMPLER_WRAP(        sSpecularMapSampler,       tSpecularMap );
SAMPLER_WRAP_LINEAR( sNormalMapSampler,         tNormalMap );
SAMPLER_WRAP(        sSpecularMapDetailSampler, tSpecularMapDetail );
SAMPLER_WRAP_LINEAR( sNormalMapDetailSampler,   tNormalMapDetail );

#define MAT_DETAIL
#include "..\..\sdk\standard_material.fxh"
