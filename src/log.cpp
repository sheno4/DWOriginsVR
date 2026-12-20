#include "log.hpp"

#include <Windows.h>
#include <array>
#include <atomic>
#include <cstdio>
#include <cwchar>

namespace dwvr {
namespace {

constexpr std::size_t kMaxSessionLogBytes = 8u * 1024u * 1024u;
std::atomic<std::size_t> writtenSessionBytes{};
std::atomic<bool> loggedCapNotice{};

struct LogPaths {
    std::array<wchar_t, 32768> current{};
    std::array<wchar_t, 32768> previous{};
};

LogPaths InitializeLogSession() noexcept {
    LogPaths paths{};
    HMODULE module{};
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            reinterpret_cast<LPCWSTR>(&Log), &module)) {
        return paths;
    }

    std::array<wchar_t, 32768> dir{};
    const DWORD length = GetModuleFileNameW(module, dir.data(), static_cast<DWORD>(dir.size()));
    const auto* slash = std::wcsrchr(dir.data(), L'\\');
    if (length == 0 || length >= dir.size() || slash == nullptr) {
        return paths;
    }
    const auto prefixLen = static_cast<std::size_t>(slash + 1 - dir.data());
    constexpr wchar_t kCurrentName[] = L"DWOriginsVR.log";
    constexpr wchar_t kPreviousName[] = L"DWOriginsVR.prev.log";
    if (dir.size() - prefixLen < std::size(kPreviousName)) {
        return paths;
    }
    std::wmemcpy(paths.current.data(), dir.data(), prefixLen);
    std::wmemcpy(paths.current.data() + prefixLen, kCurrentName, std::size(kCurrentName));
    std::wmemcpy(paths.previous.data(), dir.data(), prefixLen);
    std::wmemcpy(paths.previous.data() + prefixLen, kPreviousName, std::size(kPreviousName));

    // Keep at most one previous session log and start each launch with a clean file
    // so DWOriginsVR.log never grows without bound across runs.
    MoveFileExW(paths.current.data(), paths.previous.data(), MOVEFILE_REPLACE_EXISTING);
    HANDLE fresh = CreateFileW(paths.current.data(), GENERIC_WRITE,
                               FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                               nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (fresh != INVALID_HANDLE_VALUE) {
        CloseHandle(fresh);
    }
    return paths;
}

void AppendLogLine(const wchar_t* path, const char* message) noexcept {
    HANDLE file = CreateFileW(path, FILE_APPEND_DATA,
                              FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                              nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        return;
    }

    SYSTEMTIME now{};
    GetLocalTime(&now);
    char line[1024]{};
    const int size = sprintf_s(line, "[%02u:%02u:%02u] %.950s\r\n",
                               static_cast<unsigned>(now.wHour),
                               static_cast<unsigned>(now.wMinute),
                               static_cast<unsigned>(now.wSecond), message);
    if (size > 0) {
        DWORD written{};
        WriteFile(file, line, static_cast<DWORD>(size), &written, nullptr);
        writtenSessionBytes.fetch_add(written, std::memory_order_relaxed);
    }
    CloseHandle(file);
}

}  // namespace

void Log(const char* message) noexcept {
    OutputDebugStringA("DWOriginsVR: ");
    OutputDebugStringA(message);
    OutputDebugStringA("\n");

    static const LogPaths paths = InitializeLogSession();
    if (paths.current[0] == L'\0') {
        return;
    }
    if (writtenSessionBytes.load(std::memory_order_relaxed) >= kMaxSessionLogBytes) {
        if (!loggedCapNotice.exchange(true, std::memory_order_acq_rel)) {
            AppendLogLine(paths.current.data(),
                          "Log file reached the 8 MiB per-session limit; suppressing further file output.");
        }
        return;
    }
    AppendLogLine(paths.current.data(), message);
}

}  // namespace dwvr
