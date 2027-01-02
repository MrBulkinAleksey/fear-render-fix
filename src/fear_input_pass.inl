// D3D9 F.E.A.R. <-> universal dx12-render-helper surface adapter.
// Decodes BGRA8 + 24-bit PackedDepth + ObjectMotion into linear RGBA16F Color,
// R32F Depth [0..1], and RG16F Motion (prevUV - currUV) in a single MRT draw call,
// and encodes the linear RGBA16F helper output back into sRGB BGRA8.

#include "fear_input_decode_bytecode.hpp"

struct FearInputPass {
    IDirect3DDevice9* device = nullptr;
    UINT width = 0, height = 0;
    UINT outWidth = 0, outHeight = 0;
    IDirect3DTexture9* sceneCopy = nullptr;
    IDirect3DSurface9* sceneCopySurface = nullptr;
    IDirect3DTexture9* colorF16 = nullptr;
    IDirect3DSurface9* colorF16Surface = nullptr;
    IDirect3DTexture9* depthR32 = nullptr;
    IDirect3DSurface9* depthR32Surface = nullptr;
    IDirect3DTexture9* motionRG16 = nullptr;
    IDirect3DSurface9* motionRG16Surface = nullptr;
    IDirect3DTexture9* outputF16 = nullptr;
    IDirect3DSurface9* outputF16Surface = nullptr;
    IDirect3DTexture9* rtNormalBGRA = nullptr;
    IDirect3DSurface9* rtNormalBGRASurface = nullptr;
    IDirect3DTexture9* rtSpecularBGRA = nullptr;
    IDirect3DSurface9* rtSpecularBGRASurface = nullptr;
    IDirect3DSurface9* fgHudLessSurface = nullptr;
    IDirect3DSurface9* fgGeneratedSurface = nullptr;
    IDirect3DSurface9* fgSavedSurface = nullptr;
    IDirect3DPixelShader9* decodeShader = nullptr;
    IDirect3DPixelShader9* encodeShader = nullptr;
    IDirect3DPixelShader9* rtGbufferShader = nullptr;
    IDirect3DStateBlock9* state = nullptr;

    void Release()
    {
        auto drop = [](auto*& p) { if (p) { p->lpVtbl->Release(p); p = nullptr; } };
        drop(sceneCopySurface); drop(sceneCopy);
        drop(colorF16Surface); drop(colorF16);
        drop(depthR32Surface); drop(depthR32);
        drop(motionRG16Surface); drop(motionRG16);
        drop(outputF16Surface); drop(outputF16);
        drop(rtNormalBGRASurface); drop(rtNormalBGRA);
        drop(rtSpecularBGRASurface); drop(rtSpecularBGRA);
        drop(fgHudLessSurface); drop(fgGeneratedSurface); drop(fgSavedSurface);
        drop(decodeShader); drop(encodeShader); drop(rtGbufferShader);
        drop(state);
        device = nullptr;
        width = height = outWidth = outHeight = 0;
    }

    bool Ensure(IDirect3DDevice9* dev, UINT w, UINT h, UINT ow, UINT oh)
    {
        if (device == dev && width == w && height == h && outWidth == ow && outHeight == oh &&
            colorF16 && depthR32 && motionRG16 && outputF16 && rtNormalBGRA && rtSpecularBGRA &&
            decodeShader && encodeShader && rtGbufferShader && state)
            return true;
        Release();
        auto makeRt = [&](UINT tw, UINT th, D3DFORMAT fmt, IDirect3DTexture9*& tex, IDirect3DSurface9*& surf) -> bool {
            if (FAILED(IDirect3DDevice9_CreateTexture(dev, tw, th, 1, D3DUSAGE_RENDERTARGET, fmt, D3DPOOL_DEFAULT, &tex, nullptr)))
                return false;
            return SUCCEEDED(IDirect3DTexture9_GetSurfaceLevel(tex, 0, &surf));
        };
        if (!makeRt(w, h, D3DFMT_A8R8G8B8, sceneCopy, sceneCopySurface) ||
            !makeRt(w, h, D3DFMT_A16B16G16R16F, colorF16, colorF16Surface) ||
            !makeRt(w, h, D3DFMT_R32F, depthR32, depthR32Surface) ||
            !makeRt(w, h, D3DFMT_G16R16F, motionRG16, motionRG16Surface) ||
            !makeRt(ow, oh, D3DFMT_A16B16G16R16F, outputF16, outputF16Surface) ||
            !makeRt(w, h, D3DFMT_A8R8G8B8, rtNormalBGRA, rtNormalBGRASurface) ||
            !makeRt(w, h, D3DFMT_A8R8G8B8, rtSpecularBGRA, rtSpecularBGRASurface) ||
            FAILED(IDirect3DDevice9_CreatePixelShader(dev, FearInputDecodeBytecode, &decodeShader)) ||
            FAILED(IDirect3DDevice9_CreatePixelShader(dev, FearInputEncodeBytecode, &encodeShader)) ||
            FAILED(IDirect3DDevice9_CreatePixelShader(dev, FearRtGbufferPackBytecode, &rtGbufferShader)) ||
            FAILED(IDirect3DDevice9_CreateStateBlock(dev, D3DSBT_ALL, &state))) {
            Release();
            return false;
        }
        device = dev;
        width = w; height = h;
        outWidth = ow; outHeight = oh;
        return true;
    }

    bool EnsureFgSurfaces(IDirect3DDevice9* dev, UINT ow, UINT oh)
    {
        if (fgHudLessSurface && fgGeneratedSurface && fgSavedSurface && device == dev && outWidth == ow && outHeight == oh)
            return true;
        auto drop = [](auto*& p) { if (p) { p->lpVtbl->Release(p); p = nullptr; } };
        drop(fgHudLessSurface); drop(fgGeneratedSurface); drop(fgSavedSurface);
        if (FAILED(IDirect3DDevice9_CreateRenderTarget(dev, ow, oh, D3DFMT_A8R8G8B8, D3DMULTISAMPLE_NONE, 0, FALSE, &fgHudLessSurface, nullptr)) ||
            FAILED(IDirect3DDevice9_CreateRenderTarget(dev, ow, oh, D3DFMT_A8R8G8B8, D3DMULTISAMPLE_NONE, 0, FALSE, &fgGeneratedSurface, nullptr)) ||
            FAILED(IDirect3DDevice9_CreateRenderTarget(dev, ow, oh, D3DFMT_A8R8G8B8, D3DMULTISAMPLE_NONE, 0, FALSE, &fgSavedSurface, nullptr))) {
            drop(fgHudLessSurface); drop(fgGeneratedSurface); drop(fgSavedSurface);
            return false;
        }
        return true;
    }

    bool Decode(IDirect3DDevice9* dev, IDirect3DSurface9* source, IDirect3DTexture9* packedDepth,
        IDirect3DTexture9* objectMotion, IDirect3DTexture9* albedo,
        IDirect3DTexture9* spec, bool specSrgb, const fsr_live::Matrix& reproject, float zFromW, float zIntercept,
        float clipScale, bool hasPrevious, UINT w, UINT h, UINT ow, UINT oh, UINT activeWidth, UINT activeHeight)
    {
        if (!Ensure(dev, w, h, ow, oh)) return false;
        D3DVIEWPORT9 prevVp{};
        if (FAILED(IDirect3DDevice9_GetViewport(dev, &prevVp)) ||
            FAILED(original.StretchRect(dev, source, nullptr, sceneCopySurface, nullptr, D3DTEXF_NONE)) ||
            FAILED(IDirect3DStateBlock9_Capture(state)))
            return false;

        IDirect3DSurface9* prevRt0 = nullptr;
        IDirect3DDevice9_GetRenderTarget(dev, 0, &prevRt0);

        const D3DVIEWPORT9 vp{0, 0, activeWidth, activeHeight, 0, 1};
        original.SetRenderTarget(dev, 0, colorF16Surface);
        original.SetRenderTarget(dev, 1, depthR32Surface);
        original.SetRenderTarget(dev, 2, motionRG16Surface);
        IDirect3DDevice9_SetViewport(dev, &vp);
        IDirect3DDevice9_SetVertexShader(dev, nullptr);
        IDirect3DDevice9_SetPixelShader(dev, decodeShader);
        IDirect3DDevice9_SetFVF(dev, D3DFVF_XYZRHW | D3DFVF_TEX1);
        IDirect3DDevice9_SetTextureStageState(dev, 0, D3DTSS_TEXCOORDINDEX, 0);
        IDirect3DDevice9_SetTextureStageState(dev, 0, D3DTSS_TEXTURETRANSFORMFLAGS, D3DTTFF_DISABLE);
        original.SetTexture(dev, 0, reinterpret_cast<IDirect3DBaseTexture9*>(sceneCopy));
        original.SetTexture(dev, 1, reinterpret_cast<IDirect3DBaseTexture9*>(packedDepth));
        original.SetTexture(dev, 2, reinterpret_cast<IDirect3DBaseTexture9*>(objectMotion));
        original.SetTexture(dev, 3, reinterpret_cast<IDirect3DBaseTexture9*>(albedo));

        original.SetTexture(dev, 4, reinterpret_cast<IDirect3DBaseTexture9*>(spec ? spec : sceneCopy));
        for (DWORD s = 0; s < 5; ++s) {
            IDirect3DDevice9_SetSamplerState(dev, s, D3DSAMP_MINFILTER, D3DTEXF_POINT);
            IDirect3DDevice9_SetSamplerState(dev, s, D3DSAMP_MAGFILTER, D3DTEXF_POINT);
            IDirect3DDevice9_SetSamplerState(dev, s, D3DSAMP_MIPFILTER, D3DTEXF_NONE);
            IDirect3DDevice9_SetSamplerState(dev, s, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP);
            IDirect3DDevice9_SetSamplerState(dev, s, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);
            IDirect3DDevice9_SetSamplerState(dev, s, D3DSAMP_SRGBTEXTURE, FALSE);
        }
        IDirect3DDevice9_SetRenderState(dev, D3DRS_ZENABLE, FALSE);
        IDirect3DDevice9_SetRenderState(dev, D3DRS_ZWRITEENABLE, FALSE);
        IDirect3DDevice9_SetRenderState(dev, D3DRS_STENCILENABLE, FALSE);
        IDirect3DDevice9_SetRenderState(dev, D3DRS_ALPHATESTENABLE, FALSE);
        IDirect3DDevice9_SetRenderState(dev, D3DRS_ALPHABLENDENABLE, FALSE);
        IDirect3DDevice9_SetRenderState(dev, D3DRS_CULLMODE, D3DCULL_NONE);
        IDirect3DDevice9_SetRenderState(dev, D3DRS_FOGENABLE, FALSE);
        IDirect3DDevice9_SetRenderState(dev, D3DRS_LIGHTING, FALSE);
        IDirect3DDevice9_SetRenderState(dev, D3DRS_SCISSORTESTENABLE, FALSE);
        IDirect3DDevice9_SetRenderState(dev, D3DRS_COLORWRITEENABLE, 0xf);
        IDirect3DDevice9_SetRenderState(dev, D3DRS_COLORWRITEENABLE1, 0xf);
        IDirect3DDevice9_SetRenderState(dev, D3DRS_COLORWRITEENABLE2, 0xf);
        IDirect3DDevice9_SetRenderState(dev, D3DRS_SRGBWRITEENABLE, FALSE);
        IDirect3DDevice9_SetRenderState(dev, D3DRS_FILLMODE, D3DFILL_SOLID);
        IDirect3DDevice9_SetRenderState(dev, D3DRS_CLIPPLANEENABLE, 0);

        float constants[7 * 4]{};
        for (unsigned r = 0; r < 4; ++r)
            for (unsigned c = 0; c < 4; ++c)
                constants[r * 4 + c] = static_cast<float>(reproject[r][c]);
        constants[16] = zFromW;
        constants[17] = zIntercept;
        constants[18] = clipScale;
        constants[19] = hasPrevious ? 1.0f : 0.0f;
        constants[20] = static_cast<float>(w);
        constants[21] = static_cast<float>(h);
        constants[22] = 1.0f / static_cast<float>(w);
        constants[23] = 1.0f / static_cast<float>(h);
        constants[24] = objectMotion ? 1.0f : 0.0f;
        constants[25] = albedo ? 1.0f : 0.0f;
        constants[26] = rtEnhancedInputs ? (spec ? reflectionReactive : 0.f) : -1.f;
        constants[27] = specSrgb ? 1.f : 0.f;
        IDirect3DDevice9_SetPixelShaderConstantF(dev, 0, constants, 7);

        // The quad covers the active rectangle while UVs and object motion
        // still describe the entire source. Never interpolate packed depth.
        if (activeWidth < w) IDirect3DDevice9_SetSamplerState(dev,0,D3DSAMP_MINFILTER,D3DTEXF_LINEAR);
        const HRESULT hr = DrawFullscreenQuad(dev, activeWidth, activeHeight);

        original.SetRenderTarget(dev, 1, nullptr);
        original.SetRenderTarget(dev, 2, nullptr);
        if (prevRt0) {
            original.SetRenderTarget(dev, 0, prevRt0);
            IDirect3DSurface9_Release(prevRt0);
        }
        IDirect3DStateBlock9_Apply(state);
        IDirect3DDevice9_SetViewport(dev, &prevVp);
        return SUCCEEDED(hr);
    }

    bool Encode(IDirect3DDevice9* dev, IDirect3DSurface9* target, UINT ow, UINT oh,
        IDirect3DTexture9* reflectionDebug)
    {
        if (!encodeShader || !outputF16 || !state) return false;
        D3DVIEWPORT9 prevVp{};
        if (FAILED(IDirect3DDevice9_GetViewport(dev, &prevVp)) ||
            FAILED(IDirect3DStateBlock9_Capture(state)))
            return false;

        IDirect3DSurface9* prevRt0 = nullptr;
        IDirect3DDevice9_GetRenderTarget(dev, 0, &prevRt0);

        const D3DVIEWPORT9 vp{0, 0, ow, oh, 0, 1};
        original.SetRenderTarget(dev, 0, target);
        IDirect3DDevice9_SetViewport(dev, &vp);
        IDirect3DDevice9_SetVertexShader(dev, nullptr);
        IDirect3DDevice9_SetPixelShader(dev, encodeShader);
        IDirect3DDevice9_SetFVF(dev, D3DFVF_XYZRHW | D3DFVF_TEX1);
        IDirect3DDevice9_SetTextureStageState(dev, 0, D3DTSS_TEXCOORDINDEX, 0);
        IDirect3DDevice9_SetTextureStageState(dev, 0, D3DTSS_TEXTURETRANSFORMFLAGS, D3DTTFF_DISABLE);
        // Inspect the current helper output after Evaluate, outside the input to FSR and DXR history.
        original.SetTexture(dev, 0, reinterpret_cast<IDirect3DBaseTexture9*>(reflectionDebug ? reflectionDebug : outputF16));
        const float encodeFlags[4] = {reflectionDebug ? 1.0f : 0.0f, 0, 0, 0};
        IDirect3DDevice9_SetPixelShaderConstantF(dev, 6, encodeFlags, 1);
        IDirect3DDevice9_SetSamplerState(dev, 0, D3DSAMP_MINFILTER, D3DTEXF_POINT);
        IDirect3DDevice9_SetSamplerState(dev, 0, D3DSAMP_MAGFILTER, D3DTEXF_POINT);
        IDirect3DDevice9_SetSamplerState(dev, 0, D3DSAMP_MIPFILTER, D3DTEXF_NONE);
        IDirect3DDevice9_SetSamplerState(dev, 0, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP);
        IDirect3DDevice9_SetSamplerState(dev, 0, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);
        IDirect3DDevice9_SetSamplerState(dev, 0, D3DSAMP_SRGBTEXTURE, FALSE);
        IDirect3DDevice9_SetRenderState(dev, D3DRS_ZENABLE, FALSE);
        IDirect3DDevice9_SetRenderState(dev, D3DRS_ZWRITEENABLE, FALSE);
        IDirect3DDevice9_SetRenderState(dev, D3DRS_STENCILENABLE, FALSE);
        IDirect3DDevice9_SetRenderState(dev, D3DRS_ALPHATESTENABLE, FALSE);
        IDirect3DDevice9_SetRenderState(dev, D3DRS_ALPHABLENDENABLE, FALSE);
        IDirect3DDevice9_SetRenderState(dev, D3DRS_CULLMODE, D3DCULL_NONE);
        IDirect3DDevice9_SetRenderState(dev, D3DRS_FOGENABLE, FALSE);
        IDirect3DDevice9_SetRenderState(dev, D3DRS_LIGHTING, FALSE);
        IDirect3DDevice9_SetRenderState(dev, D3DRS_SCISSORTESTENABLE, FALSE);
        IDirect3DDevice9_SetRenderState(dev, D3DRS_COLORWRITEENABLE, 0xf);
        IDirect3DDevice9_SetRenderState(dev, D3DRS_SRGBWRITEENABLE, FALSE);
        IDirect3DDevice9_SetRenderState(dev, D3DRS_FILLMODE, D3DFILL_SOLID);
        IDirect3DDevice9_SetRenderState(dev, D3DRS_CLIPPLANEENABLE, 0);

        const HRESULT hr = DrawFullscreenQuad(dev, ow, oh);

        if (prevRt0) {
            original.SetRenderTarget(dev, 0, prevRt0);
            IDirect3DSurface9_Release(prevRt0);
        }
        IDirect3DStateBlock9_Apply(state);
        IDirect3DDevice9_SetViewport(dev, &prevVp);
        return SUCCEEDED(hr);
    }

    bool PackRtGbuffer(IDirect3DDevice9* dev, IDirect3DTexture9* normalTex, bool normalSrgb,
        IDirect3DTexture9* specTex, bool specSrgb, IDirect3DTexture9* albedo,
        float zFromW, float zIntercept, UINT w, UINT h)
    {
        if (!rtGbufferShader || !rtNormalBGRASurface || !rtSpecularBGRASurface || !normalTex || !state) return false;
        D3DVIEWPORT9 prevVp{};
        if (FAILED(IDirect3DDevice9_GetViewport(dev, &prevVp)) ||
            FAILED(IDirect3DStateBlock9_Capture(state)))
            return false;

        IDirect3DSurface9* prevRt0 = nullptr;
        IDirect3DDevice9_GetRenderTarget(dev, 0, &prevRt0);

        const D3DVIEWPORT9 vp{0, 0, w, h, 0, 1};
        original.SetRenderTarget(dev, 0, rtNormalBGRASurface);
        original.SetRenderTarget(dev, 1, rtSpecularBGRASurface);
        IDirect3DDevice9_SetViewport(dev, &vp);
        IDirect3DDevice9_SetVertexShader(dev, nullptr);
        IDirect3DDevice9_SetPixelShader(dev, rtGbufferShader);
        IDirect3DDevice9_SetFVF(dev, D3DFVF_XYZRHW | D3DFVF_TEX1);
        IDirect3DDevice9_SetTextureStageState(dev, 0, D3DTSS_TEXCOORDINDEX, 0);
        IDirect3DDevice9_SetTextureStageState(dev, 0, D3DTSS_TEXTURETRANSFORMFLAGS, D3DTTFF_DISABLE);
        original.SetTexture(dev, 0, reinterpret_cast<IDirect3DBaseTexture9*>(normalTex));
        original.SetTexture(dev, 1, reinterpret_cast<IDirect3DBaseTexture9*>(specTex ? specTex : normalTex));
        original.SetTexture(dev, 2, reinterpret_cast<IDirect3DBaseTexture9*>(depthR32));
        original.SetTexture(dev, 3, reinterpret_cast<IDirect3DBaseTexture9*>(albedo));
        auto* ao = appliedScreenAO ? indirect.textures[3+indirect.history] : nullptr;
        original.SetTexture(dev, 4, reinterpret_cast<IDirect3DBaseTexture9*>(ao ? ao : normalTex));
        for (DWORD s = 0; s < 5; ++s) {
            IDirect3DDevice9_SetSamplerState(dev, s, D3DSAMP_MINFILTER, D3DTEXF_POINT);
            IDirect3DDevice9_SetSamplerState(dev, s, D3DSAMP_MAGFILTER, D3DTEXF_POINT);
            IDirect3DDevice9_SetSamplerState(dev, s, D3DSAMP_MIPFILTER, D3DTEXF_NONE);
            IDirect3DDevice9_SetSamplerState(dev, s, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP);
            IDirect3DDevice9_SetSamplerState(dev, s, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);
            IDirect3DDevice9_SetSamplerState(dev, s, D3DSAMP_SRGBTEXTURE, (s == 0 && normalSrgb) ? TRUE : FALSE);
        }
        IDirect3DDevice9_SetRenderState(dev, D3DRS_ZENABLE, FALSE);
        IDirect3DDevice9_SetRenderState(dev, D3DRS_ZWRITEENABLE, FALSE);
        IDirect3DDevice9_SetRenderState(dev, D3DRS_STENCILENABLE, FALSE);
        IDirect3DDevice9_SetRenderState(dev, D3DRS_ALPHATESTENABLE, FALSE);
        IDirect3DDevice9_SetRenderState(dev, D3DRS_ALPHABLENDENABLE, FALSE);
        IDirect3DDevice9_SetRenderState(dev, D3DRS_CULLMODE, D3DCULL_NONE);
        IDirect3DDevice9_SetRenderState(dev, D3DRS_FOGENABLE, FALSE);
        IDirect3DDevice9_SetRenderState(dev, D3DRS_LIGHTING, FALSE);
        IDirect3DDevice9_SetRenderState(dev, D3DRS_SCISSORTESTENABLE, FALSE);
        IDirect3DDevice9_SetRenderState(dev, D3DRS_COLORWRITEENABLE, 0xf);
        IDirect3DDevice9_SetRenderState(dev, D3DRS_COLORWRITEENABLE1, 0xf);
        IDirect3DDevice9_SetRenderState(dev, D3DRS_SRGBWRITEENABLE, FALSE);
        IDirect3DDevice9_SetRenderState(dev, D3DRS_FILLMODE, D3DFILL_SOLID);
        IDirect3DDevice9_SetRenderState(dev, D3DRS_CLIPPLANEENABLE, 0);

        const float zParams[4] = {zFromW, zIntercept, ao ? occlusionStrength : 0.f, 0};
        IDirect3DDevice9_SetPixelShaderConstantF(dev, 4, zParams, 1);
        const float flagsConst[4] = {specTex ? 1.0f : 0.0f, specSrgb ? 1.0f : 0.0f, albedo ? 1.0f : 0.0f, screenReflectionBlur};
        IDirect3DDevice9_SetPixelShaderConstantF(dev, 6, flagsConst, 1);

        const HRESULT hr = DrawFullscreenQuad(dev, w, h);

        original.SetRenderTarget(dev, 1, nullptr);
        if (prevRt0) {
            original.SetRenderTarget(dev, 0, prevRt0);
            IDirect3DSurface9_Release(prevRt0);
        }
        IDirect3DStateBlock9_Apply(state);
        IDirect3DDevice9_SetViewport(dev, &prevVp);
        return SUCCEEDED(hr);
    }
};

FearInputPass fearInputPass;
