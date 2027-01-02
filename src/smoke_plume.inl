// One temporary world-space field per coherent emitter draw. The volume is
// discarded between draws, so there is no history to reproject or invalidate.
namespace plume {
constexpr int N = 32;
IDirect3DPixelShader9* shader = nullptr;
IDirect3DVolumeTexture9* field = nullptr;
struct Cell {
    float sigma, r, g, b;
};
std::array<Cell, N*N*N> grid;

struct Pass {
    bool useGpu{};
    float coverage{};
    Vertex quad[4]{};
    float constants[7][4]{}; // c3..c9, see smoke_plume.hlsl
};

#include "smoke_gpu.inl"
struct EmitterHistory {
    Vec center{};
    std::uint64_t frame{};
    bool active{};
};
std::array<EmitterHistory,32> recent{};
unsigned uploads=0, occupied=0, gpuDraws=0;

void Release()
{
    recent={};
    gpu.Release();
    if (shader) IDirect3DPixelShader9_Release(shader);
    if (field) IDirect3DVolumeTexture9_Release(field);
    shader = nullptr;
    field = nullptr;
}

void Create(IDirect3DDevice9* device)
{
    HRESULT hr = IDirect3DDevice9_CreatePixelShader(device, PlumeBytecode, &shader);
    if (SUCCEEDED(hr)) hr = IDirect3DDevice9_CreateVolumeTexture(device, N,N,N,1, D3DUSAGE_DYNAMIC,
        D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT, &field, nullptr);
    if (FAILED(hr)) {
        Log("error stage=smoke-plume-init hresult=0x%08X", unsigned(hr));
        Release();
    }
}

// Use the screen bounds of the box and interpolate unnormalised rays at
// unit clip W. This also handles off-centre projections and FSR jitter.
bool Project(Pass& pass, const fsr_live::Camera& camera, const Vec& lo, const Vec& size)
{
    fsr_live::Matrix inv{};
    try { inv = fsr_live::Inverse(camera.viewProjection); }
    catch (const std::runtime_error&) { return false; }
    if (std::abs(inv[3][2]) < 1e-10) return false;
    for (unsigned j = 0; j < 3; ++j) {
        pass.constants[0][j] = float(inv[j][2] / inv[3][2]) - lo[j];
        pass.constants[1][j] = size[j];
        pass.constants[2][j] = lo[j];
    }
    float left = 1, right = -1, bottom = 1, top = -1;
    for (unsigned i = 0; i < 8; ++i) {
        const auto project = [&](unsigned r) {
            const auto& row = camera.viewProjection[r];
            double v = row[3];
            for (unsigned j = 0; j < 3; ++j) v += row[j] * (lo[j] + ((i >> j) & 1u) * size[j]);
            return float(v);
        };
        const float w = project(3);
        if (w <= 0.0f) {
            left = bottom = -1;
            right = top = 1;
            break;
        }
        const float x = project(0)/w + live.jitterNdc[0], y = project(1)/w + live.jitterNdc[1];
        left = std::min(left,x);
        right = std::max(right,x);
        bottom = std::min(bottom,y);
        top = std::max(top,y);
    }
    if (left >= right || bottom >= top) return false;
    for (unsigned i = 0; i < 4; ++i) {
        auto& v = pass.quad[i];
        const float x = std::clamp(i & 1 ? right : left, -1.0f, 1.0f);
        const float y = std::clamp(i & 2 ? bottom : top, -1.0f, 1.0f);
        v.x = (1.0f + x) * 0.5f * live.width;
        v.y = (1.0f - y) * 0.5f * live.height;
        v.rhw = 1.0f;
        for (unsigned j = 0; j < 3; ++j)
            v.atlas[j] = float(inv[j][0]*(x-live.jitterNdc[0]) + inv[j][1]*(y-live.jitterNdc[1]) +
                inv[j][2]*camera.zFromW + inv[j][3]);
    }
    return true;
}

void Deposit(const Cloud& puff, const float* light, const Vec& lo, const Vec& step)
{
    // Integrate (1-r^2)^3 across a diameter: 32/35 radii. Maintain
    // optical mass when a small puff needs a wider reconstruction filter.
    int first[3], last[3];
    float d2[3][N];
    float sigma = -std::log(std::max(1.0f - 0.78f*puff.alpha, 0.01f)) * (35.0f/32.0f) / puff.radius;
    for (unsigned j = 0; j < 3; ++j) {
        const float center = (puff.renderCenter[j]-lo[j])/step[j] - 0.5f;
        const float radius = std::max(puff.radius/step[j], 1.65f);
        sigma *= puff.radius/(radius*step[j]);
        first[j] = std::max(1, int(std::ceil(center-radius)));
        last[j] = std::min(N-2, int(center+radius));
        for (int i = first[j]; i <= last[j]; ++i) {
            const float d = (i-center)/radius;
            d2[j][i] = d*d;
        }
    }
    for (int z = first[2]; z <= last[2]; ++z)
        for (int y = first[1]; y <= last[1]; ++y) {
            const float yz = 1.0f - d2[2][z] - d2[1][y];
            if (yz <= 0.0f) continue;
            for (int x = first[0]; x <= last[0]; ++x) {
                const float f = yz - d2[0][x];
                if (f <= 0.0f) continue;
                const float weight = sigma*f*f*f;
                auto& cell = grid[(z*N+y)*N+x];
                cell.sigma += weight;
                cell.r += weight*light[0];
                cell.g += weight*light[1];
                cell.b += weight*light[2];
            }
        }
}

bool Upload()
{
    D3DLOCKED_BOX lock{};
    const HRESULT hr = IDirect3DVolumeTexture9_LockBox(field,0,&lock,nullptr,D3DLOCK_DISCARD);
    if (FAILED(hr)) {
        if (capturedDevice) Log("error stage=smoke-plume-upload hresult=0x%08X", unsigned(hr));
        return false;
    }
    ++uploads;
    occupied=0;
    const auto pack = [](float x) { return DWORD(std::clamp(x*255.0f + 0.5f, 0.0f, 255.0f)); };
    for (int z = 0; z < N; ++z)
        for (int y = 0; y < N; ++y) {
            auto* row = reinterpret_cast<DWORD*>(static_cast<char*>(lock.pBits) + z*lock.SlicePitch + y*lock.RowPitch);
            for (int x = 0; x < N; ++x) {
                const auto& c = grid[(z*N+y)*N+x];
                if (c.sigma <= 0.0f) { row[x] = 0; continue; }
                ++occupied;
                const float scale = 0.5f/c.sigma;
                row[x] = D3DCOLOR_ARGB(pack(c.sigma*8.0f),pack(c.r*scale),pack(c.g*scale),pack(c.b*scale));
            }
        }
    return SUCCEEDED(IDirect3DVolumeTexture9_UnlockBox(field,0));
}

bool Prepare(Pass& pass, const fsr_live::Camera& camera)
{
    if (!field || batch.size() < 12) return false;
    Vec lo = batch.front().renderCenter, hi = lo, weightedDir{}, tint{}, mean{};
    float weight = 0, minRadius = batch.front().radius, maxRadius = minRadius;
    for (std::size_t i = 0; i < batch.size(); ++i) {
        const auto& puff = batch[i];
        const auto& v = triangles[i*6];
        const float power = std::max({v.lighting[0],v.lighting[1],v.lighting[2]});
        minRadius = std::min(minRadius, puff.radius);
        maxRadius = std::max(maxRadius, puff.radius);
        weight += puff.alpha;
        for (unsigned j = 0; j < 3; ++j) {
            lo[j] = std::min(lo[j],puff.renderCenter[j]-puff.radius);
            hi[j] = std::max(hi[j],puff.renderCenter[j]+puff.radius);
            weightedDir[j] += v.source[j]*power*puff.alpha;
            tint[j] += puff.color[j]*puff.alpha;
            mean[j] += puff.center[j]/float(batch.size());
        }
    }
    // A growing, connected stream. Keep sparse, constant-size particles
    // and widely separated systems on the individual puff path.
    Vec size = Delta(hi,lo), step{}, axis{};
    const float extent = std::max({size[0],size[1],size[2]});
    if (weight < 0.001f || maxRadius < 1.5f*minRadius || extent > 12.0f*maxRadius ||
        !(size[0] > 0 && size[1] > 0 && size[2] > 0)) return false;
    for (const auto& puff : batch)
        for (unsigned j = 0; j < 3; ++j) axis[j] += (puff.center[j]-mean[j])*puff.radius;
    unsigned major = 0;
    for (unsigned j = 1; j < 3; ++j)
        if (std::abs(axis[j]) > std::abs(axis[major])) major = j;
    if (std::abs(axis[major]) < 0.01f*batch.size()*extent*maxRadius) return false;
    // Reject gaps along the flow before treating the draw as one emitter.
    std::array<bool, N> covered{};
    float start = hi[major], end = lo[major];
    for (const auto& puff : batch) {
        start = std::min(start,puff.renderCenter[major]);
        end = std::max(end,puff.renderCenter[major]);
        const float u = (puff.renderCenter[major]-lo[major])/size[major];
        const float r = puff.radius/size[major];
        const int first = std::max(0,int((u-r)*N)), last = std::min(N-1,int((u+r)*N));
        for (int i = first; i <= last; ++i) covered[i] = true;
    }
    if (end-start < minRadius || std::find(covered.begin(),covered.end(),false) != covered.end()) return false;
    // Keep an empty border for trilinear filtering and the shadow rays.
    for (unsigned j = 0; j < 3; ++j) {
        step[j] = size[j]/float(N-2);
        lo[j] -= step[j];
        size[j] = N*step[j];
    }
    if (!Project(pass,camera,lo,size)) return false;
    const float inv = 1.0f/std::sqrt(std::max(1e-6f, Dot(weightedDir,weightedDir)));
    for (unsigned j = 0; j < 3; ++j) {
        pass.constants[3][j] = weightedDir[j]*inv;
        pass.constants[4][j] = tint[j]/weight;
    }
    if (axis[major] < 0) std::swap(start,end);
    pass.constants[5][major] = (axis[major] > 0 ? -80.0f : 80.0f)*FlowPhase();
    pass.constants[6][major] = 1.0f/(end-start);
    pass.constants[6][3] = (lo[major]-start)/(end-start);
    // Only the colour of the native sprite is needed. Its opacity envelope
    // has been replaced by the reconstructed volume.
    for (unsigned j = 0; j < 2; ++j) {
        float low = triangles.front().atlas[j], high = low;
        for (unsigned i = 1; i < 6; ++i) {
            low = std::min(low,triangles[i].atlas[j]);
            high = std::max(high,triangles[i].atlas[j]);
        }
        pass.constants[4+j][3] = 0.5f*(low+high);
    }
    pass.constants[0][3] = float(camera.nearPlane);
    pass.constants[1][3] = maxRadius;
    pass.constants[2][3] = minRadius;
    pass.coverage = std::abs((pass.quad[3].x-pass.quad[0].x)*(pass.quad[3].y-pass.quad[0].y)) /
        (float(live.width)*float(live.height));
    if (rtSmokeGpu) {
        auto* slot=&recent.front();
        float best=std::max(16.f,minRadius*minRadius);
        bool match=false;
        for (auto& h : recent) {
            Vec d=Delta(h.center,mean);
            float distance=Dot(d,d);
            if (live.frameId-h.frame<=2 && distance<best) {
                best=distance;
                slot=&h;
                match=true;
            } else if (!match && h.frame<slot->frame) slot=&h;
        }
        const float cutoff=(match && slot->active) ? 0.10f : 0.14f;
        pass.useGpu=pass.coverage>=cutoff && gpu.Build(lo,step);
        *slot={mean,live.frameId,pass.useGpu};
        if (pass.useGpu) return true;
    }
    grid.fill({});
    for (std::size_t i = 0; i < batch.size(); ++i)
        Deposit(batch[i],triangles[i*6].lighting,lo,step);
    return Upload();
}
} // namespace plume
