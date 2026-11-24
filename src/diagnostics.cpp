#define WIN32_LEAN_AND_MEAN
#define CINTERFACE
#define COBJMACROS
#include <windows.h>
#include <d3d9.h>

#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cwchar>

namespace {

constexpr wchar_t LogName[] = L"FEAR.RenderDiagnostics.log";
constexpr wchar_t CaptureRequestName[] = L"FEAR.RenderDiagnostics.request";
constexpr unsigned MaxEvents = 512;

enum class EventKind { BackBuffer, RenderTarget, DepthStencil, Texture, CopySource, CopyDestination };

struct Event {
    EventKind kind;
    unsigned slot;
    const void* resource;
    D3DSURFACE_DESC desc;
};

HANDLE logFile = INVALID_HANDLE_VALUE;
wchar_t captureRequestPath[MAX_PATH]{};
IDirect3DDevice9Vtbl original;
SRWLOCK captureLock = SRWLOCK_INIT;
std::atomic<bool> capturing = false;
IDirect3DDevice9* capturedDevice = nullptr;
Event events[MaxEvents];
unsigned captureId = 0;
unsigned eventCount = 0;
unsigned droppedEvents = 0;
unsigned endSceneCount = 0;
ULONGLONG nextRequestCheck = 0;
bool presentObserved = false;
bool keyWasDown = false;
bool requestSeen = false;

void Log(const char* format, ...)
{
    char line[1024];
    SYSTEMTIME time;
    GetLocalTime(&time);
    int prefix = std::snprintf(line, sizeof(line), "[%02u:%02u:%02u.%03u] [Render] ",
        unsigned(time.wHour), unsigned(time.wMinute), unsigned(time.wSecond), unsigned(time.wMilliseconds));
    if (prefix < 0 || static_cast<size_t>(prefix) >= sizeof(line) - 2) return;

    va_list args;
    va_start(args, format);
    const size_t available = sizeof(line) - static_cast<size_t>(prefix) - 2;
    const int size = std::vsnprintf(line + prefix, available, format, args);
    va_end(args);
    if (size < 0) return;

    size_t length = prefix + (static_cast<size_t>(size) < available ? size : available - 1);
    line[length++] = '\r';
    line[length++] = '\n';
    DWORD written;
    WriteFile(logFile, line, static_cast<DWORD>(length), &written, nullptr);
}

const char* EventName(EventKind kind)
{
    switch (kind) {
    case EventKind::BackBuffer:       return "backbuffer";
    case EventKind::RenderTarget:    return "render-target";
    case EventKind::DepthStencil:    return "depth-stencil";
    case EventKind::Texture:         return "sampled-texture";
    case EventKind::CopySource:      return "copy-source";
    case EventKind::CopyDestination: return "copy-destination";
    }
    return "unknown";
}

void Record(EventKind kind, const void* resource, unsigned slot, const D3DSURFACE_DESC& desc)
{
    if (eventCount == MaxEvents) {
        ++droppedEvents;
        return;
    }
    events[eventCount++] = { kind, slot, resource, desc };
}

void RecordSurface(EventKind kind, IDirect3DSurface9* surface, unsigned slot = 0)
{
    if (!surface) return;
    D3DSURFACE_DESC desc{};
    if (SUCCEEDED(IDirect3DSurface9_GetDesc(surface, &desc))) Record(kind, surface, slot, desc);
}

bool BeginObservation(IDirect3DDevice9* device)
{
    if (!capturing.load(std::memory_order_relaxed)) return false;
    if (!TryAcquireSRWLockExclusive(&captureLock)) return false;
    if (capturedDevice == device) return true;
    ReleaseSRWLockExclusive(&captureLock);
    return false;
}

HRESULT WINAPI ObserveRenderTarget(IDirect3DDevice9* device, DWORD slot, IDirect3DSurface9* surface)
{
    const HRESULT result = original.SetRenderTarget(device, slot, surface);
    if (SUCCEEDED(result) && BeginObservation(device)) {
        RecordSurface(EventKind::RenderTarget, surface, slot);
        ReleaseSRWLockExclusive(&captureLock);
    }
    return result;
}

HRESULT WINAPI ObserveDepthStencil(IDirect3DDevice9* device, IDirect3DSurface9* surface)
{
    const HRESULT result = original.SetDepthStencilSurface(device, surface);
    if (SUCCEEDED(result) && BeginObservation(device)) {
        RecordSurface(EventKind::DepthStencil, surface);
        ReleaseSRWLockExclusive(&captureLock);
    }
    return result;
}

HRESULT WINAPI ObserveTexture(IDirect3DDevice9* device, DWORD slot, IDirect3DBaseTexture9* texture)
{
    const HRESULT result = original.SetTexture(device, slot, texture);
    if (FAILED(result) || !texture || !BeginObservation(device)) return result;

    if (IDirect3DBaseTexture9_GetType(texture) == D3DRTYPE_TEXTURE) {
        D3DSURFACE_DESC desc{};
        auto* texture2d = reinterpret_cast<IDirect3DTexture9*>(texture);
        // An RGB-packed depth buffer can look like an ordinary color render target.
        if (SUCCEEDED(IDirect3DTexture9_GetLevelDesc(texture2d, 0, &desc)) &&
            (desc.Usage & (D3DUSAGE_RENDERTARGET | D3DUSAGE_DEPTHSTENCIL))) {
            IDirect3DSurface9* surface = nullptr;
            if (SUCCEEDED(IDirect3DTexture9_GetSurfaceLevel(texture2d, 0, &surface))) {
                bool seen = false;
                for (unsigned i = 0; i < eventCount && !seen; ++i) {
                    const Event& event = events[i];
                    seen = event.kind == EventKind::Texture && event.slot == slot && event.resource == surface;
                }
                if (!seen) Record(EventKind::Texture, surface, slot, desc);
                IDirect3DSurface9_Release(surface);
            }
        }
    }
    ReleaseSRWLockExclusive(&captureLock);
    return result;
}

HRESULT WINAPI ObserveCopy(IDirect3DDevice9* device, IDirect3DSurface9* source, const RECT* sourceRect,
    IDirect3DSurface9* destination, const RECT* destinationRect, D3DTEXTUREFILTERTYPE filter)
{
    const HRESULT result = original.StretchRect(device, source, sourceRect, destination, destinationRect, filter);
    if (SUCCEEDED(result) && BeginObservation(device)) {
        RecordSurface(EventKind::CopySource, source);
        RecordSurface(EventKind::CopyDestination, destination);
        ReleaseSRWLockExclusive(&captureLock);
    }
    return result;
}

void StartCapture(IDirect3DDevice9* device, const char* source)
{
    eventCount = 0;
    droppedEvents = 0;
    ++captureId;
    capturedDevice = device;
    capturing.store(true, std::memory_order_relaxed);
    Log("status stage=capture-start id=%u source=%s", captureId, source);

    IDirect3DSurface9* surface;
    if (SUCCEEDED(IDirect3DDevice9_GetBackBuffer(device, 0, 0, D3DBACKBUFFER_TYPE_MONO, &surface))) {
        RecordSurface(EventKind::BackBuffer, surface);
        IDirect3DSurface9_Release(surface);
    }
    if (SUCCEEDED(IDirect3DDevice9_GetRenderTarget(device, 0, &surface))) {
        RecordSurface(EventKind::RenderTarget, surface);
        IDirect3DSurface9_Release(surface);
    }
    if (SUCCEEDED(IDirect3DDevice9_GetDepthStencilSurface(device, &surface))) {
        RecordSurface(EventKind::DepthStencil, surface);
        IDirect3DSurface9_Release(surface);
    }
}

void FinishCapture(const char* boundary)
{
    capturing.store(false, std::memory_order_relaxed);
    capturedDevice = nullptr;
    Log("capture-begin id=%u boundary=%s", captureId, boundary);
    for (unsigned i = 0; i < eventCount; ++i) {
        const Event& event = events[i];
        Log("event index=%u kind=%s slot=%u resource=%p width=%u height=%u format=0x%08X usage=0x%08X multisample=%u",
            i, EventName(event.kind), event.slot, const_cast<void*>(event.resource), event.desc.Width, event.desc.Height,
            unsigned(event.desc.Format), unsigned(event.desc.Usage), unsigned(event.desc.MultiSampleType));
    }
    Log("capture-end id=%u events=%u dropped=%u", captureId, eventCount, droppedEvents);
}

bool PollCaptureRequest()
{
    const ULONGLONG now = GetTickCount64();
    if (now < nextRequestCheck) return false;
    nextRequestCheck = now + 250;

    const DWORD attributes = GetFileAttributesW(captureRequestPath);
    const bool exists = attributes != INVALID_FILE_ATTRIBUTES && !(attributes & FILE_ATTRIBUTE_DIRECTORY);
    if (exists && !requestSeen) Log("status stage=capture-request source=file");
    requestSeen = exists;
    return exists;
}

void FrameBoundary(IDirect3DDevice9* device, bool present)
{
    if (!TryAcquireSRWLockExclusive(&captureLock)) return;
    if (present && !presentObserved) {
        Log("status stage=present");
        presentObserved = true;
    }
    // Give the standard Present path priority. Some D3D9 clients present directly via their swap chain.
    if (!present && (presentObserved || ++endSceneCount < 30)) {
        ReleaseSRWLockExclusive(&captureLock);
        return;
    }
    if (!present && endSceneCount == 30) Log("status stage=endscene-fallback");

    const bool keyDown = (GetAsyncKeyState(VK_F8) & 0x8000) && (GetAsyncKeyState(VK_CONTROL) & 0x8000) &&
        (GetAsyncKeyState(VK_SHIFT) & 0x8000);
    if (capturedDevice) {
        FinishCapture(capturedDevice == device ? (present ? "present" : "endscene") : "device-changed");
    }
    const bool keyPressed = keyDown && !keyWasDown;
    const bool fileRequested = PollCaptureRequest();
    if (keyPressed || fileRequested) {
        DWORD foregroundProcess = 0;
        GetWindowThreadProcessId(GetForegroundWindow(), &foregroundProcess);
        if (foregroundProcess == GetCurrentProcessId()) {
            if (fileRequested && DeleteFileW(captureRequestPath)) {
                requestSeen = false;
                StartCapture(device, "file");
            } else if (keyPressed) {
                StartCapture(device, "hotkey");
            }
        } else if (keyPressed) {
            Log("status stage=hotkey-ignored reason=game-not-foreground");
        }
    }
    keyWasDown = keyDown;
    ReleaseSRWLockExclusive(&captureLock);
}

HRESULT WINAPI ObservePresent(IDirect3DDevice9* device, const RECT* source, const RECT* destination,
    HWND window, const RGNDATA* dirtyRegion)
{
    FrameBoundary(device, true);
    return original.Present(device, source, destination, window, dirtyRegion);
}

HRESULT WINAPI ObserveEndScene(IDirect3DDevice9* device)
{
    FrameBoundary(device, false);
    return original.EndScene(device);
}

template <typename Method>
bool InstallHook(Method& slot, Method expected, Method hook)
{
    DWORD protection;
    if (!VirtualProtect(&slot, sizeof(slot), PAGE_READWRITE, &protection)) return false;
    void* previous = InterlockedCompareExchangePointer(reinterpret_cast<void* volatile*>(&slot),
        reinterpret_cast<void*>(hook), reinterpret_cast<void*>(expected));
    DWORD ignored;
    VirtualProtect(&slot, sizeof(slot), protection, &ignored);
    return previous == reinterpret_cast<void*>(expected);
}

IDirect3DDevice9Vtbl* GetDeviceTable(HMODULE d3d9)
{
    auto createD3d = reinterpret_cast<IDirect3D9* (WINAPI*)(UINT)>(GetProcAddress(d3d9, "Direct3DCreate9"));
    if (!createD3d) return nullptr;
    IDirect3D9* d3d = createD3d(D3D_SDK_VERSION);
    if (!d3d) return nullptr;

    // DXVK shares the COM table between devices. A hidden device finds it even if FEAR has already created its device.
    HWND window = CreateWindowExW(0, L"STATIC", L"FEAR Render Diagnostics", WS_POPUP,
        0, 0, 64, 64, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
    if (!window) {
        IDirect3D9_Release(d3d);
        return nullptr;
    }
    D3DPRESENT_PARAMETERS params{};
    params.BackBufferWidth = 64;
    params.BackBufferHeight = 64;
    params.SwapEffect = D3DSWAPEFFECT_DISCARD;
    params.Windowed = TRUE;
    params.hDeviceWindow = window;
    params.PresentationInterval = D3DPRESENT_INTERVAL_IMMEDIATE;
    IDirect3DDevice9* device = nullptr;
    HRESULT result = IDirect3D9_CreateDevice(d3d, D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, window,
        D3DCREATE_HARDWARE_VERTEXPROCESSING | D3DCREATE_FPU_PRESERVE, &params, &device);
    IDirect3DDevice9Vtbl* table = nullptr;
    if (SUCCEEDED(result) && device) {
        table = device->lpVtbl;
        IDirect3DDevice9_Release(device);
    }
    DestroyWindow(window);
    IDirect3D9_Release(d3d);
    if (!table) Log("error stage=create-probe hresult=0x%08X", unsigned(result));
    return table;
}

bool SiblingPath(HMODULE module, const wchar_t* name, wchar_t (&path)[MAX_PATH])
{
    const DWORD length = GetModuleFileNameW(module, path, MAX_PATH);
    if (!length || length >= MAX_PATH) return false;
    wchar_t* separator = std::wcsrchr(path, L'\\');
    if (!separator || size_t(separator - path + 1) + std::wcslen(name) >= MAX_PATH) return false;
    std::wcscpy(separator + 1, name);
    return true;
}

DWORD WINAPI Initialize(void* self)
{
    wchar_t path[MAX_PATH];
    const DWORD length = GetModuleFileNameW(nullptr, path, MAX_PATH);
    if (!length || length >= MAX_PATH) return 0;
    const wchar_t* separator = std::wcsrchr(path, L'\\');
    if (!separator || _wcsicmp(separator + 1, L"FEAR.exe") != 0) return 0;

    const auto module = static_cast<HMODULE>(self);
    if (!SiblingPath(module, CaptureRequestName, captureRequestPath) || !SiblingPath(module, LogName, path)) return 0;
    logFile = CreateFileW(path, GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
        CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (logFile == INVALID_HANDLE_VALUE) return 0;
    Log("status stage=loaded schema=1 hotkey=Ctrl+Shift+F8 request_file=FEAR.RenderDiagnostics.request");

    if (!SiblingPath(nullptr, L"d3d9.dll", path)) return 0;
    HMODULE d3d9 = nullptr;
    for (unsigned retry = 0; retry < 200 && !d3d9; ++retry) {
        if (!GetModuleHandleExW(0, path, &d3d9)) Sleep(50);
    }
    if (!d3d9) {
        Log("error stage=find-d3d9 expected=game-local-d3d9.dll");
        return 0;
    }

    IDirect3DDevice9Vtbl* table = GetDeviceTable(d3d9);
    if (!table) {
        FreeLibrary(d3d9);
        return 0;
    }
    HMODULE pinned;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
        reinterpret_cast<LPCWSTR>(&Initialize), &pinned)) {
        Log("error stage=pin-plugin");
        FreeLibrary(d3d9);
        return 0;
    }

    AcquireSRWLockExclusive(&captureLock);
    original = *table;
    const bool rt = InstallHook(table->SetRenderTarget, original.SetRenderTarget, ObserveRenderTarget);
    const bool depth = InstallHook(table->SetDepthStencilSurface, original.SetDepthStencilSurface, ObserveDepthStencil);
    const bool texture = InstallHook(table->SetTexture, original.SetTexture, ObserveTexture);
    const bool copy = InstallHook(table->StretchRect, original.StretchRect, ObserveCopy);
    const bool end = InstallHook(table->EndScene, original.EndScene, ObserveEndScene);
    const bool present = InstallHook(table->Present, original.Present, ObservePresent);
    Log("status stage=hooks render_target=%d depth=%d texture=%d copy=%d present=%d endscene=%d",
        rt, depth, texture, copy, present, end);
    ReleaseSRWLockExclusive(&captureLock);
    return 0;
}

} // namespace

BOOL WINAPI DllMain(HINSTANCE instance, DWORD reason, void*)
{
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(instance);
        HANDLE worker = CreateThread(nullptr, 0, Initialize, instance, 0, nullptr);
        if (!worker) return FALSE;
        CloseHandle(worker);
    }
    return TRUE;
}
