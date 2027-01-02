// Included inside smoke::plume. Render slices into an 8x4 atlas. No volume
// readback or locking, and no new resources on the ordinary sprite path.
// One outstanding sample. Poll only on a later plume, without a flush.
// Segment intervals include the associated target and sampler changes.
struct SmokeTiming {
    IDirect3DQuery9* stamps[5]{};
    IDirect3DQuery9 *frequency{}, *disjoint{};
    unsigned cooldown{};
    bool pending{},recording{},invalid{},disabled{};
    double cpuUs{};
    void Release() {
        for (auto* q:stamps) if (q) IDirect3DQuery9_Release(q);
        if (frequency) IDirect3DQuery9_Release(frequency);
        if (disjoint) IDirect3DQuery9_Release(disjoint);
        *this={};
    }
    void Poll() {
        UINT64 t[5]{},hz=0;
        BOOL bad=TRUE;
        if (IDirect3DQuery9_GetData(disjoint,&bad,sizeof(bad),0)!=S_OK ||
            IDirect3DQuery9_GetData(frequency,&hz,sizeof(hz),0)!=S_OK) return;
        for (unsigned i=0;i<5;i++)
            if (IDirect3DQuery9_GetData(stamps[i],&t[i],sizeof(t[i]),0)!=S_OK) return;
        pending=false;
        if (bad || !hz) return;
        double us[4]{};
        for (int i=0;i<4;i++) {
            if (t[i+1]<t[i]) return;
            us[i]=1.e6*double(t[i+1]-t[i])/double(hz);
        }
        Log("status stage=smoke-time prepare_cpu_us=%.2f deposit_us=%.2f light_us=%.2f half_us=%.2f resolve_us=%.2f",
            cpuUs,us[0],us[1],us[2],us[3]);
    }
    void Stamp(unsigned i) {
        if (recording && FAILED(IDirect3DQuery9_Issue(stamps[i],D3DISSUE_END))) invalid=true;
    }
    void Begin(LARGE_INTEGER start) {
        if (!rtSmokeTiming || disabled || !live.frequency.QuadPart) return;
        LARGE_INTEGER end{};
        QueryPerformanceCounter(&end);
        if (pending) Poll();
        if (pending || dynamicScene.measuring) return;
        if (cooldown) { --cooldown; return; }
        cooldown=59;
        if (!frequency) {
            bool ok=SUCCEEDED(IDirect3DDevice9_CreateQuery(owner,D3DQUERYTYPE_TIMESTAMPFREQ,&frequency)) &&
                    SUCCEEDED(IDirect3DDevice9_CreateQuery(owner,D3DQUERYTYPE_TIMESTAMPDISJOINT,&disjoint));
            for (auto& q:stamps) ok=ok && SUCCEEDED(IDirect3DDevice9_CreateQuery(owner,D3DQUERYTYPE_TIMESTAMP,&q));
            if (!ok) { Release(); disabled=true; return; }
        }
        cpuUs=1.e6*double(end.QuadPart-start.QuadPart)/double(live.frequency.QuadPart);
        recording=SUCCEEDED(IDirect3DQuery9_Issue(disjoint,D3DISSUE_BEGIN));
        invalid=false;
        Stamp(0);
    }
    void End(bool ok) {
        if (!recording) return;
        Stamp(4);
        const auto freq=IDirect3DQuery9_Issue(frequency,D3DISSUE_END);
        const auto end=IDirect3DQuery9_Issue(disjoint,D3DISSUE_END);
        recording=false;
        pending=ok && !invalid && SUCCEEDED(freq) && SUCCEEDED(end);
    }
} timings;

struct GpuVolume {
    IDirect3DTexture9* image[4]{};
    IDirect3DSurface9* target[4]{};
    IDirect3DPixelShader9* program[4]{};
    UINT width{}, height{};
    struct SliceVertex {
        float x,y,z,rhw;
        float atlas[3], volume[4];
    };
    static_assert(sizeof(SliceVertex)==44);
    std::vector<SliceVertex> slices;
    std::vector<WORD> indices;
    void Release() {
        timings.Release();
        for (auto& p : program) { if (p) IDirect3DPixelShader9_Release(p); p=nullptr; }
        for (auto& p : target) { if (p) IDirect3DSurface9_Release(p); p=nullptr; }
        for (auto& p : image) { if (p) IDirect3DTexture9_Release(p); p=nullptr; }
        width=height=0;
    }
    bool Ensure() {
        if (width==live.width && height==live.height) return program[3]!=nullptr;
        Release();
        const DWORD* code[]={SmokeDepositBytecode,SmokeIlluminateBytecode,SmokeHalfBytecode,SmokeResolveBytecode};
        for (unsigned i=0;i<4;++i) {
            if (FAILED(IDirect3DDevice9_CreateTexture(owner,i<2 ? 256 : live.width/2,i<2 ? 128 : live.height/2,
                    1,D3DUSAGE_RENDERTARGET,D3DFMT_A16B16G16R16F,D3DPOOL_DEFAULT,&image[i],nullptr)) ||
                FAILED(IDirect3DTexture9_GetSurfaceLevel(image[i],0,&target[i])) ||
                FAILED(IDirect3DDevice9_CreatePixelShader(owner,code[i],&program[i]))) {
                Release();
                width=live.width; height=live.height;
                Log("status stage=smoke-atlas unavailable=1");
                return false;
            }
        }
        width=live.width; height=live.height;
        return true;
    }

    bool Build(const Vec& lo,const Vec& step) {
        if ((live.width|live.height)&1u || batch.size()>128 || !Ensure()) return false;
        slices.clear();
        for (size_t i=0;i<batch.size();++i) {
            const auto& puff=batch[i];
            float sigma=-std::log(std::max(1.0f-0.78f*puff.alpha,0.01f))*(35.f/32.f)/puff.radius;
            float center[3],radius[3];
            int first[3],last[3];
            for (unsigned j=0;j<3;++j) {
                center[j]=(puff.renderCenter[j]-lo[j])/step[j]-0.5f;
                radius[j]=std::max(puff.radius/step[j],1.65f);
                sigma*=puff.radius/(radius[j]*step[j]);
                first[j]=std::max(1,int(std::ceil(center[j]-radius[j])));
                last[j]=std::min(N-2,int(center[j]+radius[j]));
            }
            if (last[0]<first[0] || last[1]<first[1]) continue;
            for (int z=first[2];z<=last[2];++z) {
                SliceVertex corners[4]{};
                for (int k=0;k<4;++k) {
                    auto& v=corners[k];
                    const float x=float((k&1) ? last[0]+1 : first[0])-0.5f;
                    const float y=float((k&2) ? last[1]+1 : first[1])-0.5f;
                    v.x=x+(z%8)*32; v.y=y+(z/8)*32; v.rhw=1.f;
                    v.atlas[0]=(x-center[0])/radius[0];
                    v.atlas[1]=(y-center[1])/radius[1];
                    v.atlas[2]=(z-center[2])/radius[2];
                    for (int a=0;a<3;++a) v.volume[a]=sigma*triangles[i*6].lighting[a];
                    v.volume[3]=sigma;
                }
                // At most 128 particles x 30 slices x 4 vertices.
                if (indices.size()<6*(slices.size()/4+1))
                    for (int k : {0,1,2,2,1,3}) indices.push_back(WORD(slices.size()+k));
                slices.insert(slices.end(),corners,corners+4);
            }
        }
        return !slices.empty();
    }

    HRESULT Render(const Pass& pass) {
        auto* d=owner;
        IDirect3DSurface9 *scene=nullptr,*depth=nullptr;
        for (unsigned i=1;i<4;++i) {
            IDirect3DSurface9* bound=nullptr;
            if (SUCCEEDED(IDirect3DDevice9_GetRenderTarget(d,i,&bound)) && bound) {
                IDirect3DSurface9_Release(bound);
                return E_FAIL;
            }
        }
        if (FAILED(IDirect3DDevice9_GetRenderTarget(d,0,&scene)) || !scene) return E_FAIL;
        IDirect3DDevice9_GetDepthStencilSurface(d,&depth);
        HRESULT hr=original.SetDepthStencilSurface(d,nullptr);
        auto set=[&](D3DRENDERSTATETYPE key,DWORD value) {
            if (SUCCEEDED(hr)) hr=IDirect3DDevice9_SetRenderState(d,key,value);
        };
        auto bind=[&](unsigned slot,unsigned id) {
            if (SUCCEEDED(hr)) hr=original.SetTexture(d,slot,reinterpret_cast<IDirect3DBaseTexture9*>(image[id]));
        };
        auto begin=[&](unsigned i, bool clear) {
            if (SUCCEEDED(hr)) hr=original.SetRenderTarget(d,0,target[i]);
            if (SUCCEEDED(hr) && i==2) hr=original.SetRenderTarget(d,1,target[3]);
            if (SUCCEEDED(hr)) hr=IDirect3DDevice9_SetPixelShader(d,program[i]);
            if (SUCCEEDED(hr) && clear) hr=IDirect3DDevice9_Clear(d,0,nullptr,D3DCLEAR_TARGET,0,1,0);
        };
        set(D3DRS_ZENABLE,FALSE);
        set(D3DRS_STENCILENABLE,FALSE);
        set(D3DRS_SCISSORTESTENABLE,FALSE);
        set(D3DRS_SRGBWRITEENABLE,FALSE);
        set(D3DRS_COLORWRITEENABLE,15);
        set(D3DRS_COLORWRITEENABLE1,15);
        set(D3DRS_SEPARATEALPHABLENDENABLE,FALSE);
        set(D3DRS_SRCBLEND,D3DBLEND_ONE);
        set(D3DRS_DESTBLEND,D3DBLEND_ONE);
        begin(0,true);
        constexpr DWORD sliceFormat=D3DFVF_XYZRHW | D3DFVF_TEX2 |
            D3DFVF_TEXCOORDSIZE3(0) | D3DFVF_TEXCOORDSIZE4(1);
        if (SUCCEEDED(hr)) hr=IDirect3DDevice9_SetFVF(d,sliceFormat);
        if (SUCCEEDED(hr)) hr=original.DrawIndexedPrimitiveUP(d,D3DPT_TRIANGLELIST,0,UINT(slices.size()),
            UINT(slices.size()/2),indices.data(),D3DFMT_INDEX16,slices.data(),sizeof(SliceVertex));
        timings.Stamp(1);
        set(D3DRS_ALPHABLENDENABLE,FALSE);
        begin(1,false);
        bind(3,0);
        if (SUCCEEDED(hr)) hr=IDirect3DDevice9_SetFVF(d,D3DFVF_XYZRHW|D3DFVF_TEX1);
        if (SUCCEEDED(hr)) hr=DrawFullscreenQuad(d,256,128);
        if (SUCCEEDED(hr)) hr=IDirect3DDevice9_SetFVF(d,Format);
        timings.Stamp(2);
        begin(2,true);
        bind(3,1);
        Vertex quad[4];
        std::copy_n(pass.quad,4,quad);
        for (auto& v : quad) { v.x*=0.5f; v.y*=0.5f; }
        if (SUCCEEDED(hr)) hr=original.DrawPrimitiveUP(d,D3DPT_TRIANGLESTRIP,2,quad,sizeof(Vertex));

        timings.Stamp(3);
        // D3D9 state blocks do not save render targets or depth surfaces.
        const HRESULT detach=original.SetRenderTarget(d,1,nullptr);
        const HRESULT restore=original.SetRenderTarget(d,0,scene);
        const HRESULT restoreDepth=original.SetDepthStencilSurface(d,depth);
        IDirect3DSurface9_Release(scene);
        if (depth) IDirect3DSurface9_Release(depth);
        if (FAILED(hr) || FAILED(restore) || FAILED(detach) || FAILED(restoreDepth)) return E_FAIL;
        if (FAILED(IDirect3DStateBlock9_Apply(state))) return E_FAIL;
        set(D3DRS_CULLMODE,D3DCULL_NONE);
        set(D3DRS_ALPHATESTENABLE,FALSE);
        if (SUCCEEDED(hr)) hr=IDirect3DDevice9_SetVertexShader(d,nullptr);
        if (SUCCEEDED(hr)) hr=IDirect3DDevice9_SetFVF(d,Format);
        if (SUCCEEDED(hr)) hr=IDirect3DDevice9_SetPixelShader(d,program[3]);
        if (SUCCEEDED(hr)) hr=original.SetTexture(d,1,reinterpret_cast<IDirect3DBaseTexture9*>(SceneDepth()));
        bind(3,2); bind(4,3);
        for (DWORD slot : {1u,3u,4u}) {
            IDirect3DDevice9_SetSamplerState(d,slot,D3DSAMP_ADDRESSU,D3DTADDRESS_CLAMP);
            IDirect3DDevice9_SetSamplerState(d,slot,D3DSAMP_ADDRESSV,D3DTADDRESS_CLAMP);
            IDirect3DDevice9_SetSamplerState(d,slot,D3DSAMP_MINFILTER,D3DTEXF_POINT);
            IDirect3DDevice9_SetSamplerState(d,slot,D3DSAMP_MAGFILTER,D3DTEXF_POINT);
            IDirect3DDevice9_SetSamplerState(d,slot,D3DSAMP_MIPFILTER,D3DTEXF_NONE);
            IDirect3DDevice9_SetSamplerState(d,slot,D3DSAMP_SRGBTEXTURE,FALSE);
        }
        return hr;
    }
} gpu;
