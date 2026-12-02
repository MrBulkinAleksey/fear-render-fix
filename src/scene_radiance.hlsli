// A bounded highlight shoulder for estimating incoming radiance from the game's LDR buffers.
// Scale RGB together to retain saturated emitter colours. The brightest samples can reach four times LDR white.
float3 ExpandRadiance(float3 color, float knee)
{
    const float peak = max(color.r, max(color.g, color.b));
    const float highlight = saturate((peak - knee) / (1 - knee));
    return color / (1 - 0.75 * highlight);
}

// The lit LDR scene as light (an inverse of a Reinhard curve with its white at 1.04): mid tones stay close to the
// squared colour, a saturated pixel stands for light up to 25 times white, as a lamp or a lit screen is in reality.
// CompressLinear is the exact inverse, so PackHdr(UnpackHdr(c)) gives c back and light added in between rolls off
// smoothly instead of clipping.
float3 ExpandLinear(float3 value)
{
    value = saturate(value);
    return value / (1.04 - value);
}

float3 CompressLinear(float3 light)
{
    light = max(light, 0);
    return 1.04 * light / (1 + light);
}

float3 UnpackHdr(float3 display)
{
    return ExpandLinear(display * display);
}

float3 PackHdr(float3 light)
{
    return sqrt(CompressLinear(light));
}

float MaterialRoughness(float gloss)
{
    return lerp(0.94, 0.10, saturate(gloss));
}
