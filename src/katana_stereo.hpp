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

    // Applies only per-eye view displacement while preserving the camera's
    // authored projection (p._11/p._22/fov/aspect) with zero optical offset.
    // Used for screen-edge VFX cameras (views[1]/views[7]) so border effects
    // stay on the perimeter of the VR FOV instead of shrinking into the center.
    static std::optional<KatanaEyeCameras> BuildPreservingProjection(std::span<const std::byte> nativeCamera,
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

// Same as ApplyKatanaHeadCullingCamera for a headerless stack CameraFields
// block (eye at +0x00, view at +0x70, proj at +0xB0, viewProj at +0xF0).
bool ApplyKatanaHeadCullingCameraNoHeader(std::span<std::byte> cameraNoHeader,
                                          const XrPosef& anchor,
                                          const std::array<XrView, 2>& eyes,
                                          float unitsPerMeter,
                                          float fovPadding = 1.30f) noexcept;

// Recovers the pre-VR gameplay/anchor view matrix from a rendered stereo eye
// view matrix and the OpenXR anchor + eye poses: nativeView = eyeView * eyePose * inv(anchorPose).
bool DeriveKatanaAnchorView(std::span<const std::byte, 64> eyeViewBytes,
                            const XrPosef& anchor, const XrPosef& eyePose,
                            float unitsPerMeter,
                            std::span<std::byte, 64> outAnchorViewBytes) noexcept;

// Computes the cyclopean VR head-to-world rigid matrix from the gameplay anchor
// view and both OpenXR eye poses so left and right eyes share identical billboard frames.
bool DeriveKatanaHeadToWorld(std::span<const std::byte, 64> anchorViewBytes,
                             const XrPosef& anchor, const std::array<XrView, 2>& eyes,
                             float unitsPerMeter,
                             std::span<std::byte, 64> outHeadToWorldBytes) noexcept;

// Builds a row-vector 4x4 affine matrix mapping Katana StaticScreenLayout canvas
// space (supporting both Mode 1 Ortho and Mode 0 Perspective VP_orig by dividing
// by vp._44) onto a strictly upright, horizontal 3D plane floating straight ahead
// of headPos in gameplay/anchor forward yaw (zero pitch, zero roll, never follows HMD rotation).
bool BuildKatanaInSceneHudTransform(std::span<const std::byte, 64> vpOrigBytes,
                                    std::span<const std::byte, 64> anchorViewBytes,
                                    std::span<const std::byte, 64> headToWorldBytes,
                                    float unitsPerMeter, float distanceMeters,
                                    float widthMeters, float heightMeters,
                                    std::span<std::byte, 64> outAffineBytes,
                                    std::array<float, 3>* outPlaneCenter = nullptr) noexcept;

// Constant angular scale for #328 world-space overhead unit UI billboards and
// their head-aligned fallback plane so apparent size never jumps across
// battle or overworld map distances.
inline constexpr float kKatanaOverheadTanHalfY = 0.38f;
inline constexpr float kKatanaOverheadCanvasAspect = 16.0f / 9.0f;

// Builds a row-vector 4x4 affine matrix mapping Katana StaticScreenLayout canvas
// space onto a roll-free upright plane facing the player's current HMD head pose
// at `distanceMeters`, used as the angular-size-matched fallback for #328.
bool BuildKatanaHeadAlignedPlaneTransform(std::span<const std::byte, 64> vpOrigBytes,
                                          std::span<const std::byte, 64> headToWorldBytes,
                                          float unitsPerMeter, float distanceMeters,
                                          float widthMeters, float heightMeters,
                                          std::span<std::byte, 64> outAffineBytes,
                                          std::array<float, 3>* outPlaneCenter = nullptr) noexcept;

// Anchors the UI at the unit in world space. Scale by forward depth so the
// projected size agrees with the fallback plane even near a frustum edge.
bool BuildKatanaWorldBillboardTransform(std::span<const std::byte, 64> vpOrigBytes,
                                        float pivotNdcX, float pivotNdcY,
                                        const std::array<float, 3>& worldPos,
                                        std::span<const std::byte, 64> headToWorldBytes,
                                        float unitsPerMeter,
                                        float nudgeTowardHeadMeters,
                                        std::span<std::byte, 64> outAffineBytes,
                                        std::array<float, 3>* outPivotOrigin = nullptr) noexcept;

// Evaluates a Katana SSL element matrix's origin clip-W (w0) and perspective-divided
// canvas NDC coordinates (ndcX, ndcY) through VP_orig (works for both Mode 1 Ortho
// and Mode 0 Perspective).
bool EvaluateKatanaUiElementWAndNdc(std::span<const std::byte, 64> elemMatBytes,
                                   std::span<const std::byte, 64> vpOrigBytes,
                                   float& outW, float& outNdcX, float& outNdcY) noexcept;

// Scales a reference-plane UI affine matrix (built at refW == vp._44 around
// pivotOrigin) to exact element clip-W (elementW) so elements with non-zero
// canvas Z in perspective SSL mode project with zero scale/pivot error.
bool AdjustKatanaUiAffineForW(std::span<const std::byte, 64> baseAffineBytes,
                              const std::array<float, 3>& pivotOrigin,
                              float refW, float elementW,
                              std::span<std::byte, 64> outAffineBytes) noexcept;

// #328 executes after temporal resolve. Use this eye's symmetric OpenXR
// bounding frustum without jitter when it matches the native lens.
bool BuildKatanaOverheadViewProjection(std::span<const std::byte> camera, const XrFovf& fov,
                                       std::span<std::byte, 64> out) noexcept;

// Keep perspective placement of the pivot while sizing glyphs and bars at
// the canvas reference depth. Native animation/health scaling stays in elem.
bool BuildKatanaOverheadElement(std::span<const std::byte, 64> elem,
                                std::span<const std::byte, 64> affine,
                                const std::array<float, 3>& pivot, float refW, float elementW,
                                std::span<std::byte, 64> out) noexcept;

// Projects a 3D world point through a row-vector ViewProjection matrix into NDC.
// Returns false if the point is behind the camera (clip.w <= 0) or non-finite.
bool ProjectKatanaWorldToNdc(const std::array<float, 3>& worldPos,
                             std::span<const std::byte, 64> viewProjBytes,
                             float& outNdcX, float& outNdcY) noexcept;

// Multiplies two row-vector 4x4 matrices (lhs * rhs).
bool MultiplyKatanaMatrix4x4(std::span<const std::byte, 64> lhsBytes,
                             std::span<const std::byte, 64> rhsBytes,
                             std::span<std::byte, 64> outBytes) noexcept;

// The far sky has no IPD parallax. Move only a pass-local camera to the
// midpoint of the rendered eyes, keeping its height offset and optical axes.
bool CenterKatanaSkyCamera(std::span<std::byte> camera, std::span<const std::byte> eye,
                           std::span<const std::byte> otherEye) noexcept;

// NatureSky consumes one of sixteen sample phases on each executed update.
// Keep this state local to one wrapper invocation, including on scene cuts.
struct KatanaCloudSample {
    std::uint32_t phase{};
    std::array<std::byte, 32> offsets{};

    bool operator==(const KatanaCloudSample&) const noexcept = default;
};
static_assert(sizeof(KatanaCloudSample) == 0x24);

struct KatanaCloudSamplePair {
    std::array<std::optional<KatanaCloudSample>, 2> inputs{};
    bool aligned{};

    void Match(std::size_t eye, std::span<std::byte> sample) noexcept;
};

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
