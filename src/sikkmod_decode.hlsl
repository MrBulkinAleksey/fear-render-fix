// D3D9 ps_3_0 input/output adapter between F.E.A.R. (Sikkmod BGRA8 + 24-bit PackedDepth + ObjectMotion)
// and the universal dx12-render-helper (linear RGBA16F Color, R32F Depth [0..1], RG16F Motion prevUV - currUV).

sampler2D sceneSampler : register(s0);
sampler2D packedDepthSampler : register(s1);
sampler2D objectMotionSampler : register(s2);

float4 reproject0 : register(c0);
float4 reproject1 : register(c1);
float4 reproject2 : register(c2);
float4 reproject3 : register(c3);
// x = zFromW, y = zIntercept, z = clipScale, w = hasPrevious
float4 zParams : register(c4);
// x = width, y = height, z = 1/width, w = 1/height
float4 sizeParams : register(c5);
// x = objectMotionEnabled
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

DecodeOut SikkmodDecode(float2 uv : TEXCOORD0)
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

    float2 mvPixels = float2(0.0, 0.0);
    float4 moved = flags.x > 0.5 ? floor(saturate(tex2D(objectMotionSampler, uv)) * 255.0 + 0.5) : float4(0.0, 0.0, 0.0, 0.0);
    bool hasObjMv = (moved.r + moved.g + moved.b + moved.a) > 0.5;
    if (zParams.w > 0.5 && hasObjMv)
    {
        // object_motion.hlsl wrote (x high, x low, y high, y low) in (R, G, B, A) of 1/32 px from -1024
        mvPixels = float2(moved.r * 256.0 + moved.g, moved.b * 256.0 + moved.a) / 32.0 - 1024.0;
    }
    else if (zParams.w > 0.5)
    {
        float2 px = floor(uv * sizeParams.xy);
        float2 ndc = float2(px.x * (2.0 * sizeParams.z) - 1.0, 1.0 - px.y * (2.0 * sizeParams.w));
        float4 cur = valid ? float4(ndc * clipW, clipZ, clipW) : float4(ndc, zParams.x, 1.0);
        float4 old = float4(dot(reproject0, cur), dot(reproject1, cur), dot(reproject2, cur), dot(reproject3, cur));
        if (old.w > 1e-6)
        {
            float2 oldPx = float2((old.x / old.w + 1.0) * (sizeParams.x * 0.5), (1.0 - old.y / old.w) * (sizeParams.y * 0.5));
            mvPixels = clamp(oldPx - px, -sizeParams.xy, sizeParams.xy);
        }
    }
    // UpscalerProtocol convention: motion stores prevUV - currUV, MotionScaleX/Y = +width/+height
    o.motion = float4(mvPixels * sizeParams.zw, 0.0, 1.0);
    return o;
}

float4 SikkmodEncode(float2 uv : TEXCOORD0) : COLOR0
{
    float4 lin = tex2D(sceneSampler, uv);
    return float4(saturate(LinearToSrgb(max(lin.rgb, 0.0))), 1.0);
}
