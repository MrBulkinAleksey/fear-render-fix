// The panel is uploaded after the HUD, so neither the temporal passes nor FG see it.
bool graphicsMenuOpen = false;

void GraphicsMenu(IDirect3DDevice9* device)
{
    DWORD pid = 0;
    GetWindowThreadProcessId(GetForegroundWindow(), &pid);
    if (pid != GetCurrentProcessId()) return;
    static unsigned held = 0, selected = 0;
    unsigned keys = 0;
    const int codes[] = {VK_F4, VK_UP, VK_DOWN, VK_LEFT, VK_RIGHT, VK_RETURN, VK_ESCAPE};
    for (unsigned i = 0; i < std::size(codes); ++i)
        if (GetAsyncKeyState(codes[i]) & 0x8000) keys |= 1u << i;
    const unsigned edge = keys & ~held;
    held = keys;
    if ((edge & 1) && (GetAsyncKeyState(VK_CONTROL) & GetAsyncKeyState(VK_SHIFT) & 0x8000))
        graphicsMenuOpen = !graphicsMenuOpen;
    if (edge & 64) graphicsMenuOpen = false;
    if (!graphicsMenuOpen) return;

    constexpr const wchar_t* presets[] = {L"Performance", L"Balanced", L"Quality", L"Ultra"};
    constexpr const wchar_t* names[] = {L"Preset", L"DXR budget", L"Light grid", L"Adaptive quality",
        L"Probe lighting", L"ReSTIR DI", L"Volumetric light", L"Reflected lamps", L"Reflected clouds",
        L"Dynamic FSR scene", L"Frame generation", L"Layered alpha", L"Volumetric smoke"};
    constexpr unsigned rows = std::size(names);
    constexpr unsigned smokeRow = rows - 1, generationRow = 10;
    if (edge & 2) selected = (selected + rows - 1) % rows;
    if (edge & 4) selected = (selected + 1) % rows;
    if (edge & 56) {
        const int change = (edge & 8) ? -1 : 1;
        if (selected == 0) rtQuality = unsigned(int(rtQuality) + change + 4) % 4;
        else if (selected == 1) rtBudget = change < 0 && rtBudget <= 2 ? 0u :
            unsigned(std::clamp(int(rtBudget) + change, 2, 40));
        else if (selected == smokeRow) rtSmoke = !rtSmoke;
        else if (selected == generationRow) {
            live.fgEnabled = !live.fgEnabled;
            helperAttemptedFg = false;
        }
        else rtEffects ^= 1u << (selected - 2);
        if (selected == 4) live_server::dxrProbesEnabled.store((rtEffects & 4u) != 0, std::memory_order_relaxed);
        if (selected == 5) live_server::dxrReservoirsEnabled.store((rtEffects & 8u) != 0, std::memory_order_relaxed);
        live.reset = true;
        wchar_t value[24]{};
        const unsigned setting = selected == 0 ? rtQuality : selected == 1 ? rtBudget :
            selected == smokeRow ? unsigned(rtSmoke) : selected == generationRow ? unsigned(live.fgEnabled) : rtEffects;
        std::swprintf(value, std::size(value), L"%u", setting);
        const wchar_t* key = selected == 0 ? L"Quality" : selected == 1 ? L"BudgetMs" :
            selected == smokeRow ? L"VolumetricSmoke" : selected == generationRow ? L"FrameGeneration" : L"Effects";
        if (!WritePrivateProfileStringW(selected == generationRow ? L"Helper" : L"RayTracing", key, value, rtSettingsPath)) Log("error stage=graphics-menu-save");
    }

    IDirect3DSurface9* back = nullptr;
    if (FAILED(original.GetBackBuffer(device, 0, 0, D3DBACKBUFFER_TYPE_MONO, &back)) || !back) return;
    D3DSURFACE_DESC desc{};
    IDirect3DSurface9* panel = nullptr;
    constexpr UINT width = 374, height = 88 + rows * 24;
    if (SUCCEEDED(IDirect3DSurface9_GetDesc(back, &desc)) && desc.Width >= width + 32 && desc.Height >= height + 32 &&
        SUCCEEDED(IDirect3DDevice9_CreateOffscreenPlainSurface(device, width, height, desc.Format, D3DPOOL_SYSTEMMEM, &panel, nullptr))) {
        HDC dc = nullptr;
        if (SUCCEEDED(IDirect3DSurface9_GetDC(panel, &dc))) {
            const auto bar = [&](int top, int bottom, COLORREF color) {
                RECT box{0, top, LONG(width), bottom};
                SetBkColor(dc, color);
                ExtTextOutW(dc, 0, 0, ETO_OPAQUE, &box, nullptr, 0, nullptr);
            };
            const auto label = [&](int x, int y, const wchar_t* text, COLORREF color) {
                SetTextColor(dc, color);
                TextOutW(dc, x, y, text, lstrlenW(text));
            };
            SetBkMode(dc, TRANSPARENT);
            bar(0, height, RGB(18, 22, 30));
            bar(0, 3, RGB(240, 98, 68));
            bar(41 + int(selected) * 24, 65 + int(selected) * 24, RGB(71, 48, 47));
            label(15, 13, L"F.E.A.R.   /   GRAPHICS", RGB(255, 133, 100));
            wchar_t budget[16]{};
            if (rtBudget) std::swprintf(budget, std::size(budget), L"%u ms", rtBudget);
            else std::swprintf(budget, std::size(budget), L"Auto %u FPS", rtTargetFps);
            for (unsigned i = 0; i < rows; ++i) {
                int y = 45 + int(i) * 24;
                label(15, y, names[i], RGB(235, 239, 248));
                const wchar_t* value = i == 0 ? presets[rtQuality] : i == 1 ? budget :
                    (rtEffects & (1u << (i - 2))) ? L"On" : L"Off";
                if (i == 9 && (!LiveActive() || !dynamicAvailable)) value = L"FSR + Upscale";
                else if (i == 9 && (rtEffects & 128u) && !helperDynamicInput) value = L"Unavailable";
                if ((i == 7 || i == 8 || i == 11) && (!LiveActive() || !rtReflections)) value = L"Needs RT refl.";
                if (i == 8 && !cloudsEnabled) value = L"Needs clouds";
                if (i == generationRow) value = !live.fgEnabled ? L"Off" :
                    helperConfiguredFg ? L"On" : helperAttemptedFg ? L"Unavailable" : L"Requested";
                if (i == smokeRow) value = !rtEnabled || !LiveActive() ? L"Needs RT + FSR" : rtSmoke ? L"On" : L"Off";
                label(218, y, value, RGB(255, 180, 130));
            }
            label(15, height - 31, L"Arrows   Adjust       Esc   Close", RGB(169, 180, 197));
            IDirect3DSurface9_ReleaseDC(panel, dc);
            POINT at{16, 16};
            IDirect3DDevice9_UpdateSurface(device, panel, nullptr, back, &at);
        }
        IDirect3DSurface9_Release(panel);
    }
    IDirect3DSurface9_Release(back);
}
