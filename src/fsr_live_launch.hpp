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
    HANDLE Release()
    {
        const HANDLE value = value_;
        value_ = nullptr;
        return value;
    }
};

// An inheritable duplicate of a handle of this process, for one child
inline HANDLE Inheritable(HANDLE source, DWORD access, DWORD options)
{
    HANDLE copy = nullptr;
    const HANDLE self = GetCurrentProcess();
    return DuplicateHandle(self, source, self, &copy, access, TRUE, options) ? copy : nullptr;
}

// Starts executable with "arguments" after its quoted path. The child inherits only the given handles, which must be
// inheritable; its standard output and error go to log and its input reads NUL. Returns the process handle, or null
// with error set and the failing step in failure.
inline HANDLE StartProcess(const wchar_t* executable, const wchar_t* arguments, HANDLE log, const HANDLE* inherited,
    unsigned inheritedCount, DWORD& error, const char*& failure)
{
    const Handle childLog(Inheritable(log, 0, DUPLICATE_SAME_ACCESS));
    if (!childLog) {
        error = GetLastError();
        failure = "redirect-log";
        return nullptr;
    }
    SECURITY_ATTRIBUTES inherit{sizeof(inherit), nullptr, TRUE};
    const Handle input(CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &inherit,
        OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
    if (!input) {
        error = GetLastError();
        failure = "open-null-input";
        return nullptr;
    }

    wchar_t command[MAX_PATH * 2 + 160];
    const int length = std::swprintf(command, sizeof(command) / sizeof(command[0]), L"\"%ls\" %ls", executable, arguments);
    if (length < 0 || size_t(length) >= sizeof(command) / sizeof(command[0])) {
        error = 0;
        failure = "format-command";
        return nullptr;
    }

    HANDLE handles[8];
    if (inheritedCount + 2 > sizeof(handles) / sizeof(handles[0])) {
        error = 0;
        failure = "too-many-handles";
        return nullptr;
    }
    for (unsigned i = 0; i < inheritedCount; ++i) handles[i] = inherited[i];
    handles[inheritedCount] = childLog.Get();
    handles[inheritedCount + 1] = input.Get();

    SIZE_T bytes = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &bytes);
    auto* attributes = static_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(HeapAlloc(GetProcessHeap(), 0, bytes));
    if (!attributes) {
        error = ERROR_OUTOFMEMORY;
        failure = "allocate-launch-attributes";
        return nullptr;
    }
    if (!InitializeProcThreadAttributeList(attributes, 1, 0, &bytes)) {
        error = GetLastError();
        HeapFree(GetProcessHeap(), 0, attributes);
        failure = "initialize-launch-attributes";
        return nullptr;
    }

    STARTUPINFOEXW startup{};
    startup.StartupInfo.cb = sizeof(startup);
    startup.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    startup.StartupInfo.hStdInput = input.Get();
    startup.StartupInfo.hStdOutput = childLog.Get();
    startup.StartupInfo.hStdError = childLog.Get();
    startup.lpAttributeList = attributes;
    PROCESS_INFORMATION process{};
    const bool prepared = UpdateProcThreadAttribute(attributes, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
        handles, (inheritedCount + 2) * sizeof(HANDLE), nullptr, nullptr);
    const bool started = prepared && CreateProcessW(executable, command, nullptr, nullptr, TRUE,
        EXTENDED_STARTUPINFO_PRESENT | CREATE_NO_WINDOW, nullptr, nullptr, &startup.StartupInfo, &process);
    if (!started) error = GetLastError();
    DeleteProcThreadAttributeList(attributes);
    HeapFree(GetProcessHeap(), 0, attributes);
    if (!started) {
        failure = prepared ? "start-helper" : "set-inherited-handles";
        return nullptr;
    }
    CloseHandle(process.hThread);
    return process.hProcess;
}

inline unsigned long long HandleArgument(HANDLE handle)
{
    return static_cast<unsigned long long>(reinterpret_cast<std::uintptr_t>(handle));
}

// The one-off replay of two frames: waits for the helper to finish
inline const char* RunHelper(const wchar_t* executable, const wchar_t* output, HANDLE mapping, HANDLE log,
    DWORD& error, DWORD& exitCode)
{
    const Handle childMapping(Inheritable(mapping, FILE_MAP_READ, 0));
    if (!childMapping) {
        error = GetLastError();
        return "inherit-mapping";
    }
    wchar_t arguments[MAX_PATH + 64];
    const int length = std::swprintf(arguments, sizeof(arguments) / sizeof(arguments[0]), L"--live-input %llu \"%ls\"",
        HandleArgument(childMapping.Get()), output);
    if (length < 0 || size_t(length) >= sizeof(arguments) / sizeof(arguments[0])) return "format-command";

    const char* failure = nullptr;
    const HANDLE inherited[] = {childMapping.Get()};
    const Handle child(StartProcess(executable, arguments, log, inherited, 1, error, failure));
    if (!child) return failure;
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
