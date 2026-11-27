// Sikkmod's packed depth as ReShade's DEPTH for the effects runtime (fx_effects.hpp): a single float in which ReShade's
// linearisation with RESHADE_DEPTH_INPUT_IS_REVERSED=0 and RESHADE_DEPTH_LINEARIZATION_FAR_PLANE=F,
// d / (F - d (F - 1)), gives back the view depth over F. Nothing drawn (the sky) is the far plane.
sampler2D Depth : register(s1);    // Sikkmod's packed depth
float4 Frame : register(c0);       // inverse render size, packed Z scale, Z intercept
float4 Settings : register(c2);    // clip Z slope, unused, unused, far plane F in game units

float4 EffectsDepth(float2 uv : TEXCOORD0) : COLOR0
{
    float packed = dot(tex2Dlod(Depth, float4(uv, 0, 0)).rgb, float3(1, 1.0 / 256, 1.0 / 65536)) * Frame.z;
    if (packed <= 0) return 1;
    float z = (packed - Frame.w) / Settings.x;
    float far = Settings.w;
    float linearDepth = saturate(z / far);
    return linearDepth * far / (1 + linearDepth * (far - 1));
}
