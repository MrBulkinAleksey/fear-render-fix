// Screen-space diffuse bounce for the lit LDR scene in three passes:
//   IndirectTrace    half resolution: taps on nearby geometry around the pixel's hemisphere, with a depth test along
//                    their path; the pattern turns every frame
//   IndirectRayTrace instead of it: rays over the hemisphere marched through the depth until they hit a surface facing
//                    them, which gives its light and last frame's bounce back (several bounces over frames)
//   IndirectTemporal half resolution: this frame's trace blended into the reprojected history (camera, or a moving
//                    object's own motion where the depth pass wrote it), rejected where the depth does not match
//   IndirectLight    full resolution: the history upsampled with depth weights, added to the scene
sampler2D Scene : register(s0);    // the scene before this pass
sampler2D Depth : register(s1);    // Sikkmod's packed depth
sampler2D Trace : register(s2);    // this frame's half-resolution trace: bounce, view depth
sampler2D History : register(s3);  // accumulated bounce, view depth
sampler2D Motion : register(s4);   // object_motion.hlsl's encoding, when Movement.x is set
sampler2D OcclusionHistory : register(s5); // accumulated ambient occlusion (.r), view depth
sampler2D GBufferNormal : register(s6);    // gbuffer.hpp: world normal * 0.5 + 0.5, alpha 1 where the ambient pass drew
sampler2D GBufferAlbedo : register(s7);    // the diffuse map's colour, alpha 1 where the ambient pass drew
float4 Frame : register(c0);       // inverse render size, packed Z scale, Z intercept
float4 Project : register(c1);     // reciprocal projection scale X/Y, projection center X/Y
float4 Settings : register(c2);    // clip Z slope, intensity, radius, max view distance
float4 Temporal : register(c3);    // frame's pattern turn (0-1), history valid, inverse half size
float4 Reproject[4] : register(c4); // previous clip position from this frame's clip position
float4 Movement : register(c8);    // object motion present, unused, unused, blend of a new frame
float4 Occlusion : register(c9);   // ambient occlusion: radius in game units, strength, thin occluders, unused
float4 WorldToView[3] : register(c10); // rows: the view's right, up and forward axes in world space
float4 GBuffer : register(c13);    // x G-buffer present, y its albedo reads back linear, z the composite uses DXR bounce
float4 Rays : register(c15);       // IndirectRayTrace: ray length and surface thickness in game units, share of last
                                   // frame's bounce a hit gives back, unused

float4 RayReproject[4] : register(c16);
float4 RayJitter : register(c20); // previous and current shifts in render pixels

#include "scene_view.hlsli"

// The full-resolution pixel a half-resolution one stands for: the top left of its 2x2 block
float2 FullUV(float2 halfUV)
{
    return halfUV - 0.5 * Frame.xy;
}

float4 IndirectTrace(float2 halfUV : TEXCOORD0, float2 pixel : VPOS) : COLOR0
{
    float2 uv = FullUV(halfUV);
    float z = ViewZ(uv);
    if (z <= 0 || z >= Settings.w) return 0;
    float3 p = ViewPosition(uv, z);
    float3 n = SurfaceNormal(uv, p);
    if (dot(n, n) < 0.5) return float4(0, 0, 0, z);

    float radius = Settings.z;
    float2 screenRadius = min(radius * 0.5 / (Project.xy * z), 0.12);
    // Interleaved gradient noise of the pixel, moved along the frame's golden-ratio step
    float noise = frac(52.9829189 * frac(dot(pixel, float2(0.06711056, 0.00583715))) + Temporal.x);
    float angle = noise * 6.2831853;
    float2 direction = float2(cos(angle), sin(angle));
    float3 bounce = 0;
    [loop]
    for (int i = 0; i < 16; ++i) {
        // Four rings out to the radius, 0.6 of a turn between taps
        float ring = (fmod(i, 4) + 0.5 + 0.5 * noise) * 0.25;
        float2 tap = uv + direction * screenRadius * ring;
        direction = float2(direction.x * -0.809017 - direction.y * 0.5877853, direction.x * 0.5877853 + direction.y * -0.809017);
        if (any(tap <= 0) || any(tap >= 1)) continue;
        float farZ = ViewZ(tap);
        if (farZ <= 0) continue;
        float3 q = ViewPosition(tap, farZ);
        float3 d = q - p;
        float dist2 = dot(d, d);
        if (dist2 < 16 || dist2 >= radius * radius) continue;
        float cosine = saturate((dot(n, d) * rsqrt(dist2) - 0.07) * 1.08);
        if (cosine <= 0) continue;

        // Something nearer than the path at its quarter or middle hides the tap
        float3 quarter = lerp(p, q, 0.35);
        float3 mid = (p + q) * 0.5;
        float quarterDepth = ViewZ(ViewUV(quarter));
        float midDepth = ViewZ(ViewUV(mid));
        float slack = 4 + sqrt(dist2) * 0.08;
        if ((quarterDepth > 0 && quarterDepth < quarter.z - slack) || (midDepth > 0 && midDepth < mid.z - slack)) continue;

        float3 light = tex2Dlod(Scene, float4(tap, 0, 0)).rgb;
        float weight = cosine * (1 - dist2 / (radius * radius));
        bounce += light * light * weight;
    }
    return float4(bounce / 16, z);
}

// Interleaved gradient noise of a pixel, moved along the frame's step
float PixelNoise(float2 pixel, float turn)
{
    return frac(52.9829189 * frac(dot(pixel, float2(0.06711056, 0.00583715))) + turn);
}

// Rays as in FusionFix's SSGI_PS: four per half-resolution pixel, cosine weighted around the surface's normal (each ray
// counts the same), marched in steps that grow along the ray. A ray stops at the first surface it passes behind by less
// than the surface's thickness and that faces it, and brings back that surface's light: the lit scene, and from the
// history of the last frame the bounce that surface received, times its albedo. The light thus bounces on from frame
// to frame. Rays that leave the screen or reach nothing bring nothing; the temporal pass adds the frames up.
float4 IndirectRayTrace(float2 halfUV : TEXCOORD0, float2 pixel : VPOS) : COLOR0
{
    float2 uv = FullUV(halfUV);
    float z = ViewZ(uv);
    if (z <= 0 || z >= Settings.w) return 0;
    float3 p = ViewPosition(uv, z);
    float3 n = SurfaceNormal(uv, p);
    if (dot(n, n) < 0.5) return float4(0, 0, 0, z);
    float3 up = abs(n.y) < 0.999 ? float3(0, 1, 0) : float3(1, 0, 0);
    float3 T = normalize(cross(up, n));
    float3 B = cross(n, T);
    // Off the surface by more with distance, as the packed depth gets coarser; otherwise rays hit their own surface
    float3 start = p + n * (1 + z * 0.004);
    float noise = PixelNoise(pixel, Temporal.x);
    float noise2 = PixelNoise(pixel.yx + float2(17, 59), Temporal.x * 1.618034);
    float3 sum = 0;
    [loop]
    for (int r = 0; r < 4; ++r) {
        float u1 = frac(noise + r * 0.618034);
        float u2 = frac(noise2 + r * 0.7548777);
        float phi = 6.2831853 * u1;
        float sinTheta = sqrt(u2);
        float3 dir = T * (cos(phi) * sinTheta) + B * (sin(phi) * sinTheta) + n * sqrt(1 - u2);
        // A ray heading towards the camera stops short of it
        float len = Rays.x;
        if (dir.z < 0) len = min(len, (start.z - 4) / -dir.z);
        if (len <= 0) continue;

        float previousZ = start.z;
        [loop]
        for (int i = 0; i < 12; ++i) {
            // Denser next to the surface, still reaching the ray's end
            float s = (i + noise) / 12;
            float t = s * sqrt(s);
            float3 q = start + dir * (len * t);
            float2 tap = ViewUV(q);
            if (any(tap <= 0) || any(tap >= 1)) break;
            float sceneZ = ViewZ(tap);
            float thickness = abs(q.z - previousZ) + Rays.y + q.z * 0.01;
            previousZ = q.z;
            float behind = q.z - sceneZ;
            if (sceneZ <= 0 || behind <= 0 || behind >= thickness) continue;

            // Only a surface facing the ray lights it: next to its start, and along a floor seen at a grazing angle
            // where a row of pixels spans a long stretch of depth, a ray lands behind the surface it left, which then
            // lit itself in its own colour. Such a sample is no hit and the ray marches on. The normal is the
            // G-buffer's, or one from the depth where the ambient pass did not draw.
            float4 hitNormal = GBuffer.x > 0 ? tex2Dlod(GBufferNormal, float4(tap, 0, 0)) : 0;
            float3 m;
            if (hitNormal.a > 0.5) {
                float3 world = hitNormal.xyz * 2 - 1;
                m = float3(dot(WorldToView[0].xyz, world), dot(WorldToView[1].xyz, world), dot(WorldToView[2].xyz, world));
            } else {
                m = ReceiverNormal(tap, ViewPosition(tap, sceneZ));
            }
            if (dot(m, dir) > -0.1 * length(m)) continue;

            float3 light = tex2Dlod(Scene, float4(tap, 0, 0)).rgb;
            light *= light;
            if (Temporal.y > 0 && Rays.z > 0) {
                // Last frame's bounce at the hit, where the history holds the same surface
                float2 ndc = q.xy / (q.z * Project.xy) + Project.zw;
                float4 clip = float4(ndc * q.z, Settings.x * q.z + Frame.w, q.z);
                float4 old = float4(dot(Reproject[0], clip), dot(Reproject[1], clip), dot(Reproject[2], clip), dot(Reproject[3], clip));
                float2 previousUV = old.w > 1e-4 ? (old.xy / old.w) * float2(0.5, -0.5) + 0.5 + 0.5 * Frame.xy : -1;
                float4 history = tex2Dlod(History, float4(previousUV + 0.5 * Frame.xy, 0, 0));
                if (all(previousUV > 0) && all(previousUV < 1) && history.a > 0 && abs(history.a - old.w) < 0.06 * old.w + 4) {
                    float4 albedo = GBuffer.x > 0 ? tex2Dlod(GBufferAlbedo, float4(tap, 0, 0)) : 0;
                    float3 linearAlbedo = albedo.a > 0.5 ? (GBuffer.y > 0 ? albedo.rgb : albedo.rgb * albedo.rgb) : 0.2;
                    light += linearAlbedo * min(history.rgb, 1) * Rays.z;
                }
            }
            // Fades out towards the ray's end, not along it
            sum += min(light, 1) * (1 - t * t);
            break;
        }
    }
    return float4(sum / 4, z);
}

float FastAcos(float x)
{
    float a = abs(x);
    float r = (-0.156583 * a + 1.570796) * sqrt(1.0 - a);
    return x >= 0.0 ? r : 3.14159265 - r;
}

// Ground truth ambient occlusion as in FusionFix's AO.fx (Jimenez et al. 2016, after Intel's XeGTAO): in a few slices
// through the view direction the highest horizon on either side is found by stepping across the screen, and the
// cosine-weighted share of the hemisphere between the two horizons is integrated exactly. A corner or the seam where
// a wall meets the floor darkens as much as it is closed in; open surfaces keep their light.
float4 AmbientOcclusionTrace(float2 halfUV : TEXCOORD0, float2 pixel : VPOS) : COLOR0
{
    float2 uv = FullUV(halfUV);
    float z = ViewZ(uv);
    if (z <= 0 || z >= Settings.w) return float4(1, 1, 1, z > 0 ? z : 0);
    float3 C = ViewPosition(uv, z);
    float3 n = SurfaceNormal(uv, C);
    if (dot(n, n) < 0.5) return float4(1, 1, 1, z);

    float3 viewV = normalize(-C);
    float pixelsPerUnit = 0.5 / (Project.y * z * Frame.y);
    float radiusPx = min(Occlusion.x * pixelsPerUnit, 0.25 / Frame.y);
    if (radiusPx < 1) return float4(1, 1, 1, z);
    float falloffRange = 0.615 * Occlusion.x;
    float falloffMul = -1 / falloffRange;
    float falloffAdd = (Occlusion.x - falloffRange) / falloffRange + 1;

    // Interleaved gradient noise of the pixel, moved every frame; the temporal pass adds the frames up
    float noiseSlice = frac(52.9829189 * frac(dot(pixel, float2(0.06711056, 0.00583715))) + Temporal.x);
    float noiseStep = frac(52.9829189 * frac(dot(pixel.yx + float2(5, 13), float2(0.06711056, 0.00583715))) + Temporal.x * 1.618034);
    float visibility = 0;
    [loop]
    for (int slice = 0; slice < 3; ++slice) {
        float phi = (slice + noiseSlice) * (3.14159265 / 3);
        float2 omega = float2(cos(phi), sin(phi));
        // The slice's direction in view space: where a step along omega on the screen leads at this depth
        float3 dirV = ViewPosition(uv + omega * Frame.xy, z) - C;
        float3 orthoDir = normalize(dirV - dot(dirV, viewV) * viewV);
        float3 axis = normalize(cross(orthoDir, viewV));
        float3 projN = n - axis * dot(n, axis);
        float projLen = length(projN);
        float cosN = saturate(dot(projN, viewV) / max(projLen, 1e-4));
        float angN = (dot(orthoDir, projN) >= 0 ? 1 : -1) * FastAcos(cosN);
        float lowCos0 = cos(angN + 1.5707963);
        float lowCos1 = cos(angN - 1.5707963);
        float horizonCos0 = lowCos0, horizonCos1 = lowCos1;
        [loop]
        for (int step = 0; step < 4; ++step) {
            float t = (step + noiseStep) / 4;
            float offsetPx = max(t * t * radiusPx, step + 1.0);
            float2 tap0 = uv + omega * offsetPx * Frame.xy, tap1 = uv - omega * offsetPx * Frame.xy;
            float z0 = ViewZ(tap0), z1 = ViewZ(tap1);
            float3 delta0 = z0 > 0 ? ViewPosition(tap0, z0) - C : 0;
            float3 delta1 = z1 > 0 ? ViewPosition(tap1, z1) - C : 0;
            float len0 = length(delta0), len1 = length(delta1);
            // Thin occluders (pipes, railings) fade out sooner in front and behind
            float3 thin = float3(1, 1, 1 + Occlusion.z);
            float fall0 = len0 > 0 ? saturate(length(delta0 * thin) * falloffMul + falloffAdd) : 0;
            float fall1 = len1 > 0 ? saturate(length(delta1 * thin) * falloffMul + falloffAdd) : 0;
            horizonCos0 = max(horizonCos0, lerp(lowCos0, dot(delta0, viewV) / max(len0, 1e-4), fall0));
            horizonCos1 = max(horizonCos1, lerp(lowCos1, dot(delta1, viewV) / max(len1, 1e-4), fall1));
        }
        float h0 = -FastAcos(horizonCos1);
        float h1 = FastAcos(horizonCos0);
        h0 = angN + clamp(h0 - angN, -1.5707963, 1.5707963);
        h1 = angN + clamp(h1 - angN, -1.5707963, 1.5707963);
        float sinN = sin(angN);
        float arc0 = (cosN + 2 * h0 * sinN - cos(2 * h0 - angN)) * 0.25;
        float arc1 = (cosN + 2 * h1 * sinN - cos(2 * h1 - angN)) * 0.25;
        visibility += projLen * (arc0 + arc1);
    }
    float ao = saturate(visibility / 3);
    // Fade out towards the far end, as the bounce does
    ao = lerp(ao, 1, saturate((z - 0.75 * Settings.w) / (0.25 * Settings.w)));
    return float4(ao, ao, ao, z);
}

float4 IndirectTemporal(float2 halfUV : TEXCOORD0) : COLOR0
{
    float4 current = tex2Dlod(Trace, float4(halfUV, 0, 0));
    float z = current.a;
    if (z <= 0 || Temporal.y <= 0) return current;

    // The current trace's neighbourhood bounds the history: little ghosting where the lighting changed
    float3 low = current.rgb, high = current.rgb;
    float2 offsets[4] = {float2(Temporal.z, 0), float2(-Temporal.z, 0), float2(0, Temporal.w), float2(0, -Temporal.w)};
    for (int i = 0; i < 4; ++i) {
        float3 neighbour = tex2Dlod(Trace, float4(halfUV + offsets[i], 0, 0)).rgb;
        low = min(low, neighbour);
        high = max(high, neighbour);
    }

    float2 uv = FullUV(halfUV);
    float2 ndc = (uv - 0.5 * Frame.xy) * float2(2, -2) + float2(-1, 1);
    float4 clip = float4(ndc * z, Settings.x * z + Frame.w, z);
    float4 old = float4(dot(Reproject[0], clip), dot(Reproject[1], clip), dot(Reproject[2], clip), dot(Reproject[3], clip));
    float2 previousUV = old.w > 1e-4 ? (old.xy / old.w) * float2(0.5, -0.5) + 0.5 + 0.5 * Frame.xy : -1;
    float expected = old.w;
    if (Movement.x > 0) {
        // A moving object's own motion: bytes (x high, x low, y high, y low) in 1/32 pixel from -1024
        float4 bytes = round(tex2Dlod(Motion, float4(uv, 0, 0)) * 255);
        if (dot(bytes, 1) > 0) {
            float2 moved = float2(bytes.r * 256 + bytes.g, bytes.b * 256 + bytes.a) / 32 - 1024;
            previousUV = uv + moved * Frame.xy;
            expected = z;
        }
    }
    float4 history = tex2Dlod(History, float4(previousUV + 0.5 * Frame.xy, 0, 0));
    bool inside = all(previousUV > 0) && all(previousUV < 1);
    bool sameSurface = history.a > 0 && abs(history.a - expected) < 0.06 * expected + 2;
    if (!inside || !sameSurface) return current;
    return float4(lerp(clamp(history.rgb, low, high), current.rgb, Movement.w), z);
}

float4 IndirectLight(float2 uv : TEXCOORD0) : COLOR0
{
    float4 base = tex2Dlod(Scene, float4(uv, 0, 0));
    float z = ViewZ(uv);
    if (z <= 0 || z >= Settings.w) return base;

    // The four nearest half-resolution texels, weighted by distance and by how close their depth is to this pixel's
    float2 halfSize = 1 / Temporal.zw;
    float2 position = (uv - 0.5 * Frame.xy) * halfSize;
    float2 previousPosition = position;
    float previousZ = z;
    bool previousValid = true;
    float edgeCoverage = 1;
    if (GBuffer.z > 0 || GBuffer.w > 0) {
        // The helper's textures were traced at the previous camera. Reject disocclusions before adding light.
        float clipZ = (Settings.x * z + Frame.w) * (255.0 / 256.0);
        float w = (clipZ - Frame.w) / Settings.x;
        float2 ndc = (uv - (0.5 + RayJitter.zw) * Frame.xy) * float2(2, -2) + float2(-1, 1);
        float4 clip = float4(ndc * w, clipZ, w);
        float4 old = float4(dot(RayReproject[0], clip), dot(RayReproject[1], clip),
                            dot(RayReproject[2], clip), dot(RayReproject[3], clip));
        float2 oldPixel = (old.xy / max(old.w, 1e-4) * float2(0.5, -0.5) + 0.5) / Frame.xy + RayJitter.xy;
        previousZ = old.w;
        if (Movement.x > 0) {
            float4 bytes = round(tex2Dlod(Motion, float4(uv, 0, 0)) * 255);
            if (dot(bytes, 1) > 0) {
                float2 motion = float2(bytes.r * 256 + bytes.g, bytes.b * 256 + bytes.a) / 32 - 1024;
                oldPixel = uv / Frame.xy - 0.5 + motion + RayJitter.xy - RayJitter.zw;
            }
        }
        previousValid = old.w > 0 && all(oldPixel >= 0) && all(oldPixel < 1 / Frame.xy);
        float2 edge = min(oldPixel, 1 / Frame.xy - 1 - oldPixel);
        edgeCoverage = previousValid ? saturate((min(edge.x, edge.y) + 0.5) * 0.25) : 0;
        previousPosition = oldPixel * 0.5;
    }
    float3 bounce = 0;
    float occlusion = 0;
    float total = 0, occlusionTotal = 0;
    float2 bouncePosition = GBuffer.z > 0 ? previousPosition : position;
    float2 aoPosition = GBuffer.w > 0 ? previousPosition : position;
    for (int i = 0; i < 4; ++i) {
        float2 o = float2(i % 2, i / 2);
        float2 bw = lerp(1 - frac(bouncePosition), frac(bouncePosition), o);
        float4 tap = tex2Dlod(History, float4((floor(bouncePosition) + o + 0.5) * Temporal.zw, 0, 0));
        float bz = GBuffer.z > 0 ? previousZ : z;
        float weight = GBuffer.z > 0
            ? bw.x * bw.y * (tap.a > 0 ? saturate(1 - abs(tap.a - bz) / (0.025 * bz + 2)) : 0)
            : bw.x * bw.y * (tap.a > 0 ? exp(-abs(tap.a - z) / (0.03 * z + 1)) : 0) + 1e-5;
        bounce += tap.rgb * weight;
        total += weight;
        float2 aw = lerp(1 - frac(aoPosition), frac(aoPosition), o);
        float4 seen = tex2Dlod(OcclusionHistory, float4((floor(aoPosition) + o + 0.5) * Temporal.zw, 0, 0));
        float az = GBuffer.w > 0 ? previousZ : z;
        float aoWeight = GBuffer.w > 0
            ? aw.x * aw.y * (seen.a > 0 ? saturate(1 - abs(seen.a - az) / (0.025 * az + 2)) : 0)
            : aw.x * aw.y * (seen.a > 0 ? exp(-abs(seen.a - z) / (0.03 * z + 1)) : 0) + 1e-5;
        occlusion += (1 - seen.r) * aoWeight;
        occlusionTotal += aoWeight;
    }
    bounce /= max(total, 1e-5);
    if (GBuffer.z > 0) {
        // DXR describes the previous view. Fill missing coverage on the current surface,
        // including the border revealed by stepping back and the far side of a doorway.
        float coverage = edgeCoverage * smoothstep(0, 0.75, total);
        [branch] if (coverage < 1) {
            float3 current = 0;
            float currentWeight = 0;
            for (int j = 0; j < 4; ++j) {
                float2 o = float2(j % 2, j / 2);
                float2 bw = lerp(1 - frac(position), frac(position), o);
                float4 tap = tex2Dlod(Trace, float4((floor(position) + o + 0.5) * Temporal.zw, 0, 0));
                float weight = tap.a > 0 ? bw.x * bw.y * exp(-abs(tap.a - z) / (0.03 * z + 1)) : 0;
                current += tap.rgb * weight;
                currentWeight += weight;
            }
            bounce = lerp(current / max(currentWeight, 1e-5), bounce, coverage);
        }
    }
    occlusion = 1 - ((GBuffer.w <= 0 || previousValid) ? occlusion / max(occlusionTotal, GBuffer.w > 0 ? 0.25 : 1e-5) : 0);
    // Light surfaces bounce light into their own corners and darken less there (Jimenez et al. 2016's multiple
    // bounce fit, with the scene's luminance for the albedo, as FusionFix's MultiBounce)
    // The material's own colour where the G-buffer holds it, the lit scene's otherwise
    float4 material = GBuffer.x > 0 ? tex2Dlod(GBufferAlbedo, float4(uv, 0, 0)) : 0;
    bool known = material.a > 0.5;
    float albedo = dot(known ? material.rgb : base.rgb, float3(0.2126, 0.7152, 0.0722));
    float3 fit = float3(2.0404 * albedo - 0.3324, -4.7951 * albedo + 0.6417, 2.7552 * albedo + 0.6903);
    float multiBounce = max(occlusion, ((occlusion * fit.x + fit.y) * occlusion + fit.z) * occlusion);
    float darken = lerp(1, saturate(multiBounce), Occlusion.y);

    float fade = saturate((Settings.w - z) / (0.25 * Settings.w));
    // Light a surface receives comes back by its albedo: in linear terms the diffuse map's colour squared; without the
    // G-buffer, an estimate from the lit colour as before. Read through sRGB conversion it is linear already.
    float3 linearAlbedo = GBuffer.y > 0 ? material.rgb : material.rgb * material.rgb;
    float3 receiver = known ? linearAlbedo : sqrt(max(base.rgb, 0.025));
    float3 incoming = min(bounce, 0.25);
    if (GBuffer.z > 0) {
        // Keep the new highlight energy, with a soft limit that scales RGB together.
        const float peak = max(bounce.r, max(bounce.g, bounce.b));
        incoming = bounce / (1 + 2 * max(0, peak - 0.25));
    }
    float3 color = sqrt(saturate(base.rgb * base.rgb * darken + incoming * receiver * Settings.y * fade));
    return float4(color, base.a);
}
