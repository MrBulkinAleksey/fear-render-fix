#ifndef FEAR_SDK_BASEDEFS_FXH
#define FEAR_SDK_BASEDEFS_FXH

// F.E.A.R. passes row-major matrices in effect constants.
#pragma pack_matrix( row_major )

struct PSOutput {
    float4 Color : COLOR;
};

// Material metadata macros expected by the engine's effect loader.
#define DECLARE_VERTEX_FORMAT( VertFormat ) VertFormat MaterialVertexDef
#define DECLARE_PARENT_MATERIAL( Level, Parent ) string ParentMaterial0 = Parent
#define DECLARE_DESCRIPTION( DescStr ) string Description = DescStr
#define DECLARE_DOCUMENATION( DocStr ) string DocumentationLink = DescStr

// Material instance parameter annotations read by the engine.
#define MIPARAM_TEXTURE( Name, MappingNum, TextureLayerNum, Def, Preview, Desc ) \
    texture Name < bool InstanceParam = true; int Mapping = MappingNum; int TextureLayer = TextureLayerNum; string Default = Def; bool PreviewTexture = Preview; string Description = Desc; >

#define MIPARAM_INT( Name, Def, Desc ) \
    int Name < bool InstanceParam = true; int Default = Def; string Description = Desc; > = Def

#define MIPARAM_BOOL( Name, Def, Desc ) \
    bool Name < bool InstanceParam = true; bool Default = Def; string Description = Desc; > = Def

#define MIPARAM_FLOAT( Name, Def, Desc ) \
    float Name < bool InstanceParam = true; float Default = Def; string Description = Desc; > = Def

#define MIPARAM_VECTOR( Name, DefX, DefY, DefZ, Desc ) \
    float3 Name < bool InstanceParam = true; float3 Default = { DefX, DefY, DefZ }; string Description = Desc; > = float3( DefX, DefY, DefZ )

#define MIPARAM_VECTOR4( Name, DefX, DefY, DefZ, DefW, Desc ) \
    float4 Name < bool InstanceParam = true; float4 Default = { DefX, DefY, DefZ, DefW }; string Description = Desc; > = float4( DefX, DefY, DefZ, DefW )

#define MIPARAM_MATRIX4X4( Name, Desc ) \
    float4x4 Name < bool InstanceParam = true; string Description = Desc; >

#define MIPARAM_SURFACEFLAGS \
    int   SurfaceFlags  < bool InstanceParam = true; bool UseAtRuntime = false; int Default = 0;   string Description = "Surface flags"; > = 0; \
    float DefaultWidth  < bool InstanceParam = true; bool UseAtRuntime = false; int Default = 100; string Description = "Default horizontal scale"; > = 100; \
    float DefaultHeight < bool InstanceParam = true; bool UseAtRuntime = false; int Default = 100; string Description = "Default vertical scale"; > = 100;

// Sampler helpers: anisotropic filtering for material maps, linear/point for utility maps.
#define SAMPLER_WRAP( SamplerName, TextureName ) \
sampler SamplerName = sampler_state { \
    texture = <TextureName>; \
    AddressU = Wrap; \
    AddressV = Wrap; \
    MinFilter = Anisotropic; \
    MagFilter = Linear; \
    MipFilter = Linear; \
    MaxAnisotropy = 16; \
}

#define SAMPLER_WRAP_SRGB( SamplerName, TextureName ) \
sampler SamplerName = sampler_state { \
    texture = <TextureName>; \
    AddressU = Wrap; \
    AddressV = Wrap; \
    MinFilter = Anisotropic; \
    MagFilter = Linear; \
    MipFilter = Linear; \
    MaxAnisotropy = 16; \
    SRGBTexture = true; \
}

#define SAMPLER_WRAP_LINEAR( SamplerName, TextureName ) \
sampler SamplerName = sampler_state { \
    texture = <TextureName>; \
    AddressU = Wrap; \
    AddressV = Wrap; \
    MinFilter = Anisotropic; \
    MagFilter = Linear; \
    MipFilter = Linear; \
    MaxAnisotropy = 16; \
}

#define SAMPLER_WRAP_POINT( SamplerName, TextureName ) \
sampler SamplerName = sampler_state { \
    texture = <TextureName>; \
    AddressU = Wrap; \
    AddressV = Wrap; \
    MinFilter = Point; \
    MagFilter = Point; \
    MipFilter = Point; \
}

#define SAMPLER_WRAP_NOMIP_SRGB( SamplerName, TextureName ) \
sampler SamplerName = sampler_state { \
    texture = <TextureName>; \
    AddressU = Wrap; \
    AddressV = Wrap; \
    MinFilter = Linear; \
    MagFilter = Linear; \
    MipFilter = None; \
    SRGBTexture = true; \
}

#define SAMPLER_CLAMP( SamplerName, TextureName ) \
sampler SamplerName = sampler_state { \
    texture = <TextureName>; \
    AddressU = Clamp; \
    AddressV = Clamp; \
    MinFilter = Linear; \
    MagFilter = Linear; \
    MipFilter = Linear; \
}

#define SAMPLER_CLAMP_LINEAR_NOMIP( SamplerName, TextureName ) \
sampler SamplerName = sampler_state { \
    texture = <TextureName>; \
    AddressU = Clamp; \
    AddressV = Clamp; \
    MinFilter = Linear; \
    MagFilter = Linear; \
    MipFilter = None; \
}

#define SAMPLER_CLAMP_NOMIP_SRGB( SamplerName, TextureName ) \
sampler SamplerName = sampler_state { \
    texture = <TextureName>; \
    AddressU = Clamp; \
    AddressV = Clamp; \
    MinFilter = Linear; \
    MagFilter = Linear; \
    MipFilter = None; \
    SRGBTexture = true; \
}

#define SAMPLER_CLAMP_POINT( SamplerName, TextureName ) \
sampler SamplerName = sampler_state { \
    texture = <TextureName>; \
    AddressU = Clamp; \
    AddressV = Clamp; \
    MinFilter = Point; \
    MagFilter = Point; \
    MipFilter = Point; \
}

#define SAMPLER_CLAMP_POINT_NOMIP( SamplerName, TextureName ) \
sampler SamplerName = sampler_state { \
    texture = <TextureName>; \
    AddressU = Clamp; \
    AddressV = Clamp; \
    MinFilter = Point; \
    MagFilter = Point; \
    MipFilter = None; \
}

#define SAMPLER_CLAMP_POINT_NOMIP_BORDER( SamplerName, TextureName, BColor ) \
sampler SamplerName = sampler_state { \
    texture = <TextureName>; \
    BorderColor = BColor; \
    AddressU = Border; \
    AddressV = Border; \
    MinFilter = Point; \
    MagFilter = Point; \
    MipFilter = None; \
}

float  ColorToUnitVector( float  v ) { return v * 2.0 - 1.0; }
float2 ColorToUnitVector( float2 v ) { return v * 2.0 - 1.0; }
float3 ColorToUnitVector( float3 v ) { return v * 2.0 - 1.0; }
float4 ColorToUnitVector( float4 v ) { return v * 2.0 - 1.0; }

float  UnitVectorToColor( float  v ) { return v * 0.5 + 0.5; }
float2 UnitVectorToColor( float2 v ) { return v * 0.5 + 0.5; }
float3 UnitVectorToColor( float3 v ) { return v * 0.5 + 0.5; }
float4 UnitVectorToColor( float4 v ) { return v * 0.5 + 0.5; }

float3x3 GetInverseTangentSpace( float3 vTangent, float3 vBinormal, float3 vNormal ) {
    float3x3 m;
    m[0] = vTangent;
    m[1] = vBinormal;
    m[2] = vNormal;
    return m;
}

#endif
