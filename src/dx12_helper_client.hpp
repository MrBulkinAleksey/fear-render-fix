#pragma once

// Client-side IPC bridge to the standalone universal x64 dx12-render-helper.exe
// (external/dx12-render-helper/include/upscaler_protocol.hpp).
// Provides DLSS, FSR 3.1/4, Frame Generation, DXR 1.1, NRD, and DLSSNR-AMD over
// shared memory + Win32 events + shared D3D12/DXVK handles.

#include <windows.h>
#include <cstdint>
#include <cstring>
#include <cwchar>

#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wunused-function"
#pragma clang diagnostic ignored "-Wmissing-field-initializers"
#endif
#include <upscaler_protocol.hpp>
#if defined(__clang__)
#pragma clang diagnostic pop
#endif

namespace dx12_helper {

namespace Protocol = UpscalerProtocol;

class Client {
public:
    Protocol::Shared* shared = nullptr;
    const char* failure = nullptr;
    DWORD error = 0;

    ~Client() { Stop(); }

    bool Start(const wchar_t* executable, const wchar_t* gameDir, const wchar_t* pluginsDir,
        const wchar_t* logPath, LUID adapter, DWORD timeoutMs = 15000)
    {
        Stop();
        const DWORD pid = GetCurrentProcessId();
        static std::uint32_t instanceCounter = 0;
        const std::uint32_t id = ++instanceCounter;

        wchar_t mapName[128]{}, reqName[128]{}, resName[128]{};
        std::swprintf(mapName, 128, L"Local\\DX12RenderHelper_Map_%lu_%u", pid, id);
        std::swprintf(reqName, 128, L"Local\\DX12RenderHelper_Req_%lu_%u", pid, id);
        std::swprintf(resName, 128, L"Local\\DX12RenderHelper_Res_%lu_%u", pid, id);

        mapping_ = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, sizeof(Protocol::Shared), mapName);
        if (!mapping_) return Fail("create-mapping");
        shared = static_cast<Protocol::Shared*>(MapViewOfFile(mapping_, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(Protocol::Shared)));
        if (!shared) return Fail("map-shared");
        std::memset(shared, 0, sizeof(*shared));
        shared->Version = Protocol::Version;
        shared->GameProcessId = pid;
        shared->AdapterLuidLow = adapter.LowPart;
        shared->AdapterLuidHigh = adapter.HighPart;
        if (gameDir) lstrcpynW(shared->GameDirectory, gameDir, Protocol::PathLength);
        if (pluginsDir) lstrcpynW(shared->PluginsDirectory, pluginsDir, Protocol::PathLength);
        if (logPath) lstrcpynW(shared->LogPath, logPath, Protocol::PathLength);

        request_ = CreateEventW(nullptr, FALSE, FALSE, reqName);
        response_ = CreateEventW(nullptr, FALSE, FALSE, resName);
        if (!request_ || !response_) return Fail("create-events");

        wchar_t cmdLine[1024]{};
        std::swprintf(cmdLine, 1024, L"\"%s\" \"%s\" \"%s\" \"%s\"", executable, mapName, reqName, resName);

        STARTUPINFOW si{};
        si.cb = sizeof(si);
        PROCESS_INFORMATION pi{};
        if (!CreateProcessW(executable, cmdLine, nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, pluginsDir, &si, &pi)) {
            return Fail("create-process");
        }
        CloseHandle(pi.hThread);
        process_ = pi.hProcess;

        const HANDLE waits[2] = { response_, process_ };
        const DWORD w = WaitForMultipleObjects(2, waits, FALSE, timeoutMs);
        if (w != WAIT_OBJECT_0) {
            Stop();
            return Fail(w == WAIT_OBJECT_0 + 1 ? "helper-exited-early" : "helper-start-timeout");
        }
        return true;
    }

    bool Call(Protocol::Command cmd, DWORD timeoutMs = 10000)
    {
        if (!shared || !process_) return Fail("not-started");
        shared->Cmd = cmd;
        MemoryBarrier();
        if (!SetEvent(request_)) return Fail("set-request");
        const HANDLE waits[2] = { response_, process_ };
        const DWORD w = WaitForMultipleObjects(2, waits, FALSE, timeoutMs);
        if (w != WAIT_OBJECT_0) return Fail(w == WAIT_OBJECT_0 + 1 ? "helper-exited" : "helper-timeout");
        MemoryBarrier();
        return shared->Status == Protocol::Status::Ok || Fail("helper-failed");
    }

    void Stop()
    {
        if (process_ && shared) {
            shared->Cmd = Protocol::Command::Shutdown;
            MemoryBarrier();
            SetEvent(request_);
            if (WaitForSingleObject(process_, 2000) != WAIT_OBJECT_0) TerminateProcess(process_, 1);
        } else if (process_) {
            TerminateProcess(process_, 1);
        }
        if (process_) { CloseHandle(process_); process_ = nullptr; }
        if (request_) { CloseHandle(request_); request_ = nullptr; }
        if (response_) { CloseHandle(response_); response_ = nullptr; }
        if (shared) { UnmapViewOfFile(shared); shared = nullptr; }
        if (mapping_) { CloseHandle(mapping_); mapping_ = nullptr; }
    }

private:
    HANDLE mapping_ = nullptr;
    HANDLE request_ = nullptr;
    HANDLE response_ = nullptr;
    HANDLE process_ = nullptr;

    bool Fail(const char* step)
    {
        failure = step;
        error = GetLastError();
        return false;
    }
};

} // namespace dx12_helper
