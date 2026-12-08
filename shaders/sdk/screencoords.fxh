#ifndef FEAR_SDK_SCREENCOORDS_FXH
#define FEAR_SDK_SCREENCOORDS_FXH

shared float2 vScene_ScreenRes;

float4 GetScreenTexCoords( float4 pos ) {
    float4 o;
    o.xy = pos.xy * ( 0.5 + 0.25 / vScene_ScreenRes ) +
           pos.w * float2( 0.5 + 0.5 / vScene_ScreenRes.x, 0.5 - 0.5 / vScene_ScreenRes.y );
    o.y  = pos.w - o.y;
    o.zw = pos.zw;
    return o;
}

#endif
