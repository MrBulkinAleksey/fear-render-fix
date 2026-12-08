#include "..\..\sdk\basedefs.fxh"
#include "..\..\sdk\skeletal.fxh"
#include "..\..\sdk\transforms.fxh"
#include "..\..\sdk\lights.fxh"
#include "..\..\sdk\clipmap.fxh"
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
DECLARE_DESCRIPTION( "Two-tone iridescent metallic paint material." );

MIPARAM_SURFACEFLAGS;
MIPARAM_FLOAT( fMaxSpecularPower, 64, "Maximum specular power." );
MIPARAM_TEXTURE( tDiffuseMap,  0, 0, "", true,  "Diffuse map (alpha masks two-tone paint)" );
MIPARAM_TEXTURE( tEmissiveMap, 0, 1, "", false, "Emissive map" );
MIPARAM_TEXTURE( tSpecularMap, 0, 2, "", false, "Specular map" );
MIPARAM_TEXTURE( tNormalMap,   0, 3, "", false, "Normal map" );
MIPARAM_VECTOR( vBaseColor,   0.0, 0.0, 0.1,  "Base paint colour" );
MIPARAM_VECTOR( vPaintColor0, 0.0, 0.0, 0.1,  "Top grazing paint layer" );
MIPARAM_VECTOR( vPaintColor1, 0.0, 0.15, 0.1, "Middle paint layer" );
MIPARAM_VECTOR( vPaintColor2, 0.0, 0.3, 0.1,  "Bottom head-on paint layer" );

SAMPLER_WRAP_SRGB(   sDiffuseMapSampler,  tDiffuseMap );
SAMPLER_WRAP_SRGB(   sEmissiveMapSampler, tEmissiveMap );
SAMPLER_WRAP(        sSpecularMapSampler, tSpecularMap );
SAMPLER_WRAP_LINEAR( sNormalMapSampler,   tNormalMap );

float3 EvaluateTwoToneAlbedo( float4 diffTex, float3 wsN, float3 wsV ) {
    float ndotv = saturate( dot( wsN, wsV ) );
    float t1 = ndotv * ndotv;
    float t2 = t1 * t1;
    float3 base = DecodeSrgbApprox( saturate( vBaseColor.rgb ) );
    float3 c0   = DecodeSrgbApprox( saturate( vPaintColor0.rgb ) );
    float3 c1   = DecodeSrgbApprox( saturate( vPaintColor1.rgb ) );
    float3 c2   = DecodeSrgbApprox( saturate( vPaintColor2.rgb ) );
    float3 paint = base + c0 * ( 1.0 - ndotv ) + c1 * t1 + c2 * t2;
    return lerp( diffTex.rgb, paint, diffTex.a );
}

float3 GetPosition( MaterialVertex v ) { return SKIN_POINT( v.Position, v ); }

void GetWorldTBN( MaterialVertex v, out float3 wsT, out float3 wsB, out float3 wsN ) {
    float3x3 o2w = (float3x3)mObjectToWorld;
    wsT = mul( o2w, SKIN_VECTOR( v.Tangent,  v ) );
    wsB = mul( o2w, SKIN_VECTOR( v.Binormal, v ) );
    wsN = mul( o2w, SKIN_VECTOR( v.Normal,   v ) );
}

// Ambient (native G-buffer MRT)
struct PSData_Ambient {
    float4 P   : POSITION;
    float2 TC  : TEXCOORD0;
    float3 T   : TEXCOORD1;
    float3 B   : TEXCOORD2;
    float3 N   : TEXCOORD3;
    float3 wsV : TEXCOORD4;
};

PSData_Ambient Ambient_VS( MaterialVertex IN ) {
    PSData_Ambient O;
    float3 P = GetPosition( IN );
    O.P   = TransformToClipSpace( P );
    O.TC  = IN.TexCoord;
    GetWorldTBN( IN, O.T, O.B, O.N );
    O.wsV = mul( (float3x3)mObjectToWorld, vObjectSpaceEyePos - P );
    return O;
}

AmbientMRT Ambient_PS( PSData_Ambient IN ) {
    float4 diffTex  = tex2D( sDiffuseMapSampler, IN.TC );
    float3 emissive = tex2D( sEmissiveMapSampler, IN.TC ).rgb;
    float4 specTex  = SanitizeSpecular( tex2D( sSpecularMapSampler, IN.TC ) );
    float3 wsN      = SampleWorldNormal( sNormalMapSampler, IN.TC, IN.T, IN.B, IN.N );
    float3 wsV      = normalize( IN.wsV );
    float3 albedo   = EvaluateTwoToneAlbedo( diffTex, wsN, wsV );
    return MakeAmbientMRT( albedo, emissive, wsN, specTex );
}

technique Ambient {
    pass Draw {
        VertexShader    = compile vs_3_0 Ambient_VS();
        PixelShader     = compile ps_3_0 Ambient_PS();
        SRGBWriteEnable = true;
    }
}

// PointFill
struct PSData_PointFill {
    float4 P  : POSITION;
    float2 TC : TEXCOORD0;
    float4 T  : TEXCOORD1;
    float4 B  : TEXCOORD2;
    float4 N  : TEXCOORD3;
    float3 L0 : TEXCOORD4;
    float3 L1 : TEXCOORD5;
    float3 L2 : TEXCOORD6;
};

PSData_PointFill PointFill_VS( MaterialVertex IN ) {
    PSData_PointFill O;
    float3 P = GetPosition( IN );
    O.P  = TransformToClipSpace( P );
    O.TC = IN.TexCoord;
    float3 wsT, wsB, wsN;
    GetWorldTBN( IN, wsT, wsB, wsN );
    float3 wsV = mul( (float3x3)mObjectToWorld, vObjectSpaceEyePos - P );
    O.T  = float4( wsT, wsV.x );
    O.B  = float4( wsB, wsV.y );
    O.N  = float4( wsN, wsV.z );
    O.L0 = mul( (float3x3)mObjectToWorld, vObjectSpaceFillLightPos[0] - P );
    O.L1 = mul( (float3x3)mObjectToWorld, vObjectSpaceFillLightPos[1] - P );
    O.L2 = mul( (float3x3)mObjectToWorld, vObjectSpaceFillLightPos[2] - P );
    return O;
}

float4 PointFill_PS( PSData_PointFill IN ) : COLOR {
    float4 diffTex = tex2D( sDiffuseMapSampler, IN.TC );
    float4 specTex = SanitizeSpecular( tex2D( sSpecularMapSampler, IN.TC ) );
    float3 wsN     = SampleWorldNormal( sNormalMapSampler, IN.TC, IN.T.xyz, IN.B.xyz, IN.N.xyz );
    float3 wsV     = normalize( float3( IN.T.w, IN.B.w, IN.N.w ) );
    float3 albedo  = EvaluateTwoToneAlbedo( diffTex, wsN, wsV );
    return float4( EvaluatePointFillLight( wsN, wsV, IN.L0, IN.L1, IN.L2, albedo, specTex ), 1.0 );
}

technique PointFill {
    pass Draw {
        VertexShader    = compile vs_3_0 PointFill_VS();
        PixelShader     = compile ps_3_0 PointFill_PS();
        SRGBWriteEnable = true;
    }
}

// Point
struct PSData_Point {
    float4 P   : POSITION;
    float2 TC  : TEXCOORD0;
    float3 wsL : TEXCOORD1;
    float3 T   : TEXCOORD2;
    float3 B   : TEXCOORD3;
    float3 N   : TEXCOORD4;
    float3 wsV : TEXCOORD5;
};

PSData_Point Point_VS( MaterialVertex IN ) {
    PSData_Point O;
    float3 P = GetPosition( IN );
    O.P   = TransformToClipSpace( P );
    O.TC  = IN.TexCoord;
    O.wsL = mul( (float3x3)mObjectToWorld, vObjectSpaceLightPos - P );
    GetWorldTBN( IN, O.T, O.B, O.N );
    O.wsV = mul( (float3x3)mObjectToWorld, vObjectSpaceEyePos - P );
    return O;
}

float4 Point_PS( PSData_Point IN ) : COLOR {
    float4 diffTex = tex2D( sDiffuseMapSampler, IN.TC );
    float4 specTex = SanitizeSpecular( tex2D( sSpecularMapSampler, IN.TC ) );
    float3 wsN     = SampleWorldNormal( sNormalMapSampler, IN.TC, IN.T, IN.B, IN.N );
    float3 V       = normalize( IN.wsV );
    float3 L       = normalize( IN.wsL );
    float3 albedo  = EvaluateTwoToneAlbedo( diffTex, wsN, V );
    float3 light   = GetLinearLightColor( vObjectLightColor.rgb, albedo ) * GetPunctualAttenuation( IN.wsL );
    return float4( EvaluateDirectLight( wsN, V, L, light, albedo, specTex, fMaxSpecularPower ), 1.0 );
}

technique Point {
    pass Draw {
        VertexShader    = compile vs_3_0 Point_VS();
        PixelShader     = compile ps_3_0 Point_PS();
        SRGBWriteEnable = true;
    }
}

// CubeProjector
struct PSData_Cube {
    float4 P   : POSITION;
    float2 TC  : TEXCOORD0;
    float3 wsL : TEXCOORD1;
    float4 T   : TEXCOORD2;
    float4 B   : TEXCOORD3;
    float4 N   : TEXCOORD4;
    float3 LTC : TEXCOORD5;
};

PSData_Cube Cube_VS( MaterialVertex IN ) {
    PSData_Cube O;
    float3 P = GetPosition( IN );
    O.P   = TransformToClipSpace( P );
    O.TC  = IN.TexCoord;
    O.wsL = mul( (float3x3)mObjectToWorld, vObjectSpaceLightPos - P );
    float3 wsT, wsB, wsN;
    GetWorldTBN( IN, wsT, wsB, wsN );
    float3 wsV = mul( (float3x3)mObjectToWorld, vObjectSpaceEyePos - P );
    O.T   = float4( wsT, wsV.x );
    O.B   = float4( wsB, wsV.y );
    O.N   = float4( wsN, wsV.z );
    O.LTC = GetCubeProjectorTexCoord( P );
    return O;
}

float4 Cube_PS( PSData_Cube IN ) : COLOR {
    float4 diffTex = tex2D( sDiffuseMapSampler, IN.TC );
    float4 specTex = SanitizeSpecular( tex2D( sSpecularMapSampler, IN.TC ) );
    float3 wsN     = SampleWorldNormal( sNormalMapSampler, IN.TC, IN.T.xyz, IN.B.xyz, IN.N.xyz );
    float3 V       = normalize( float3( IN.T.w, IN.B.w, IN.N.w ) );
    float3 L       = normalize( IN.wsL );
    float3 albedo  = EvaluateTwoToneAlbedo( diffTex, wsN, V );
    float3 light   = GetCubeProjLightColor( IN.LTC, IN.wsL );
    return float4( EvaluateDirectLight( wsN, V, L, light, albedo, specTex, fMaxSpecularPower ), 1.0 );
}

technique CubeProjector {
    pass Draw {
        VertexShader    = compile vs_3_0 Cube_VS();
        PixelShader     = compile ps_3_0 Cube_PS();
        SRGBWriteEnable = true;
    }
}

// SpotProjector
struct PSData_Spot {
    float4 P   : POSITION;
    float4 TC  : TEXCOORD0;
    float3 wsL : TEXCOORD1;
    float4 T   : TEXCOORD2;
    float4 B   : TEXCOORD3;
    float4 N   : TEXCOORD4;
    float4 LTC : TEXCOORD5;
};

PSData_Spot Spot_VS( MaterialVertex IN ) {
    PSData_Spot O;
    float3 P = GetPosition( IN );
    O.P   = TransformToClipSpace( P );
    O.TC  = float4( IN.TexCoord, GetSpotProjectorClipInterpolants( P ) );
    O.wsL = mul( (float3x3)mObjectToWorld, vObjectSpaceLightPos - P );
    float3 wsT, wsB, wsN;
    GetWorldTBN( IN, wsT, wsB, wsN );
    float3 wsV = mul( (float3x3)mObjectToWorld, vObjectSpaceEyePos - P );
    O.T   = float4( wsT, wsV.x );
    O.B   = float4( wsB, wsV.y );
    O.N   = float4( wsN, wsV.z );
    O.LTC = GetSpotProjectorTexCoord( P );
    return O;
}

float4 Spot_PS( PSData_Spot IN ) : COLOR {
    float4 diffTex = tex2D( sDiffuseMapSampler, IN.TC.xy );
    float4 specTex = SanitizeSpecular( tex2D( sSpecularMapSampler, IN.TC.xy ) );
    float3 wsN     = SampleWorldNormal( sNormalMapSampler, IN.TC.xy, IN.T.xyz, IN.B.xyz, IN.N.xyz );
    float3 V       = normalize( float3( IN.T.w, IN.B.w, IN.N.w ) );
    float3 L       = normalize( IN.wsL );
    float3 albedo  = EvaluateTwoToneAlbedo( diffTex, wsN, V );
    float3 light   = GetSpotProjLightColor( IN.LTC, IN.wsL ) * GetSpotProjectorClipResult( IN.TC.zw, IN.LTC );
    return float4( EvaluateDirectLight( wsN, V, L, light, albedo, specTex, fMaxSpecularPower ), 1.0 );
}

technique SpotProjector {
    pass Draw {
        VertexShader    = compile vs_3_0 Spot_VS();
        PixelShader     = compile ps_3_0 Spot_PS();
        SRGBWriteEnable = true;
    }
}

// Directional
struct PSData_Dir {
    float4 P   : POSITION;
    float2 TC  : TEXCOORD0;
    float3 wsL : TEXCOORD1;
    float4 T   : TEXCOORD2;
    float4 B   : TEXCOORD3;
    float4 N   : TEXCOORD4;
    float3 LTC : TEXCOORD5;
};

PSData_Dir Dir_VS( MaterialVertex IN ) {
    PSData_Dir O;
    float3 P = GetPosition( IN );
    O.P   = TransformToClipSpace( P );
    O.TC  = IN.TexCoord;
    O.wsL = mul( (float3x3)mObjectToWorld, -vDirectional_Dir );
    float3 wsT, wsB, wsN;
    GetWorldTBN( IN, wsT, wsB, wsN );
    float3 wsV = mul( (float3x3)mObjectToWorld, vObjectSpaceEyePos - P );
    O.T   = float4( wsT, wsV.x );
    O.B   = float4( wsB, wsV.y );
    O.N   = float4( wsN, wsV.z );
    O.LTC = mul( mDirectional_ObjectToTex, float4( P, 1.0 ) ).xyz;
    return O;
}

float4 Dir_PS( PSData_Dir IN ) : COLOR {
    float4 diffTex = tex2D( sDiffuseMapSampler, IN.TC );
    float4 specTex = SanitizeSpecular( tex2D( sSpecularMapSampler, IN.TC ) );
    float3 wsN     = SampleWorldNormal( sNormalMapSampler, IN.TC, IN.T.xyz, IN.B.xyz, IN.N.xyz );
    float3 V       = normalize( float3( IN.T.w, IN.B.w, IN.N.w ) );
    float3 L       = normalize( IN.wsL );
    float3 albedo  = EvaluateTwoToneAlbedo( diffTex, wsN, V );
    float3 light   = GetDirectionalLightColor( IN.LTC );
    return float4( EvaluateDirectLight( wsN, V, L, light, albedo, specTex, fMaxSpecularPower ), 1.0 );
}

technique Directional {
    pass Draw {
        VertexShader    = compile vs_3_0 Dir_VS();
        PixelShader     = compile ps_3_0 Dir_PS();
        SRGBWriteEnable = true;
    }
}

ENCODE_DEPTH_DEFAULT( MaterialVertex )
