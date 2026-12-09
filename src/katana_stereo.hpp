#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>

#include <openxr/openxr.h>

namespace dwvr {

// The first 0x150 bytes contain the native view and optical fields. The
// remaining engine metadata must stay with the camera actually being rendered.
using KatanaCameraBasis = std::array<std::byte, 0x150>;
inline constexpr std::size_t kKatanaCameraPayloadSize = KatanaCameraBasis{}.size() - 0x10;
using KatanaCameraPayload = std::array<std::byte, kKatanaCameraPayloadSize>;

// Tracks the last actually claimed/rendered OpenXR camera pose per eye so
// speculative or superseded view-build jobs never corrupt temporal motion vectors.
class KatanaCommittedCameraHistory {
public:
    void ResolvePrevious(std::size_t eye, std::uintptr_t scene, std::uint64_t trackingOrigin,
                         const KatanaCameraPayload& current, KatanaCameraPayload& outPrevious,
                         KatanaCameraPayload& outOlder) const noexcept;

    void CommitClaimed(std::size_t eye, std::uintptr_t scene, std::uint64_t trackingOrigin,
                       const KatanaCameraPayload& claimed, KatanaCameraPayload& outPrevious,
                       KatanaCameraPayload& outOlder) noexcept;

    void Reset() noexcept;

private:
    struct Entry {
        std::uintptr_t scene{};
        std::uint64_t trackingOrigin{};
        KatanaCameraPayload current{};
        KatanaCameraPayload older{};
        bool valid{};
    };
    std::array<Entry, 2> eyes_{};
};

// Per-eye temporal ViewProjection state bank for engine objects that store
// a single (lastFrame, prevVP, curVP) tuple shared across both stereo eyes.
struct KatanaSunProjEyeState {
    std::uint32_t lastFrame{};
    std::array<std::byte, 64> prevViewProj{};
    std::array<std::byte, 64> curViewProj{};
    bool initialized{};
};

class KatanaSunProjBank {
public:
    bool SwitchEye(std::uintptr_t objectKey, std::size_t eye, std::uint32_t currentFrame,
                   std::span<const std::byte, 64> incomingViewProj, std::uint32_t& liveLastFrame,
                   std::span<std::byte, 64> livePrevViewProj,
                   std::span<std::byte, 64> liveCurViewProj) noexcept;
    void Reset() noexcept;

private:
    struct Slot {
        std::uintptr_t key{};
        std::size_t activeEye{};
        bool hasActiveEye{};
        std::array<KatanaSunProjEyeState, 2> eyes{};
    };
    std::array<Slot, 16> slots_{};
    std::size_t nextEvict_{};
};

class KatanaEyeCameras {
public:
    // Both transforms start with the same unpublished native camera. A bad
    // projection or tracking pose discards the pair before any engine write.
    static std::optional<KatanaEyeCameras> Build(std::span<const std::byte> nativeCamera,
                                               const XrPosef& anchor,
                                               const std::array<XrView, 2>& eyes,
                                               float unitsPerMeter) noexcept;

    // Apply only the optical fields to the engine's own camera storage.
    bool Write(std::size_t eye, std::span<std::byte> nativeCamera) const noexcept;
    bool MatchesView(std::size_t eye, std::span<const std::byte> view) const noexcept;

private:
    std::array<KatanaCameraBasis, 2> cameras_{};
};

// Applies one eye to an unpublished camera for the verified Katana layout.
// The camera is untouched if its matrices or the tracking data are unsuitable.
bool ApplyKatanaEye(std::span<std::byte> camera, const XrPosef& anchor,
                    const XrView& eye, float unitsPerMeter,
                    const KatanaCameraBasis* sharedBasis = nullptr) noexcept;

// Checks whether a camera's near/far depth range represents a 3D gameplay,
// world-map, or close-up/cutscene perspective camera (rather than 2D UI).
bool IsKatanaGameplayDepthRange(float nearPlane, float farPlane) noexcept;

// Updates a visual culling camera copy to follow the cyclopean VR head pose
// with a conservative wide symmetric union FOV covering both eyes.
bool ApplyKatanaHeadCullingCamera(std::span<std::byte> camera, const XrPosef& anchor,
                                  const std::array<XrView, 2>& eyes, float unitsPerMeter,
                                  float fovPadding = 1.30f) noexcept;

// NatureSky has already moved the eye. Translate its target and matrices by
// the same amount, preserving the existing stereo orientation and projection.
bool PreserveKatanaSkyView(std::span<std::byte> camera, float originalEyeHeight) noexcept;

// Keep the native sky-ray camera's origin and depth range. Its corner rays
// must use the same rotation and off-center lens as the view being rendered.
bool PreserveKatanaSkyRayOptics(std::span<std::byte> rayCamera,
                                std::span<const std::byte> renderedCamera) noexcept;

// Preserve sourceCamera's stereo orientation and asymmetric lens on a
// vertically shifted local sky camera (used by NatureSky::Update).
bool PreserveKatanaShiftedSkyView(std::span<std::byte> localCamera,
                                  std::span<const std::byte> sourceCamera) noexcept;

// Preserve sourceCamera's stereo orientation and lens on a zero-origin sky
// dome camera (eye == 0, at == source.at - source.eye, keeping local depth).
bool PreserveKatanaZeroOriginSkyView(std::span<std::byte> localCamera,
                                     std::span<const std::byte> sourceCamera) noexcept;

// Compute the exact UV-to-view-ray mapping (scaleX, scaleY, biasX, biasY)
// for a reverse-depth asymmetric perspective projection (_34 == -1).
// Returns false when the projection is symmetric or invalid.
bool ComputeKatanaAsymmetricUvToViewRay(std::span<const std::byte> projection,
                                        std::array<float, 4>& outRay) noexcept;

// Copy asymmetric lens terms (_11, _22, _31, _32) from sourceProjection into
// targetProjection while keeping targetProjection's depth range (_33, _34, _43).
bool ApplyKatanaAsymmetricFrustumLens(std::span<std::byte> targetProjection,
                                      std::span<const std::byte> sourceProjection) noexcept;

// Compute conservative half-tangent bounds (1 + |_31|) / _11 and
// (1 + |_32|) / _22 so symmetric frustum consumers cover off-center VR eyes.
bool ComputeKatanaAsymmetricMaxTan(std::span<const std::byte> projection,
                                   float& outTanX, float& outTanY) noexcept;

// Compare two 4x4 projection matrices while tolerating temporal subpixel
// jitter in _31 (index 8) and _32 (index 9).
bool MatchesKatanaProjectionIgnoringJitter(std::span<const std::byte> a,
                                           std::span<const std::byte> b,
                                           float jitterTolerance = 0.01f) noexcept;

}  // namespace dwvr
