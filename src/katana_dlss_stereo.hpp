#pragma once

#include <Windows.h>
#include <array>
#include <atomic>
#include <bit>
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
    std::uint64_t tokenCorrections{};
    std::uint64_t extentCorrections{};
    std::array<std::uint64_t, 2> resets{};
    std::uint64_t jitterReuses{};
};

// The recording thread publishes a pointer, not a copy. A slow worker owns
// its slot until Decode returns, even if other commands finish out of order.
class KatanaDlssPayloadSlots {
public:
    static constexpr std::size_t capacity = 64;
    std::size_t Claim() noexcept {
        auto used = used_.load(std::memory_order_relaxed);
        while (used != UINT64_MAX) {
            const auto slot = std::countr_one(used);
            if (used_.compare_exchange_weak(used, used | (std::uint64_t{1} << slot),
                                            std::memory_order_acquire, std::memory_order_relaxed)) {
                return static_cast<std::size_t>(slot);
            }
        }
        return capacity;
    }

    void Release(std::size_t slot) noexcept {
        if (slot < capacity) used_.fetch_and(~(std::uint64_t{1} << slot), std::memory_order_release);
    }

private:
    std::atomic<std::uint64_t> used_{};
};

struct KatanaDlssSnapshot {
    std::uintptr_t frameToken{};
    std::array<std::uint32_t, 4> extent{};

    bool CorrectToken(std::uintptr_t& token) const noexcept {
        if (!frameToken || token == frameToken) return false;
        token = frameToken;
        return true;
    }

    bool CorrectExtent(std::array<std::uint32_t, 4>& live) const noexcept {
        if (!extent[2] || !extent[3] || live == extent) return false;
        live = extent;
        return true;
    }
};

inline KatanaDlssSnapshot SnapshotKatanaDlss(std::uintptr_t token, std::uint32_t width,
                                            std::uint32_t height, float drsW, float drsH) noexcept {
    KatanaDlssSnapshot result{token};
    if (width && height && width <= 16384 && height <= 16384 &&
        drsW > 0 && drsW <= 1 && drsH > 0 && drsH <= 1) {
        result.extent = {0, 0, static_cast<std::uint32_t>(static_cast<float>(width) * drsW),
                               static_cast<std::uint32_t>(static_cast<float>(height) * drsH)};
    }
    return result;
}

struct KatanaDlssFrame {
    std::uint32_t frame{};
    std::uint64_t generation{};
    bool valid{};
};

// ViewSetting jitters these three projections in place. Apply normally
// undoes it. Only undo an exact, still-resident post-image of the same call.
using KatanaDlssProjections = std::array<std::array<std::byte, 64>, 3>;
struct KatanaDlssJitter {
    std::uintptr_t package{}, view{};
    KatanaDlssProjections before{}, after{};

    bool Begin(std::uintptr_t pkg, std::uintptr_t eyeView, bool duplicate,
               const KatanaDlssProjections& live) noexcept {
        if (duplicate && package == pkg && view == eyeView && live == after && before != after) {
            return true;
        }
        package = pkg;
        view = eyeView;
        before = live;
        after = live;
        return false;
    }
};

struct KatanaDlssAdapterState {
    std::uintptr_t adapter{};
    alignas(8) std::array<std::byte, 40> rightViewport{};
    std::array<std::uintptr_t, 3> savedPlanes{};  // output (+0x08), depth (+0x10), depthCopy (+0x1b0)
    std::uint32_t activeSlot{};                   // 0 = left planes on adapter, 6 = right planes on adapter
    bool rightViewportInitialized{};
    bool rightViewportUsed{};
    bool pendingRightReset{};
    std::array<KatanaDlssFrame, 2> eyes{};
    std::array<KatanaDlssJitter, 2> jitter{};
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

inline bool PropagateKatanaDlssResetFlag(KatanaDlssAdapterState& state, std::uint32_t slot,
                                         bool nativeReset, std::uint32_t frame,
                                         std::uint64_t generation) noexcept {
    if (slot != 0 && slot != kKatanaDlssRightSlot) return nativeReset;
    auto& eye = state.eyes[slot != 0];
    const bool reset = nativeReset || !eye.valid || frame - eye.frame != 1u || eye.generation != generation;
    eye = {frame, generation, true};
    if (slot == 0) {
        state.pendingRightReset |= nativeReset;
        return reset;
    }
    const bool pending = state.pendingRightReset;
    state.pendingRightReset = false;
    return reset || pending;
}

void NotifyKatanaDlssHistoryReset() noexcept;
bool InstallKatanaDlssStereo(HMODULE game) noexcept;
KatanaDlssStats GetKatanaDlssStats() noexcept;

}  // namespace dwvr
