#pragma once

#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>

namespace dwvr {

inline constexpr std::uint32_t kKatanaEa2StereoRightSlot = 6u;
inline constexpr std::size_t kEa2LastWant4kGlobalRva = 0x3c2a2e4;
inline constexpr std::size_t kLensSimulatePrevModeGlobalRva = 0x3c2a080;

enum class KatanaRightEa2Action : std::uint8_t {
    LeaveNative = 0,
    UsePrimaryReadOnly = 1,
    BypassToOwnUav = 2,
};

// Native EA2OutputExposureScale is a UAV-capable 2x1 (or wider) exposure
// texture, unlike ViewSetting's 2x1 RTV-only published texture (which lacks
// D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS). Requiring hasUav distinguishes
// the genuine compute output from ViewSetting's non-UAV 2x1 texture even when
// both share 2x1 dimensions.
inline bool IsValidNativeEa2ExposureTexture(const void* texture, const void* published2x1Texture,
                                            std::uint16_t width, std::uint16_t height,
                                            bool hasUav) noexcept {
    return texture != nullptr && texture != published2x1Texture && hasUav && width >= 2u && height >= 1u;
}

// Decides how Apply's slot 1..15 swap at 0x1FD2F4D should handle the right eye:
// - If the primary eye published a valid native EA2OutputExposureScale texture,
//   bind it read-only into Right's plane 0x16 and skip Right's EA2 compute passes
//   so both eyes evaluate identical exposure, bloom prefilter, and tonemapping.
// - Otherwise bypass the swap to 0x1FD2FFB so Right retains its own native UAV
//   EA2OutputExposureScale texture instead of binding non-UAV 2x1 Right_2x1.
inline KatanaRightEa2Action PlanRightEyeEa2Swap(bool isRightStereoApply,
                                                const void* primaryEa2Texture) noexcept {
    if (!isRightStereoApply) {
        return KatanaRightEa2Action::LeaveNative;
    }
    return primaryEa2Texture != nullptr ? KatanaRightEa2Action::UsePrimaryReadOnly
                                        : KatanaRightEa2Action::BypassToOwnUav;
}

// Identifies plEyeAdaptation2's four histogram/exposure compute-write passes:
// ClearHistogramCS (+0x1CC), CalcKEyeHistogramCS (+0x1D0),
// CalcExposureScaleCS (+0x1D4), and CalcKEyeHistogram_WithMaskWeightCS (+0x1EC).
inline bool IsEa2ComputePassId(std::uint32_t passId, std::uint32_t clearHistId,
                               std::uint32_t calcHistId, std::uint32_t calcExpId,
                               std::uint32_t calcHistMaskId) noexcept {
    if (passId == 0u) {
        return false;
    }
    return passId == clearHistId || passId == calcHistId ||
           passId == calcExpId || passId == calcHistMaskId;
}

// plEyeAdaptation2::PrePass (0x28A468A) compares `want4k` (bl) against a single
// process-global byte [0x143C2A2E4] shared by both eyes' plEyeAdaptation2
// instances. When Left toggles the global, Right skips swapping [r15+0x10] and
// BL2BloomPrefiltered between BL2Bloom4KCB ([r15+0x18]) and BL2Bloom ([r15+0x20]).
// Returns the value to prime into [0x143C2A2E4] when a swap is required, or
// std::nullopt when this instance already holds the matching bloom texture.
inline std::optional<std::uint8_t> ResolveEyeAdaptation4KCBFlag(
    bool want4k, const void* currentBloomTex, const void* bloom4kTex,
    const void* bloomDefaultTex, std::uint8_t currentGlobalLastWant4k) noexcept {
    const void* desired = (want4k && bloom4kTex != nullptr) ? bloom4kTex : bloomDefaultTex;
    if (desired == nullptr || currentBloomTex == desired) {
        return std::nullopt;
    }
    const std::uint8_t targetFlag = want4k ? 1u : 0u;
    if (currentGlobalLastWant4k == targetFlag) {
        return static_cast<std::uint8_t>(targetFlag ^ 1u);
    }
    return std::nullopt;
}

// Remaps the right stereo eye's slot (6) to slot 0 at inlined point-light shadow
// gates ((slot - 1) <= 0xE) in DeferredLighting (0x1F90706) and 0x1CB7103.
inline std::uint32_t RemapRightPointLightShadowSlot(bool isRightStereoActive,
                                                    std::uint32_t activeSlot,
                                                    std::uint32_t candidateSlot) noexcept {
    if (isRightStereoActive && activeSlot == kKatanaEa2StereoRightSlot &&
        candidateSlot == kKatanaEa2StereoRightSlot) {
        return 0u;
    }
    return candidateSlot;
}

// Per-eye isolation for LensSimulate::Exec's static previous-mode global
// at [0x143C2A080] so 0 -> non-zero transitions trigger IsFirstExec for both eyes.
class KatanaLensModeBank {
public:
    std::uint32_t SwapForEye(std::size_t eye, std::uint32_t currentMode) noexcept {
        const std::size_t idx = eye != 0u ? 1u : 0u;
        const std::uint32_t previous = initialized_[idx] ? prevMode_[idx] : 0u;
        prevMode_[idx] = currentMode;
        initialized_[idx] = true;
        return previous;
    }

    void Reset() noexcept {
        prevMode_.fill(0u);
        initialized_.fill(false);
    }

private:
    std::array<std::uint32_t, 2> prevMode_{};
    std::array<bool, 2> initialized_{};
};

// Validates that BeginScene::Execute (0x1FD6670) actually pushed a fresh
// offscreen render target (such as GBuffer or DirectOcclusion) before issuing
// our right-eye clear. During loading/transition frames where CheckSkip sets
// [context+0x780] < 0 or BeginScene early-exits, the bound target remains the
// eye's base color surface; clearing DirectOcclusion to 0xFFFFFFFF would paint
// the entire right eye pure white (or flat gray under FadeWidget).
inline bool ShouldClearRightBeginSceneTarget(bool contextNotSkipped, bool matchedBeginScene,
                                             std::int32_t preDepth, const void* preSurface,
                                             std::int32_t curDepth, const void* curSurface,
                                             std::int32_t baseDepth, const void* baseSurface,
                                             const void* primarySceneColor) noexcept {
    return contextNotSkipped && matchedBeginScene && preDepth >= 0 && curDepth == preDepth + 1 &&
           curDepth > baseDepth && curSurface != nullptr && curSurface != baseSurface &&
           curSurface != primarySceneColor && curSurface != preSurface;
}

// Tracks LensSimulate::Exec (0x1DDFF40 -> 0x1DE0208) IsFirstExec parity across
// scene loads and monoSkipped gaps. While the game is in loading/menu screens,
// only Left executes Apply/LensSimulate and consumes scene-cut resets; when
// stereo resumes, Right must also set IsFirstExec=1 so TAA3/Bloom/DOF/MB
// discard pre-load history cleanly on frame 1 of the new scene.
class KatanaRightLensResetTracker {
public:
    bool ShouldForceRightFirstExec(std::uint64_t frameSerial, const void* scene,
                                   const void* lensObj, bool primaryFirstExec,
                                   bool nativeRightFirstExec) noexcept {
        const bool gapOrSceneChange =
            !valid_ || lensObj != lastLensObj_ || scene != lastScene_ ||
            frameSerial <= lastFrameSerial_ || (frameSerial - lastFrameSerial_) > 1u;
        valid_ = true;
        lastFrameSerial_ = frameSerial;
        lastScene_ = scene;
        lastLensObj_ = lensObj;
        return !nativeRightFirstExec && (primaryFirstExec || gapOrSceneChange);
    }

    void Reset() noexcept {
        valid_ = false;
        lastFrameSerial_ = 0;
        lastScene_ = nullptr;
        lastLensObj_ = nullptr;
    }

private:
    bool valid_{};
    std::uint64_t lastFrameSerial_{};
    const void* lastScene_{};
    const void* lastLensObj_{};
};

// Apply::OnSceneReset (0x1FCD050) arms [Apply+0x3A4] |= 0x400000. During
// monoSkipped loading only Left runs Apply and consumes it; Right later reaches
// Apply::ExecuteInner (0x1FD04C3) with the bit still armed and calls
// Apply::ClearResetPlanes (0x1FD4D50), which clears every persistent plane in
// the LensSimulate plane table, including Left's live EA2OutputExposureScale.
// PostEa2Compute then copies (0,0) into Right's 3-deep exposure readback ring.
// Returns true when the candidate plane at 0x1FD4E04 belongs to the primary eye
// and must not be cleared by the right stereo eye.
inline bool ShouldSkipRightApplyResetPlaneClear(bool isRightStereoApply, const void* candidateTexture,
                                                const void* candidatePlaneTable,
                                                const void* primaryEa2Texture,
                                                const void* primaryLensPlaneTable) noexcept {
    if (!isRightStereoApply || candidateTexture == nullptr) {
        return false;
    }
    return (primaryEa2Texture != nullptr && candidateTexture == primaryEa2Texture) ||
           (primaryLensPlaneTable != nullptr && candidatePlaneTable == primaryLensPlaneTable);
}

// ScenePackage::UpdateViewsPreExposure (0x1EC2690) reads each view slot's
// 3-frame-latent EA2 readback and computes invExposure = 1 / max(exposure, 1e-7)
// at 0x1EC27F0 before View::BuildLightTable. A poisoned 0.0f right-slot readback
// yields 1e7 and saturates every lit pixel to white. Within one loop the primary
// slot (0) is processed before the right slot (6); the right slot consumes the
// primary value only for the same package.
class KatanaPreExposureSyncState {
public:
    void RecordPrimary(const void* package, float value) noexcept {
        package_ = package;
        value_ = value;
        valid_ = package != nullptr && std::isfinite(value) && value > 0.0f;
    }

    std::optional<float> ConsumeRight(const void* package) noexcept {
        const bool matches = valid_ && package != nullptr && package == package_;
        valid_ = false;
        return matches ? std::optional<float>{value_} : std::nullopt;
    }

    void Reset() noexcept {
        package_ = nullptr;
        value_ = 0.0f;
        valid_ = false;
    }

private:
    const void* package_{};
    float value_{};
    bool valid_{};
};

// Tracks static-shadow cache invalidation when directional sun shadow maps are
// shared across stereo eyes. While Right Eye skips WorldShadowUpdate, Left Eye
// keeps Katana's native cross-frame static shadow cache warm (dirty=0). If any
// non-standard scene falls back to per-eye shadows on Right Eye, both Right Eye
// and the following Left Eye frame perform a one-shot resync before returning
// to cached static shadows.
struct StereoStaticShadowCacheState {
    bool forceLeftResetNextFrame{};

    bool ShouldInvalidateStaticCache(bool sharedShadowsEnabled, bool isRightEye) noexcept {
        if (!sharedShadowsEnabled) {
            forceLeftResetNextFrame = false;
            return true;
        }
        if (isRightEye) {
            forceLeftResetNextFrame = true;
            return true;
        }
        if (forceLeftResetNextFrame) {
            forceLeftResetNextFrame = false;
            return true;
        }
        return false;
    }

    bool ShouldIsolateWorldShadowKey(bool sharedShadowsEnabled, bool isRightEye) const noexcept {
        if (!sharedShadowsEnabled) {
            return true;
        }
        return isRightEye || forceLeftResetNextFrame;
    }
};

// Swaps only the Directional Sun CSM fields (+0x08 shader params, +0x20
// WorldShadowRenderer** holder) inside Right Eye's ShadowWrapper ([view+0x3D38]),
// leaving SubLightShadow (+0x30..+0x48) and TertiaryShadow (+0x50) private to
// Right Eye. Keeping only Directional Sun CSM shared preserves Katana's
// world-locked static Freeze shadow cache across frames (preventing thin
// fence-bar shadow flicker) without corrupting per-slot SubLightShadow or
// TertiaryShadow state.
inline constexpr std::size_t kShadowWrapperParamsOffset = 0x08;
inline constexpr std::size_t kShadowWrapperDirectionalHolderOffset = 0x20;

struct StereoDirectionalShadowSwap {
    void* rightWrapper{};
    const void* savedParams{};
    const void* savedHolder{};
    bool active{};

    bool Activate(const void* leftWrapper, const void* expectedLeftRenderer,
                  void* candidateRightWrapper) noexcept {
        Restore();
        if (!leftWrapper || !expectedLeftRenderer || !candidateRightWrapper ||
            candidateRightWrapper == leftWrapper) {
            return false;
        }
        const void* leftParams{};
        const void* leftHolder{};
        std::memcpy(&leftParams,
                    static_cast<const std::byte*>(leftWrapper) + kShadowWrapperParamsOffset,
                    sizeof(leftParams));
        std::memcpy(&leftHolder,
                    static_cast<const std::byte*>(leftWrapper) + kShadowWrapperDirectionalHolderOffset,
                    sizeof(leftHolder));
        if (!leftHolder) {
            return false;
        }
        const void* heldRenderer{};
        std::memcpy(&heldRenderer, leftHolder, sizeof(heldRenderer));
        if (heldRenderer != expectedLeftRenderer) {
            return false;
        }
        auto* rightBytes = static_cast<std::byte*>(candidateRightWrapper);
        std::memcpy(&savedParams, rightBytes + kShadowWrapperParamsOffset, sizeof(savedParams));
        std::memcpy(&savedHolder, rightBytes + kShadowWrapperDirectionalHolderOffset, sizeof(savedHolder));
        std::memcpy(rightBytes + kShadowWrapperParamsOffset, &leftParams, sizeof(leftParams));
        std::memcpy(rightBytes + kShadowWrapperDirectionalHolderOffset, &leftHolder, sizeof(leftHolder));
        rightWrapper = candidateRightWrapper;
        active = true;
        return true;
    }

    void Restore() noexcept {
        if (active && rightWrapper) {
            auto* rightBytes = static_cast<std::byte*>(rightWrapper);
            std::memcpy(rightBytes + kShadowWrapperParamsOffset, &savedParams, sizeof(savedParams));
            std::memcpy(rightBytes + kShadowWrapperDirectionalHolderOffset, &savedHolder, sizeof(savedHolder));
        }
        active = false;
        rightWrapper = nullptr;
        savedParams = nullptr;
        savedHolder = nullptr;
    }
};

// Swaps Right Eye's world-space local-light list pointers on View
// (+0x3C78 point list, +0x3C80 spot list, +0x3D50 shadow-caster linked list,
// +0x3D58 special/volumetric linked list) to point to Left Eye's binocular-culled
// lists while Right Eye executes its render graph, then restores Right's original
// pointers on LeaveWrapper before any view destruction. Because Katana builds
// these lists in pure world space (0x1EA3435 -> 0x1EFEE30/0x1EF9C70/0x1EFA680)
// and indexes #28 LightPass shadow atlas slices sequentially by list order,
// unifying Right Eye's light lists with Left Eye makes sharing #28 LightPass
// local point/spot shadows bit-exact without light-index/shadow-slice mismatch.
inline constexpr std::size_t kViewPointLightListOffset = 0x3c78;
inline constexpr std::size_t kViewSpotLightListOffset = 0x3c80;
inline constexpr std::size_t kViewShadowLightListOffset = 0x3d50;
inline constexpr std::size_t kViewSpecialLightListOffset = 0x3d58;

struct StereoLocalLightListSwap {
    void* rightView{};
    std::array<const void*, 4> saved{};
    bool active{};

    static constexpr std::array<std::size_t, 4> kOffsets{
        kViewPointLightListOffset,
        kViewSpotLightListOffset,
        kViewShadowLightListOffset,
        kViewSpecialLightListOffset,
    };

    bool Activate(const void* leftView, void* candidateRightView) noexcept {
        Restore();
        if (!leftView || !candidateRightView || leftView == candidateRightView) {
            return false;
        }
        const auto* leftBytes = static_cast<const std::byte*>(leftView);
        std::array<const void*, 4> leftPtrs{};
        for (std::size_t i = 0; i < kOffsets.size(); ++i) {
            std::memcpy(&leftPtrs[i], leftBytes + kOffsets[i], sizeof(const void*));
        }
        if (!leftPtrs[0] && !leftPtrs[1]) {
            return false;
        }
        auto* rightBytes = static_cast<std::byte*>(candidateRightView);
        for (std::size_t i = 0; i < kOffsets.size(); ++i) {
            std::memcpy(&saved[i], rightBytes + kOffsets[i], sizeof(const void*));
            std::memcpy(rightBytes + kOffsets[i], &leftPtrs[i], sizeof(const void*));
        }
        rightView = candidateRightView;
        active = true;
        return true;
    }

    void Restore() noexcept {
        if (active && rightView) {
            auto* rightBytes = static_cast<std::byte*>(rightView);
            for (std::size_t i = 0; i < kOffsets.size(); ++i) {
                std::memcpy(rightBytes + kOffsets[i], &saved[i], sizeof(const void*));
            }
        }
        active = false;
        rightView = nullptr;
        saved = {};
    }
};

// Fixed-capacity, allocation-free per-frame set of (skinBinding, simObject) pairs
// used to deduplicate #013 SimulationMeshUpdate (0x1E96770 -> 0x25BDB90) across
// eyes. Katana's #013 checks only that the mesh was skinned this frame (true for
// both eyes) and unconditionally dispatches GPU cloth/hair simulation a second
// time on Right Eye into the shared skinned vertex buffer. Keying on the pair
// (rcx = per-instance skinned mesh binding, r13 = SimulationMesh object) ensures
// distinct instances sharing a simulation template are never conflated, while
// right-edge-only characters absent from Left Eye still simulate once normally.
struct StereoSimMeshDedupSet {
    static constexpr std::size_t kCapacity = 512;
    static constexpr std::size_t kMask = kCapacity - 1;
    static constexpr std::size_t kMaxProbes = 16;

    struct Entry {
        std::uintptr_t skinBinding{};
        std::uintptr_t simObject{};
    };

    std::array<Entry, kCapacity> entries{};
    std::size_t count{};

    static std::size_t Hash(std::uintptr_t a, std::uintptr_t b) noexcept {
        std::uint64_t h = static_cast<std::uint64_t>(a) * 0x9e3779b97f4a7c15ull;
        h ^= static_cast<std::uint64_t>(b) * 0xbf58476d1ce4e5b9ull;
        h ^= h >> 30;
        h *= 0xbf58476d1ce4e5b9ull;
        h ^= h >> 27;
        h *= 0x94d049bb133111ebull;
        h ^= h >> 31;
        return static_cast<std::size_t>(h);
    }

    void Reset() noexcept {
        entries = {};
        count = 0;
    }

    bool Insert(std::uintptr_t skinBinding, std::uintptr_t simObject) noexcept {
        if (skinBinding == 0u || simObject == 0u) {
            return false;
        }
        const std::size_t base = Hash(skinBinding, simObject);
        for (std::size_t step = 0; step < kMaxProbes; ++step) {
            auto& slot = entries[(base + step) & kMask];
            if (slot.skinBinding == 0u) {
                slot = {skinBinding, simObject};
                ++count;
                return true;
            }
            if (slot.skinBinding == skinBinding && slot.simObject == simObject) {
                return true;
            }
        }
        return false;
    }

    bool Contains(std::uintptr_t skinBinding, std::uintptr_t simObject) const noexcept {
        if (skinBinding == 0u || simObject == 0u || count == 0u) {
            return false;
        }
        const std::size_t base = Hash(skinBinding, simObject);
        for (std::size_t step = 0; step < kMaxProbes; ++step) {
            const auto& slot = entries[(base + step) & kMask];
            if (slot.skinBinding == 0u) {
                return false;
            }
            if (slot.skinBinding == skinBinding && slot.simObject == simObject) {
                return true;
            }
        }
        return false;
    }
};

// Computes a deterministic content signature for Katana's #023 TerrainA update
// chain ([View+0x3D28], node size 0xF0: up to 4 entries of 0x38 bytes, next
// node pointer at +0xE0, entry count at +0xE8). Because 0x1CFC249 clones the
// 0x78-byte rect array per slot (0x1E27CE0) while pointing both eyes to the same
// 5 world-space terrain render targets (+0x00..+0x20), this signature hashes the
// RT pointers, rect counts, and rect contents (not the cloned rect array pointer)
// so Right Eye skips #023 A only when its draws are provably bit-identical.
inline std::optional<std::uint64_t> ComputeTerrainAtlasSignature(const void* headNode) noexcept {
    if (!headNode) {
        return std::nullopt;
    }
    constexpr std::size_t kEntryStride = 0x38;
    constexpr std::size_t kMaxEntriesPerNode = 4;
    constexpr std::size_t kPrevNodeOffset = 0xe0;
    constexpr std::size_t kEntryCountOffset = 0xe8;
    constexpr std::size_t kEntryRtCount = 5;
    constexpr std::size_t kEntryRectPtrOffset = 0x28;
    constexpr std::size_t kEntryRectCountOffset = 0x30;
    constexpr std::size_t kRectStride = 0x78;
    constexpr std::size_t kMaxNodes = 16;
    constexpr std::uint32_t kMaxRectsPerEntry = 64;

    std::uint64_t hash = 0xcbf29ce484222325ull;
    const auto mix = [&hash](std::uint64_t v) noexcept {
        hash ^= v;
        hash *= 0x100000001b3ull;
    };

    const auto* node = static_cast<const std::byte*>(headNode);
    std::size_t visited = 0;
    while (node != nullptr) {
        if (++visited > kMaxNodes) {
            return std::nullopt;
        }
        std::uint32_t entryCount{};
        std::memcpy(&entryCount, node + kEntryCountOffset, sizeof(entryCount));
        if (entryCount > kMaxEntriesPerNode) {
            return std::nullopt;
        }
        mix(entryCount);
        for (std::uint32_t i = 0; i < entryCount; ++i) {
            const auto* entry = node + static_cast<std::size_t>(i) * kEntryStride;
            for (std::size_t r = 0; r < kEntryRtCount; ++r) {
                std::uintptr_t rt{};
                std::memcpy(&rt, entry + r * sizeof(std::uintptr_t), sizeof(rt));
                mix(static_cast<std::uint64_t>(rt));
            }
            const void* rectArray{};
            std::uint32_t rectCount{};
            std::memcpy(&rectArray, entry + kEntryRectPtrOffset, sizeof(rectArray));
            std::memcpy(&rectCount, entry + kEntryRectCountOffset, sizeof(rectCount));
            if (rectCount > kMaxRectsPerEntry || (rectCount > 0u && !rectArray)) {
                return std::nullopt;
            }
            mix(rectCount);
            const auto* rects = static_cast<const std::byte*>(rectArray);
            for (std::uint32_t j = 0; j < rectCount; ++j) {
                const auto* rect = rects + static_cast<std::size_t>(j) * kRectStride;
                for (std::size_t s = 0; s < kEntryRtCount; ++s) {
                    std::uintptr_t srcTex{};
                    std::memcpy(&srcTex, rect + s * sizeof(std::uintptr_t), sizeof(srcTex));
                    mix(static_cast<std::uint64_t>(srcTex));
                }
                std::array<std::uint32_t, 4> box{};
                std::memcpy(box.data(), rect + 0x28, sizeof(box));
                for (std::uint32_t coord : box) {
                    mix(coord);
                }
            }
        }
        const void* prev{};
        std::memcpy(&prev, node + kPrevNodeOffset, sizeof(prev));
        node = static_cast<const std::byte*>(prev);
    }
    return hash;
}

}  // namespace dwvr
