// Shared template for standard opaque/alpha-tested F.E.A.R. materials.
// Each material .fx declares its MaterialVertex, MIPARAM_* parameters and samplers,
// defines optional feature flags (MAT_BUMP, MAT_ALPHATEST, MAT_NO_SPECULAR, MAT_DETAIL, MAT_ENV, MAT_SKIN),
// and includes this file.

#ifndef FEAR_SDK_STANDARD_MATERIAL_FXH
#define FEAR_SDK_STANDARD_MATERIAL_FXH

float3 GetPosition( MaterialVertex v ) {
    return SKIN_POINT( v.Position, v );
}

float3x3 GetObjToTan( MaterialVertex v ) {
    return GetInverseTangentSpace(
        SKIN_VECTOR( v.Tangent, v ),
        SKIN_VECTOR( v.Binormal, v ),
        SKIN_VECTOR( v.Normal, v ) );
}

void GetWorldTBN( MaterialVertex v, out float3 wsT, out float3 wsB, out float3 wsN ) {
    float3x3 objToWorld = (float3x3)mObjectToWorld;
    wsT = mul( objToWorld, SKIN_VECTOR( v.Tangent, v ) );
    wsB = mul( objToWorld, SKIN_VECTOR( v.Binormal, v ) );
    wsN = mul( objToWorld, SKIN_VECTOR( v.Normal, v ) );
}

float4 SampleMaterialDiffuse( float2 uv, float2 dx, float2 dy ) {
    #ifdef MAT_BUMP
        return tex2Dgrad( sDiffuseMapSampler, uv, dx, dy );
    #else
        return tex2D( sDiffuseMapSampler, uv );
    #endif
}

#ifdef MAT_ALPHATEST
    #define MAT_ALPHATEST_STATES \
        AlphaTestEnable = True; \
        AlphaFunc       = GreaterEqual; \
        AlphaRef        = 128;
    #define MAT_OUT_ALPHA( d ) ( (d).a )
#else
    #define MAT_ALPHATEST_STATES
    #define MAT_OUT_ALPHA( d ) ( 1.0 )
#endif

float3 SampleMaterialEmissive( float2 uv, float2 dx, float2 dy ) {
    #ifdef MAT_BUMP
        return tex2Dgrad( sEmissiveMapSampler, uv, dx, dy ).rgb;
    #else
        return tex2D( sEmissiveMapSampler, uv ).rgb;
    #endif
}

float4 SampleMaterialSpecular( float2 uv, float2 dx, float2 dy ) {
    #ifdef MAT_NO_SPECULAR
        return float4( 0.12, 0.12, 0.12, 0.10 );
    #elif defined( MAT_DETAIL )
        float4 baseSpec = SanitizeSpecular( tex2D( sSpecularMapSampler, uv ) );
        float4 detSpec  = tex2D( sSpecularMapDetailSampler, uv * fDetailTiling );
        return saturate( baseSpec * fSpecularBaseBlend + detSpec * fSpecularDetailBlend );
    #elif defined( MAT_BUMP )
        return SanitizeSpecular( tex2Dgrad( sSpecularMapSampler, uv, dx, dy ) );
    #else
        return SanitizeSpecular( tex2D( sSpecularMapSampler, uv ) );
    #endif
}

float3 SampleMaterialWorldNormal( float2 uv, float2 dx, float2 dy, float3 T, float3 B, float3 N ) {
    #ifdef MAT_DETAIL
        float3 n0 = ColorToUnitVector( tex2D( sNormalMapSampler, uv ).xyz );
        float3 nd = ( tex2D( sNormalMapDetailSampler, uv * fDetailTiling ).xyz - 0.5 ) * ( 2.0 * fDetailDepth );
        float3 tn = normalize( n0 + nd );
        return normalize( T * tn.x + B * tn.y + N * tn.z );
    #elif defined( MAT_BUMP )
        return SampleWorldNormalGrad( sNormalMapSampler, uv, dx, dy, T, B, N );
    #else
        return SampleWorldNormal( sNormalMapSampler, uv, T, B, N );
    #endif
}

// ============================================================================
// Ambient pass (writes native G-buffer MRT: COLOR0..COLOR3)
// ============================================================================
struct PSData_Ambient {
    float4 P   : POSITION;
    float2 TC  : TEXCOORD0;
    float3 T   : TEXCOORD1;
    float3 B   : TEXCOORD2;
    float3 N   : TEXCOORD3;
    float3 wsV : TEXCOORD4;
    #ifdef MAT_BUMP
        float4 tsV : TEXCOORD5; // xyz = tangent-space view, w = aspect.x
        float  ay  : TEXCOORD6; // aspect.y
    #endif
};

PSData_Ambient Ambient_VS( MaterialVertex IN ) {
    PSData_Ambient O = (PSData_Ambient)0;
    float3 P = GetPosition( IN );
    O.P  = TransformToClipSpace( P );
    O.TC = IN.TexCoord;
    GetWorldTBN( IN, O.T, O.B, O.N );
    O.wsV = mul( (float3x3)mObjectToWorld, vObjectSpaceEyePos - P );
    #ifdef MAT_BUMP
        float2 aspect = float2( DefaultHeight, DefaultWidth ) / max( DefaultWidth, DefaultHeight );
        O.tsV = float4( mul( GetObjToTan( IN ), vObjectSpaceEyePos - P ), aspect.x );
        O.ay  = aspect.y;
    #endif
    return O;
}

AmbientMRT Ambient_PS( PSData_Ambient IN ) {
    float2 uv = IN.TC;
    float2 dx = ddx( uv );
    float2 dy = ddy( uv );
    #ifdef MAT_BUMP
        uv += GetParallaxOffset( sNormalMapSampler, uv, IN.tsV.xyz, float2( IN.tsV.w, IN.ay ), fBumpScale, dx, dy );
    #endif
    float4 diffTex  = SampleMaterialDiffuse( uv, dx, dy );
    float3 albedo   = diffTex.rgb;
    float3 emissive = SampleMaterialEmissive( uv, dx, dy );
    float4 specTex  = SampleMaterialSpecular( uv, dx, dy );
    float3 wsN      = SampleMaterialWorldNormal( uv, dx, dy, IN.T, IN.B, IN.N );

    #ifdef MAT_ENV
        // Subtle cubemap fallback for environment-mapped materials (DXR reflections composite on top).
        float4 envMask = tex2D( sEnvironmentMapMaskSampler, uv );
        float3 V = normalize( IN.wsV );
        float3 R = reflect( -V, wsN );
        float3 envCol = texCUBE( sEnvironmentMapSampler, R ).rgb * envMask.rgb;
        float fresnel = pow( 1.0 - saturate( dot( wsN, V ) ), 4.0 );
        emissive += envCol * ( envMask.a * lerp( 0.08, 0.35, fresnel ) );
    #endif

    AmbientMRT mrt = MakeAmbientMRT( albedo, emissive, wsN, specTex );
    #ifdef MAT_ALPHATEST
        mrt.Color.a = diffTex.a;
    #endif
    return mrt;
}

technique Ambient {
    pass Draw {
        MAT_ALPHATEST_STATES
        VertexShader    = compile vs_3_0 Ambient_VS();
        PixelShader     = compile ps_3_0 Ambient_PS();
        SRGBWriteEnable = true;
    }
}

// ============================================================================
// PointFill pass (3 fill lights)
// ============================================================================
struct PSData_PointFill {
    float4 P  : POSITION;
    float2 TC : TEXCOORD0;
    float4 T  : TEXCOORD1; // xyz = T, w = wsV.x
    float4 B  : TEXCOORD2; // xyz = B, w = wsV.y
    float4 N  : TEXCOORD3; // xyz = N, w = wsV.z
    float3 L0 : TEXCOORD4;
    float3 L1 : TEXCOORD5;
    float3 L2 : TEXCOORD6;
    #ifdef MAT_BUMP
        float4 tsV : TEXCOORD7;
    #endif
};

PSData_PointFill PointFill_VS( MaterialVertex IN ) {
    PSData_PointFill O = (PSData_PointFill)0;
    float3 P = GetPosition( IN );
    O.P  = TransformToClipSpace( P );
    O.TC = IN.TexCoord;
    float3 T, B, N;
    GetWorldTBN( IN, T, B, N );
    float3x3 o2w = (float3x3)mObjectToWorld;
    float3 wsV = mul( o2w, vObjectSpaceEyePos - P );
    O.T  = float4( T, wsV.x );
    O.B  = float4( B, wsV.y );
    O.N  = float4( N, wsV.z );
    O.L0 = mul( o2w, vObjectSpaceFillLightPos[0] - P );
    O.L1 = mul( o2w, vObjectSpaceFillLightPos[1] - P );
    O.L2 = mul( o2w, vObjectSpaceFillLightPos[2] - P );
    #ifdef MAT_BUMP
        O.tsV = float4( mul( GetObjToTan( IN ), vObjectSpaceEyePos - P ),
                        DefaultHeight / max( DefaultWidth, DefaultHeight ) );
    #endif
    return O;
}

float4 PointFill_PS( PSData_PointFill IN ) : COLOR {
    float2 uv = IN.TC;
    float2 dx = ddx( uv );
    float2 dy = ddy( uv );
    #ifdef MAT_BUMP
        float2 aspect = float2( IN.tsV.w, DefaultWidth / max( DefaultWidth, DefaultHeight ) );
        uv += GetParallaxOffset( sNormalMapSampler, uv, IN.tsV.xyz, aspect, fBumpScale, dx, dy );
    #endif
    float4 diffTex = SampleMaterialDiffuse( uv, dx, dy );
    float3 albedo  = diffTex.rgb;
    float4 specTex = SampleMaterialSpecular( uv, dx, dy );
    float3 wsN     = SampleMaterialWorldNormal( uv, dx, dy, IN.T.xyz, IN.B.xyz, IN.N.xyz );
    float3 V       = normalize( float3( IN.T.w, IN.B.w, IN.N.w ) );
    #ifdef MAT_NO_SPECULAR
        float3 color = EvaluatePointFillLight( wsN, IN.L0, IN.L1, IN.L2, albedo );
    #else
        float3 color = EvaluatePointFillLight( wsN, V, IN.L0, IN.L1, IN.L2, albedo, specTex );
    #endif
    return float4( color, MAT_OUT_ALPHA( diffTex ) );
}

technique PointFill {
    pass Draw {
        MAT_ALPHATEST_STATES
        VertexShader    = compile vs_3_0 PointFill_VS();
        PixelShader     = compile ps_3_0 PointFill_PS();
        SRGBWriteEnable = true;
    }
}

// ============================================================================
// Point light pass
// ============================================================================
struct PSData_Point {
    float4 P   : POSITION;
    float2 TC  : TEXCOORD0;
    float3 T   : TEXCOORD1;
    float3 B   : TEXCOORD2;
    float3 N   : TEXCOORD3;
    float3 wsL : TEXCOORD4;
    float3 wsV : TEXCOORD5;
    #ifdef MAT_BUMP
        float4 tsV : TEXCOORD6; // xyz = tsV, w = aspect.x
        float4 tsL : TEXCOORD7; // xyz = tsL, w = aspect.y
    #endif
};

PSData_Point Point_VS( MaterialVertex IN ) {
    PSData_Point O = (PSData_Point)0;
    float3 P = GetPosition( IN );
    O.P  = TransformToClipSpace( P );
    O.TC = IN.TexCoord;
    GetWorldTBN( IN, O.T, O.B, O.N );
    float3x3 o2w = (float3x3)mObjectToWorld;
    O.wsL = mul( o2w, vObjectSpaceLightPos - P );
    O.wsV = mul( o2w, vObjectSpaceEyePos - P );
    #ifdef MAT_BUMP
        float3x3 o2t = GetObjToTan( IN );
        float2 aspect = float2( DefaultHeight, DefaultWidth ) / max( DefaultWidth, DefaultHeight );
        O.tsV = float4( mul( o2t, vObjectSpaceEyePos - P ), aspect.x );
        O.tsL = float4( mul( o2t, vObjectSpaceLightPos - P ), aspect.y );
    #endif
    return O;
}

float4 Point_PS( PSData_Point IN ) : COLOR {
    float2 uv = IN.TC;
    float2 dx = ddx( uv );
    float2 dy = ddy( uv );
    float reliefShadow = 1.0;
    #ifdef MAT_BUMP
        uv += GetParallaxOffset( sNormalMapSampler, uv, IN.tsV.xyz, float2( IN.tsV.w, IN.tsL.w ), fBumpScale, dx, dy );
        reliefShadow = GetReliefShadow( sNormalMapSampler, uv, IN.tsL.xyz, fBumpScale, dx, dy );
    #endif
    float4 diffTex = SampleMaterialDiffuse( uv, dx, dy );
    float3 albedo  = diffTex.rgb;
    float4 specTex = SampleMaterialSpecular( uv, dx, dy );
    float3 wsN     = SampleMaterialWorldNormal( uv, dx, dy, IN.T, IN.B, IN.N );
    float3 L       = normalize( IN.wsL );
    float3 V       = normalize( IN.wsV );
    float3 light   = GetLinearLightColor( vObjectLightColor.rgb, albedo ) * GetPunctualAttenuation( IN.wsL ) * reliefShadow;
    #ifdef MAT_NO_SPECULAR
        float3 color = EvaluateDirectDiffuse( wsN, L, light, albedo );
    #else
        float3 color = EvaluateDirectLight( wsN, V, L, light, albedo, specTex, fMaxSpecularPower );
    #endif
    return float4( color, MAT_OUT_ALPHA( diffTex ) );
}

technique Point {
    pass Draw {
        MAT_ALPHATEST_STATES
        VertexShader    = compile vs_3_0 Point_VS();
        PixelShader     = compile ps_3_0 Point_PS();
        SRGBWriteEnable = true;
    }
}

// ============================================================================
// CubeProjector light pass
// ============================================================================
struct PSData_Cube {
    float4 P    : POSITION;
    float2 TC   : TEXCOORD0;
    float4 T    : TEXCOORD1; // xyz = T, w = wsV.x
    float4 B    : TEXCOORD2; // xyz = B, w = wsV.y
    float4 N    : TEXCOORD3; // xyz = N, w = wsV.z
    float3 wsL  : TEXCOORD4;
    float3 LTC  : TEXCOORD5;
    #ifdef MAT_BUMP
        float4 tsV : TEXCOORD6;
        float4 tsL : TEXCOORD7;
    #endif
};

PSData_Cube CubeProjector_VS( MaterialVertex IN ) {
    PSData_Cube O = (PSData_Cube)0;
    float3 P = GetPosition( IN );
    O.P  = TransformToClipSpace( P );
    O.TC = IN.TexCoord;
    float3 T, B, N;
    GetWorldTBN( IN, T, B, N );
    float3x3 o2w = (float3x3)mObjectToWorld;
    float3 wsV = mul( o2w, vObjectSpaceEyePos - P );
    O.T = float4( T, wsV.x );
    O.B = float4( B, wsV.y );
    O.N = float4( N, wsV.z );
    O.wsL = mul( o2w, vObjectSpaceLightPos - P );
    O.LTC = GetCubeProjectorTexCoord( P );
    #ifdef MAT_BUMP
        float3x3 o2t = GetObjToTan( IN );
        float2 aspect = float2( DefaultHeight, DefaultWidth ) / max( DefaultWidth, DefaultHeight );
        O.tsV = float4( mul( o2t, vObjectSpaceEyePos - P ), aspect.x );
        O.tsL = float4( mul( o2t, vObjectSpaceLightPos - P ), aspect.y );
    #endif
    return O;
}

float4 CubeProjector_PS( PSData_Cube IN ) : COLOR {
    float2 uv = IN.TC;
    float2 dx = ddx( uv );
    float2 dy = ddy( uv );
    float reliefShadow = 1.0;
    #ifdef MAT_BUMP
        uv += GetParallaxOffset( sNormalMapSampler, uv, IN.tsV.xyz, float2( IN.tsV.w, IN.tsL.w ), fBumpScale, dx, dy );
        reliefShadow = GetReliefShadow( sNormalMapSampler, uv, IN.tsL.xyz, fBumpScale, dx, dy );
    #endif
    float4 diffTex = SampleMaterialDiffuse( uv, dx, dy );
    float3 albedo  = diffTex.rgb;
    float4 specTex = SampleMaterialSpecular( uv, dx, dy );
    float3 wsN     = SampleMaterialWorldNormal( uv, dx, dy, IN.T.xyz, IN.B.xyz, IN.N.xyz );
    float3 L       = normalize( IN.wsL );
    float3 V       = normalize( float3( IN.T.w, IN.B.w, IN.N.w ) );
    float3 light   = GetCubeProjLightColor( IN.LTC, IN.wsL ) * reliefShadow;
    #ifdef MAT_NO_SPECULAR
        float3 color = EvaluateDirectDiffuse( wsN, L, light, albedo );
    #else
        float3 color = EvaluateDirectLight( wsN, V, L, light, albedo, specTex, fMaxSpecularPower );
    #endif
    return float4( color, MAT_OUT_ALPHA( diffTex ) );
}

technique CubeProjector {
    pass Draw {
        MAT_ALPHATEST_STATES
        VertexShader    = compile vs_3_0 CubeProjector_VS();
        PixelShader     = compile ps_3_0 CubeProjector_PS();
        SRGBWriteEnable = true;
    }
}

// ============================================================================
// SpotProjector light pass
// ============================================================================
struct PSData_Spot {
    float4 P    : POSITION;
    float4 TC   : TEXCOORD0; // xy = uv, zw = clip interpolants
    float4 T    : TEXCOORD1; // xyz = T, w = wsV.x
    float4 B    : TEXCOORD2; // xyz = B, w = wsV.y
    float4 N    : TEXCOORD3; // xyz = N, w = wsV.z
    float3 wsL  : TEXCOORD4;
    float4 LTC  : TEXCOORD5;
    #ifdef MAT_BUMP
        float4 tsV : TEXCOORD6;
        float4 tsL : TEXCOORD7;
    #endif
};

PSData_Spot SpotProjector_VS( MaterialVertex IN ) {
    PSData_Spot O = (PSData_Spot)0;
    float3 P = GetPosition( IN );
    O.P = TransformToClipSpace( P );
    O.TC = float4( IN.TexCoord, GetSpotProjectorClipInterpolants( P ) );
    float3 T, B, N;
    GetWorldTBN( IN, T, B, N );
    float3x3 o2w = (float3x3)mObjectToWorld;
    float3 wsV = mul( o2w, vObjectSpaceEyePos - P );
    O.T = float4( T, wsV.x );
    O.B = float4( B, wsV.y );
    O.N = float4( N, wsV.z );
    O.wsL = mul( o2w, vObjectSpaceLightPos - P );
    O.LTC = GetSpotProjectorTexCoord( P );
    #ifdef MAT_BUMP
        float3x3 o2t = GetObjToTan( IN );
        float2 aspect = float2( DefaultHeight, DefaultWidth ) / max( DefaultWidth, DefaultHeight );
        O.tsV = float4( mul( o2t, vObjectSpaceEyePos - P ), aspect.x );
        O.tsL = float4( mul( o2t, vObjectSpaceLightPos - P ), aspect.y );
    #endif
    return O;
}

float4 SpotProjector_PS( PSData_Spot IN ) : COLOR {
    float2 uv = IN.TC.xy;
    float2 dx = ddx( uv );
    float2 dy = ddy( uv );
    float reliefShadow = 1.0;
    #ifdef MAT_BUMP
        uv += GetParallaxOffset( sNormalMapSampler, uv, IN.tsV.xyz, float2( IN.tsV.w, IN.tsL.w ), fBumpScale, dx, dy );
        reliefShadow = GetReliefShadow( sNormalMapSampler, uv, IN.tsL.xyz, fBumpScale, dx, dy );
    #endif
    float4 diffTex = SampleMaterialDiffuse( uv, dx, dy );
    float3 albedo  = diffTex.rgb;
    float4 specTex = SampleMaterialSpecular( uv, dx, dy );
    float3 wsN     = SampleMaterialWorldNormal( uv, dx, dy, IN.T.xyz, IN.B.xyz, IN.N.xyz );
    float3 L       = normalize( IN.wsL );
    float3 V       = normalize( float3( IN.T.w, IN.B.w, IN.N.w ) );
    float3 light   = GetSpotProjLightColor( IN.LTC, IN.wsL ) * GetSpotProjectorClipResult( IN.TC.zw, IN.LTC ) * reliefShadow;
    #ifdef MAT_NO_SPECULAR
        float3 color = EvaluateDirectDiffuse( wsN, L, light, albedo );
    #else
        float3 color = EvaluateDirectLight( wsN, V, L, light, albedo, specTex, fMaxSpecularPower );
    #endif
    return float4( color, MAT_OUT_ALPHA( diffTex ) );
}

technique SpotProjector {
    pass Draw {
        MAT_ALPHATEST_STATES
        VertexShader    = compile vs_3_0 SpotProjector_VS();
        PixelShader     = compile ps_3_0 SpotProjector_PS();
        SRGBWriteEnable = true;
    }
}

// ============================================================================
// Directional light pass
// ============================================================================
struct PSData_Dir {
    float4 P    : POSITION;
    float2 TC   : TEXCOORD0;
    float4 T    : TEXCOORD1; // xyz = T, w = wsV.x
    float4 B    : TEXCOORD2; // xyz = B, w = wsV.y
    float4 N    : TEXCOORD3; // xyz = N, w = wsV.z
    float3 wsL  : TEXCOORD4;
    float3 LTC  : TEXCOORD5;
    #ifdef MAT_BUMP
        float4 tsV : TEXCOORD6;
        float4 tsL : TEXCOORD7;
    #endif
};

PSData_Dir Directional_VS( MaterialVertex IN ) {
    PSData_Dir O = (PSData_Dir)0;
    float3 P = GetPosition( IN );
    O.P  = TransformToClipSpace( P );
    O.TC = IN.TexCoord;
    float3 T, B, N;
    GetWorldTBN( IN, T, B, N );
    float3x3 o2w = (float3x3)mObjectToWorld;
    float3 wsV = mul( o2w, vObjectSpaceEyePos - P );
    O.T = float4( T, wsV.x );
    O.B = float4( B, wsV.y );
    O.N = float4( N, wsV.z );
    O.wsL = mul( o2w, -vDirectional_Dir );
    O.LTC = mul( mDirectional_ObjectToTex, float4( P, 1.0 ) ).xyz;
    #ifdef MAT_BUMP
        float3x3 o2t = GetObjToTan( IN );
        float2 aspect = float2( DefaultHeight, DefaultWidth ) / max( DefaultWidth, DefaultHeight );
        O.tsV = float4( mul( o2t, vObjectSpaceEyePos - P ), aspect.x );
        O.tsL = float4( mul( o2t, -vDirectional_Dir ), aspect.y );
    #endif
    return O;
}

float4 Directional_PS( PSData_Dir IN ) : COLOR {
    float2 uv = IN.TC;
    float2 dx = ddx( uv );
    float2 dy = ddy( uv );
    float reliefShadow = 1.0;
    #ifdef MAT_BUMP
        uv += GetParallaxOffset( sNormalMapSampler, uv, IN.tsV.xyz, float2( IN.tsV.w, IN.tsL.w ), fBumpScale, dx, dy );
        reliefShadow = GetReliefShadow( sNormalMapSampler, uv, IN.tsL.xyz, fBumpScale, dx, dy );
    #endif
    float4 diffTex = SampleMaterialDiffuse( uv, dx, dy );
    float3 albedo  = diffTex.rgb;
    float4 specTex = SampleMaterialSpecular( uv, dx, dy );
    float3 wsN     = SampleMaterialWorldNormal( uv, dx, dy, IN.T.xyz, IN.B.xyz, IN.N.xyz );
    float3 L       = normalize( IN.wsL );
    float3 V       = normalize( float3( IN.T.w, IN.B.w, IN.N.w ) );
    float3 light   = GetDirectionalLightColor( IN.LTC ) * reliefShadow;
    #ifdef MAT_NO_SPECULAR
        float3 color = EvaluateDirectDiffuse( wsN, L, light, albedo );
    #else
        float3 color = EvaluateDirectLight( wsN, V, L, light, albedo, specTex, fMaxSpecularPower );
    #endif
    return float4( color, MAT_OUT_ALPHA( diffTex ) );
}

technique Directional {
    pass Draw {
        MAT_ALPHATEST_STATES
        VertexShader    = compile vs_3_0 Directional_VS();
        PixelShader     = compile ps_3_0 Directional_PS();
        SRGBWriteEnable = true;
    }
}

// ============================================================================
// Depth encoding pass (matches vanilla FogVolume_Depth contract)
// ============================================================================
#ifdef MAT_ALPHATEST
    ENCODE_DEPTH_ALPHATEST( MaterialVertex )
#else
    ENCODE_DEPTH_DEFAULT( MaterialVertex )
#endif

#endif
