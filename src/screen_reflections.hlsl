// Trace the visible opaque scene and reconstruct it at full resolution before FSR and the HUD. The trace target is
// the scene's size: a smooth receiver (roughness below Reflection.w) gets a ray of its own, a rougher one a ray at
// every second pixel both ways, which the composite spreads over the rest as before at half resolution. Half
// resolution for all blurred the near-mirror doors next to Sikkmod's native reflection, which this one replaces.
sampler2D Scene : register(s0);
sampler2D Depth : register(s1);
sampler2D Reflections : register(s2); // premultiplied hit radiance, confidence + 1 for a skinned hit (-1 for a miss)
sampler2D GBufferNormal : register(s6);
sampler2D GBufferAlbedo : register(s7); // alpha is the receiver coverage mask
sampler2D GBufferSpecular : register(s8); // specular colour (material encoding), gloss in alpha
sampler2D RayReflections : register(s9);  // last frame's DXR radiance and receiver depth, at the scene's size
float4 Frame : register(c0); // inverse scene size, packed Z scale, Z intercept
float4 Project : register(c1); // reciprocal projection scale X/Y, projection center X/Y
float4 Settings : register(c2); // clip Z slope, unused, unused, max view distance
float4 Temporal : register(c3); // inverse half size in zw
float4 PreviousProjection[4] : register(c4);
float4 Jitter : register(c8);    // previous and current frame shifts in pixels
float4 WorldToView[3] : register(c10);
float4 GBuffer : register(c13); // x: normals available, y: roughness blur
float4 Reflection : register(c15); // strength, max ray length, DXR result from the previous frame, roughness below which a pixel traces its own ray

#include "scene_view.hlsli"
#include "scene_radiance.hlsli"
#include "viewmodel_motion.hlsli"

float2 ReceiverUV(float2 halfPixel)
{
    return min(halfPixel * 2 + 0.5, rcp(Frame.xy) - 0.5) * Frame.xy;
}

float EdgeFade(float2 uv)
{
    float2 edge = min(uv, 1 - uv);
    return smoothstep(0, 0.075, min(edge.x, edge.y));
}

float3 LinearScene(float2 uv)
{
    float3 rgb = tex2Dlod(Scene, float4(uv, 0, 0)).rgb;
    // With DXR the reflections are HDR light, on the same scale as the ray-traced ones (rt_trace.hlsl SceneLight)
    return Reflection.z > 0 ? UnpackHdrHue(rgb) : rgb * rgb;
}

bool SkinnedAt(float2 uv)
{
    const float mark = tex2Dlod(GBufferAlbedo, float4(uv, 0, 0)).a;
    return IsSkinned(mark);
}

// A ray can cross the gun silhouette long before it reaches the floor.
// Treat these depths as holes during both marching and binary refinement.
float TraceDepth(float2 uv)
{
    float z = ViewZ(uv);
    [branch] if (z > 0 && z < ViewModelRange) {
        if (SkinnedAt(uv)) return -1; // distinct from an unwritten scene depth
    }
    return z;
}

float3 HitRadiance(float2 uv, float z, float distance, float roughness, bool skinned)
{
    float3 sum = LinearScene(uv) * 2;
    float weight = 2;
    // Sikkmod's native reflection does not blur by roughness: next to it, ours at full width smeared a brushed
    // partition's reflection of the floor and the logo. GBuffer.y scales it ([Lighting] ScreenReflectionsBlur)
    float radius = min(10.0, distance * roughness * roughness * 0.07 * GBuffer.y / (z * Project.y * Frame.y));
    if (radius < 0.75) return sum * 0.5;
    [loop]
    for (int i = 0; i < 4; ++i) {
        float2 axis = i < 2 ? float2(1, 0) : float2(0, 1);
        float2 tap = uv + axis * (i % 2 == 0 ? radius : -radius) * Frame.xy;
        float tapZ = TraceDepth(tap);
        float tolerance = max(4, z * 0.015);
        if (all(tap > 0) && all(tap < 1) && tapZ > 0) {
            float w = saturate(1 - abs(tapZ - z) / tolerance);
            if (Reflection.z > 0 && SkinnedAt(tap) != skinned) w = 0;
            sum += LinearScene(tap) * w;
            weight += w;
        }
    }
    return sum / weight;
}

// The G-buffer's normal averaged over 5x5 pixels of the same surface, as the DXR ray's (rt_trace.hlsl ReflectionNormal):
// per pixel a brushed partition's normal map made the reflection shimmer under FSR's shift and FSR smeared it
float3 ReflectionSurfaceNormal(float2 uv, float3 p)
{
    float3 centre = SurfaceNormal(uv, p);
    if (GBuffer.x <= 0 || dot(centre, centre) < 0.5) return centre;
    float3 sum = centre;
    [unroll]
    for (int i = 0; i < 9; ++i) {
        if (i == 4) continue;
        float2 tapUV = uv + float2(i % 3 - 1, i / 3 - 1) * 2 * Frame.xy;
        float4 stored = tex2Dlod(GBufferNormal, float4(tapUV, 0, 0));
        if (stored.a <= 0.5) continue;
        float3 world = stored.xyz * 2 - 1;
        float3 n = float3(dot(WorldToView[0].xyz, world), dot(WorldToView[1].xyz, world), dot(WorldToView[2].xyz, world));
        n *= rsqrt(max(dot(n, n), 1e-6));
        if (dot(n, p) > 0) n = -n;
        if (dot(n, centre) > 0.7) sum += n;
    }
    return normalize(sum);
}

float4 ReflectionTrace(float2 traceUV : TEXCOORD0) : COLOR0
{
    const float2 pixel = floor(traceUV / Frame.xy);
    const bool representative = all(fmod(pixel, 2) < 0.5);
    float2 uv = (pixel + 0.5) * Frame.xy;
    float z = ViewZ(uv);
    const float mark = tex2Dlod(GBufferAlbedo, float4(uv, 0, 0)).a;
    if (z <= 0 || z > Settings.w || mark <= 0.5 || IsViewModel(mark, z)) return 0;
    float4 miss = float4(0, 0, 0, -1);
    float4 spec = tex2Dlod(GBufferSpecular, float4(uv, 0, 0));
    // Alpha 0: no ray here, the composite reads the representatives around
    const float roughness = MaterialRoughness(spec.rgb, spec.a);
    if (!representative && roughness >= Reflection.w) return 0;
    // Past ReflectionFadeEnd the composite shows none of it
    if (max(spec.r, max(spec.g, spec.b)) < 0.02 || roughness >= ReflectionFadeEnd) return miss;

    float3 p = ViewPosition(uv, z);
    float3 n = ReflectionSurfaceNormal(uv, p);
    if (dot(n, n) < 0.5) return miss;
    float3 ray = reflect(normalize(p), n);

    // Offset the start past the depth quantization and clip rays heading back toward the eye.
    float3 start = p + n * max(1.2, z * 0.002) + ray * 2;
    float limit = Reflection.y;
    if (ray.z < -0.0001) limit = min(limit, (start.z - 2) / -ray.z);
    if (start.z <= 2 || limit <= 0) return miss;
    float3 end = start + ray * limit;
    float2 startUV = ViewUV(start);
    float2 delta = ViewUV(end) - startUV;
    float2 bounds = (step(0, delta) - startUV) / ((step(0, delta) * 2 - 1) * max(abs(delta), 1.0e-6));
    float screenEnd = min(1, min(bounds.x, bounds.y));
    float pixels = max(abs(delta.x) / Frame.x, abs(delta.y) / Frame.y) * screenEnd;
    if (pixels < 2 || any(startUV <= 0) || any(startUV >= 1)) return miss;
    int steps = (int)clamp(ceil(pixels), 2, 40);
    float stride = screenEnd / steps;
    float invStart = rcp(start.z), invEnd = rcp(end.z);
    float previous = 0;
    float previousZ = TraceDepth(startUV);
    float previousDelta = start.z - previousZ;

    // March in projected space, interpolating inverse depth. Refine front-to-back crossings against point depth.
    float2 hitUV = 0;
    float hitDepth = 0, hitDistance = 0, hitConfidence = 0;
    [loop]
    for (int i = 1; i <= steps; ++i) {
        float t = i * stride;
        float2 hit = startUV + delta * t;
        float hitZ = TraceDepth(hit);
        if (hitZ < 0) continue;
        float rayZ = rcp(lerp(invStart, invEnd, t));
        float separation = rayZ - hitZ;
        if (hitZ > 0 && previousZ > 0 && separation >= 0 && previousDelta < 0) {
            float lo = previous, hi = t;
            [loop]
            for (int j = 0; j < 5; ++j) {
                float mid = (lo + hi) * 0.5;
                float midZ = TraceDepth(startUV + delta * mid);
                if (midZ <= 0 || rcp(lerp(invStart, invEnd, mid)) < midZ) lo = mid;
                else hi = mid;
            }
            float2 refinedUV = startUV + delta * hi;
            float refinedZ = TraceDepth(refinedUV);
            float residual = rcp(lerp(invStart, invEnd, hi)) - refinedZ;
            float thickness = clamp(refinedZ * 0.01, 2.0, 14.0);
            if (refinedZ > 0 && residual >= 0 && residual < thickness) {
                float distance = length(ViewPosition(refinedUV, refinedZ) - p);
                float confidence = EdgeFade(refinedUV) * smoothstep(3, 10, distance) *
                    (1 - smoothstep(limit * 0.7, limit, distance)) * (1 - residual / thickness);
                if (confidence > 0) {
                    hitUV = refinedUV;
                    hitDepth = refinedZ;
                    hitDistance = distance;
                    hitConfidence = confidence;
                    break;
                }
            } else if (Reflection.z > 0 && refinedZ > 0 && residual >= thickness) {
                // The ray went behind something thicker than the screen can tell (the far side of a chair). Marching
                // on would take whatever lies past it as a confident hit; with DXR that is a miss, the ray-traced
                // hit sees the hidden side
                break;
            }
        }
        previous = t;
        previousZ = hitZ;
        previousDelta = separation;
    }
    if (hitConfidence <= 0) return miss;
    const bool skinned = Reflection.z > 0 && SkinnedAt(hitUV);
    const float3 hitLight = HitRadiance(hitUV, hitDepth, hitDistance, roughness, skinned);
    return float4(hitLight * hitConfidence, hitConfidence + (skinned ? 1 : 0));
}

float4 ReflectionComposite(float2 uv : TEXCOORD0) : COLOR0
{
    float4 scene = tex2Dlod(Scene, float4(uv, 0, 0));
    float4 spec = tex2Dlod(GBufferSpecular, float4(uv, 0, 0));
    const float mark = tex2Dlod(GBufferAlbedo, float4(uv, 0, 0)).a;
    if (max(spec.r, max(spec.g, spec.b)) < 0.02 || mark <= 0.5)
        return scene;
    float z = ViewZ(uv);
    // Camera-attached meshes have no matching world-space reflection history.
    // Preserve the native direct specular and environment lighting on them.
    if (z <= 0 || z > Settings.w || IsViewModel(mark, z)) return scene;

    float3 p = ViewPosition(uv, z);
    float3 n = SurfaceNormal(uv, p);
    if (dot(n, n) < 0.5) return scene;
    float4 stored = tex2Dlod(GBufferNormal, float4(uv, 0, 0));
    float2 q = max(0, (uv / Frame.xy - 0.5) * 0.5);
    float2 base = floor(q), f = frac(q);
    float3 radiance = 0;
    float total = 0, coverage = 0;
    float4 character = 0; // current-frame skinned hits, premultiplied by confidence
    const bool smooth = MaterialRoughness(spec.rgb, spec.a) < Reflection.w;
    if (smooth) {
        // Its own ray
        const float4 own = tex2Dlod(Reflections, float4(uv, 0, 0));
        if (own.a != 0) {
            radiance = own.rgb;
            total = 1;
            coverage = own.a > 1 ? own.a - 1 : max(own.a, 0);
            if (own.a > 1) character = float4(own.rgb, coverage);
        }
    }
    [loop]
    for (int i = 0; i < (smooth ? 0 : 4); ++i) {
        float2 corner = float2(i % 2, i / 2);
        float2 tap = min(base + corner, rcp(Temporal.zw) - 1);
        float2 sampleUV = ReceiverUV(tap);
        float4 sample = tex2Dlod(Reflections, float4(sampleUV, 0, 0));
        float4 tapNormal = tex2Dlod(GBufferNormal, float4(sampleUV, 0, 0));
        float4 tapSpec = tex2Dlod(GBufferSpecular, float4(sampleUV, 0, 0));
        float plane = dot(n, ViewPosition(sampleUV, ViewZ(sampleUV)) - p);
        float depthWeight = saturate(1 - abs(plane) / max(2, z * 0.006));
        float3 difference = tapNormal.xyz - stored.xyz;
        float normalWeight = saturate(1 - 5 * dot(difference, difference)) * (1 - abs(stored.a - tapNormal.a));
        float specWeight = saturate(1 - 3 * abs(spec.a - tapSpec.a));
        float2 w = lerp(1 - f, f, corner);
        float weight = sample.a != 0 ? w.x * w.y * depthWeight * normalWeight * specWeight : 0;
        radiance += sample.rgb * weight;
        total += weight;
        const float confidence = sample.a > 1 ? sample.a - 1 : max(sample.a, 0);
        coverage += confidence * weight;
        if (sample.a > 1) character += float4(sample.rgb, confidence) * weight;
    }
    const float normalization = max(total, 0.25);
    radiance /= normalization;
    coverage /= normalization;
    character /= normalization;
    if (Reflection.z > 0) {
        const float2 ndc = (uv - (0.5 + Jitter.zw) * Frame.xy) * float2(2, -2) + float2(-1, 1);
        const float4 clip = float4(ndc * z, Settings.x * z + Frame.w, z);
        const float4 old = float4(dot(PreviousProjection[0], clip), dot(PreviousProjection[1], clip),
            dot(PreviousProjection[2], clip), dot(PreviousProjection[3], clip));
        const float2 source = old.xy / max(old.w, 1e-4) * float2(0.5, -0.5) + 0.5 + (0.5 + Jitter.xy) * Frame.xy;
        if (old.w > 0) {
            float3 raySum = 0;
            float rayWeight = 0;
            float4 sky = 0;
            if (all(source > 0) && all(source < 1)) {
                // Gather the previous full-resolution DXR result at the reprojected receiver.
                const float2 oldQ = max(0, source / Frame.xy - 0.5);
                const float2 oldBase = floor(oldQ), oldF = frac(oldQ);
                [unroll]
                for (int j = 0; j < 4; ++j) {
                    const float2 corner = float2(j % 2, j / 2);
                    const float2 tap = min(oldBase + corner, rcp(Frame.xy) - 1);
                    const float4 sample = tex2Dlod(RayReflections, float4((tap + 0.5) * Frame.xy, 0, 0));
                    const float2 w = lerp(1 - oldF, oldF, corner);
                    // dx12-render-helper stores signed linear viewDepth in meters; old.w is linear view Z in cm
                    const float sampleDepth = abs(sample.a) * 100.0;
                    const float depthWeight = saturate(1 - abs(sampleDepth - old.w) / max(4, old.w * 0.025));
                    const float weight = w.x * w.y * depthWeight;
                    // Negative depth is a sky miss. Its optional glow is additive
                    // and a black miss must never attenuate a valid surface.
                    if (sample.a < 0) sky += float4(sample.rgb, 1) * weight;
                    if (sample.a > 0) {
                        raySum += sample.rgb * weight;
                        rayWeight += weight;
                    }
                }
            }
            // Fill small disocclusions from nearby receivers at matching depth.
            // Preserve a confirmed sky miss instead of copying adjacent geometry.
            if (rayWeight + sky.a <= 0) {
                const float2 centre = clamp(source, Frame.xy, 1 - Frame.xy);
                const float2 directions[8] = {float2(1, 0), float2(-1, 0), float2(0, 1), float2(0, -1),
                    float2(0.7, 0.7), float2(-0.7, 0.7), float2(0.7, -0.7), float2(-0.7, -0.7)};
                // Keep one copy of the eight taps within the ps_3_0 instruction budget.
                [loop]
                for (int ring = 1; ring <= 2; ++ring) {
                    if (rayWeight > 0) break;
                    const float radius = ring * 2.0; // 2 px and 4 px only
                    const float tolerance = max(6, old.w * 0.04 * ring);
                    [unroll]
                    for (int k = 0; k < 8; ++k) {
                        const float2 tapUV = centre + directions[k] * radius * Frame.xy;
                        if (any(tapUV <= 0) || any(tapUV >= 1)) continue;
                        const float4 sample = tex2Dlod(RayReflections, float4(tapUV, 0, 0));
                        if (sample.a <= 0) continue;
                        const float sampleDepth = abs(sample.a) * 100.0;
                        const float weight = saturate(1 - abs(sampleDepth - old.w) / tolerance);
                        raySum += sample.rgb * weight;
                        rayWeight += weight;
                    }
                }
            }
            // Keep the same lighting on both sides of a screen-space occluder.
            // Reprojection confidence depends on the receiver alone. Animated
            // characters keep their current pose over the traced background.
            if (rayWeight > 0) {
                const float reliable = smoothstep(0, 0.5, rayWeight);
                const float3 traced = character.rgb + (1 - saturate(character.a)) * (raySum / rayWeight);
                radiance = lerp(radiance, traced, reliable);
                coverage = lerp(coverage, 1, reliable);
            } else {
                radiance += sky.rgb * (1 - saturate(coverage));
            }
        }
    }

    float roughness = MaterialRoughness(spec.rgb, spec.a);
    if (Reflection.z > 0) {
        // A white LDR texel can stand for up to 25 times white after the HDR expansion. The narrow reflection rays
        // carry that full peak onto rough walls, where a bright lamp should spread over a much wider lobe.
        // Bring the peaks towards their LDR range as the receiver gets rougher, scaling RGB together.
        const float peak = max(radiance.r, max(radiance.g, radiance.b));
        const float ldrScale = min(1, CompressLinear(peak.xxx).r / max(peak, 1e-4));
        radiance *= lerp(1, ldrScale, smoothstep(0.50, 0.72, roughness));
    }
    float3 f0 = min(spec.rgb * spec.rgb * 0.55, 0.65);
    float grazing = 1 - saturate(dot(n, normalize(-p)));
    float3 f90 = saturate(f0 * 4 + 0.04) * (1 - 0.85 * roughness);
    float3 fresnel = lerp(f0, max(f0, f90), pow(grazing, 5));
    float3 reflectFactor = fresnel * Reflection.x * (1 - 0.72 * roughness) *
        (1 - smoothstep(ReflectionFadeStart, ReflectionFadeEnd, roughness));
    float3 light = radiance * reflectFactor;
    // Energy-conserving attenuation of the underlying scene where a reflection hit exists, so dark reflected
    // silhouettes (lamp shades, stems, furniture) read clearly over brightly lit metallic panels.
    float3 baseKeep = 1 - saturate(reflectFactor * 0.65) * saturate(coverage);
    if (Reflection.z > 0) return float4(PackHdr(UnpackHdr(scene.rgb) * baseKeep + light), scene.a);
    return float4(sqrt(saturate(scene.rgb * scene.rgb * baseKeep + light)), scene.a);
}
