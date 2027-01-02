// D3D9 ps_3_0 input/output adapter between F.E.A.R. (BGRA8 + 24-bit PackedDepth + ObjectMotion)
// and the universal dx12-render-helper (linear RGBA16F Color, R32F Depth [0..1], RG16F Motion prevUV - currUV).

#include "viewmodel_motion.hlsli"
#include "scene_radiance.hlsli"

sampler2D sceneSampler : register(s0);
sampler2D packedDepthSampler : register(s1);
sampler2D motionOrDepthSampler : register(s2); // object motion (decode), device depth (G-buffer)
sampler2D albedoSampler : register(s3);
sampler2D specSampler : register(s4); // specular on decode, AO visibility + depth on pack

float4 reproject0 : register(c0);
float4 reproject1 : register(c1);
float4 reproject2 : register(c2);
float4 reproject3 : register(c3);
// x = zFromW, y = zIntercept, z = clipScale, w = hasPrevious
float4 zParams : register(c4);
// x = width, y = height, z = 1/width, w = 1/height
float4 sizeParams : register(c5);
// x = objectMotionEnabled (decode), reflection debug view (encode), or specular present (G-buffer)
// y = albedo with skinned surface marks available (decode), or specular sRGB (G-buffer)
float4 flags : register(c6);

float3 SrgbToLinear(float3 c)
{
    float3 lo = c / 12.92;
    float3 hi = pow(max((c + 0.055) / 1.055, 0.0), 2.4);
    return lerp(lo, hi, step(0.04045, c));
}

float3 LinearToSrgb(float3 c)
{
    float3 lo = c * 12.92;
    float3 hi = 1.055 * pow(max(c, 0.0), 1.0 / 2.4) - 0.055;
    return lerp(lo, hi, step(0.0031308, c));
}

struct DecodeOut
{
    float4 color  : COLOR0; // D3DFMT_A16B16G16R16F (linear HDR)
    float4 depth  : COLOR1; // D3DFMT_R32F ([0, 1] standard depth)
    float4 motion : COLOR2; // D3DFMT_G16R16F (prevUV - currUV)
};

DecodeOut FearInputDecode(float2 uv : TEXCOORD0)
{
    DecodeOut o;
    float4 scene = tex2D(sceneSampler, uv);
    o.color = float4(SrgbToLinear(saturate(scene.rgb)), 1.0);

    // Sikkmod packed depth (D3D9 sampler returns R,G,B in .r,.g,.b):
    // clipZ = (R * 65536 + G * 256 + B) * clipScale
    float3 dRgb = floor(saturate(tex2D(packedDepthSampler, uv).rgb) * 255.0 + 0.5);
    float code = dRgb.r * 65536.0 + dRgb.g * 256.0 + dRgb.b;
    float clipZ = code * zParams.z;
    float clipW = (clipZ - zParams.y) / zParams.x;
    float z = clipW > 0.0 ? clipZ / clipW : 0.0;
    bool valid = (code > 0.5) && (clipW > 0.0) && (z >= 0.0) && (z <= 1.0);
    o.depth = float4(valid ? z : 1.0, 0.0, 0.0, 1.0);

    bool hasObjMv;
    float4 moved = flags.x > 0.5 ? tex2D(motionOrDepthSampler, uv) : 0;
    float2 objectPixels = DecodeObjectMotion(moved, hasObjMv);
    float2 mvPixels = zParams.w > 0.5 && hasObjMv ? objectPixels : float2(0, 0);
    float mark = flags.y > 0.5 ? tex2D(albedoSampler, uv).a : 0.0;
    bool viewModel = valid && IsViewModel(mark, clipW);
    // Keep the old 18 cm fallback only where the material mask is missing.
    bool cameraFallback = !hasObjMv && !viewModel && (mark > 0.5 || !valid || clipW >= 18.0);
    if (zParams.w > 0.5 && (cameraFallback || (viewModel && hasObjMv)))
    {
        float2 px = floor(uv * sizeParams.xy);
        float2 ndc = float2(px.x * (2.0 * sizeParams.z) - 1.0, 1.0 - px.y * (2.0 * sizeParams.w));
        float4 cur = valid ? float4(ndc * clipW, clipZ, clipW) : float4(ndc, zParams.x, 1.0);
        float4 old = float4(dot(reproject0, cur), dot(reproject1, cur), dot(reproject2, cur), dot(reproject3, cur));
        if (old.w > 1e-6)
        {
            float2 oldPx = float2((old.x / old.w + 1.0) * (sizeParams.x * 0.5), (1.0 - old.y / old.w) * (sizeParams.y * 0.5));
            float2 cameraMotion = clamp(oldPx - px, -sizeParams.xy, sizeParams.xy);
            mvPixels = cameraFallback ? cameraMotion : ViewModelMotion(objectPixels, hasObjMv, cameraMotion);
        }
    }
    // Carry coverage independently of vector validity. Do not repair weapon
    // motion or any pixel that already has an object vector.
    if (flags.z >= 0.0)
    {
        float mask = 0.0;
        if (flags.z > 0.0 && valid && !viewModel)
        {
            float4 spec = tex2D(specSampler,uv);
            if (flags.w > 0.5) spec.rgb = SrgbToLinear(spec.rgb);
            float rough = MaterialRoughness(spec.rgb,spec.a);
            mask = flags.z * (1.0-smoothstep(0.18,ReflectionFadeEnd,rough)) *
                saturate(3.0*max(spec.r,max(spec.g,spec.b)));
        }
        bool missing = valid && !viewModel && !hasObjMv && IsSkinned(mark) && cameraFallback;
        o.color.a = (missing ? 0.0 : 0.5) + 0.49*saturate(mask);
    }
    // UpscalerProtocol convention: motion stores prevUV - currUV, MotionScaleX/Y = +width/+height
    o.motion = float4(mvPixels * sizeParams.zw, 0.0, 1.0);
    return o;
}

float4 FearInputEncode(float2 uv : TEXCOORD0) : COLOR0
{
    float4 lin = tex2D(sceneSampler, uv);
    if (flags.x > 0.5)
    {
        // The helper exports signed receiver depth. Distinguish missing coverage and
        // sky misses from valid hits on dark materials without changing scene inputs.
        if (lin.a == 0) return float4(0.35, 0, 0.35, 1);
        if (lin.a < 0) return float4(0, 0.15, 0.6, 1);
    }
    return float4(saturate(LinearToSrgb(max(lin.rgb, 0.0))), 1.0);
}

struct RtGbufferOut
{
    float4 normal   : COLOR0; // D3DFMT_A8R8G8B8 (Z-up world normal * 0.5 + 0.5)
    float4 specular : COLOR1; // D3DFMT_A8R8G8B8 (R/B = specular intensity, G = gloss, A = 1)
};

RtGbufferOut FearRtGbufferPack(float2 uv : TEXCOORD0)
{
    RtGbufferOut o;
    float3 n = tex2D(sceneSampler, uv).rgb * 2.0 - 1.0;
    float len2 = dot(n, n);
    // Rotate F.E.A.R. Y-up world normal to helper Z-up: (x, y, z) -> (x, -z, y)
    float3 nZup = len2 > 1e-4 ? normalize(float3(n.x, -n.z, n.y)) : float3(0.0, 0.0, 1.0);
    o.normal = float4(nZup * 0.5 + 0.5, 1.0);

    float4 sp = tex2D(packedDepthSampler, uv);
    float intensity = flags.x > 0.5 ? max(sp.r, max(sp.g, sp.b)) : 0.04;
    if (flags.x > 0.5 && flags.y > 0.5) intensity = SrgbToLinear(intensity.xxx).x;
    // SSR spreads its lobe by blur*roughness^2. The helper decodes
    // 1-gloss, so target the same width, including sharp mode.
    float fearRough = MaterialRoughness(intensity.xxx,sp.a);
    float rayRough = max(0.04,fearRough*sqrt(saturate(flags.w)));
    float gloss = flags.x > 0.5 && intensity >= 0.02 && fearRough < ReflectionFadeEnd ? 1.0-rayRough : 0.0;
    // A rough reflection request can bypass the helper's camera visibility
    // check. Exclude first-person pixels even then, and keep the glossy
    // screen-sample rejection active so they cannot light secondary hits.
    float deviceZ = tex2D(motionOrDepthSampler, uv).r;
    float viewZ = -zParams.y / max(zParams.x - deviceZ, 1e-7);
    bool viewModel = flags.z > 0.5 && IsViewModel(tex2D(albedoSampler, uv).a, viewZ);
    // Keep reflection strength in B. Alpha contains only the host AO
    // that reached this frame's composite, validated at full resolution.
    float visibility = 1.0;
    if (zParams.z > 0.0 && viewZ > 0.0)
    {
        float4 seen = tex2D(specSampler,uv);
        float agreement = seen.a > 0.0 ? saturate(1.0-abs(seen.a-viewZ)/(0.03*viewZ+2.0)) : 0.0;
        visibility = 1.0-saturate(zParams.z*agreement)*(1.0-saturate(seen.r));
    }
    float specular = saturate(intensity);
    o.specular = viewModel ? float4(0, 1, 0, 1) : float4(specular, saturate(gloss), specular, visibility);
    return o;
}
