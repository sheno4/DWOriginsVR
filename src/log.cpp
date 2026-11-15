#include "log.hpp"

#include <Windows.h>
#include <array>
#include <cwchar>
#include <cstdio>

namespace dwvr {

void Log(const char* message) noexcept {
    OutputDebugStringA("DWOriginsVR: ");
    OutputDebugStringA(message);
    OutputDebugStringA("\n");

    static const auto path = [] {
        std::array<wchar_t, 32768> result{};
        HMODULE module{};
        if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                    GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                reinterpret_cast<LPCWSTR>(&Log), &module)) {
            return result;
        }

        const DWORD length = GetModuleFileNameW(module, result.data(),
                                                static_cast<DWORD>(result.size()));
        const auto* slash = std::wcsrchr(result.data(), L'\\');
        constexpr wchar_t name[] = L"DWOriginsVR.log";
        if (length == 0 || length >= result.size() || slash == nullptr ||
            result.size() - static_cast<size_t>(slash + 1 - result.data()) < std::size(name)) {
            result[0] = L'\0';
            return result;
        }
        std::wmemcpy(result.data() + (slash + 1 - result.data()), name, std::size(name));
        return result;
    }();

    if (path[0] == L'\0') {
        return;
    }
    HANDLE file = CreateFileW(path.data(), FILE_APPEND_DATA,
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
    }
    CloseHandle(file);
}

}
