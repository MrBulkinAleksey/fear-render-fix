// The game can keep references to its original surfaces across Present.
// Map the full-size scene targets and their texture views together. Keep
// depth/stencil allocated at the maximum extent (D3D9 permits a larger DS).
struct DynamicScene {
    struct Alias {
        IDirect3DSurface9* source{};
        IDirect3DTexture9* texture{};
        IDirect3DTexture9* smallTexture{};
        IDirect3DSurface9* small{};
        void Release() {
            if (source) IDirect3DSurface9_Release(source);
            if (texture) IDirect3DTexture9_Release(texture);
            if (small) IDirect3DSurface9_Release(small);
            if (smallTexture) IDirect3DTexture9_Release(smallTexture);
            *this={};
        }
    };
    struct Timer {
        IDirect3DQuery9 *start{}, *end{}, *freq{}, *disjoint{};
        bool pending{};
        void Release() {
            for (auto* q : {start,end,freq,disjoint}) if (q) IDirect3DQuery9_Release(q);
            *this={};
        }
    };
    Timer timers[4]{};
    unsigned cursor{};
    IDirect3DDevice9* timerOwner{};
    bool measuring{}, available{}, failed{};
    double rasterMs{}, dxrMs{};
    UINT width{},height{};
    IDirect3DSurface9 *full{}, *reduced{};
    Alias aliases[16]{};

    void Release() {
        for (auto& t:timers) t.Release();
        for (auto& a:aliases) a.Release();
        if (full) scale.standIn=full;
        if (reduced) IDirect3DSurface9_Release(reduced);
        bool hooks=available;
        *this={};
        available=hooks;
    }

    void Begin(IDirect3DDevice9* device) {
        if (measuring || !available || (scale.active && scale.device!=device) || !(rtEffects&128u)) return;
        if (timerOwner && timerOwner!=device) return;
        timerOwner=device;
        rasterMs=0;
        auto& t=timers[cursor];
        if (!t.start) {
            if (FAILED(IDirect3DDevice9_CreateQuery(device,D3DQUERYTYPE_TIMESTAMP,&t.start)) ||
                FAILED(IDirect3DDevice9_CreateQuery(device,D3DQUERYTYPE_TIMESTAMP,&t.end)) ||
                FAILED(IDirect3DDevice9_CreateQuery(device,D3DQUERYTYPE_TIMESTAMPFREQ,&t.freq)) ||
                FAILED(IDirect3DDevice9_CreateQuery(device,D3DQUERYTYPE_TIMESTAMPDISJOINT,&t.disjoint))) {
                t.Release();
                available=false;
                return;
            }
        }
        if (t.pending) {
            UINT64 a=0,b=0,hz=0;
            BOOL bad=TRUE;
            if (IDirect3DQuery9_GetData(t.disjoint,&bad,sizeof(bad),0)!=S_OK ||
                IDirect3DQuery9_GetData(t.start,&a,sizeof(a),0)!=S_OK ||
                IDirect3DQuery9_GetData(t.end,&b,sizeof(b),0)!=S_OK ||
                IDirect3DQuery9_GetData(t.freq,&hz,sizeof(hz),0)!=S_OK) return;
            t.pending=false;
            rasterMs=!bad && hz && b>a ? 1000.*double(b-a)/double(hz) : 0.;
        }
        if (FAILED(IDirect3DQuery9_Issue(t.disjoint,D3DISSUE_BEGIN))) return;
        if (FAILED(IDirect3DQuery9_Issue(t.start,D3DISSUE_END))) {
            IDirect3DQuery9_Issue(t.disjoint,D3DISSUE_END);
            return;
        }
        measuring=true;
    }
    void Finish() {
        if (!measuring) return;
        auto& t=timers[cursor];
        bool ok=SUCCEEDED(IDirect3DQuery9_Issue(t.end,D3DISSUE_END));
        ok=SUCCEEDED(IDirect3DQuery9_Issue(t.freq,D3DISSUE_END)) && ok;
        t.pending=SUCCEEDED(IDirect3DQuery9_Issue(t.disjoint,D3DISSUE_END)) && ok;
        cursor=(cursor+1)%4;
        measuring=false;
    }
    bool Active(IDirect3DDevice9* d) const {
        return reduced && scale.active && scale.device==d && scale.standIn==reduced && !scale.hudPhase;
    }
    bool Back(IDirect3DSurface9* s) const {
        return s && (s==full || s==reduced || s==scale.standIn);
    }
    IDirect3DSurface9* Map(IDirect3DDevice9* d,IDirect3DSurface9* s,bool create) {
        if (!s || d!=scale.device) return s;
        if (Back(s)) return scale.hudPhase ? scale.hudSurface : scale.standIn;
        Alias* freeSlot=nullptr;
        for (auto& a:aliases) {
            if (!a.source) { if (!freeSlot) freeSlot=&a; continue; }
            if (s==a.source || s==a.small) return Active(d) ? a.small : a.source;
        }
        if (!create || !Active(d)) return s;
        D3DSURFACE_DESC desc{};
        if (FAILED(IDirect3DSurface9_GetDesc(s,&desc)) || desc.Width!=scale.renderWidth ||
            desc.Height!=scale.renderHeight || desc.MultiSampleType!=D3DMULTISAMPLE_NONE ||
            !(desc.Usage&D3DUSAGE_RENDERTARGET)) return s;
        constexpr GUID Texture9 = {0x85c31227,0x3de5,0x4f00,{0x9b,0x3a,0xf1,0x1a,0xc3,0x8c,0x18,0xb5}};
        IDirect3DTexture9* tex=nullptr;
        if (FAILED(IDirect3DSurface9_GetContainer(s,Texture9,reinterpret_cast<void**>(&tex)))) return s;
        if (!freeSlot || IDirect3DTexture9_GetLevelCount(tex)!=1) {
            IDirect3DTexture9_Release(tex);
            failed=true;
            return s;
        }
        Alias& a=*freeSlot;
        a.texture=tex;
        if (FAILED(IDirect3DDevice9_CreateTexture(d,width,height,1,D3DUSAGE_RENDERTARGET,desc.Format,
                D3DPOOL_DEFAULT,&a.smallTexture,nullptr)) ||
            FAILED(IDirect3DTexture9_GetSurfaceLevel(a.smallTexture,0,&a.small))) {
            a.Release(); failed=true; return s;
        }
        a.source=s;
        IDirect3DSurface9_AddRef(s);
        return a.small;
    }
    // Cached full-size surfaces can arrive with explicit copy rectangles.
    // Keep null (whole-surface) and already scaled calls untouched.
    const RECT* MappedRect(IDirect3DDevice9* d,IDirect3DSurface9* before,IDirect3DSurface9* after,
                           const RECT* rect,RECT& out) const {
        if (!rect || before==after || !Active(d) || rect->left<0 || rect->top<0 ||
            rect->right<=rect->left || rect->bottom<=rect->top ||
            UINT(rect->right)>scale.renderWidth || UINT(rect->bottom)>scale.renderHeight) return rect;
        out={MulDiv(rect->left,width,scale.renderWidth),MulDiv(rect->top,height,scale.renderHeight),
             MulDiv(rect->right,width,scale.renderWidth),MulDiv(rect->bottom,height,scale.renderHeight)};
        if (out.left==out.right) { if (out.right<LONG(width)) ++out.right; else --out.left; }
        if (out.top==out.bottom) { if (out.bottom<LONG(height)) ++out.bottom; else --out.top; }
        return &out;
    }
    IDirect3DBaseTexture9* Sample(IDirect3DDevice9* d,IDirect3DBaseTexture9* t) const {
        if (t && d==scale.device && reduced)
            for (const auto& a:aliases)
                if (a.source && (t==reinterpret_cast<IDirect3DBaseTexture9*>(a.texture) ||
                        t==reinterpret_cast<IDirect3DBaseTexture9*>(a.smallTexture)))
                    return reinterpret_cast<IDirect3DBaseTexture9*>(Active(d) ? a.smallTexture : a.texture);
        return t;
    }
    bool Select(IDirect3DDevice9* d,bool low) {
        if (!scale.active || scale.device!=d) return false;
        if (low && !reduced) {
            D3DSURFACE_DESC desc{};
            width=(scale.renderWidth*7/8)&~1u;
            height=(scale.renderHeight*7/8)&~1u;
            if (!width || !height || scale.outputWidth>width*3 || scale.outputHeight>height*3 ||
                FAILED(IDirect3DSurface9_GetDesc(scale.standIn,&desc)) ||
                FAILED(IDirect3DDevice9_CreateRenderTarget(d,width,height,desc.Format,D3DMULTISAMPLE_NONE,
                    0,FALSE,&reduced,nullptr))) { failed=true; return false; }
            full=scale.standIn;
        }
        if (!full || Active(d)==low) return false;
        auto* next=low ? reduced : full;
        if (FAILED(original.SetRenderTarget(d,0,next))) { failed=true; return false; }
        scale.standIn=next;
        Log("status stage=dynamic-scene size=%ux%u raster_ms=%.3f dxr_ms=%.3f",
            low ? width : scale.renderWidth,low ? height : scale.renderHeight,rasterMs,dxrMs);
        return true;
    }
} dynamicScene;

HRESULT WINAPI ObserveViewport(IDirect3DDevice9* d,const D3DVIEWPORT9* v)
{
    if (v && dynamicScene.Active(d) && v->Width==scale.renderWidth && v->Height==scale.renderHeight) {
        IDirect3DSurface9* target=nullptr;
        if (SUCCEEDED(original.GetRenderTarget(d,0,&target)) && target) {
            D3DSURFACE_DESC desc{};
            bool small=SUCCEEDED(IDirect3DSurface9_GetDesc(target,&desc)) && desc.Width==dynamicScene.width &&
                desc.Height==dynamicScene.height;
            IDirect3DSurface9_Release(target);
            if (small) {
                auto scaled=*v;
                scaled.Width=desc.Width;
                scaled.Height=desc.Height;
                return original.SetViewport(d,&scaled);
            }
        }
    }
    return original.SetViewport(d,v);
}
