#pragma once

#include <cstdint>
#include <cwchar>

namespace fsr_live {

class Handle {
    HANDLE value_;

public:
    explicit Handle(HANDLE value = nullptr) : value_(value) {}
    Handle(const Handle&) = delete;
    Handle& operator=(const Handle&) = delete;
    ~Handle() { if (*this) CloseHandle(value_); }
    explicit operator bool() const { return value_ && value_ != INVALID_HANDLE_VALUE; }
    HANDLE Get() const { return value_; }
};

inline const char* RunHelper(const wchar_t* executable, const wchar_t* output, HANDLE mapping, HANDLE log,
    DWORD& error, DWORD& exitCode)
{
    const HANDLE self = GetCurrentProcess();
    HANDLE inheritedMapping = nullptr;
    if (!DuplicateHandle(self, mapping, self, &inheritedMapping, FILE_MAP_READ, TRUE, 0)) {
        error = GetLastError();
        return "inherit-mapping";
    }
    const Handle childMapping(inheritedMapping);
    HANDLE inheritedLog = nullptr;
    if (!DuplicateHandle(self, log, self, &inheritedLog, 0, TRUE, DUPLICATE_SAME_ACCESS)) {
        error = GetLastError();
        return "redirect-log";
    }
    const Handle childLog(inheritedLog);
    SECURITY_ATTRIBUTES inherit{sizeof(inherit), nullptr, TRUE};
    const Handle input(CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &inherit,
        OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
    if (!input) {
        error = GetLastError();
        return "open-null-input";
    }

    wchar_t command[MAX_PATH * 2 + 64];
    const int length = std::swprintf(command, sizeof(command) / sizeof(command[0]), L"\"%ls\" --live-input %llu \"%ls\"",
        executable, static_cast<unsigned long long>(reinterpret_cast<std::uintptr_t>(childMapping.Get())), output);
    if (length < 0 || size_t(length) >= sizeof(command) / sizeof(command[0])) return "format-command";

    SIZE_T bytes = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &bytes);
    auto* attributes = static_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(HeapAlloc(GetProcessHeap(), 0, bytes));
    if (!attributes) return "allocate-launch-attributes";
    if (!InitializeProcThreadAttributeList(attributes, 1, 0, &bytes)) {
        error = GetLastError();
        HeapFree(GetProcessHeap(), 0, attributes);
        return "initialize-launch-attributes";
    }

    HANDLE handles[] = {childMapping.Get(), childLog.Get(), input.Get()};
    STARTUPINFOEXW startup{};
    startup.StartupInfo.cb = sizeof(startup);
    startup.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    startup.StartupInfo.hStdInput = input.Get();
    startup.StartupInfo.hStdOutput = childLog.Get();
    startup.StartupInfo.hStdError = childLog.Get();
    startup.lpAttributeList = attributes;
    PROCESS_INFORMATION process{};
    const bool prepared = UpdateProcThreadAttribute(attributes, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
        handles, sizeof(handles), nullptr, nullptr);
    const bool started = prepared && CreateProcessW(executable, command, nullptr, nullptr, TRUE,
        EXTENDED_STARTUPINFO_PRESENT | CREATE_NO_WINDOW, nullptr, nullptr, &startup.StartupInfo, &process);
    if (!started) error = GetLastError();
    DeleteProcThreadAttributeList(attributes);
    HeapFree(GetProcessHeap(), 0, attributes);
    if (!started) return prepared ? "start-helper" : "set-inherited-handles";

    const Handle child(process.hProcess);
    CloseHandle(process.hThread);
    const DWORD result = WaitForSingleObject(child.Get(), 130000);
    if (result != WAIT_OBJECT_0) {
        error = result == WAIT_FAILED ? GetLastError() : ERROR_TIMEOUT;
        TerminateProcess(child.Get(), 1);
        return "wait-for-helper";
    }
    if (!GetExitCodeProcess(child.Get(), &exitCode)) {
        error = GetLastError();
        return "read-helper-exit";
    }
    return exitCode == 0 ? nullptr : "helper-exit";
}

} // namespace fsr_live
