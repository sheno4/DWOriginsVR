#pragma once

#include "xr_session.hpp"

#include <Windows.h>
#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>

namespace dwvr {

// The stock dual-view graph and the primary-view preparation both use 0 and 6.
inline constexpr std::uint32_t kKatanaStereoRightSlot = 6;
inline constexpr std::uint32_t kKatanaEffectsLeftSlot = 1;
inline constexpr std::uint32_t kKatanaEffectsRightSlot = kKatanaStereoRightSlot + kKatanaEffectsLeftSlot;
inline constexpr std::size_t kKatanaSkyResourceOffset = 0x2400;

struct KatanaNativeViewPair {
    std::uint64_t frameSerial{};
    std::uint64_t sceneEpoch{};
    const void* scene{};
    const void* package{};
    std::array<const std::byte*, 2> views{};
    XrPosef anchor{};
    std::array<XrView, 2> eyes{};
    bool hasPose{};
    bool symmetricProjection{};

    bool operator==(const KatanaNativeViewPair& other) const noexcept {
        return frameSerial == other.frameSerial && sceneEpoch == other.sceneEpoch &&
               scene == other.scene && package == other.package && views == other.views &&
               symmetricProjection == other.symmetricProjection;
    }
};

struct KatanaScenePackage {
    const void* scene{};
    const void* manager{};
    const void* package{};
    std::uint64_t sceneEpoch{};
    bool rightOwnerReady{};
    bool stereoViewsReady{};
    const std::byte* trackedPrimaryView{};
};

// The native recorder arms this only after identifying the scene and its
// registered owners. Install separately from the legacy AFR hooks.
bool InstallKatanaNativeViewProducer(HMODULE game) noexcept;
// Select an observed world scene for preparation on its next native view job.
void PrepareKatanaNativeScene(const void* scene) noexcept;
bool RequestKatanaNativeViews(const StereoFrame& frame, const XrPosef& anchor,
                              const void* scene) noexcept;
bool HasPendingKatanaNativeViews() noexcept;
// Keep the last optical pose across game frames between OpenXR captures.
void FinishKatanaNativeFrame(bool clearTracking) noexcept;
// Marks whether the OpenXR presentation layer is currently showing the 2D flat-screen
// desktop quad (menus, Title, Loading, Movie, stalled-stereo 2D transitions) rather
// than live 3D stereo eyes.
void SetKatanaFlat2dPresentation(bool flat2d) noexcept;
bool IsKatanaFlat2dPresentation() noexcept;

// Call while the main native graph is consuming this exact live package.
// A returned identity is one completed native camera job, not a game tick.
std::optional<KatanaScenePackage> TakeKatanaScenePackage(const void* manager,
                                                         const void* package) noexcept;

// Match both the requested XR frame and the renderer's consumed package.
// The game owns the package and views for the duration of that consumption.
std::optional<KatanaNativeViewPair> TakeKatanaNativeViews(std::uint64_t frameSerial,
                                                        const void* package) noexcept;

// Claim the newest completed native stereo pair produced for this package.
std::optional<KatanaNativeViewPair> TakeKatanaNativeViewsForPackage(const void* package) noexcept;

struct KatanaNativeViewStats {
    std::uint64_t pairsReady{};
    std::uint64_t pairsUnculled{};
    std::uint64_t pairsMissedHandoff{};
    std::uint64_t packagesMissing{};
    std::uint64_t monoSkippedRight{};
};

KatanaNativeViewStats GetKatanaNativeViewStats() noexcept;
bool TryGetKatanaHeadTracking(XrPosef& outAnchor, std::array<XrView, 2>& outEyes,
                              std::uintptr_t* outScene = nullptr) noexcept;
bool TryGetKatanaGameplayEyeAtUp(std::uintptr_t view,
                                 std::array<std::byte, 48>& outGameplayEyeAtUp) noexcept;
bool TryGetKatanaGameplayEyeAtUpForCamera(std::uintptr_t camera, std::span<const std::byte, 64> viewMatrix,
                                          std::array<std::byte, 48>& outGameplayEyeAtUp) noexcept;
bool TryGetKatanaBillboardCameraBasis(std::uintptr_t camera, std::span<const std::byte, 64> viewMatrix,
                                      std::array<std::byte, 48>& outGameplayEyeAtUp,
                                      std::array<float, 3>& outHeadForward) noexcept;
bool TryGetKatanaBinocularCullViewProj(std::span<const std::byte, 64> eyeViewMatrix,
                                       std::array<std::byte, 64>& outUnionViewProj) noexcept;

}  // namespace dwvr
