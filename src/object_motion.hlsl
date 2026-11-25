// Per-object motion, appended to Sikkmod's depth-pass pixel shader and written to a second render target.
// The depth pass interpolates clip z times a known scale in TEXCOORD0.x. With this object's matrix from its current
// clip space to its clip space in the previous frame, the pixel's offset to where its surface was follows directly.
float4 Motion[3] : register(c200); // rows x, y and w of the previous clip position, from the current clip position
float4 Frame : register(c203);     // 2 / width, 2 / height, clip z per TEXCOORD0.x, unused
float4 Depth : register(c204);     // clip z = zFromW * w + zIntercept: zFromW, zIntercept; width / 2, height / 2

// Motion in render pixels as two 16-bit numbers in 1/32 pixel from -1024: (x high, x low, y high, y low) bytes.
// All four bytes zero means "no object motion here" and the camera's motion is used.
float4 ObjectMotion(float2 pixel : VPOS, float2 coded : TEXCOORD0) : COLOR0
{
    float clipZ = coded.x * Frame.z;
    float w = (clipZ - Depth.y) / Depth.x;
    // D3D9 pixel centres are on integer coordinates, as in the helper's camera motion
    float2 ndc = float2(pixel.x * Frame.x - 1, 1 - pixel.y * Frame.y);
    float4 clip = float4(ndc * w, clipZ, w);
    float3 old = float3(dot(Motion[0], clip), dot(Motion[1], clip), dot(Motion[2], clip));
    float2 oldPixel = float2(old.x / old.z + 1, 1 - old.y / old.z) * Depth.zw;
    float2 code = round((clamp(oldPixel - pixel, -1023, 1023) + 1024) * 32);
    float2 high = floor(code / 256);
    float2 low = code - high * 256;
    return old.z > 1e-4 && w > 0 ? float4(high.x, low.x, high.y, low.y) / 255 : 0;
}
