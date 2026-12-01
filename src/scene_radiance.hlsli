// A bounded highlight shoulder for estimating incoming radiance from the game's LDR buffers.
// Scale RGB together to retain saturated emitter colours. The brightest samples can reach four times LDR white.
float3 ExpandRadiance(float3 color, float knee)
{
    const float peak = max(color.r, max(color.g, color.b));
    const float highlight = saturate((peak - knee) / (1 - knee));
    return color / (1 - 0.75 * highlight);
}

float MaterialRoughness(float gloss)
{
    return lerp(0.94, 0.10, saturate(gloss));
}
