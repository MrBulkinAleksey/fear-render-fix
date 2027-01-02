// Feed the same validated F.E.A.R. billboards to the primary pass and DXR.
// Only replace complete smoke draws. Keep mixed batches and additive FX native.
namespace smoke {
using Vec = std::array<float, 3>;
struct Corner {
    Vec world;
    float uv[2];
    DWORD color;
};

struct Cloud {
    Vec center, color;
    float radius, alpha;
    Vec renderCenter;
};
std::vector<Cloud> batch;

void Reflect(const Cloud& cloud, bool additive, const float* lighting)
{
    const auto& [nativeCenter, color, radius, alpha, renderCenter] = cloud;
    const auto& center = lighting ? renderCenter : nativeCenter;
    if (alpha < 0.04f || radius < 3.0f) return;
    auto col = color;
    if (lighting)
        for (unsigned j = 0; j < 3; ++j) col[j] *= 0.65f + 0.85f * lighting[j];
    const float signedAlpha = additive ? -std::min(alpha, 0.85f) : std::min(alpha * 0.45f, 0.50f);
    // Merge nearby overlapping sprites of the same blend mode into one cloud sphere.
    bool merged = false;
    for (auto& existing : rtFrameParticles) {
        if ((existing.alpha < 0) != additive) continue;
        const float dx = existing.position[0] - center[0];
        const float dy = existing.position[1] - center[1];
        const float dz = existing.position[2] - center[2];
        const float mergeDist = 0.65f * (existing.radius + radius);
        if (dx * dx + dy * dy + dz * dz <= mergeDist * mergeDist) {
            const float wNew = std::abs(signedAlpha), wOld = std::abs(existing.alpha);
            const float invW = 1.0f / std::max(wOld + wNew, 1e-4f);
            for (int c = 0; c < 3; ++c) {
                existing.position[c] = (existing.position[c] * wOld + center[c] * wNew) * invW;
                existing.color[c] = (existing.color[c] * wOld + col[c] * wNew) * invW;
            }
            existing.radius = std::min(std::max(existing.radius, radius) * 1.04f, 180.0f);
            if (additive) existing.alpha = -std::min(-existing.alpha + wNew * 0.35f, 1.0f);
            else existing.alpha = std::min(existing.alpha + (1.0f - existing.alpha) * signedAlpha * 0.45f, 0.55f);
            merged = true;
            break;
        }
    }
    if (!merged && rtFrameParticles.size() < 256) {
        rt_link::Particle p{};
        std::copy(center.begin(), center.end(), p.position);
        p.radius = radius;
        std::copy(col.begin(), col.end(), p.color);
        p.alpha = signedAlpha;
        rtFrameParticles.push_back(p);
    }
}

struct Vertex {
    float x, y, z, rhw;
    DWORD color;
    float atlas[4], volume[4], lighting[4], source[4];
};
constexpr DWORD Format = D3DFVF_XYZRHW | D3DFVF_DIFFUSE | D3DFVF_TEX4 |
    D3DFVF_TEXCOORDSIZE4(0) | D3DFVF_TEXCOORDSIZE4(1) | D3DFVF_TEXCOORDSIZE4(2) | D3DFVF_TEXCOORDSIZE4(3);
static_assert(sizeof(Vertex) == 84);

IDirect3DDevice9* owner = nullptr;
IDirect3DPixelShader9* shader = nullptr;
IDirect3DStateBlock9* state = nullptr;
IDirect3DVolumeTexture9* noise = nullptr;
std::vector<Vertex> triangles;

float Dot(const Vec& a, const Vec& b)
{
    return a[0]*b[0] + a[1]*b[1] + a[2]*b[2];
}

Vec Delta(const Vec& a, const Vec& b)
{
    return {a[0]-b[0], a[1]-b[1], a[2]-b[2]};
}

float FlowPhase()
{
    return float(cloudFrameTime % 100000u) * 0.00001f;
}

// A continuous curl field bends neighbouring puffs together. Keep the small
// particles at the emitter anchored and cap the drift of large clouds (cm).
Vec Advect(const Vec& p, float radius)
{
    const float amplitude = std::clamp((radius - 4.0f) * 0.24f, 0.0f, 12.0f);
    const float t = FlowPhase() * 6.2831853f;
    const float x = 0.056f*p[0] + 23.0f*t;
    const float y = 0.071f*p[1] - 31.0f*t;
    const float z = 0.049f*p[2] + 17.0f*t;
    return {p[0] + amplitude * (std::sin(y) + 0.45f*std::cos(z)),
            p[1] + amplitude * (std::sin(z) + 0.65f*std::cos(x)),
            p[2] + amplitude * (std::sin(x) + 0.45f*std::cos(y))};
}

// Accumulate the colour of the current lamp draws. Weight the incident
// direction by power so crossing between lamps does not flip the shadows.
struct Illumination {
    Vec color{}, direction{};
};
Illumination Lighting(const Vec& center)
{
    Illumination result;
    for (const auto& lamp : rtFrameLights) {
        if (!(lamp.inverseRadius > 0.0f)) continue;
        const Vec toLamp{lamp.position[0]-center[0],lamp.position[1]-center[1],lamp.position[2]-center[2]};
        const float d2 = Dot(toLamp,toLamp);
        float weight = 1.0f - d2 * lamp.inverseRadius * lamp.inverseRadius;
        if (!(weight > 0.0f)) continue;
        weight *= weight;
        const float inv = 1.0f / std::sqrt(std::max(d2, 0.01f));
        if (lamp.type == rt_link::Spot) {
            const auto& row = lamp.projection[2];
            const Vec axis{row[0], row[1], row[2]};
            const float length = std::sqrt(Dot(axis,axis));
            if (!(length > 1e-5f)) continue;
            const float cosine = -Dot(toLamp,axis) * inv / length;
            const float cone = std::clamp((cosine - 0.78f) / 0.18f, 0.0f, 1.0f);
            weight *= cone * cone * (3.0f - 2.0f * cone);
        }
        const float power = weight * std::max({lamp.color[0],lamp.color[1],lamp.color[2]});
        for (unsigned j = 0; j < 3; ++j) {
            result.color[j] += weight * lamp.color[j];
            result.direction[j] += power * toLamp[j] * inv;
        }
    }
    const float inv = 1.0f / std::sqrt(std::max(0.01f, Dot(result.direction,result.direction)));
    for (unsigned j = 0; j < 3; ++j) {
        result.direction[j] *= inv;
        result.color[j] = 1.65f * result.color[j] / (1.0f + result.color[j]);
    }
    return result;
}

bool Append(const Corner (&corners)[4], const unsigned (&order)[6], const Cloud& cloud,
    const fsr_live::Camera& camera, const char*& reason)
{
    const auto light = Lighting(cloud.renderCenter);
    const auto diagonal = Delta(corners[0].world, cloud.center);
    Vertex quad[4]{};
    for (unsigned k = 0; k < 4; ++k) {
        auto& v = quad[k];
        const auto& c = corners[k];
        const auto diff = Delta(c.world, cloud.center);
        for (unsigned j = 0; j < 3; ++j) v.volume[j] = cloud.renderCenter[j] + diff[j];
        const auto project = [&](unsigned r) {
            const auto& row = camera.viewProjection[r];
            return float(row[0]*v.volume[0] + row[1]*v.volume[1] + row[2]*v.volume[2] + row[3]);
        };
        // RecoverCamera reports farPlane == 0 for an infinite projection.
        // D3D9's clip interval works for both finite and infinite cameras.
        const float z = project(2), w = project(3);
        if (!(std::isfinite(w) && w > 0.0f && z >= 0.0f && z <= w)) {
            reason = "clip-depth";
            return false;
        }
        v.rhw = 1.0f / w;
        v.x = (1.0f + project(0)*v.rhw + live.jitterNdc[0]) * (0.5f * live.width);
        v.y = (1.0f - project(1)*v.rhw - live.jitterNdc[1]) * (0.5f * live.height);
        v.z = z / w;
        v.color = c.color;
        if (!std::isfinite(c.uv[0]) || !std::isfinite(c.uv[1])) {
            reason = "invalid-uv";
            return false;
        }
        v.atlas[0] = c.uv[0];
        v.atlas[1] = c.uv[1];
        // The two in-plane axes come from the quad itself. Atlas frames may
        // be mirrored, rotated or occupy only a fraction of the source map.
        const float alignment = Dot(diff,diagonal) / Dot(diagonal,diagonal);
        v.atlas[2] = alignment > 0.5f ? 1.0f : alignment < -0.5f ? -1.0f : 0.0f;
        v.atlas[3] = 0.0f;
        for (unsigned j = 0; j < 3; ++j) {
            v.lighting[j] = light.color[j];
            v.source[j] = light.direction[j];
        }
        v.volume[3] = cloud.radius;
        v.lighting[3] = Dot(diff, light.direction) / cloud.radius;
        v.source[3] = w;
    }
    unsigned across = 0;
    for (auto& v : quad) {
        if (v.atlas[2] == 0.0f) v.atlas[3] = ++across == 1 ? 1.0f : -1.0f;
        v.atlas[2] *= 1.414214f;
        v.atlas[3] *= 1.414214f;
    }
    if (across != 2) {
        reason = "quad-axes";
        return false;
    }
    for (auto index : order) triangles.push_back(quad[index]);
    return true;
}
#include "smoke_plume.inl"
} // namespace smoke

void ReleaseSmoke()
{
    smoke::plume::Release();
    if (smoke::shader) IDirect3DPixelShader9_Release(smoke::shader);
    if (smoke::noise) IDirect3DVolumeTexture9_Release(smoke::noise);
    if (smoke::state) IDirect3DStateBlock9_Release(smoke::state);
    smoke::owner = nullptr;
    smoke::shader = nullptr;
    smoke::noise = nullptr;
    smoke::state = nullptr;
}

namespace smoke {
// Estimate extinction by adjacent puffs along the incoming light. Particle
// systems submit many thin layers, so a single puff rarely shadows itself
// enough to give a thick plume a darker core. Bound CPU work per particle.
void ShadeNeighbours()
{
    for (std::size_t i = 0; i < batch.size(); ++i) {
        const auto* source = triangles[i*6].source;
        const Vec dir{source[0],source[1],source[2]};
        if (Dot(dir,dir) < 0.5f) continue;
        float opticalDepth = 0.0f;
        const auto begin = i > 24 ? i - 24 : 0;
        const auto end = std::min(batch.size(),i + 25);
        for (std::size_t k = begin; k < end; ++k) {
            if (k == i) continue;
            const auto& other = batch[k];
            const auto offset = Delta(other.renderCenter,batch[i].renderCenter);
            const float along = Dot(offset,dir);
            if (along <= 0.0f || along > 4.0f * (batch[i].radius + other.radius)) continue;
            const float extent = other.radius + 0.25f * batch[i].radius;
            const float lateral = std::max(0.0f, Dot(offset,offset) - along*along);
            const float overlap = std::max(0.0f, 1.0f - lateral / (extent*extent));
            opticalDepth += other.alpha * overlap * overlap * std::min(1.0f, along/extent);
        }
        const float transmission = std::exp(-0.4f * std::min(opticalDepth, 4.0f));
        for (unsigned v = 0; v < 6; ++v)
            for (unsigned j = 0; j < 3; ++j) triangles[i*6+v].lighting[j] *= transmission;
    }
}

bool Render(IDirect3DDevice9* device, const fsr_live::Camera& camera, const Vec& forward, DWORD sampler)
{
    if (triangles.empty() || !SceneDepth() || !(live.clipDepthScale > 0) || !live.width || !live.height) return false;
    D3DVIEWPORT9 vp{};
    if (FAILED(IDirect3DDevice9_GetViewport(device, &vp)) || vp.X || vp.Y || vp.Width != live.width ||
        vp.Height != live.height || vp.MinZ > 0.001f || vp.MaxZ < 0.999f) return false;
    if (owner != device) {
        ReleaseSmoke();
        owner = device;
        HRESULT hr = IDirect3DDevice9_CreatePixelShader(device, SmokeBytecode, &shader);
        if (SUCCEEDED(hr)) hr = IDirect3DDevice9_CreateStateBlock(device, D3DSBT_ALL, &state);
        if (SUCCEEDED(hr)) {
            noise = reinterpret_cast<IDirect3DVolumeTexture9*>(cloudResources.DetailTexture());
            if (noise) IDirect3DVolumeTexture9_AddRef(noise);
            else hr = volumetric_clouds::CreateDetail(device, &noise);
        }
        if (FAILED(hr)) Log("error stage=volumetric-smoke-init hresult=0x%08X", unsigned(hr));
        else plume::Create(device);
    }
    if (!shader || !state || !noise) return false;
    IDirect3DBaseTexture9* sprite = nullptr;
    if (FAILED(IDirect3DDevice9_GetTexture(device, sampler, &sprite)) || !sprite) return false;
    D3DSURFACE_DESC desc{};
    const bool valid = IDirect3DBaseTexture9_GetType(sprite) == D3DRTYPE_TEXTURE &&
        SUCCEEDED(IDirect3DTexture9_GetLevelDesc(reinterpret_cast<IDirect3DTexture9*>(sprite), 0, &desc)) &&
        !(desc.Usage & D3DUSAGE_RENDERTARGET) && desc.Width >= 8 && desc.Height >= 8;
    if (!valid || FAILED(IDirect3DStateBlock9_Capture(state))) {
        IDirect3DBaseTexture9_Release(sprite);
        return false;
    }
    DWORD srgb = 0, sampleSrgb = 0;
    IDirect3DDevice9_GetRenderState(device, D3DRS_SRGBWRITEENABLE, &srgb);
    IDirect3DDevice9_GetSamplerState(device, sampler, D3DSAMP_SRGBTEXTURE, &sampleSrgb);
    LARGE_INTEGER prepareStart{};
    if (rtSmokeTiming) QueryPerformanceCounter(&prepareStart);
    plume::Pass pass{};
    const bool volume = plume::Prepare(pass, camera);
    // The volume marches shadows through the unattenuated field. Retain the
    // neighbour estimate for individual sprites and simplified DXR particles.
    if (!volume || rtReflections) ShadeNeighbours();
    const float phase = FlowPhase();
    const float constants[3][4] = {
        {1.0f/live.width, 1.0f/live.height, live.clipDepthScale, float(camera.zIntercept)},
        {forward[0], forward[1], forward[2], float(camera.zFromW)},
        {3.0f*phase, -12.0f*phase, 5.0f*phase, srgb ? 1.0f : 0.0f}
    };
    // Blend profiles by opacity over the whole emitter. Atlas animation
    // and particle sorting must not flip the material of a plume.
    float profile[4]{};
    float mass=0;
    for (const auto& puff : batch) {
        const float r=puff.color[0], b=puff.color[2];
        const float heat=std::clamp((r-1.6f*b-0.08f)*5.f,0.f,1.f);
        const float dust=(1.f-heat)*std::clamp((r-1.15f*b)*8.f,0.f,1.f);
        const float steam=(1.f-heat-dust)*std::clamp((b-0.45f)*5.f,0.f,1.f)*
            std::clamp((54.f-puff.radius)/24.f,0.f,1.f);
        const float smoke=1.f-steam-dust-heat;
        profile[0]+=puff.alpha*(0.55f*dust+0.18f*steam+0.30f*smoke+0.24f*heat);
        profile[1]+=puff.alpha*(0.74f*dust+0.88f*steam+smoke+1.12f*heat);
        profile[2]+=puff.alpha*(0.55f*dust+1.15f*steam+smoke+0.72f*heat);
        mass+=puff.alpha;
    }
    for (float& channel : profile) channel/=std::max(0.001f,mass);
    if (volume && pass.useGpu) plume::timings.Begin(prepareStart);
    HRESULT hr = IDirect3DDevice9_SetVertexShader(device, nullptr);
    if (SUCCEEDED(hr)) hr = IDirect3DDevice9_SetFVF(device, Format);
    if (SUCCEEDED(hr)) hr = IDirect3DDevice9_SetPixelShader(device, volume ? plume::shader : shader);
    if (SUCCEEDED(hr)) hr = IDirect3DDevice9_SetPixelShaderConstantF(device, 0, constants[0], 3);
    if (SUCCEEDED(hr)) hr=IDirect3DDevice9_SetPixelShaderConstantF(device,10,profile,1);
    if (SUCCEEDED(hr) && volume) hr = IDirect3DDevice9_SetPixelShaderConstantF(device, 3, pass.constants[0], 7);
    if (SUCCEEDED(hr)) hr = IDirect3DDevice9_SetRenderState(device, D3DRS_CULLMODE, D3DCULL_NONE);
    if (SUCCEEDED(hr)) hr = IDirect3DDevice9_SetRenderState(device, D3DRS_ALPHATESTENABLE, FALSE);
    if (SUCCEEDED(hr)) hr = original.SetTexture(device, 0, sprite);
    if (SUCCEEDED(hr)) hr = original.SetTexture(device, 1, reinterpret_cast<IDirect3DBaseTexture9*>(SceneDepth()));
    if (SUCCEEDED(hr)) hr = original.SetTexture(device, 2, reinterpret_cast<IDirect3DBaseTexture9*>(noise));
    if (SUCCEEDED(hr) && volume)
        hr = original.SetTexture(device, 3, reinterpret_cast<IDirect3DBaseTexture9*>(plume::field));
    IDirect3DBaseTexture9_Release(sprite);
    for (DWORD slot = 0; slot < (volume ? 4u : 3u); ++slot) {
        const auto set = [&](D3DSAMPLERSTATETYPE key, DWORD value) {
            if (SUCCEEDED(hr)) hr = IDirect3DDevice9_SetSamplerState(device, slot, key, value);
        };
        set(D3DSAMP_SRGBTEXTURE, slot == 0 ? sampleSrgb : FALSE);
        set(D3DSAMP_ADDRESSU, slot == 2 ? D3DTADDRESS_WRAP : D3DTADDRESS_CLAMP);
        set(D3DSAMP_ADDRESSV, slot == 2 ? D3DTADDRESS_WRAP : D3DTADDRESS_CLAMP);
        if (slot == 2) set(D3DSAMP_ADDRESSW, D3DTADDRESS_WRAP);
        if (slot == 3) set(D3DSAMP_ADDRESSW, D3DTADDRESS_CLAMP);
        set(D3DSAMP_MINFILTER, slot == 1 ? D3DTEXF_POINT : D3DTEXF_LINEAR);
        set(D3DSAMP_MAGFILTER, slot == 1 ? D3DTEXF_POINT : D3DTEXF_LINEAR);
        set(D3DSAMP_MIPFILTER, slot == 0 ? D3DTEXF_LINEAR : D3DTEXF_NONE);
        set(D3DSAMP_MAXMIPLEVEL, 0);
    }
    if (SUCCEEDED(hr)) {
        if (volume && pass.useGpu) {
            hr=plume::gpu.Render(pass);
            if (SUCCEEDED(hr)) hr=IDirect3DDevice9_SetPixelShaderConstantF(device,0,constants[0],3);
            if (SUCCEEDED(hr)) hr=original.DrawPrimitiveUP(device,D3DPT_TRIANGLESTRIP,2,pass.quad,sizeof(Vertex));
            if (SUCCEEDED(hr)) ++plume::gpuDraws;
        }
        else if (volume) hr = original.DrawPrimitiveUP(device, D3DPT_TRIANGLESTRIP, 2, pass.quad, sizeof(Vertex));
        else hr = original.DrawPrimitiveUP(device, D3DPT_TRIANGLELIST, UINT(triangles.size()/3),
            triangles.data(), sizeof(Vertex));
    }
    if (volume && pass.useGpu) plume::timings.End(SUCCEEDED(hr));
    IDirect3DStateBlock9_Apply(state);
    if (FAILED(hr)) {
        static bool warned = false;
        if (!warned) Log("error stage=volumetric-smoke-draw hresult=0x%08X", unsigned(hr));
        warned = true;
        return false;
    }
    if (capturedDevice == device)
        Log("status stage=smoke-plume volume=%d count=%zu coverage=%.3f gpu=%d gpu_draws=%u uploads=%u occupied_cpu=%u size=%.1f,%.1f,%.1f",
            int(volume),batch.size(),pass.coverage,int(pass.useGpu),plume::gpuDraws,plume::uploads,
            volume && !pass.useGpu ? plume::occupied : 0u,
            pass.constants[1][0], pass.constants[1][1], pass.constants[1][2]);
    smokeParticles += unsigned(triangles.size()/6);
    return true;
}
} // namespace smoke

bool DrawParticles(IDirect3DDevice9* device, D3DPRIMITIVETYPE type, INT base, UINT startVertexOrIndex,
    UINT primCount, bool indexed, const void* upVertices, UINT upStride, const void* upIndices,
    D3DFORMAT format, UINT minIndex, UINT vertices)
{
    using namespace smoke;
    const bool singleQuad = primCount == 2 && (type == D3DPT_TRIANGLESTRIP || type == D3DPT_TRIANGLEFAN);
    if (!rtEnabled || (!rtReflections && !rtSmoke && !rtFlashParticles && !rtSurfaceMarks) || !LiveActive() || live.evaluated || !live.cameraSeen ||
        (!singleQuad && type != D3DPT_TRIANGLELIST) || primCount < 2 || (primCount & 1u) || primCount > 2048) return false;
    DWORD blend = 0, zEnable = 0, zWrite = 1, src = 0, dst = 0, op = 0;
    if (FAILED(IDirect3DDevice9_GetRenderState(device, D3DRS_ALPHABLENDENABLE, &blend)) || !blend ||
        FAILED(IDirect3DDevice9_GetRenderState(device, D3DRS_ZENABLE, &zEnable)) || !zEnable ||
        FAILED(IDirect3DDevice9_GetRenderState(device, D3DRS_ZWRITEENABLE, &zWrite)) || zWrite ||
        FAILED(IDirect3DDevice9_GetRenderState(device, D3DRS_BLENDOP, &op)) || op != D3DBLENDOP_ADD ||
        FAILED(IDirect3DDevice9_GetRenderState(device, D3DRS_SRCBLEND, &src)) ||
        FAILED(IDirect3DDevice9_GetRenderState(device, D3DRS_DESTBLEND, &dst))) return false;
    // shaders/rigid/Translucent/multiply.fx. Do not suppress the host
    // pigment or feed these draws into the particle/flash classifiers.
    const bool mark=rtSurfaceMarks && src==D3DBLEND_ZERO && dst==D3DBLEND_SRCCOLOR;
    if (mark) {
        DWORD cull=0, z=0;
        if (FAILED(IDirect3DDevice9_GetRenderState(device,D3DRS_CULLMODE,&cull)) || cull!=D3DCULL_NONE ||
            FAILED(IDirect3DDevice9_GetRenderState(device,D3DRS_ZFUNC,&z)) ||
            (z!=D3DCMP_LESSEQUAL && z!=D3DCMP_EQUAL && z!=D3DCMP_LESS)) return false;
    } else if (src!=D3DBLEND_SRCALPHA || (dst!=D3DBLEND_INVSRCALPHA && dst!=D3DBLEND_ONE)) return false;
    IDirect3DSurface9* target = nullptr;
    if (FAILED(IDirect3DDevice9_GetRenderTarget(device, 0, &target)) || !target) return false;
    const bool mainScene = target == live.backBuffer;
    IDirect3DSurface9_Release(target);
    if (!mainScene) return false;

    // Skip glass/light passes (they have inverseLightRadius or normalSampler).
    int diffuse = 0;
    std::uint64_t pixelHash = 0;
    IDirect3DPixelShader9* ps = nullptr;
    if (SUCCEEDED(IDirect3DDevice9_GetPixelShader(device, &ps)) && ps) {
        UseShaderTable(device);
        const auto& pm = LookupShader(ps);
        if (mark && (pm.diffuseSampler!=0 || pm.samplerCount!=1)) return false;
        pixelHash = pm.hash;
        if (pm.inverseLightRadius >= 0 || pm.normalSampler >= 0 || pm.nativeGBuffer ||
            pm.reflectionSceneSampler >= 0 || pm.skinned || pm.controlMap || pm.sky || pm.skybox) return false;
        if (pm.diffuseSampler >= 0) diffuse = pm.diffuseSampler;
    }

    // Locate POSITION and COLOR0. Only the primary pass requires atlas UVs.
    int posOffset = -1, colOffset = -1, uvOffset = -1;
    IDirect3DVertexDeclaration9* decl = nullptr;
    if (SUCCEEDED(IDirect3DDevice9_GetVertexDeclaration(device, &decl)) && decl) {
        UINT elemCount = 0;
        if (SUCCEEDED(IDirect3DVertexDeclaration9_GetDeclaration(decl, nullptr, &elemCount)) && elemCount > 0 && elemCount <= 32) {
            D3DVERTEXELEMENT9 elems[32]{};
            if (SUCCEEDED(IDirect3DVertexDeclaration9_GetDeclaration(decl, elems, &elemCount))) {
                for (UINT i = 0; i < elemCount && elems[i].Stream != 0xff; ++i) {
                    if (elems[i].Stream != 0) continue;
                    if (elems[i].Usage == D3DDECLUSAGE_POSITIONT) { IDirect3DVertexDeclaration9_Release(decl); return false; }
                    if (elems[i].Usage == D3DDECLUSAGE_POSITION && elems[i].UsageIndex == 0 &&
                        (elems[i].Type == D3DDECLTYPE_FLOAT3 || elems[i].Type == D3DDECLTYPE_FLOAT4))
                        posOffset = elems[i].Offset;
                    if (elems[i].Usage == D3DDECLUSAGE_TEXCOORD && elems[i].UsageIndex == 0 &&
                        (elems[i].Type == D3DDECLTYPE_FLOAT2 || elems[i].Type == D3DDECLTYPE_FLOAT4))
                        uvOffset = elems[i].Offset;
                    if (elems[i].Usage == D3DDECLUSAGE_COLOR && elems[i].UsageIndex == 0 && elems[i].Type == D3DDECLTYPE_D3DCOLOR)
                        colOffset = elems[i].Offset;
                }
            }
        }
        IDirect3DVertexDeclaration9_Release(decl);
    } else {
        DWORD fvf = 0;
        if (SUCCEEDED(IDirect3DDevice9_GetFVF(device, &fvf)) && fvf) {
            if ((fvf & D3DFVF_POSITION_MASK) == D3DFVF_XYZRHW) return false;
            if ((fvf & D3DFVF_POSITION_MASK) == D3DFVF_XYZ) {
                posOffset = 0;
                int off = 12;
                if (fvf & D3DFVF_NORMAL) off += 12;
                if (fvf & D3DFVF_PSIZE) off += 4;
                if (fvf & D3DFVF_DIFFUSE) { colOffset = off; off += 4; }
                if (fvf & D3DFVF_SPECULAR) off += 4;
                if (fvf & D3DFVF_TEXCOUNT_MASK) uvOffset = off;
            }
        }
    }
    // Particle systems (smoke, dust, sparks, muzzle flashes) always carry per-vertex COLOR0 for alpha fade.
    // Requiring colOffset >= 0 skips volumetric light slices, decals, and non-particle translucent meshes.
    if (capturedDevice == device)
        Log("status stage=particle-draw ps=0x%016llX type=%u indexed=%d up=%d primitives=%u additive=%d pos=%d color=%d uv=%d",
            static_cast<unsigned long long>(pixelHash), unsigned(type), int(indexed), int(upVertices != nullptr),
            primCount, int(dst == D3DBLEND_ONE), posOffset, colOffset, uvOffset);
    if (posOffset < 0 || colOffset < 0 || (mark && (!pixelHash || uvOffset<0))) return false;

    fsr_live::Camera camera{};
    try { camera = fsr_live::RecoverCamera(live.camera); }
    catch (const std::runtime_error&) { return false; }
    // Recover objectToWorld transform (identity if vertices are already in world space).
    double o2w[4][4] = {{1, 0, 0, 0}, {0, 1, 0, 0}, {0, 0, 1, 0}, {0, 0, 0, 1}};
    IDirect3DVertexShader9* vs = nullptr;
    if (SUCCEEDED(IDirect3DDevice9_GetVertexShader(device, &vs)) && vs) {
        UseShaderTable(device);
        const auto& vm = LookupShader(vs);
        if (vm.skinned || (mark && vm.objectToClip<0 && vm.objectToWorld<0)) return false;
        float m[4][4]{};
        if (vm.objectToWorld >= 0 && SUCCEEDED(IDirect3DDevice9_GetVertexShaderConstantF(device, vm.objectToWorld, &m[0][0], 4))) {
            for (int r = 0; r < 4; ++r) for (int c = 0; c < 4; ++c) o2w[r][c] = m[r][c];
        } else if (vm.objectToClip >= 0 && SUCCEEDED(IDirect3DDevice9_GetVertexShaderConstantF(device, vm.objectToClip, &m[0][0], 4))) {
            try {
                const auto invVp = fsr_live::Inverse(camera.viewProjection);
                for (int r = 0; r < 4; ++r)
                    for (int c = 0; c < 4; ++c) {
                        double s = 0;
                        for (int k = 0; k < 4; ++k) s += invVp[r][k] * m[k][c];
                        o2w[r][c] = s;
                    }
            } catch (const std::runtime_error&) {
                return false;
            }
        }
    } else {
        D3DMATRIX wm{};
        if (SUCCEEDED(IDirect3DDevice9_GetTransform(device, D3DTS_WORLD, &wm))) {
            // D3D fixed-function matrices are transposed relative to row-major HLSL mul(M, v)
            for (int r = 0; r < 4; ++r) for (int c = 0; c < 4; ++c) o2w[r][c] = wm.m[c][r];
        }
    }

    const auto& forward = camera.viewProjection[3];
    const float invLength = 1.0f / float(std::sqrt(fsr_live::Dot3(forward, forward)));
    const Vec camFwd{float(forward[0])*invLength,float(forward[1])*invLength,float(forward[2])*invLength};
    const bool additive = dst == D3DBLEND_ONE;
    const UINT quads = primCount / 2;
    const UINT count = primCount * 3;
    const UINT inputCount = singleQuad ? 4 : count;
    UINT invisible = 0;
    bool replace = !mark && rtSmoke && !additive && uvOffset >= 0 && live.packedDepth &&
        smokeParticles + quads <= 2048 && rtView == 0;
    const char* reason = replace ? "none" : !rtSmoke ? "disabled" : additive ? "additive" :
        uvOffset < 0 ? "no-uv" : !live.packedDepth ? "no-depth" : rtView ? "debug" : "budget";
    if (!mark && !replace && !(rtFlashParticles && additive) && (!rtReflections || rtFrameParticles.size() >= 256)) return false;
    triangles.clear();
    batch.clear();

    // Resolve the actual six corners of each triangle pair. D3D9 allows
    // negative base vertices, non-zero first indices and either index width.
    std::vector<UINT> vertexIds;
    if (indexed) {
        if (!vertices || (upVertices && !upIndices)) return false;
        const auto readIndices = [&](const void* data, std::size_t size, UINT width) {
            if (!data || (width != 2 && width != 4) ||
                std::uint64_t(startVertexOrIndex) + inputCount > size / width) return false;
            const auto* bytes = static_cast<const std::uint8_t*>(data) + std::size_t(startVertexOrIndex)*width;
            vertexIds.resize(inputCount);
            for (UINT i = 0; i < inputCount; ++i) {
                UINT index = 0;
                std::memcpy(&index, bytes + i*width, width);
                const std::int64_t absolute = std::int64_t(base) + index;
                if (index < minIndex || index - minIndex >= vertices || absolute < 0 || absolute > UINT32_MAX) return false;
                vertexIds[i] = UINT(absolute);
            }
            return true;
        };
        if (upIndices) {
            const UINT width = format == D3DFMT_INDEX16 ? 2 : format == D3DFMT_INDEX32 ? 4 : 0;
            if (!readIndices(upIndices, inputCount*width, width)) return false;
        } else {
            IDirect3DIndexBuffer9* ib = nullptr;
            if (FAILED(IDirect3DDevice9_GetIndices(device, &ib)) || !ib) return false;
            const auto readCopy = [&](const rt_scene::BufferCopy* copy) {
                return copy && readIndices(copy->bytes.data(), copy->bytes.size(), copy->indexSize);
            };
            const bool read = buffer_census::particleIndices.With(ib, readCopy) || buffer_census::store.With(ib, readCopy);
            IDirect3DIndexBuffer9_Release(ib);
            if (!read) {
                if (capturedDevice == device) Log("status stage=particle-skip reason=index-copy");
                return false;
            }
        }
    }

    auto processVertices = [&](const std::uint8_t* bytes, std::size_t byteSize, UINT stride, UINT streamOffset) {
        if (!bytes || stride < UINT(posOffset + 12) || stride < UINT(colOffset + 4) ||
            (uvOffset >= 0 && stride < UINT(uvOffset + 8)) || streamOffset > byteSize) return;
        const std::size_t capacity = (byteSize - streamOffset) / stride;
        for (UINT q = 0; q < quads; ++q) {
            Corner corners[4]{};
            unsigned order[6]{}, unique = 0;
            DWORD combinedAlpha = 0;
            bool seam = false;
            for (UINT k = 0; k < 6; ++k) {
                constexpr UINT strip[] = {0,1,2,2,1,3}, fan[] = {0,1,2,0,2,3};
                const UINT offset = type == D3DPT_TRIANGLESTRIP ? strip[k] : type == D3DPT_TRIANGLEFAN ? fan[k] : q*6 + k;
                const std::uint64_t index = indexed ? vertexIds[offset] : std::uint64_t(startVertexOrIndex) + offset;
                if (index >= capacity) return;
                const auto* v = bytes + streamOffset + std::size_t(index)*stride;
                Vec p{};
                std::memcpy(p.data(), v + posOffset, 12);
                Corner c{};
                for (int r = 0; r < 3; ++r) {
                    c.world[r] = float(o2w[r][0]*p[0] + o2w[r][1]*p[1] + o2w[r][2]*p[2] + o2w[r][3]);
                    if (!std::isfinite(c.world[r])) return;
                }
                std::memcpy(&c.color, v + colOffset, 4);
                combinedAlpha |= c.color & 0xff000000u;
                if (uvOffset >= 0) std::memcpy(c.uv, v + uvOffset, 8);
                unsigned id = 0;
                while (id < unique && c.world != corners[id].world) ++id;
                if (id == unique) {
                    if (unique == 4) return;
                    corners[unique++] = c;
                } else if (c.color != corners[id].color || c.uv[0] != corners[id].uv[0] || c.uv[1] != corners[id].uv[1]) {
                    seam = true;
                }
                order[k] = id;
            }
            // A just-spawned or expired particle can collapse to one point.
            // Do not switch a whole plume back to the original shader for it.
            if (!combinedAlpha) {
                ++invisible;
                continue;
            }
            if (replace && seam) {
                reason = "seam";
                replace = false;
            }
            if (unique != 4) continue;
            Vec center{};
            for (const auto& c : corners)
                for (unsigned j = 0; j < 3; ++j) center[j] += 0.25f * c.world[j];
            float r2Max = 0, r2Min = 1e30f;
            for (const auto& c : corners) {
                const auto diff = Delta(c.world, center);
                const float d2 = Dot(diff,diff);
                r2Max = std::max(r2Max, d2);
                r2Min = std::min(r2Min, d2);
            }
            if (r2Max <= 0 || r2Min < 0.65f * r2Max) continue;
            const Vec e1 = Delta(corners[1].world, corners[0].world);
            const Vec e2 = Delta(corners[2].world, corners[0].world);
            const Vec normal{e1[1]*e2[2]-e1[2]*e2[1], e1[2]*e2[0]-e1[0]*e2[2], e1[0]*e2[1]-e1[1]*e2[0]};
            const float area = std::sqrt(Dot(normal, normal));
            if (mark) {
                if (seam || !(area>1.5f*r2Max) ||
                    std::abs(Dot(normal,Delta(corners[3].world,corners[0].world)))>area*0.25f) continue;
                // The input is centimetres, Y up. Use the inscribed disc
                // of a compact quad, so highlights stay inside the mark.
                rtMarks.Observe({{center[0]*0.01f,-center[2]*0.01f,center[1]*0.01f},
                    std::sqrt(r2Max)*0.005f,{normal[0]/area,-normal[2]/area,normal[1]/area},
                    float(combinedAlpha>>24)/255.f});
                continue;
            }
            if (!(area > 1e-4f) || std::abs(Dot(normal,camFwd)) < 0.8f * area) continue;
            const float radius = std::sqrt(r2Max) * 0.65f;
            if (!std::isfinite(radius) || radius < 0.5f || radius > 180.0f) continue;
            Vec col{};
            float alpha = 0.0f;
            for (const auto& c : corners) {
                alpha += float(c.color >> 24) / 1020.0f;
                for (unsigned j = 0; j < 3; ++j) {
                    const float value = float((c.color >> (16 - 8*j)) & 255u) / 255.0f;
                    col[j] += 0.25f * value * value;
                }
            }
            // Long streaks, shards, coloured FX and decals retain their own draw.
            if (replace && ((quads == 1 && alpha > 0.98f) || area < 1.55f * r2Max ||
                std::max({col[0],col[1],col[2]}) - std::min({col[0],col[1],col[2]}) > 0.45f)) {
                reason = "shape-or-tint";
                replace = false;
            }
            batch.push_back({center,col,radius,alpha,replace ? Advect(center,radius) : center});
            if (replace) replace = Append(corners,order,batch.back(),camera,reason);
        }
    };

    if (upVertices) {
        const auto n = indexed ? std::uint64_t(minIndex) + vertices : std::uint64_t(inputCount);
        if (!upStride || n > SIZE_MAX / upStride) return false;
        processVertices(static_cast<const std::uint8_t*>(upVertices), std::size_t(n)*upStride, upStride, 0);
    } else {
        IDirect3DVertexBuffer9* vb = nullptr;
        UINT offsetBytes = 0, stride = 0;
        if (FAILED(IDirect3DDevice9_GetStreamSource(device, 0, &vb, &offsetBytes, &stride)) || !vb) return false;
        const bool read = buffer_census::WithDynamicVertexCopy(vb, [&](const std::uint8_t* data, std::size_t size) {
            processVertices(data, size, stride, offsetBytes);
        });
        IDirect3DVertexBuffer9_Release(vb);
        if (!read && capturedDevice == device) Log("status stage=particle-skip reason=vertex-copy stride=%u", stride);
    }
    if (mark) return false;
    // Publish the same lighting to reflections only after the replacement
    // succeeds. A rejected or mixed draw keeps the game's particle colours.
    if (replace && (batch.empty() || triangles.size() != batch.size()*6 || batch.size() + invisible != quads)) {
        reason = "incomplete";
        replace = false;
    }
    if (replace) {
        replace = Render(device, camera, camFwd, DWORD(diffuse));
        if (!replace) reason = "render";
    }
    if (capturedDevice == device) {
        Log("status stage=particle-batch quads=%u recognized=%zu prepared=%zu replaced=%d lights=%zu reason=%s", quads,
            batch.size(), triangles.size()/6, int(replace), rtFrameLights.size(), reason);
        if (replace) {
            float smallest = batch.front().radius, largest = smallest, peak = 0.0f;
            unsigned lit = 0;
            for (std::size_t i = 0; i < batch.size(); ++i) {
                smallest = std::min(smallest, batch[i].radius);
                largest = std::max(largest, batch[i].radius);
                const auto* rgb = triangles[i*6].lighting;
                const float power = std::max({rgb[0],rgb[1],rgb[2]});
                if (power > 0.01f) ++lit;
                peak = std::max(peak, power);
            }
            Log("status stage=smoke-lighting radius_min=%.2f radius_max=%.2f lit=%u total=%zu peak=%.3f",
                smallest, largest, lit, batch.size(), peak);
        }
    }
    if (rtFlashParticles && additive) {
        for (const auto& c : batch) {
            if (rtFlashCandidates.size()>=256) break;
            if (c.alpha>0.4f && c.radius>=8 && c.color[0]>0.75f)
                rtFlashCandidates.push_back({{c.center[0],c.center[1],c.center[2]},c.radius,
                    {c.color[0],c.color[1],c.color[2]},-c.alpha});
        }
    }
    if (rtReflections)
        for (std::size_t i = 0; i < batch.size(); ++i)
            Reflect(batch[i], additive, replace ? triangles[i*6].lighting : nullptr);
    if (!replace) return false;
    // UP draws clear these bindings even when the previous state was saved.
    if (upVertices) {
        IDirect3DDevice9_SetStreamSource(device, 0, nullptr, 0, 0);
        if (indexed) IDirect3DDevice9_SetIndices(device, nullptr);
    }
    return true;
}
