#pragma once

// The game's end of FEAR.FsrReplay.exe --serve: the shared request block, two events and the helper process.

#include <cstdint>
#include <cstring>
#include <cwchar>

#include "fsr_link.hpp"
#include "fsr_live_launch.hpp"

namespace fsr_client {

class Helper {
public:
    fsr_link::Shared* shared = nullptr;
    const char* failure = nullptr;
    DWORD error = 0;

    ~Helper() { Stop(); }

    // Starts the helper and waits until it has made its device on the game's adapter and loaded FSR
    // scene: the ray-traced scene's mapping (rt_link.hpp), handed to the helper as a fifth handle, or nullptr
    bool Start(const wchar_t* executable, HANDLE log, LUID adapter, DWORD timeoutMs, HANDLE scene = nullptr)
    {
        Stop();
        mapping_ = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, sizeof(fsr_link::Shared), nullptr);
        if (!mapping_) return Fail("create-mapping");
        shared = static_cast<fsr_link::Shared*>(MapViewOfFile(mapping_, FILE_MAP_WRITE, 0, 0, sizeof(fsr_link::Shared)));
        if (!shared) return Fail("map-shared");
        std::memset(shared, 0, sizeof(*shared));
        shared->magic = fsr_link::Magic;
        shared->version = fsr_link::Version;
        shared->gameProcessId = GetCurrentProcessId();
        shared->adapterLuidLow = adapter.LowPart;
        shared->adapterLuidHigh = adapter.HighPart;
        // The first request: the helper answers it once it is ready
        shared->command = fsr_link::Command::None;
        shared->requestSerial = serial_ = 1;

        request_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        response_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (!request_ || !response_) return Fail("create-events");

        const fsr_live::Handle childMapping(fsr_live::Inheritable(mapping_, FILE_MAP_READ | FILE_MAP_WRITE, 0));
        const fsr_live::Handle childRequest(fsr_live::Inheritable(request_, SYNCHRONIZE, 0));
        const fsr_live::Handle childResponse(fsr_live::Inheritable(response_, EVENT_MODIFY_STATE, 0));
        const fsr_live::Handle childGame(fsr_live::Inheritable(GetCurrentProcess(), PROCESS_DUP_HANDLE | SYNCHRONIZE, 0));
        if (!childMapping || !childRequest || !childResponse || !childGame) return Fail("inherit-handles");
        const fsr_live::Handle childScene(scene ? fsr_live::Inheritable(scene, FILE_MAP_READ | FILE_MAP_WRITE, 0) : nullptr);
        if (scene && !childScene) return Fail("inherit-scene");

        wchar_t arguments[200];
        int length = std::swprintf(arguments, sizeof(arguments) / sizeof(arguments[0]), L"--serve %llu %llu %llu %llu",
            fsr_live::HandleArgument(childMapping.Get()), fsr_live::HandleArgument(childRequest.Get()),
            fsr_live::HandleArgument(childResponse.Get()), fsr_live::HandleArgument(childGame.Get()));
        if (length > 0 && scene)
            length += std::swprintf(arguments + length, sizeof(arguments) / sizeof(arguments[0]) - length, L" %llu",
                fsr_live::HandleArgument(childScene.Get()));
        if (length < 0 || size_t(length) >= sizeof(arguments) / sizeof(arguments[0])) return Fail("format-arguments");
        const HANDLE inherited[] = {childMapping.Get(), childRequest.Get(), childResponse.Get(), childGame.Get(), childScene.Get()};
        const char* launchFailure = nullptr;
        process_ = fsr_live::StartProcess(executable, arguments, log, inherited, scene ? 5 : 4, error, launchFailure);
        if (!process_) {
            failure = launchFailure;
            return false;
        }
        posted_ = true;
        return Collect(timeoutMs);
    }

    // Sends a request and waits for its answer
    bool Call(fsr_link::Command command, DWORD timeoutMs)
    {
        return Post(command) && Collect(timeoutMs);
    }

    // Sends a request; the answer to the one before must have been collected
    bool Post(fsr_link::Command command)
    {
        if (!shared || posted_) return Fail("post-out-of-order");
        shared->command = command;
        MemoryBarrier();
        shared->requestSerial = ++serial_;
        posted_ = true;
        return SetEvent(request_) || Fail("set-request");
    }

    bool Posted() const { return posted_; }
    HANDLE ProcessHandle() const { return process_; }

    // Waits for the answer to the posted request; false if it failed, the helper exited or the wait timed out
    bool Collect(DWORD timeoutMs)
    {
        if (!posted_) return true;
        const ULONGLONG deadline = GetTickCount64() + timeoutMs;
        for (;;) {
            MemoryBarrier();
            if (shared->responseSerial == serial_) {
                posted_ = false;
                return shared->status == fsr_link::Status::Ok || Fail("helper-failed");
            }
            const ULONGLONG now = GetTickCount64();
            if (now >= deadline) return Fail("helper-timeout");
            const HANDLE handles[] = {response_, process_};
            const DWORD wait = WaitForMultipleObjects(2, handles, FALSE, static_cast<DWORD>(deadline - now));
            if (wait == WAIT_OBJECT_0 + 1) return Fail("helper-exited");
            if (wait == WAIT_FAILED) return Fail("wait-helper");
        }
    }

    // The helper's last message, always terminated
    const char* Message()
    {
        if (!shared) return "";
        shared->message[sizeof(shared->message) - 1] = '\0';
        return shared->message;
    }

    void Stop()
    {
        if (process_ && shared && !posted_) {
            shared->command = fsr_link::Command::Shutdown;
            MemoryBarrier();
            shared->requestSerial = ++serial_;
            SetEvent(request_);
            if (WaitForSingleObject(process_, 2000) != WAIT_OBJECT_0) TerminateProcess(process_, 1);
        } else if (process_) {
            TerminateProcess(process_, 1);
        }
        for (auto* handle : {&process_, &request_, &response_}) {
            if (*handle) CloseHandle(*handle);
            *handle = nullptr;
        }
        if (shared) UnmapViewOfFile(shared);
        shared = nullptr;
        if (mapping_) CloseHandle(mapping_);
        mapping_ = nullptr;
        posted_ = false;
    }

private:
    HANDLE mapping_ = nullptr;
    HANDLE request_ = nullptr;
    HANDLE response_ = nullptr;
    HANDLE process_ = nullptr;
    std::uint32_t serial_ = 0;
    bool posted_ = false;

    bool Fail(const char* step)
    {
        failure = step;
        error = GetLastError();
        return false;
    }
};

} // namespace fsr_client
