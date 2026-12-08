// Shared template for F.E.A.R. glass materials (glass, glass_flat, glass_env, glass_env_flat).
// Renders translucent glass in linear/sRGB space with Fresnel reflection and GGX punctual highlights.

#ifndef FEAR_SDK_GLASS_MATERIAL_FXH
#define FEAR_SDK_GLASS_MATERIAL_FXH

shared float4 vObjectColor;

float3 GetPosition( MaterialVertex v ) {
    return SKIN_POINT( v.Position, v );
}

void GetGlassBasis( MaterialVertex v, out float3 wsT, out float3 wsB, out float3 wsN ) {
    float3x3 o2w = (float3x3)mObjectToWorld;
    #ifdef GLASS_FLAT
        wsT = float3( 1.0, 0.0, 0.0 );
        wsB = float3( 0.0, 1.0, 0.0 );
        wsN = mul( o2w, SKIN_VECTOR( v.Normal, v ) );
    #else
        wsT = mul( o2w, SKIN_VECTOR( v.Tangent, v ) );
        wsB = mul( o2w, SKIN_VECTOR( v.Binormal, v ) );
        wsN = mul( o2w, SKIN_VECTOR( v.Normal, v ) );
    #endif
}

float3 SampleGlassNormal( float2 uv, float3 T, float3 B, float3 N ) {
    #ifdef GLASS_FLAT
        return normalize( N );
    #else
        return SampleWorldNormal( sNormalMapSampler, uv, T, B, N );
    #endif
}

// ============================================================================
// FogVolume_Blend (base glass pass)
// ============================================================================
struct PSData_GlassBase {
    float4 P   : POSITION;
    float2 TC  : TEXCOORD0;
    float3 T   : TEXCOORD1;
    float3 B   : TEXCOORD2;
    float3 N   : TEXCOORD3;
    float3 wsV : TEXCOORD4;
};

PSData_GlassBase GlassBase_VS( MaterialVertex IN ) {
    PSData_GlassBase O;
    float3 P = GetPosition( IN );
    O.P  = TransformToClipSpace( P );
    O.TC = IN.TexCoord;
    GetGlassBasis( IN, O.T, O.B, O.N );
    O.wsV = mul( (float3x3)mObjectToWorld, vObjectSpaceEyePos - P );
    return O;
}

float4 GlassBase_PS( PSData_GlassBase IN ) : COLOR {
    float4 diff = tex2D( sDiffuseMapSampler, IN.TC );
    float3 wsN  = SampleGlassNormal( IN.TC, IN.T, IN.B, IN.N );
    float3 V    = normalize( IN.wsV );
    float ndotv = saturate( abs( dot( wsN, V ) ) );
    float fresnel = lerp( 0.015, 0.16, pow( 1.0 - ndotv, 5.0 ) );
    float3 objTint = DecodeSrgbApprox( vObjectColor.rgb );
    float3 minAmb  = DecodeSrgbApprox( FEAR_MIN_AMBIENT );
    // Clear window glass is additive (One/One): keep diffuse near-zero so windows stay crystal clear
    // instead of adding a milky green/blue veil over the room behind them.
    float3 color = diff.rgb * objTint * minAmb * ( vObjectColor.a * diff.a * 0.06 );
    #ifdef GLASS_ENV
        float4 envMask = tex2D( sEnvironmentMapMaskSampler, IN.TC );
        float3 R = reflect( -V, wsN );
        float3 envCol = texCUBE( sEnvironmentMapSampler, R ).rgb * envMask.rgb;
        color += envCol * ( envMask.a * fresnel * 0.25 );
    #else
        color += minAmb * ( fresnel * 0.04 );
    #endif
    return float4( color, 1.0 );
}

technique FogVolume_Blend {
    pass Draw {
        StencilEnable    = False;
        FogEnable        = True;
        CullMode         = CCW;
        ZEnable          = True;
        ZFunc            = LessEqual;
        ZWriteEnable     = False;
        AlphaBlendEnable = True;
        SrcBlend         = One;
        DestBlend        = One;
        VertexShader     = compile vs_3_0 GlassBase_VS();
        PixelShader      = compile ps_3_0 GlassBase_PS();
        SRGBWriteEnable  = true;
    }
}

// ============================================================================
// PointFill pass
// ============================================================================
struct PSData_GlassFill {
    float4 P  : POSITION;
    float2 TC : TEXCOORD0;
    float3 T  : TEXCOORD1;
    float3 B  : TEXCOORD2;
    float3 N  : TEXCOORD3;
    float3 L0 : TEXCOORD4;
    float3 L1 : TEXCOORD5;
    float3 L2 : TEXCOORD6;
};

PSData_GlassFill GlassFill_VS( MaterialVertex IN ) {
    PSData_GlassFill O;
    float3 P = GetPosition( IN );
    O.P  = TransformToClipSpace( P );
    O.TC = IN.TexCoord;
    GetGlassBasis( IN, O.T, O.B, O.N );
    float3x3 o2w = (float3x3)mObjectToWorld;
    O.L0 = mul( o2w, vObjectSpaceFillLightPos[0] - P );
    O.L1 = mul( o2w, vObjectSpaceFillLightPos[1] - P );
    O.L2 = mul( o2w, vObjectSpaceFillLightPos[2] - P );
    return O;
}

float4 GlassFill_PS( PSData_GlassFill IN ) : COLOR {
    float4 diff = tex2D( sDiffuseMapSampler, IN.TC );
    float3 wsN  = SampleGlassNormal( IN.TC, IN.T, IN.B, IN.N );
    float3 color = EvaluatePointFillLight( wsN, IN.L0, IN.L1, IN.L2, diff.rgb * DecodeSrgbApprox( vObjectColor.rgb ) ) * ( vObjectColor.a * diff.a * 0.04 );
    return float4( color, 1.0 );
}

technique PointFill {
    pass Draw {
        ZWriteEnable    = False;
        VertexShader    = compile vs_3_0 GlassFill_VS();
        PixelShader     = compile ps_3_0 GlassFill_PS();
        SRGBWriteEnable = true;
    }
}

// ============================================================================
// Point pass
// ============================================================================
struct PSData_GlassPoint {
    float4 P   : POSITION;
    float2 TC  : TEXCOORD0;
    float3 T   : TEXCOORD1;
    float3 B   : TEXCOORD2;
    float3 N   : TEXCOORD3;
    float3 wsL : TEXCOORD4;
    float3 wsV : TEXCOORD5;
};

PSData_GlassPoint GlassPoint_VS( MaterialVertex IN ) {
    PSData_GlassPoint O;
    float3 P = GetPosition( IN );
    O.P  = TransformToClipSpace( P );
    O.TC = IN.TexCoord;
    GetGlassBasis( IN, O.T, O.B, O.N );
    float3x3 o2w = (float3x3)mObjectToWorld;
    O.wsL = mul( o2w, vObjectSpaceLightPos - P );
    O.wsV = mul( o2w, vObjectSpaceEyePos - P );
    return O;
}

float4 GlassPoint_PS( PSData_GlassPoint IN ) : COLOR {
    float4 diff = tex2D( sDiffuseMapSampler, IN.TC );
    float4 spec = SanitizeSpecular( tex2D( sSpecularMapSampler, IN.TC ) );
    float3 wsN  = SampleGlassNormal( IN.TC, IN.T, IN.B, IN.N );
    float3 L    = normalize( IN.wsL );
    float3 V    = normalize( IN.wsV );
    float3 light = GetLinearLightColor( vObjectLightColor.rgb, diff.rgb ) * GetPunctualAttenuation( IN.wsL );
    float3 color = EvaluateDirectLight( wsN, V, L, light, diff.rgb * DecodeSrgbApprox( vObjectColor.rgb ) * ( vObjectColor.a * diff.a * 0.04 ), spec, fMaxSpecularPower );
    return float4( color, 1.0 );
}

technique Point {
    pass Draw {
        ZWriteEnable    = False;
        VertexShader    = compile vs_3_0 GlassPoint_VS();
        PixelShader     = compile ps_3_0 GlassPoint_PS();
        SRGBWriteEnable = true;
    }
}

// ============================================================================
// CubeProjector pass
// ============================================================================
struct PSData_GlassCube {
    float4 P   : POSITION;
    float2 TC  : TEXCOORD0;
    float4 T   : TEXCOORD1;
    float4 B   : TEXCOORD2;
    float4 N   : TEXCOORD3;
    float3 wsL : TEXCOORD4;
    float3 LTC : TEXCOORD5;
};

PSData_GlassCube GlassCube_VS( MaterialVertex IN ) {
    PSData_GlassCube O;
    float3 P = GetPosition( IN );
    O.P  = TransformToClipSpace( P );
    O.TC = IN.TexCoord;
    float3 T, B, N;
    GetGlassBasis( IN, T, B, N );
    float3x3 o2w = (float3x3)mObjectToWorld;
    float3 wsV = mul( o2w, vObjectSpaceEyePos - P );
    O.T = float4( T, wsV.x );
    O.B = float4( B, wsV.y );
    O.N = float4( N, wsV.z );
    O.wsL = mul( o2w, vObjectSpaceLightPos - P );
    O.LTC = GetCubeProjectorTexCoord( P );
    return O;
}

float4 GlassCube_PS( PSData_GlassCube IN ) : COLOR {
    float4 diff = tex2D( sDiffuseMapSampler, IN.TC );
    float4 spec = SanitizeSpecular( tex2D( sSpecularMapSampler, IN.TC ) );
    float3 wsN  = SampleGlassNormal( IN.TC, IN.T.xyz, IN.B.xyz, IN.N.xyz );
    float3 L    = normalize( IN.wsL );
    float3 V    = normalize( float3( IN.T.w, IN.B.w, IN.N.w ) );
    float3 light = GetCubeProjLightColor( IN.LTC, IN.wsL );
    float3 color = EvaluateDirectLight( wsN, V, L, light, diff.rgb * DecodeSrgbApprox( vObjectColor.rgb ) * ( vObjectColor.a * diff.a * 0.04 ), spec, fMaxSpecularPower );
    return float4( color, 1.0 );
}

technique CubeProjector {
    pass Draw {
        ZWriteEnable    = False;
        VertexShader    = compile vs_3_0 GlassCube_VS();
        PixelShader     = compile ps_3_0 GlassCube_PS();
        SRGBWriteEnable = true;
    }
}

// ============================================================================
// SpotProjector pass
// ============================================================================
struct PSData_GlassSpot {
    float4 P   : POSITION;
    float4 TC  : TEXCOORD0;
    float4 T   : TEXCOORD1;
    float4 B   : TEXCOORD2;
    float4 N   : TEXCOORD3;
    float3 wsL : TEXCOORD4;
    float4 LTC : TEXCOORD5;
};

PSData_GlassSpot GlassSpot_VS( MaterialVertex IN ) {
    PSData_GlassSpot O;
    float3 P = GetPosition( IN );
    O.P  = TransformToClipSpace( P );
    O.TC = float4( IN.TexCoord, GetSpotProjectorClipInterpolants( P ) );
    float3 T, B, N;
    GetGlassBasis( IN, T, B, N );
    float3x3 o2w = (float3x3)mObjectToWorld;
    float3 wsV = mul( o2w, vObjectSpaceEyePos - P );
    O.T = float4( T, wsV.x );
    O.B = float4( B, wsV.y );
    O.N = float4( N, wsV.z );
    O.wsL = mul( o2w, vObjectSpaceLightPos - P );
    O.LTC = GetSpotProjectorTexCoord( P );
    return O;
}

float4 GlassSpot_PS( PSData_GlassSpot IN ) : COLOR {
    float4 diff = tex2D( sDiffuseMapSampler, IN.TC.xy );
    float4 spec = SanitizeSpecular( tex2D( sSpecularMapSampler, IN.TC.xy ) );
    float3 wsN  = SampleGlassNormal( IN.TC.xy, IN.T.xyz, IN.B.xyz, IN.N.xyz );
    float3 L    = normalize( IN.wsL );
    float3 V    = normalize( float3( IN.T.w, IN.B.w, IN.N.w ) );
    float3 light = GetSpotProjLightColor( IN.LTC, IN.wsL ) * GetSpotProjectorClipResult( IN.TC.zw, IN.LTC );
    float3 color = EvaluateDirectLight( wsN, V, L, light, diff.rgb * DecodeSrgbApprox( vObjectColor.rgb ) * ( vObjectColor.a * diff.a * 0.04 ), spec, fMaxSpecularPower );
    return float4( color, 1.0 );
}

technique SpotProjector {
    pass Draw {
        ZWriteEnable    = False;
        VertexShader    = compile vs_3_0 GlassSpot_VS();
        PixelShader     = compile ps_3_0 GlassSpot_PS();
        SRGBWriteEnable = true;
    }
}

// ============================================================================
// Directional pass
// ============================================================================
struct PSData_GlassDir {
    float4 P   : POSITION;
    float2 TC  : TEXCOORD0;
    float4 T   : TEXCOORD1;
    float4 B   : TEXCOORD2;
    float4 N   : TEXCOORD3;
    float3 wsL : TEXCOORD4;
    float3 LTC : TEXCOORD5;
};

PSData_GlassDir GlassDir_VS( MaterialVertex IN ) {
    PSData_GlassDir O;
    float3 P = GetPosition( IN );
    O.P  = TransformToClipSpace( P );
    O.TC = IN.TexCoord;
    float3 T, B, N;
    GetGlassBasis( IN, T, B, N );
    float3x3 o2w = (float3x3)mObjectToWorld;
    float3 wsV = mul( o2w, vObjectSpaceEyePos - P );
    O.T = float4( T, wsV.x );
    O.B = float4( B, wsV.y );
    O.N = float4( N, wsV.z );
    O.wsL = mul( o2w, -vDirectional_Dir );
    O.LTC = mul( mDirectional_ObjectToTex, float4( P, 1.0 ) ).xyz;
    return O;
}

float4 GlassDir_PS( PSData_GlassDir IN ) : COLOR {
    float4 diff = tex2D( sDiffuseMapSampler, IN.TC );
    float4 spec = SanitizeSpecular( tex2D( sSpecularMapSampler, IN.TC ) );
    float3 wsN  = SampleGlassNormal( IN.TC, IN.T.xyz, IN.B.xyz, IN.N.xyz );
    float3 L    = normalize( IN.wsL );
    float3 V    = normalize( float3( IN.T.w, IN.B.w, IN.N.w ) );
    float3 light = GetDirectionalLightColor( IN.LTC );
    float3 color = EvaluateDirectLight( wsN, V, L, light, diff.rgb * DecodeSrgbApprox( vObjectColor.rgb ) * ( vObjectColor.a * diff.a * 0.04 ), spec, fMaxSpecularPower );
    return float4( color, 1.0 );
}

technique Directional {
    pass Draw {
        ZWriteEnable    = False;
        VertexShader    = compile vs_3_0 GlassDir_VS();
        PixelShader     = compile ps_3_0 GlassDir_PS();
        SRGBWriteEnable = true;
    }
}

#endif
