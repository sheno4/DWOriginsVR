#include "game_build.hpp"

#include "log.hpp"

#include <bcrypt.h>
#include <array>
#include <cwchar>

namespace dwvr {
namespace {

constexpr DWORD gameSize = 66051064;
constexpr std::array<UCHAR, 32> gameHash{
    0x5b, 0x85, 0x99, 0x85, 0x41, 0x43, 0xef, 0x74,
    0x83, 0xb2, 0x72, 0xdf, 0xa2, 0x8f, 0x7c, 0xae,
    0x61, 0x6a, 0xdd, 0x6b, 0x2a, 0x8c, 0x31, 0x55,
    0x0c, 0x8a, 0x0c, 0x8e, 0xb1, 0xbd, 0x63, 0xd9,
};

bool HasSupportedHash(HANDLE file) noexcept {
    LARGE_INTEGER length{};
    if (!GetFileSizeEx(file, &length) || length.QuadPart != gameSize) {
        return false;
    }

    HANDLE mapping = CreateFileMappingW(file, nullptr, PAGE_READONLY, 0, 0, nullptr);
    if (mapping == nullptr) {
        return false;
    }
    auto* bytes = static_cast<UCHAR*>(MapViewOfFile(mapping, FILE_MAP_READ, 0, 0, gameSize));
    CloseHandle(mapping);
    if (bytes == nullptr) {
        return false;
    }

    std::array<UCHAR, 32> hash{};
    BCRYPT_ALG_HANDLE algorithm{};
    NTSTATUS status = BCryptOpenAlgorithmProvider(&algorithm, BCRYPT_SHA256_ALGORITHM, nullptr, 0);
    if (status >= 0) {
        status = BCryptHash(algorithm, nullptr, 0, bytes, gameSize, hash.data(),
                            static_cast<ULONG>(hash.size()));
        BCryptCloseAlgorithmProvider(algorithm, 0);
    }
    UnmapViewOfFile(bytes);
    return status >= 0 && hash == gameHash;
}

}

HMODULE GetSupportedGame() noexcept {
    HMODULE game = GetModuleHandleW(nullptr);
    std::array<wchar_t, 32768> path{};
    const DWORD length = GetModuleFileNameW(game, path.data(), static_cast<DWORD>(path.size()));
    if (length == 0 || length >= path.size()) {
        return nullptr;
    }
    const auto* slash = std::wcsrchr(path.data(), L'\\');
    if (slash == nullptr || _wcsicmp(slash + 1, L"DWORIGINS.exe") != 0) {
        return nullptr;
    }

    HANDLE file = CreateFileW(path.data(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                              FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        Log("Unable to read DWORIGINS.exe for the build check.");
        return nullptr;
    }
    const bool match = HasSupportedHash(file);
    CloseHandle(file);
    if (!match) {
        Log("Unsupported DWORIGINS.exe. Expected Steam build 21711288 (1.0.1.2).");
        return nullptr;
    }
    return game;
}

}
