#include "game_build.hpp"

#include "log.hpp"

#include <array>
#include <atomic>
#include <cwchar>

namespace dwvr {
namespace {

std::atomic<bool> loggedVersionCheckDisabled{};

}  // namespace

HMODULE GetSupportedGame() noexcept {
    HMODULE game = GetModuleHandleW(nullptr);
    if (game == nullptr) {
        return nullptr;
    }
    std::array<wchar_t, 32768> path{};
    const DWORD length = GetModuleFileNameW(game, path.data(), static_cast<DWORD>(path.size()));
    if (length == 0 || length >= path.size()) {
        return nullptr;
    }
    const auto* slash = std::wcsrchr(path.data(), L'\\');
    if (slash == nullptr || _wcsicmp(slash + 1, L"DWORIGINS.exe") != 0) {
        return nullptr;
    }

    // Game build size/SHA-256 gating is disabled so minor patches do not block
    // startup; each runtime hook installer still verifies its exact instruction
    // byte signatures before patching.
    if (!loggedVersionCheckDisabled.exchange(true, std::memory_order_relaxed)) {
        Log("DWOriginsVR: game version/hash gate disabled; relying on runtime byte-signature verification.");
    }
    return game;
}

}  // namespace dwvr
