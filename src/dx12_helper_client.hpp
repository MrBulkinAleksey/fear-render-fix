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

        wchar_t baseName[96]{};
        std::swprintf(baseName, 96, L"Local\\DX12RenderHelper_%lu_%u", pid, id);
        wchar_t mapName[128]{}, reqName[128]{}, resName[128]{};
        std::swprintf(mapName, 128, L"%s%s", baseName, Protocol::MappingSuffix);
        std::swprintf(reqName, 128, L"%s%s", baseName, Protocol::RequestSuffix);
        std::swprintf(resName, 128, L"%s%s", baseName, Protocol::ResponseSuffix);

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
        serial_ = 0;

        request_ = CreateEventW(nullptr, FALSE, FALSE, reqName);
        response_ = CreateEventW(nullptr, FALSE, FALSE, resName);
        if (!request_ || !response_) return Fail("create-events");

        wchar_t cmdLine[1024]{};
        std::swprintf(cmdLine, 1024, L"\"%s\" %s %s", executable, Protocol::ArgumentName, baseName);

        STARTUPINFOW si{};
        si.cb = sizeof(si);
        PROCESS_INFORMATION pi{};
        if (!CreateProcessW(executable, cmdLine, nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, pluginsDir, &si, &pi)) {
            return Fail("create-process");
        }
        CloseHandle(pi.hThread);
        process_ = pi.hProcess;

        // Helper answers the implicit startup request with ResponseSerial == 0 and ResponseStatus == Ok/Failed.
        const ULONGLONG deadline = GetTickCount64() + timeoutMs;
        for (;;) {
            const auto st = shared->ResponseStatus;
            if (st == Protocol::Status::Ok) return true;
            if (st == Protocol::Status::Failed) { Stop(); return Fail("helper-start-failed"); }
            const ULONGLONG now = GetTickCount64();
            if (now >= deadline) { Stop(); return Fail("helper-start-timeout"); }
            const HANDLE waits[2] = { response_, process_ };
            const DWORD w = WaitForMultipleObjects(2, waits, FALSE, static_cast<DWORD>(deadline - now));
            if (w == WAIT_OBJECT_0 + 1) { Stop(); return Fail("helper-exited-early"); }
            if (w == WAIT_FAILED) { Stop(); return Fail("wait-start"); }
        }
    }

    bool Post(Protocol::Command cmd)
    {
        if (!shared || !process_) return Fail("not-started");
        shared->PublishRequest(cmd, ++serial_);
        return SetEvent(request_) != 0 || Fail("set-request");
    }

    bool Collect(DWORD timeoutMs = 10000)
    {
        if (!shared || !process_) return Fail("not-started");
        const ULONGLONG deadline = GetTickCount64() + timeoutMs;
        for (;;) {
            const auto st = shared->ResponseFor(serial_);
            if (st == Protocol::Status::Ok) return true;
            if (st == Protocol::Status::Failed) return Fail("helper-failed");
            const ULONGLONG now = GetTickCount64();
            if (now >= deadline) return Fail("helper-timeout");
            const HANDLE waits[2] = { response_, process_ };
            const DWORD w = WaitForMultipleObjects(2, waits, FALSE, static_cast<DWORD>(deadline - now));
            if (w == WAIT_OBJECT_0 + 1) return Fail("helper-exited");
            if (w == WAIT_FAILED) return Fail("wait-helper");
        }
    }

    bool Call(Protocol::Command cmd, DWORD timeoutMs = 10000)
    {
        return Post(cmd) && Collect(timeoutMs);
    }

    HANDLE ProcessHandle() const { return process_; }

    const char* Message() const
    {
        return shared ? shared->Message : "";
    }

    void Stop()
    {
        if (process_ && shared) {
            shared->PublishRequest(Protocol::Command::Shutdown, ++serial_);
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
        serial_ = 0;
    }

private:
    HANDLE mapping_ = nullptr;
    HANDLE request_ = nullptr;
    HANDLE response_ = nullptr;
    HANDLE process_ = nullptr;
    std::uint32_t serial_ = 0;

    bool Fail(const char* step)
    {
        failure = step;
        error = GetLastError();
        return false;
    }
};

} // namespace dx12_helper
