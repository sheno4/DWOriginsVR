#pragma once

#include "katana_native_views.hpp"
#include "katana_stereo.hpp"

#include <safetyhook.hpp>

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
#include <span>

namespace dwvr::native_views_detail {

inline constexpr std::uint32_t kRightEyeBit = 1u << kKatanaStereoRightSlot;
inline constexpr std::uint32_t kEyeMask = 1u | kRightEyeBit;
inline constexpr std::uint32_t kLeftEffectsBit = 1u << kKatanaEffectsLeftSlot;
inline constexpr std::uint32_t kRightEffectsBit = 1u << kKatanaEffectsRightSlot;
inline constexpr std::uint32_t kEffectsMask = kLeftEffectsBit | kRightEffectsBit;
inline constexpr std::size_t kBuiltSlots = 0x19870;
inline constexpr std::size_t kActivePackage = 0x18610;
inline constexpr std::size_t kViewSlots = 0x158;
inline constexpr std::size_t kCameraPayload = 0x10;
inline constexpr std::size_t kCameraHistoryStride = 0x150;
inline constexpr std::size_t kSceneCameraHistory = 0x198a0;
inline constexpr std::size_t kSceneOlderCameraHistory = 0x1c2a0;
inline constexpr std::size_t kPackageCameraHistory = 0x950;
inline constexpr std::size_t kPackageOlderCameraHistory = 0x3350;
inline constexpr std::size_t kStaticTerrainVtable = 0x353ebb0;
inline constexpr float kUnitsPerMeter = static_cast<float>(DWORIGINSVR_KATANA_UNITS_PER_METRE);
static_assert(kUnitsPerMeter > 0.0f);

using TrackingClock = std::chrono::steady_clock;
inline constexpr auto kMaxTrackingAge = std::chrono::milliseconds(250);

struct Request {
    StereoFrame frame;
    XrPosef anchor;
    std::uintptr_t scene;
    TrackingClock::time_point sampledAt;
};

struct Job {
    std::optional<Request> request;
    std::uintptr_t stack{};
    std::uintptr_t scene{};
    std::uintptr_t manager{};
    std::uintptr_t package{};
    std::optional<KatanaEyeCameras> cameras;
    std::optional<KatanaEyeCameras> effectsCameras;
    std::array<const std::byte*, 2> views{};
    std::array<const std::byte*, 2> effectsViews{};
    std::array<KatanaCameraPayload, 2> eyeCameraPayloads{};
    std::uint64_t eyeTrackingOrigin{};
    std::uint32_t eyeCameraMask{};
    std::uintptr_t primaryHdri{};
    std::uintptr_t primaryViewParam{};
    std::uintptr_t activeStackCamFields{};
    std::uint32_t shadowGroup{};
    std::uint32_t shadowmapType{};
    std::uint32_t cameraMask{};
    std::uint32_t historyWrites{};
    std::uint32_t cullMask{};
    std::array<std::byte, 48> gameplayEyeAtUp{};
    std::array<float, 3> cyclopeanHeadForward{};
    bool hasGameplayEyeAtUp{};
    bool hasPrimaryCamera{};
    bool cullEntered{};
    bool rightOwnerReady{};
    bool rightEffectsOwnerReady{};
    bool captureRequested{};
};

enum class RegistrationStage : std::uint32_t {
    PlaceableRegistration,
    WorldRegistration,
    WorldPostHiddenRegistration,
    WorldOpacityParity,
    StaticTerrainRegistration,
    SceneLightRegistration,
    SceneSubmitRegistration,
    FrustumCheckRegistration,
    ShadowMaskRegistration,
    OldEffectMergeMask,
    ViewLightBuildSynced,
    HeadCullingFrustum,
    HeadCullingSoldiers,
    HeadCullingBattleObjects,
    HeadCullingUnitModels,
    HeadCullingCharPriority,
    HeadCullingEffectsVisibility,
    HeadCullingEffectInstanceFade,
    HeadCullingProjectileVfx,
    HeadCullingSceneFrustum,
    HeadCullingScreenChecks,
    HeadTrackedUiDepth,
    RightHiddenMaskCleared,
    RightEffectsRegistration,
    RightPreExposureSynced,
};

struct Site {
    std::size_t rva;
    std::span<const std::uint8_t> bytes;
    void (*callback)(SafetyHookContext&) noexcept;
};

template <typename T>
inline T Read(std::uintptr_t address) noexcept {
    T result{};
    std::memcpy(&result, reinterpret_cast<const void*>(address), sizeof(result));
    return result;
}

extern std::atomic<bool> ready;
extern std::atomic<std::uintptr_t> selectedScene;
extern std::atomic<std::uintptr_t> inFlightStereoScene;
extern std::atomic<std::uintptr_t> inFlightStereoPackage;
extern HMODULE imageModule;
extern SRWLOCK handoff;
extern std::optional<Request> pending;
extern std::optional<Request> tracking;
extern std::atomic<std::uint64_t> statPairsReady;
extern std::atomic<std::uint64_t> statPairsUnculled;
extern std::atomic<std::uint64_t> statPairsMissedHandoff;
extern std::atomic<std::uint64_t> statMonoSkippedRight;
extern thread_local Job job;

HMODULE GetNativeViewImage() noexcept;
void MarkInFlightStereoPackage(std::uintptr_t scene, std::uintptr_t package) noexcept;
void ClearInFlightStereoPackage(std::uintptr_t package) noexcept;
bool HasPreparedStereoViews(std::uintptr_t scene) noexcept;
bool HasPreparedStereoPackage(std::uintptr_t packageAddress) noexcept;
bool HasPreparedRightEffects(std::uintptr_t scene) noexcept;
bool TryGetActiveHeadTracking(XrPosef& outAnchor, std::array<XrView, 2>& outEyes,
                              std::uintptr_t* outScene = nullptr) noexcept;
bool FirstRegistrationReport(RegistrationStage stage) noexcept;
void StoreRenderedCameraHistory(std::uint32_t slot, std::size_t eye, const std::byte* view) noexcept;
void RecordPostBuildLightCamera(const std::byte* view, std::uintptr_t package, bool isPrimaryEye,
                                std::span<const std::byte, 48> gameplayEyeAtUp,
                                std::span<const std::byte, 64> renderedViewMatrix,
                                std::span<const float, 3> headForward) noexcept;
bool TryGetPostBuildLightCamera(std::uintptr_t view, std::array<std::byte, 48>& outGameplayEyeAtUp) noexcept;
bool TryGetPostBuildLightCameraOrMatrix(std::uintptr_t camera, std::span<const std::byte, 64> viewMatrix,
                                        std::array<std::byte, 48>& outGameplayEyeAtUp) noexcept;
bool TryGetBillboardCameraBasis(std::uintptr_t camera, std::span<const std::byte, 64> viewMatrix,
                                std::array<std::byte, 48>& outGameplayEyeAtUp,
                                std::array<float, 3>& outHeadForward) noexcept;
void RecordBinocularCullViewProj(const KatanaEyeCameras& cameras, float fovPadding) noexcept;
bool TryClaimPostBuildLightUpdate(std::uintptr_t view, std::uintptr_t lightPayload) noexcept;
bool PublishCompletedJob(std::uintptr_t package, std::uintptr_t view, bool publishedBothViews,
                         bool stereoViewsReady, bool& currentRequest) noexcept;
std::span<const Site> GetKatanaSceneRegistrationSites() noexcept;
std::span<const Site> GetKatanaHeadCullingSites() noexcept;

}  // namespace dwvr::native_views_detail
