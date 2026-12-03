#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d9.h>

#include <cwchar>

namespace {

HMODULE LoadSystemD3D9()
{
    wchar_t path[MAX_PATH]{};
    constexpr wchar_t name[] = L"\\d3d9.dll";
    const UINT length = GetSystemDirectoryW(path, MAX_PATH);
    if (!length || length > MAX_PATH - sizeof(name) / sizeof(*name)) return nullptr;
    std::wmemcpy(path + length, name, sizeof(name) / sizeof(*name));
    return LoadLibraryExW(path, nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
}

FARPROC ResolveSystemExport(const char* name)
{
    static const HMODULE system = LoadSystemD3D9();
    return system ? GetProcAddress(system, name) : nullptr;
}

template <typename Proc>
Proc Resolve(const char* name)
{
    return reinterpret_cast<Proc>(ResolveSystemExport(name));
}

// Documented Direct3DCreate9On12 override. The x86 build headers predate d3d9on12.h.
struct On12Args {
    BOOL enable;
    IUnknown* device;
    IUnknown* queues[2];
    UINT queueCount;
    UINT nodeMask;
};

} // namespace

extern "C" __declspec(dllexport) IDirect3D9* WINAPI Direct3DCreate9(UINT version)
{
    static const auto create = Resolve<IDirect3D9* (WINAPI*)(UINT, On12Args*, UINT)>("Direct3DCreate9On12");
    On12Args args{};
    args.enable = TRUE;
    return create ? create(version, &args, 1) : nullptr;
}

extern "C" __declspec(dllexport) HRESULT WINAPI Direct3DCreate9Ex(UINT version, IDirect3D9Ex** d3d)
{
    static const auto create = Resolve<HRESULT (WINAPI*)(UINT, On12Args*, UINT, IDirect3D9Ex**)>("Direct3DCreate9On12Ex");
    On12Args args{};
    args.enable = TRUE;
    if (create) return create(version, &args, 1, d3d);
    if (d3d) *d3d = nullptr;
    return D3DERR_NOTAVAILABLE;
}

extern "C" __declspec(dllexport) int WINAPI D3DPERF_BeginEvent(D3DCOLOR color, const WCHAR* name)
{
    static const auto call = Resolve<decltype(&D3DPERF_BeginEvent)>("D3DPERF_BeginEvent");
    return call ? call(color, name) : -1;
}

extern "C" __declspec(dllexport) int WINAPI D3DPERF_EndEvent()
{
    static const auto call = Resolve<decltype(&D3DPERF_EndEvent)>("D3DPERF_EndEvent");
    return call ? call() : -1;
}

extern "C" __declspec(dllexport) DWORD WINAPI D3DPERF_GetStatus()
{
    static const auto call = Resolve<decltype(&D3DPERF_GetStatus)>("D3DPERF_GetStatus");
    return call ? call() : 0;
}

extern "C" __declspec(dllexport) BOOL WINAPI D3DPERF_QueryRepeatFrame()
{
    static const auto call = Resolve<decltype(&D3DPERF_QueryRepeatFrame)>("D3DPERF_QueryRepeatFrame");
    return call ? call() : FALSE;
}

extern "C" __declspec(dllexport) void WINAPI D3DPERF_SetMarker(D3DCOLOR color, const WCHAR* name)
{
    static const auto call = Resolve<decltype(&D3DPERF_SetMarker)>("D3DPERF_SetMarker");
    if (call) call(color, name);
}

extern "C" __declspec(dllexport) void WINAPI D3DPERF_SetOptions(DWORD options)
{
    static const auto call = Resolve<decltype(&D3DPERF_SetOptions)>("D3DPERF_SetOptions");
    if (call) call(options);
}

extern "C" __declspec(dllexport) void WINAPI D3DPERF_SetRegion(D3DCOLOR color, const WCHAR* name)
{
    static const auto call = Resolve<decltype(&D3DPERF_SetRegion)>("D3DPERF_SetRegion");
    if (call) call(color, name);
}

extern "C" __declspec(dllexport) void* WINAPI Direct3DShaderValidatorCreate9()
{
    static const auto call = Resolve<decltype(&Direct3DShaderValidatorCreate9)>("Direct3DShaderValidatorCreate9");
    return call ? call() : nullptr;
}
