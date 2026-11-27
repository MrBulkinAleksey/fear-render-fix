// fx_effects::Host on DXVK under Wine (lavapipe): a D3D9 device from DXVK's d3d9.dll, a scene render target and an R32F
// depth texture in the effects' encoding, effects loaded on the worker thread and run for a few frames, the result read
// back through D3D9. Usage: fx_effects_wine_test <shader dir> <texture dir> <effect.fx>...
#define WIN32_LEAN_AND_MEAN
#define CINTERFACE
#define COBJMACROS
#include <windows.h>
#include <d3d9.h>
#include "fx_effects.hpp"
#include <cstdio>
#include <cstdlib>

#define CHECK(x) do { HRESULT h_ = (x); if (FAILED(h_)) { std::printf("FAILED %s = 0x%08lX (line %d)\n", #x, (unsigned long)h_, __LINE__); return 1; } } while (0)

int main(int argc, char** argv)
{
    if (argc < 4) { std::printf("usage: fx_effects_wine_test shaders textures effect...\n"); return 2; }
    const UINT W = 320, H = 200;
    HWND window = CreateWindowExW(0, L"STATIC", L"fx", WS_OVERLAPPEDWINDOW, 0, 0, W, H, nullptr, nullptr, nullptr, nullptr);
    IDirect3D9* api = Direct3DCreate9(D3D_SDK_VERSION);
    if (!api) { std::printf("no d3d9\n"); return 1; }
    D3DPRESENT_PARAMETERS pp{};
    pp.BackBufferWidth = W; pp.BackBufferHeight = H; pp.BackBufferFormat = D3DFMT_A8R8G8B8;
    pp.SwapEffect = D3DSWAPEFFECT_DISCARD; pp.Windowed = TRUE; pp.hDeviceWindow = window;
    IDirect3DDevice9* device = nullptr;
    CHECK(IDirect3D9_CreateDevice(api, 0, D3DDEVTYPE_HAL, window, D3DCREATE_HARDWARE_VERTEXPROCESSING, &pp, &device));
    IDirect3DTexture9 *sceneTexture, *depthTexture;
    CHECK(IDirect3DDevice9_CreateTexture(device, W, H, 1, D3DUSAGE_RENDERTARGET, D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT, &sceneTexture, nullptr));
    CHECK(IDirect3DDevice9_CreateTexture(device, W, H, 1, D3DUSAGE_RENDERTARGET, D3DFMT_R32F, D3DPOOL_DEFAULT, &depthTexture, nullptr));
    IDirect3DSurface9 *scene, *depth, *sceneUpload, *depthUpload, *readback;
    IDirect3DTexture9_GetSurfaceLevel(sceneTexture, 0, &scene);
    IDirect3DTexture9_GetSurfaceLevel(depthTexture, 0, &depth);
    CHECK(IDirect3DDevice9_CreateOffscreenPlainSurface(device, W, H, D3DFMT_A8R8G8B8, D3DPOOL_SYSTEMMEM, &sceneUpload, nullptr));
    CHECK(IDirect3DDevice9_CreateOffscreenPlainSurface(device, W, H, D3DFMT_R32F, D3DPOOL_SYSTEMMEM, &depthUpload, nullptr));
    CHECK(IDirect3DDevice9_CreateOffscreenPlainSurface(device, W, H, D3DFMT_A8R8G8B8, D3DPOOL_SYSTEMMEM, &readback, nullptr));
    std::vector<DWORD> input(W * H);
    D3DLOCKED_RECT cl{}, dl{};
    IDirect3DSurface9_LockRect(sceneUpload, &cl, nullptr, 0);
    IDirect3DSurface9_LockRect(depthUpload, &dl, nullptr, 0);
    const float F = 1000;
    for (UINT y = 0; y < H; ++y) for (UINT x = 0; x < W; ++x) {
        const float ndcy = 1 - 2.0f * (y + 0.5f) / H;
        float z = 400; DWORD color = 0xffe02020;
        if (ndcy < 0 && -100 / ndcy < 400) { z = -100 / ndcy; color = 0xff707070; }
        if (x > W / 2 - 20 && x < W / 2 + 20 && y > H / 2 && y < H / 2 + 50) { z = 250; color = 0xff20e020; }
        const float L = z / F;
        reinterpret_cast<DWORD*>(static_cast<char*>(cl.pBits) + y * cl.Pitch)[x] = color;
        reinterpret_cast<float*>(static_cast<char*>(dl.pBits) + y * dl.Pitch)[x] = L * F / (1 + L * (F - 1));
        input[y * W + x] = color;
    }
    IDirect3DSurface9_UnlockRect(sceneUpload);
    IDirect3DSurface9_UnlockRect(depthUpload);

    fx_effects::Host host;
    if (!host.Init(device)) { std::printf("host init failed: %s\n", host.failure.c_str()); return 1; }
    dxvk_bridge::GameImage image;
    // DXVK 2.x answers the interop query on textures only (3.x on surfaces too)
    if (!dxvk_bridge::GetGameImage(sceneTexture, image)) { std::printf("no game image\n"); return 1; }
    std::printf("scene image format %d layout %d\n", int(image.info.format), int(image.layout));
    fx_runtime::Settings settings;
    settings.shaderDirectory = argv[1];
    settings.textureDirectory = argv[2];
    for (int i = 3; i < argc; ++i) settings.effects.push_back(argv[i]);
    settings.definitions = {{"RESHADE_DEPTH_INPUT_IS_REVERSED", "0"}, {"RESHADE_DEPTH_LINEARIZATION_FAR_PLANE", "1000.0"},
        {"RESHADE_DEPTH_INPUT_IS_UPSIDE_DOWN", "0"}, {"RESHADE_DEPTH_INPUT_IS_LOGARITHMIC", "0"}};
    host.StartLoad(settings, W, H, image.info.format);
    while (host.Current() == fx_effects::State::loading) Sleep(50);
    for (const auto& line : host.TakeLog()) std::printf("runtime: %s\n", line.c_str());
    if (host.Current() != fx_effects::State::ready) { std::printf("load failed\n"); return 1; }
    std::printf("loaded, %u passes\n", unsigned(host.Passes()));

    for (int frame = 0; frame < 6; ++frame) {
        CHECK(IDirect3DDevice9_UpdateSurface(device, sceneUpload, nullptr, scene, nullptr));
        CHECK(IDirect3DDevice9_UpdateSurface(device, depthUpload, nullptr, depth, nullptr));
        // Something drawn through D3D9 before, as the game does, so DXVK has its own work queued around ours
        CHECK(IDirect3DDevice9_SetRenderTarget(device, 0, scene));
        CHECK(IDirect3DDevice9_BeginScene(device));
        if (!host.Run(sceneTexture, depthTexture, 16.6f)) { std::printf("run failed: %s\n", host.failure.c_str()); return 1; }
        CHECK(IDirect3DDevice9_EndScene(device));
        CHECK(IDirect3DDevice9_GetRenderTargetData(device, scene, readback));
        D3DLOCKED_RECT rl{};
        IDirect3DSurface9_LockRect(readback, &rl, nullptr, D3DLOCK_READONLY);
        auto px = [&](UINT x, UINT y) { return reinterpret_cast<const DWORD*>(static_cast<const char*>(rl.pBits) + y * rl.Pitch)[x]; };
        unsigned changed = 0; int maxDiff = 0;
        for (UINT y = 0; y < H; ++y) for (UINT x = 0; x < W; ++x) {
            const DWORD a = input[y * W + x], b = px(x, y);
            int d = 0;
            for (int c = 0; c < 24; c += 8) d += std::abs(int((a >> c) & 255) - int((b >> c) & 255));
            if (d > 3) ++changed;
            maxDiff = std::max(maxDiff, d);
        }
        std::printf("frame %d: %.1f%% changed, max diff %d; wall %08lX, floor near %08lX, box %08lX\n", frame,
            100.0 * changed / (W * H), maxDiff, (unsigned long)px(W / 4, 20), (unsigned long)px(W / 4, H - 5),
            (unsigned long)px(W / 2, H / 2 + 25));
        IDirect3DSurface9_UnlockRect(readback);
    }
    host.Unload();
    std::printf("ok\n");
    return 0;
}
