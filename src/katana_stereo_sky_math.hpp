#pragma once

#include "katana_stereo_camera.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>

namespace dwvr {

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


// The far sky has no IPD parallax. Use one midpoint and atmosphere
// height per pass and the optical axes of the corresponding rendered eye.
bool CenterKatanaSkyCamera(std::span<std::byte> camera, std::span<const std::byte> eye,
                           std::span<const std::byte> otherEye,
                           const KatanaCameraBasis* pairedSky = nullptr) noexcept;

// NatureSky's four world-space far-minus-near vectors, TL/BL/TR/BR.
// Each pass owns its data. Retain native length and the fourth component.
struct KatanaSkyRays {
    std::array<float, 2> inputError{};
    std::optional<float> primaryScale;
    unsigned eyes{};
    bool Align(unsigned eye, std::span<const std::byte> camera,
               std::span<std::byte, 64> corners) noexcept;
};

// NatureSky consumes one of sixteen sample phases on each executed update.
// Keep this state local to one wrapper invocation, including on scene cuts.
struct KatanaCloudSample {
    std::uint32_t phase{};
    std::array<std::byte, 32> offsets{};

    bool operator==(const KatanaCloudSample&) const noexcept = default;
};
static_assert(sizeof(KatanaCloudSample) == 0x24);

// All 28 dynamic wind accumulators ticked by CloudWindTick (0x25E8800) on
// CloudState ([env+0x1B38]) and their 28 wrap periods:
//   [0..19]:  2 x (base.xyz, detail.xyz, distort.xy, layerWeather.xy)
//   [20..27]: weather1.xy, weather2.xy, cirrus.xy, cirrusWarp.xy
struct KatanaCloudWindState {
    static constexpr std::size_t kCount = 28;
    std::array<float, kCount> offset{};
    std::array<float, kCount> period{};
};

struct KatanaCloudWindPair {
    std::optional<KatanaCloudWindState> primary{};
    std::uintptr_t primaryState{};
    bool aligned{};
    bool rejected{};
    float maxDelta{};
    bool Match(unsigned eye, std::uintptr_t stateAddress, KatanaCloudWindState& values) noexcept;
};

// Absolute UV origins used by VCLOUD (0x2616880):
//   [0..19]:  2 x (base.xyz, detail.xyz, distort.xy, layerWeather.xy)
//   [20..27]: cirrus.xy, cirrusWarp.xy, weather1.xy, weather2.xy
struct KatanaCloudCoordinates {
    static constexpr std::size_t kPerLayer = 10;
    static constexpr std::size_t kGlobalStart = 2 * kPerLayer;
    static constexpr std::size_t kGlobalCount = 8;
    static constexpr std::size_t kTotal = kGlobalStart + kGlobalCount;
    std::array<float, kTotal> offset{}, scale{};
    unsigned layers{};
};
struct KatanaCloudCoordinatePair {
    std::array<std::optional<KatanaCloudCoordinates>, 2> primary{};
    unsigned seen{}, aligned{}, rejected{};
    float maxDelta{};
    bool Match(unsigned eye, unsigned path, KatanaCloudCoordinates& values) noexcept;
};

// A cloud renderer can be reused for two draws of the same stereo pair.
// Keep only a value snapshot, never dereference the saved identity.
struct KatanaCloudHistoryPair {
    using Matrix = std::array<std::byte, 64>;
    struct Input {
        std::uintptr_t renderer{};
        Matrix previous{};
    };
    std::array<Input, 2> inputs{};
    Matrix primaryVp{};
    unsigned seen{}, shared{}, changed{}, restored{};

    void Match(unsigned eye, unsigned path, std::uintptr_t renderer,
               std::span<const std::byte, 64> current, std::span<std::byte, 64> previous) noexcept;
};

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

// Copy asymmetric lens terms scaled by (-target._34) for far-normalized
// projection matrices (e.g. OldEffect second projection where _34 == -1/far).
bool ApplyKatanaAsymmetricFarNormalizedLens(std::span<std::byte> targetProjection,
                                            std::span<const std::byte> sourceProjection) noexcept;

// Shear row 2 (back axis) of a row-vector View^-1 matrix so symmetric ray
// rebuilders (ndc_x * tanX * d, ndc_y * tanY * d, -d, 1) * invView produce
// exact asymmetric world-space positions while keeping R0, R1, and camPos (R3).
//   R2' = R2 - (P._31 / P._11) * R0 - (P._32 / P._22) * R1
bool ApplyKatanaAsymmetricInvViewShear(std::span<const float, 4> row0,
                                       std::span<const float, 4> row1,
                                       std::span<float, 4> row2,
                                       std::span<const std::byte> sourceProjection) noexcept;

// Shear row 2 in-place on a 64-byte row-vector View^-1 matrix buffer.
bool ApplyKatanaAsymmetricInvViewShearMatrix(std::span<std::byte> invViewMatrix,
                                             std::span<const std::byte> sourceProjection) noexcept;

// Compute the symmetric SSAO screen-space radius scale (-1 / P._11) from an
// asymmetric UV-to-view ray whose rayX == 2 / P._11, fixing L/R radius mismatch
// when SSAO reads rayZ == (-1 + P._31) / P._11.
bool ComputeKatanaAsymmetricSsaoRadiusScale(float rayX, float rayY, float rayZ,
                                            float& outScale) noexcept;

// Compute conservative half-tangent bounds (1 + |_31|) / _11 and
// (1 + |_32|) / _22 so symmetric frustum consumers cover off-center VR eyes.
bool ComputeKatanaAsymmetricMaxTan(std::span<const std::byte> projection,
                                   float& outTanX, float& outTanY) noexcept;

// Compute a single widened tanY = max(maxTanY, maxTanX / aspect) for shadow
// caster culling code that derives both half-height = tanY*far and
// half-width = aspect*tanY*far from a single tan(vfov/2) scalar.
bool ComputeKatanaAsymmetricWidenTanY(std::span<const std::byte> projection,
                                      float aspect, float currentTanY,
                                      float& outTanY) noexcept;

// Maps a symmetric NDC [-1, +1] (+X right, +Y up) radial-blur center into the
// active eye's asymmetric NDC [-1, +1] so the blur radiates from the same 3D
// optical axis in both eyes (for (0, 0), maps to (-P._31, -P._32)).
// Returns false when the projection is symmetric or invalid.
bool ComputeKatanaAsymmetricRadialBlurCenterNdc(std::span<const std::byte> projection,
                                                float inNdcX, float inNdcY,
                                                float& outNdcX, float& outNdcY) noexcept;

// Shifts Composite2's cbComposite.g_vRadialBlurCenter ([rbx+0x80/+0x84], where
// the shader evaluates (2*uv - 1) - center) by (-P._31 * uScale, +P._32 * vScale)
// after Katana's version >= 4 viewport remap at 0x1428A6704..0x1428A6752.
bool ShiftKatanaAsymmetricComposite2RadialBlurCenter(std::span<const std::byte> projection,
                                                     float uScale, float vScale,
                                                     float& inOutCenterX,
                                                     float& inOutCenterY) noexcept;

// Neutralizes Composite2's hardcoded-(0.5, 0.5) radial vignette weight
// (cbComposite.g_vLimbDarkenningInfo.w / LimbDarkenningLinFade at [rbx+0x5C]).
// In Composite2 PS (cb2[5]), radial vignette has no center-offset uniform and
// skips cleanly when !(0.0f < cb2[5].w), eliminating asymmetric nasal-edge
// darkening mismatch and VR peripheral dark rings.
bool NeutralizeKatanaStereoLimbDarkenningWeight(std::span<const std::byte> projection,
                                                float& inOutWeight) noexcept;

// Computes the exact angular screen width/height aspect ratio (P._22 / P._11)
// from an active VR eye projection for plLensFlare cbFlare2[2].xy (0x2893D53),
// keeping sun-centered DrawStarBurstPS diffraction rays circular on portrait VR eyes.
bool ComputeKatanaStereoLensFlareAspect(std::span<const std::byte> projection,
                                        float& outAspect) noexcept;

// Zeroes plLensFlare cbFlare2[3] (LensHaloInfo0 at [rcx+0x30..0x3C]) in stereo VR
// so screen-center circular lens halos cannot split into misaligned L/R double rings
// under asymmetric VR projection.
bool NeutralizeKatanaStereoLensHalo(std::span<const std::byte> projection,
                                    std::span<float, 4> inOutHaloInfo) noexcept;

// Remaps Composite2's VerticalLimbDarkenningTopInfo/BottomInfo (cb2[25..26],
// [rbx+0x190..+0x1AF]) from asymmetric eye vertical UV space into symmetric
// bounding-frustum vertical angle space so top/bottom gradients evaluate at
// identical 3D elevation angles without creeping downward on smaller upper FOV.
// Returns false when P._32 == 0, invalid, or neither vertical fade is active.
bool RemapKatanaAsymmetricComposite2VerticalLimbDarkenning(
    std::span<const std::byte> projection,
    float vOffset, float vScale,
    float topWeight, float& inOutTopStart, float& inOutTopInvSpan,
    float botWeight, float& inOutBotStart, float& inOutBotInvSpan) noexcept;

// Compare two 4x4 projection matrices while tolerating temporal subpixel
// jitter in _31 (index 8) and _32 (index 9).
bool MatchesKatanaProjectionIgnoringJitter(std::span<const std::byte> a,
                                           std::span<const std::byte> b,
                                           float jitterTolerance = 0.01f) noexcept;

}  // namespace dwvr
