#pragma once

#include <Windows.h>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace dwvr {

inline constexpr std::uint32_t kKatanaDlssRightSlot = 6;

struct KatanaDlssStats {
    std::uint64_t leftEvaluations{};
    std::uint64_t rightEvaluations{};
    bool frameGenForcedOff{};
    bool multiViewportActive{};
};

// Pure-logic state machine helpers exposed for unit testing as well as runtime hooks.
struct KatanaDlssAdapterState {
    std::uintptr_t adapter{};
    alignas(8) std::array<std::byte, 40> rightViewport{};
    std::array<std::uintptr_t, 3> savedPlanes{};  // output (+0x08), depth (+0x10), depthCopy (+0x1b0)
    std::uint32_t activeSlot{};                   // 0 = left planes on adapter, 6 = right planes on adapter
    bool rightViewportInitialized{};
    bool rightViewportUsed{};
    bool pendingRightReset{};
};

inline void InitializeKatanaDlssRightViewport(KatanaDlssAdapterState& state,
                                              const std::array<std::byte, 40>& stockViewport) noexcept {
    if (state.rightViewportInitialized) {
        return;
    }
    state.rightViewport = stockViewport;
    constexpr std::uint32_t kRightViewportId = 1;
    std::memcpy(state.rightViewport.data() + 0x20, &kRightViewportId, sizeof(kRightViewportId));
    state.rightViewportInitialized = true;
}

// Swaps adapter plane pointers with state.savedPlanes whenever targetSlot differs from activeSlot.
// Returns true if a swap occurred.
inline bool SyncKatanaDlssPlaneBank(KatanaDlssAdapterState& state, std::uint32_t targetSlot,
                                    std::array<std::uintptr_t, 3>& adapterPlanes) noexcept {
    const std::uint32_t normalized = targetSlot == kKatanaDlssRightSlot ? kKatanaDlssRightSlot : 0u;
    if (state.activeSlot == normalized) {
        return false;
    }
    const auto previous = adapterPlanes;
    adapterPlanes = state.savedPlanes;
    state.savedPlanes = previous;
    state.activeSlot = normalized;
    return true;
}

// Propagates a left-eye camera-cut reset flag to the paired right-eye ViewSetting call.
inline bool PropagateKatanaDlssResetFlag(KatanaDlssAdapterState& state, std::uint32_t slot,
                                         bool nativeReset) noexcept {
    if (slot == 0) {
        if (nativeReset) {
            state.pendingRightReset = true;
        }
        return nativeReset;
    }
    if (slot == kKatanaDlssRightSlot && state.pendingRightReset) {
        state.pendingRightReset = false;
        return true;
    }
    return nativeReset;
}

bool InstallKatanaDlssStereo(HMODULE game) noexcept;
KatanaDlssStats GetKatanaDlssStats() noexcept;

}  // namespace dwvr
