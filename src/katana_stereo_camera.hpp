#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
#include <span>

#include <openxr/openxr.h>

namespace dwvr {

// The first 0x150 bytes contain the native view and optical fields. The
// remaining engine metadata must stay with the camera actually being rendered.
using KatanaCameraBasis = std::array<std::byte, 0x150>;
inline constexpr std::size_t kKatanaCameraPayloadSize = KatanaCameraBasis{}.size() - 0x10;
using KatanaCameraPayload = std::array<std::byte, kKatanaCameraPayloadSize>;

inline void SeedKatanaCameraBanks(std::byte* first, std::byte* dropped,
                                  const KatanaCameraPayload& previous) noexcept {
    std::memcpy(first, previous.data(), previous.size());
    std::memcpy(dropped, previous.data(), previous.size());
}

// Tracks the last actually claimed/rendered OpenXR camera pose per eye so
// speculative or superseded view-build jobs never corrupt temporal motion vectors.
class KatanaCommittedCameraHistory {
public:
    // Both native banks select the same rendered predecessor. The package
    // drop count still selects different histories for animated geometry.
    bool ResolvePrevious(std::size_t eye, std::uintptr_t scene, std::uint64_t trackingOrigin,
                         const KatanaCameraPayload& current, KatanaCameraPayload& previous) const noexcept;
    bool CommitClaimed(std::size_t eye, std::uintptr_t scene, std::uint64_t trackingOrigin,
                       const KatanaCameraPayload& claimed, KatanaCameraPayload& previous) noexcept;

    void Reset() noexcept;

private:
    struct Entry {
        std::uintptr_t scene{};
        std::uint64_t trackingOrigin{};
        KatanaCameraPayload current{};
        bool valid{};
    };
    std::array<Entry, 2> eyes_{};
};

struct KatanaVolumetricFogTemporalDecision {
    float temporalFactor{-1.0f};
    bool disableJitter{true};
    bool sharedStateFallback{false};
};

// Computes per-eye motion-adaptive temporal accumulation and 4x4 Halton jitter
// for Katana's #131 VolumetricFogScatter (0x2661c2f / 0x2662214). Each stereo
// eye owns an independent VolFogState (private 3D ping-pong history textures +
// gPrevW2P), so preserving native temporal super-sampling during steady gaze
// and normal turns eliminates the HMD-locked coarse froxel & 1-tap point-shadow
// grid across fire halos, while cutting history on fast head whips or camera
// teleports prevents clamp-to-edge light-shaft smearing.
class KatanaVolumetricFogTemporalController {
public:
    KatanaVolumetricFogTemporalDecision Evaluate(
        std::size_t eye,
        std::uintptr_t volFogState,
        std::uint64_t frameSerial,
        std::span<const std::byte, 64> viewMatrix,
        std::span<const std::byte, 16> eyePosition,
        float nativeTemporalFactor) noexcept;

    void Reset() noexcept;

private:
    struct EyeState {
        std::uintptr_t volFogState{};
        std::uint64_t frameSerial{};
        std::array<float, 3> backDir{};
        std::array<float, 3> eyePos{};
        bool valid{};
    };
    std::array<EyeState, 2> eyes_{};
};


struct KatanaHudEffectsLayout {
    float distanceMeters{2.0f};
    float arcWidthMeters{3.36f};
    float heightMeters{2.52f};
    float cylinderRadiusMeters{2.65f};
    float authoredAspect{16.0f / 9.0f};
    float refU{0.85f};
    float refV{0.85f};
};

// Returns true for View-1 screen-space effect IDs that belong on the world-locked
// 4:3 curved HUD rather than head-locked full-FOV eye space (morale UP/DOWN VFX
// spawned at 0x140095740: 0x280 = morale up, 0x281 = morale down).
constexpr bool IsKatanaMoraleHudEffectId(std::uint32_t effectId) noexcept {
    return effectId == 0x280u || effectId == 0x281u;
}

// Returns true while a recently submitted View 1 HUD effect is within its active window.
constexpr bool IsKatanaMoraleHudEffectActive(std::uint64_t nowMs, std::uint64_t lastSeenMs,
                                             std::uint64_t graceMs = 150u) noexcept {
    return lastSeenMs != 0u && nowMs >= lastSeenMs && (nowMs - lastSeenMs) <= graceMs;
}

// Selects the curved-HUD alignment anchor for View 1 (#322 OldEffect) effects:
// - When morale-change VFX (0x280/0x281) is active on its own, aligns to the
//   bottom-right morale corner (0.85, 0.85).
// - Otherwise (screen-edge frost 0x1B77, dizzy/status borders, speed lines
//   0x2CC/0x2CD/0x2DB, foreground battle VFX 0x1F40/0x1F41, or concurrent
//   morale + border VFX), aligns symmetrically to the curved HUD center
//   (0.50, 0.50) so full-border effects sit on the world-locked 4:3 curved HUD
//   and never jump vertically when morale triggers concurrently.
constexpr KatanaHudEffectsLayout SelectKatanaView1HudEffectsLayout(
    bool moraleActive, bool nonMoraleEdgeActive) noexcept {
    KatanaHudEffectsLayout layout{};
    if (!moraleActive || nonMoraleEdgeActive) {
        layout.refU = 0.5f;
        layout.refV = 0.5f;
    }
    return layout;
}

class KatanaEyeCameras {
public:
    // Both transforms start with the same unpublished native camera. A bad
    // projection or tracking pose discards the pair before any engine write.
    static std::optional<KatanaEyeCameras> Build(std::span<const std::byte> nativeCamera,
                                               const XrPosef& anchor,
                                               const std::array<XrView, 2>& eyes,
                                               float unitsPerMeter,
                                               bool symmetricProjection = false) noexcept;

    // Applies per-eye view displacement while preserving the camera's authored
    // framing. In asymmetric mode (symmetricProjection == false), applies the
    // crop-equivalent scale and optical-axis shift so screen-edge VFX (views[1]/views[7])
    // stay aligned across both eyes instead of diverging across the optical axis.
    static std::optional<KatanaEyeCameras> BuildPreservingProjection(std::span<const std::byte> nativeCamera,
                                                                     const XrPosef& anchor,
                                                                     const std::array<XrView, 2>& eyes,
                                                                     float unitsPerMeter,
                                                                     bool symmetricProjection = false) noexcept;

    // Anchors View 1 (views[1]/views[7]) onto the world-locked yaw-only 4:3 curved
    // HUD cylinder using each eye's OpenXR symmetric bounding frustum so HUD-bound
    // effects (such as morale-change bottom-right VFX 0x280/0x281) stay glued to
    // the curved HUD instead of floating head-locked in front of the eyes.
    static std::optional<KatanaEyeCameras> BuildHudAligned(std::span<const std::byte> nativeCamera,
                                                           const XrPosef& anchor,
                                                           const std::array<XrView, 2>& eyes,
                                                           float unitsPerMeter,
                                                           const KatanaHudEffectsLayout& layout = {},
                                                           bool symmetricProjection = false) noexcept;

    // Apply only the optical fields to the engine's own camera storage.
    bool Write(std::size_t eye, std::span<std::byte> nativeCamera) const noexcept;
    bool MatchesView(std::size_t eye, std::span<const std::byte> view) const noexcept;

    // Writes Katana's 128-byte CPU culling frustum ([View + 0x3980..0x39FF]) as a
    // pulled-back binocular union covering BOTH eye frustums so engine cullers that
    // hardcode views[0] (or View 1 morale effects on views[1]) never clip objects at
    // either eye's outer asymmetric edge or during rapid head turns.
    bool WriteBinocularCullingFrustum(std::span<std::byte, 0x80> frustum,
                                      bool reverseDepth = true,
                                      bool dxZeroToOneDepth = true,
                                      float fovPadding = 1.20f) const noexcept;

    // Populates a headerless 0x140-byte CameraFields block with the pulled-back
    // binocular union view/projection covering BOTH eyes (used for OcclUpdateAll
    // at 0x1EB8B80 so software occluder culling stays conservative across both eyes).
    bool BuildBinocularCullingCameraFields(std::span<std::byte, 0x140> outCameraFields,
                                           float fovPadding = 1.25f) const noexcept;

    // Copies the 64-byte row-vector View matrix (+0x80..+0xBF) of eye 0 or 1.
    bool CopyEyeViewMatrix(std::size_t eye, std::span<std::byte, 64> outView) const noexcept;

    // Builds the 64-byte pulled-back binocular union ViewProjection matrix
    // enclosing both stereo eyes (used by OldEffect::IsEmitterCulled 0x241F23C).
    bool BuildBinocularCullingViewProj(std::span<std::byte, 64> outViewProj,
                                       float fovPadding = 1.60f) const noexcept;

private:
    std::array<KatanaCameraBasis, 2> cameras_{};
};

// Ring cache mapping recent stereo eye pairs' 64-byte View matrices to their
// shared pulled-back binocular union ViewProjection matrix so per-eye worker-
// thread cullers (OldEffect::IsEmitterCulled at 0x241F23C) test the exact same
// wide frustum on Left and Right eyes (preventing one-eye arrow rain & VFX pops).
class KatanaBinocularCullVpCache {
public:
    void RecordPair(std::span<const std::byte, 64> leftView,
                    std::span<const std::byte, 64> rightView,
                    std::span<const std::byte, 64> unionViewProj) noexcept;
    bool TryLookupUnionViewProj(std::span<const std::byte, 64> eyeView,
                                std::array<std::byte, 64>& outUnionViewProj) const noexcept;
    void Reset() noexcept;

private:
    struct Entry {
        std::array<std::byte, 64> leftView{};
        std::array<std::byte, 64> rightView{};
        std::array<std::byte, 64> unionViewProj{};
        bool valid{};
    };
    static constexpr std::size_t kCapacity = 8;
    std::array<Entry, kCapacity> entries_{};
    std::size_t nextSlot_{};
};

// Applies one eye to an unpublished camera for the verified Katana layout.
// The camera is untouched if its matrices or the tracking data are unsuitable.
bool ApplyKatanaEye(std::span<std::byte> camera, const XrPosef& anchor,
                    const XrView& eye, float unitsPerMeter,
                    const KatanaCameraBasis* sharedBasis = nullptr,
                    bool symmetricProjection = false) noexcept;

// Checks whether a camera's near/far depth range represents a 3D gameplay,
// world-map, or close-up/cutscene perspective camera (rather than 2D UI).
bool IsKatanaGameplayDepthRange(float nearPlane, float farPlane) noexcept;

// Normalizes a symmetric reverse-depth 3D perspective camera (Title, Menus,
// Briefing, Pause, Camp, Cutscene/Loading 2D backdrop) from a non-16:9 XR
// render-target aspect (e.g. portrait 3072x3264) back to targetAspect (16:9)
// so fullscreen HdrOutput blits onto the 16:9 desktop backbuffer / OpenXR 2D
// quad with exact 1:1 square proportions and zero buffer reallocation.
bool NormalizeKatanaFlat2dAspect(std::span<std::byte> camera,
                                 float targetAspect = 16.0f / 9.0f,
                                 float expectedSourceAspect = 0.0f) noexcept;

// Updates a visual culling camera copy to follow the cyclopean VR head pose
// with a conservative wide symmetric union FOV covering both eyes.
bool ApplyKatanaHeadCullingCamera(std::span<std::byte> camera, const XrPosef& anchor,
                                  const std::array<XrView, 2>& eyes, float unitsPerMeter,
                                  float fovPadding = 1.30f) noexcept;

// Updates a world-to-screen overhead UI camera copy to follow the cyclopean VR
// head pose with a symmetric union FOV whose aspect matches canvasAspect (16:9),
// enclosing 100% of both eyes while keeping 1:1 square UI pixels.
bool ApplyKatanaHeadOverheadW2sCamera(std::span<std::byte> camera, const XrPosef& anchor,
                                      const std::array<XrView, 2>& eyes, float unitsPerMeter,
                                      float canvasAspect = 16.0f / 9.0f) noexcept;

// Same as ApplyKatanaHeadCullingCamera for a headerless stack CameraFields
// block (eye at +0x00, view at +0x70, proj at +0xB0, viewProj at +0xF0).
bool ApplyKatanaHeadCullingCameraNoHeader(std::span<std::byte> cameraNoHeader,
                                          const XrPosef& anchor,
                                          const std::array<XrView, 2>& eyes,
                                          float unitsPerMeter,
                                          float fovPadding = 1.30f) noexcept;

// Stabilizes a copied Katana shadow-builder stack camera (header at +0x00,
// CameraFields at +0x10, roll at +0x150, dirty flags at +0x160/+0x161) against
// HMD pitch, roll, micro-yaw, micro-translation, and off-center asymmetric
// projections so CSM cascades, split planes, and static shadow caches stay
// world-stable across head movement and identical between symmetric and
// asymmetric VR projections.
bool StabilizeKatanaShadowCamera(std::span<std::byte> camera,
                                 std::span<const std::byte, 48> gameplayEyeAtUp,
                                 bool markDirty = true) noexcept;

// Builds a head-independent right-handed rigid View (world-to-camera) and
// InvView (camera-to-world) matrix pair from the pre-VR gameplay camera's
// (eye, at, up) vectors (48 bytes = 3 x XMFLOAT4). Locks billboard orientation
// completely to the gameplay camera while keeping each eye's true stereo ViewProj.
bool BuildKatanaFixedBillboardViewPair(std::span<const std::byte, 48> gameplayEyeAtUp,
                                       std::span<std::byte, 64> outView,
                                       std::span<std::byte, 64> outInvView) noexcept;

// Builds a stabilized right-handed rigid View, InvView, and (eye, at, up) triple
// for 3D mist/cloud/smoke/fire billboards across all scenes:
// - Origin stays anchored to gameplayEye (exact L/R eye parity).
// - fullLock == true (default across World Map, battlefields, and inns):
//   orientation is completely locked to gameplayEyeAtUp (0 deg spin on head turn).
// - fullLock == false: upright cylindrical yaw-only mode (0 deg roll, 0 deg pitch,
//   1:1 cyclopean horizontal yaw).
bool BuildKatanaStabilizedBillboardViewPair(std::span<const std::byte, 48> gameplayEyeAtUp,
                                            std::span<const float, 3> cyclopeanHeadForward,
                                            bool fullLock,
                                            std::span<std::byte, 64> outView,
                                            std::span<std::byte, 64> outInvView,
                                            std::span<std::byte, 48> outStabilizedEyeAtUp) noexcept;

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


// Same symmetric frustum as the native world-to-screen camera.
bool KatanaHeadTangents(const std::array<XrView, 2>& eyes, float padding,
                        float& tanX, float& tanY) noexcept;
// Aspect-matched (e.g. 16:9) symmetric union tangents enclosing both VR eyes
// so #328 W2S and unowned overhead UI preserve 1:1 square aspect on portrait HMDs.
bool KatanaOverheadHeadTangents(const std::array<XrView, 2>& eyes, float padding,
                                float canvasAspect, float& tanX, float& tanY) noexcept;

// Builds a pulled-back binocular union row-vector ViewProjection matrix (reverse-Z,
// DX [0, 1] depth) whose 6 frustum planes strictly enclose every 3D point visible
// to either leftCamera or rightCamera across [nearPlane, farPlane].
bool BuildKatanaBinocularUnionViewProj(std::span<const std::byte> leftCamera,
                                       std::span<const std::byte> rightCamera,
                                       std::span<std::byte, 64> outViewProj,
                                       float fovPadding = 1.20f) noexcept;

// Writes Katana's 128-byte culling frustum layout at [View + 0x3980..0x39FF],
// matching Frustum::SetFromViewProj (0x1424D2740) + 0x1424D2440 bit-for-bit:
//   [+0x00..+0x5F]: 6 unit-normal outward planes (Left, Right, Bottom, Top, Near, Far)
//   [+0x60..+0x77]: 6 x 4 sign-index bytes (plane[i].{x,y,z} < 0 ? 1 : 0)
bool WriteKatanaCullingFrustumFromViewProj(std::span<std::byte, 0x80> frustum,
                                           std::span<const std::byte, 64> viewProj,
                                           bool reverseDepth = true,
                                           bool dxZeroToOneDepth = true) noexcept;

}  // namespace dwvr
