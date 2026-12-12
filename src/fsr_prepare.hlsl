// The helper's passes around FSR, compiled by build_fsr_replay.py with fxc into fsr_prepare.h.
//
// The shared textures hold D3D9 A8R8G8B8 bytes read through R8G8B8A8_UNORM views: blue is in .r and red in .b.

cbuffer Constants : register(b0)
{
    row_major float4x4 reproject; // this frame's clip space to the previous frame's
    float zFromW;                 // D3D projection: clip z = zFromW * clip w + zIntercept
    float zIntercept;
    float clipScale;              // packed depth code to clip z
    float hasPrevious;
    uint2 size;                   // render size
    uint objectMotion;            // objectMotionBgra holds this frame's moving objects
    float reactive;               // FSR's reactive mask on reflective surfaces at most (0 off)
    uint specularSrgb;            // specularBgra holds sRGB-encoded colour
    uint fogEnabled;
    uint2 inputSize;
};

Texture2D<float4> sceneBgra : register(t0);
Texture2D<float4> packedDepth : register(t1);
Texture2D<float4> objectMotionBgra : register(t2);
RWTexture2D<unorm float4> colorOut : register(u0);
RWTexture2D<float> depthOut : register(u1);
RWTexture2D<float2> motionOut : register(u2);
Texture2D<float4> specularBgra : register(t3);  // the G-buffer's specular colour and gloss, when reactive is on
RWTexture2D<float> reactiveOut : register(u3);

// Sikkmod's packed depth: clip z = (R * 65536 + G * 256 + B) * clipScale, which the CPU replay decoder matches.
// Motion is the offset in pixels from this pixel to where its surface was in the previous frame.
[numthreads(8, 8, 1)]
void Prepare(uint3 id : SV_DispatchThreadID)
{
    if (any(id.xy >= inputSize)) return;
    uint2 sourcePixel = min(size - 1, uint2((id.xy + 0.5) * size / inputSize));
    const float4 scene = sceneBgra[sourcePixel];
    colorOut[id.xy] = float4(scene.b, scene.g, scene.r, 1);

    const uint3 bytes = (uint3)round(saturate(packedDepth[sourcePixel].rgb) * 255.0);
    const uint code = (bytes.z << 16) | (bytes.y << 8) | bytes.x;
    const float clipZ = code * clipScale;
    const float clipW = (clipZ - zIntercept) / zFromW;
    const float z = clipW > 0 ? clipZ / clipW : 0;
    const bool valid = code != 0 && clipW > 0 && z >= 0 && z <= 1;
    depthOut[id.xy] = valid ? z : 1;

    float2 motion = 0;
    // Moving objects: object_motion.hlsl wrote (x high, x low, y high, y low) bytes of 1/32 pixel from -1024 into the
    // D3D9 target, here read with B in .r. All zero: no object there, the camera's motion follows.
    const uint4 moved = objectMotion ? (uint4)round(saturate(objectMotionBgra[sourcePixel]) * 255.0) : 0;
    if (hasPrevious > 0 && any(moved != 0))
    {
        motion = float2((moved.b << 8) | moved.g, (moved.r << 8) | moved.a) / 32.0 - 1024.0;
    }
    else if (hasPrevious > 0)
    {
        // D3D9 pixel centres sit on integer coordinates, as in the captured frames
        const float2 ndc = float2(sourcePixel.x * (2.0 / size.x) - 1, 1 - sourcePixel.y * (2.0 / size.y));
        // Clip space itself rather than NDC depth, which has little precision left near the far plane. A pixel
        // without depth (sky, beyond the far plane) is a point at infinity on its view ray: clip (ndc, zFromW, 1)
        // is the limit of the clip position as w grows, so only the camera's turn moves it, not its travel.
        // Zero motion there smeared the sky and far edges along every turn.
        const float4 old = mul(reproject, valid ? float4(ndc * clipW, clipZ, clipW) : float4(ndc, zFromW, 1));
        if (old.w > 1e-6)
        {
            const float2 oldPixel = float2((old.x / old.w + 1) * (size.x * 0.5), (1 - old.y / old.w) * (size.y * 0.5));
            motion = clamp(oldPixel - float2(sourcePixel), -float2(size), float2(size));
        }
    }
    motionOut[id.xy] = motion * inputSize / size;

    // FSR's reactive mask: how far to take this frame over its history. A reflection moves with the reflected scene,
    // not the surface FSR follows, so FSR held the old one and the reflections settled from noise slowly. The brighter
    // and glossier the specular, the more; matte and default materials (roughness 0.8 and up) none
    float reactiveness = 0;
    if (reactive > 0) {
        const float4 spec = specularBgra[sourcePixel];
        float3 level3 = spec.rgb;
        if (specularSrgb) level3 *= level3;
        const float level = max(level3.r, max(level3.g, level3.b));
        // scene_radiance.hlsli MaterialRoughness
        const float roughness = max(lerp(0.94, 0.10, saturate(spec.a)), lerp(0.94, 0.10, saturate(level * 2)));
        reactiveness = reactive * saturate(level * 4) * saturate((0.8 - roughness) / 0.5);
    }
    reactiveOut[id.xy] = reactiveness;
}

Texture2D<float4> upscaled : register(t0);
RWTexture2D<unorm float4> outputBgra : register(u0);

// FSR's RGBA output back into the byte order of the game's back buffer
[numthreads(8, 8, 1)]
void Finish(uint3 id : SV_DispatchThreadID)
{
    uint width, height;
    outputBgra.GetDimensions(width, height);
    if (id.x >= width || id.y >= height) return;
    float4 color = upscaled[id.xy];
    if (fogEnabled) {
        // Finish binds the quarter-resolution scattering field at t1.
        float2 uv = (id.xy + 0.5) * size / float2(width, height) * 0.25 - 0.5;
        int2 hi = int2((size + 3) / 4) - 1;
        float4 medium = 0;
        [unroll] for (int i = 0; i < 4; ++i) {
            int2 offset = int2(i & 1, i >> 1);
            float2 w = 1 - abs(frac(uv) - offset);
            medium += packedDepth[clamp(int2(floor(uv)) + offset, 0, hi)] * w.x * w.y;
        }
        color.rgb = sqrt(saturate(color.rgb * color.rgb * medium.a + medium.rgb));
    }
    outputBgra[id.xy] = float4(color.b, color.g, color.r, 1);
}

SamplerState linearClamp : register(s0);

// The scene itself stretched to the output, when FSR can't run on a frame. Bytes stay in the back buffer's order.
[numthreads(8, 8, 1)]
void Stretch(uint3 id : SV_DispatchThreadID)
{
    uint width, height;
    outputBgra.GetDimensions(width, height);
    if (id.x >= width || id.y >= height) return;
    const float2 uv = (float2(id.xy) + 0.5) / float2(width, height);
    outputBgra[id.xy] = float4(sceneBgra.SampleLevel(linearClamp, uv, 0).rgb, 1);
}
