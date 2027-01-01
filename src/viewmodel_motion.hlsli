// Shared by motion decoding, DXR receiver selection and screen reflections.
bool IsSkinned(float mark)
{
    return mark > 0.625 && mark < 0.875; // gbuffer::SkinnedMark
}

static const float ViewModelRange = 80.0; // centimetres along the view axis

bool IsViewModel(float mark, float viewZ)
{
    return IsSkinned(mark) && viewZ > 0.0 && viewZ < ViewModelRange;
}

// object_motion.hlsl stores two 16-bit offsets at 1/32 pixel, biased by 1024.
// Four zero bytes mean that the draw had no previous transform.
float2 DecodeObjectMotion(float4 encodedMotion, out bool present)
{
    float4 bytes = floor(saturate(encodedMotion) * 255.0 + 0.5);
    present = any(bytes > 0.0);
    return float2(bytes.r * 256.0 + bytes.g, bytes.b * 256.0 + bytes.a) / 32.0 - 1024.0;
}

float2 ViewModelMotion(float2 objectPixels, bool present, float2 cameraPixels)
{
    // The depth pass follows mObjectToClip. Camera attachment through bones can
    // leave just the world motion in this matrix. Preserve distinct recoil/sway.
    float2 delta = objectPixels - cameraPixels;
    float toleranceSquared = 0.25 + 0.0025 * dot(cameraPixels, cameraPixels);
    return present && dot(delta, delta) > toleranceSquared ? objectPixels : float2(0, 0);
}
