#include "katana_native_views.hpp"

#include "katana_right_slot.hpp"
#include "katana_stereo.hpp"
#include "log.hpp"
#include "mod.hpp"

#include <safetyhook.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <memory>
#include <span>

namespace dwvr {
namespace {

constexpr std::uint32_t kRightEyeBit = 1u << kKatanaStereoRightSlot;
constexpr std::uint32_t kEyeMask = 1u | kRightEyeBit;
constexpr std::uint32_t kLeftEffectsBit = 1u << kKatanaEffectsLeftSlot;
constexpr std::uint32_t kRightEffectsBit = 1u << kKatanaEffectsRightSlot;
constexpr std::size_t kRegisteredSlots = 0x19860;
constexpr std::size_t kSceneTaskMask0 = 0x19864;
constexpr std::size_t kSceneTaskMask1 = 0x19868;
constexpr std::size_t kSceneTaskMask2 = 0x1986c;
constexpr std::size_t kBuiltSlots = 0x19870;
constexpr std::size_t kActivePackage = 0x18610;
constexpr std::size_t kViewSlots = 0x158;
constexpr std::size_t kStackCameraSize = 0x3980;
constexpr std::size_t kStackCameraCtorRva = 0x9d78c0;
constexpr std::size_t kStackCameraCopyRva = 0x9d05a0;
constexpr std::size_t kStackCameraCopyBodyOffset = 0x0a;
constexpr std::size_t kStackCameraDtorRva = 0x9d7640;
constexpr std::size_t kGlobalSceneUpdateRva = 0x1cff699;
constexpr std::size_t kGlobalSceneSkipTargetRva = 0x1cff92a;
constexpr std::size_t kViewParamReadRva = 0x1cffdae;
constexpr std::size_t kCameraPayload = 0x10;
constexpr std::size_t kCameraRollOffset = 0x150;
constexpr std::size_t kCameraHistoryStride = 0x150;
constexpr std::size_t kSceneCameraHistory = 0x198a0;
constexpr std::size_t kSceneOlderCameraHistory = 0x1c2a0;
constexpr std::size_t kPackageCameraHistory = 0x950;
constexpr std::size_t kPackageOlderCameraHistory = 0x3350;
constexpr std::size_t kViewRect = 0x1e9c;
constexpr std::size_t kCameraShadowGroup = 0xdcc;
constexpr std::size_t kShadowmapType = 0xe10;
constexpr std::size_t kStaticTerrainVtable = 0x353ebb0;
constexpr std::size_t kHdriProviderVtable = 0x3362d20;
constexpr std::size_t kSkyMaterialSource = 0x2408;
constexpr std::size_t kCloudMaterial = 0x23e0;
constexpr std::size_t kCloudDetailMaterial = 0x23e8;
constexpr std::uint32_t kWorldDrawShadowmapType = 11;
constexpr float kUnitsPerMeter = static_cast<float>(DWORIGINSVR_KATANA_UNITS_PER_METRE);
using TrackingClock = std::chrono::steady_clock;
constexpr auto kMaxTrackingAge = std::chrono::milliseconds(250);
static_assert(kUnitsPerMeter > 0.0f);

// These sites are in the same native view-production job. The constructor
// runs inside the job's synchronous view-build call, before any culling.
constexpr std::uint8_t kBeginBytes[]{0xe8, 0xeb, 0x55, 0x22, 0x00, 0x4c, 0x8b, 0xb6};
constexpr std::uint8_t kCameraHdriBytes[]{0x48, 0x89, 0x45, 0xd0, 0x48, 0x8b, 0x43, 0x20};
constexpr std::uint8_t kSavedCameraHistoryBytes[]{0x4d, 0x85, 0xed, 0x0f, 0x84, 0x27, 0x01, 0x00, 0x00};
constexpr std::uint8_t kCameraBytes[]{0x8b, 0x45, 0x88, 0xf7, 0xd0, 0x21, 0x45, 0x8c};
constexpr std::uint8_t kPublishViewBytes[]{0xe8, 0x92, 0x34, 0x01, 0x00, 0x48, 0x8b, 0x5d, 0xd0};
constexpr std::uint8_t kCullMaskBytes[]{0x4c, 0x89, 0xa4, 0x24, 0xf0, 0x00, 0x00, 0x00, 0x45, 0x33, 0xe4};
constexpr std::uint8_t kCulledBytes[]{0x8b, 0xc7, 0xf7, 0xd0, 0x23, 0xe8, 0x41, 0xff, 0xc4, 0xd1, 0xc7};
constexpr std::uint8_t kFinishBytes[]{0x48, 0x8b, 0x8c, 0x24, 0xe0, 0x00, 0x00, 0x00, 0x48, 0x33, 0xcc};
// These calls pass the effective opaque, alpha and shadow registration masks
// to a native scene provider. The preceding filters have already run.
constexpr std::uint8_t kWorkerRegistrationBytes[]{0xff, 0x50, 0x30, 0x48, 0x8b, 0x05, 0xf1, 0x3d, 0x0e, 0x02};
constexpr std::uint8_t kListRegistrationBytes[]{0xff, 0x50, 0x30, 0x48, 0x8b, 0x05, 0xa1, 0x15, 0x0e, 0x02};
constexpr std::uint8_t kListAltRegistrationBytes[]{0xff, 0x50, 0x30, 0x48, 0x8b, 0x05, 0x6d, 0x14, 0x0e, 0x02};
constexpr std::uint8_t kDynamicRegistrationBytes[]{0xff, 0x50, 0x30, 0x48, 0x8b, 0x05, 0x07, 0xa5, 0x1b, 0x02};
constexpr std::uint8_t kWorldRegistrationBytes[]{0x8b, 0x85, 0x88, 0x3b, 0x00, 0x00, 0x89, 0x85, 0x0c, 0x01, 0x00, 0x00};
constexpr std::uint8_t kStaticTerrainMaskBytes[]{0x45, 0x85, 0xe4, 0x0f, 0x84, 0x6f, 0x01, 0x00, 0x00};
constexpr std::uint8_t kSceneLightMaskBytes[]{0x4d, 0x8d, 0x4d, 0x18, 0x0f, 0x84, 0x8e, 0x01, 0x00, 0x00};
constexpr std::uint8_t kDirectionalMaskBytes[]{0x4d, 0x8d, 0x47, 0x18, 0x0f, 0x84, 0xdc, 0x00, 0x00, 0x00};
constexpr std::uint8_t kDirectionalAltMaskBytes[]{0x4c, 0x8b, 0xb0, 0x10, 0x86, 0x01, 0x00, 0x0f, 0x84, 0xc6, 0x00, 0x00, 0x00};
// The primary camera setup and the separate environment task include both slots.
constexpr std::uint8_t kPrimarySlotsBytes[]{0x45, 0x85, 0xd2, 0x74, 0x3a, 0x41, 0x83, 0xfa, kKatanaStereoRightSlot, 0x74, 0x34};
constexpr std::uint8_t kPrimaryEnvironmentMaskBytes[]{0x83, 0xe3, kEyeMask};
// 0x1C7DBB0's native viewport accessor reads x, y, width and height as floats.
constexpr std::uint8_t kViewRectBytes[]{0xf3, 0x0f, 0x10, 0x8a, 0x9c, 0x1e, 0x00, 0x00};
// The stock camera stores ShadowLightGroupID in its cached frame parameters.
// Its getter copies the cache from owner+0x2e40, so +0x3c0c becomes +0xdcc.
constexpr std::uint8_t kStoreShadowGroupBytes[]{0x89, 0x87, 0x0c, 0x3c, 0x00, 0x00};
constexpr std::uint8_t kCopyCameraParamsBytes[]{0x48, 0x8d, 0x93, 0x40, 0x2e, 0x00, 0x00};
constexpr std::uint8_t kCopySkyResourceBytes[]{0x48, 0x8b, 0x83, 0x00, 0x24, 0x00, 0x00,
                                              0x48, 0x89, 0x87, 0x00, 0x24, 0x00, 0x00,
                                              0x48, 0x8b, 0x83, 0x08, 0x24, 0x00, 0x00,
                                              0x48, 0x89, 0x87, 0x08, 0x24, 0x00, 0x00};
constexpr std::uint8_t kRetainSkyResourceBytes[]{0x48, 0x8b, 0x95, 0xd0, 0x24, 0x00, 0x00, 0x48, 0x85, 0xd2,
                                                0x74, 0x08, 0x48, 0x8b, 0xce, 0xe8, 0xe4, 0x12, 0x1c, 0x00,
                                                0x48, 0x8b, 0x95, 0xd8, 0x24, 0x00, 0x00, 0x48, 0x85, 0xd2,
                                                0x74, 0x08, 0x48, 0x8b, 0xce, 0xe8, 0xd0, 0x12, 0x1c, 0x00};
constexpr std::uint8_t kCloneSkyMaterialSourceBytes[]{0x4d, 0x8b, 0x91, 0x08, 0x24, 0x00, 0x00, 0x48, 0x89,
                                                       0x5c, 0x24, 0x50, 0x4d, 0x85, 0xd2, 0x74, 0x52};
constexpr std::uint8_t kCloneSkyMaterialCallBytes[]{0xe8, 0x74, 0xf9, 0x02, 0x00};
constexpr std::uint8_t kCopyCloudMaterialBytes[]{0x48, 0x8b, 0x83, 0xe0, 0x23, 0x00, 0x00,
                                                0x48, 0x89, 0x87, 0xe0, 0x23, 0x00, 0x00,
                                                0x48, 0x8b, 0x83, 0xe8, 0x23, 0x00, 0x00,
                                                0x48, 0x89, 0x87, 0xe8, 0x23, 0x00, 0x00};
constexpr std::uint8_t kRetainCloudMaterialBytes[]{0x48, 0x8b, 0x95, 0xb0, 0x24, 0x00, 0x00, 0x48,
                                                  0x85, 0xd2, 0x74, 0x08, 0x48, 0x8b, 0xce, 0xe8,
                                                  0x34, 0x13, 0x1c, 0x00,
                                                  0x48, 0x8b, 0x95, 0xb8, 0x24, 0x00, 0x00, 0x48,
                                                  0x85, 0xd2, 0x74, 0x08, 0x48, 0x8b, 0xce, 0xe8,
                                                  0x20, 0x13, 0x1c, 0x00};
constexpr std::uint8_t kCopyViewShadowGroupBytes[]{0x8b, 0x83, 0xcc, 0x0d, 0x00, 0x00,
                                                  0x89, 0x86, 0xcc, 0x0d, 0x00, 0x00};
constexpr std::uint8_t kWorldDrawShadowProfileBytes[]{
    0xc7, 0x83, 0x10, 0x0e, 0x00, 0x00, 0x0b, 0x00, 0x00, 0x00,
    0xc7, 0x83, 0x5c, 0x0e, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00,
    0xc7, 0x83, 0x60, 0x0e, 0x00, 0x00, 0x80, 0x00, 0x00, 0x00,
    0xc7, 0x83, 0x64, 0x0e, 0x00, 0x00, 0x00, 0x02, 0x00, 0x00,
};
constexpr std::uint8_t kCopyShadowmapTypeBytes[]{
    0x8b, 0x83, 0x10, 0x0e, 0x00, 0x00, 0x89, 0x86, 0x10, 0x0e, 0x00, 0x00,
};
constexpr std::uint8_t kStackCameraCtorBytes[]{
    0x48, 0x89, 0x4c, 0x24, 0x08, 0x53, 0x56, 0x57, 0x48, 0x83, 0xec, 0x40, 0x48, 0xc7, 0x44, 0x24,
};
// Verify the body past +0x0a because camera_probe.cpp installs a MinHook
// entry detour at 0x9d05a0 before InstallKatanaNativeViewProducer runs.
constexpr std::uint8_t kStackCameraCopyBodyBytes[]{
    0x48, 0x8b, 0xda, 0x48, 0x8b, 0xf9, 0xe8, 0xeb, 0x07, 0x99, 0xff, 0x8b, 0x83, 0x70, 0x01, 0x00,
};
constexpr std::uint8_t kStackCameraDtorBytes[]{
    0x40, 0x53, 0x48, 0x83, 0xec, 0x30, 0x48, 0xc7, 0x44, 0x24, 0x20, 0xfe, 0xff, 0xff, 0xff, 0x48,
};
constexpr std::uint8_t kGlobalSceneUpdateBytes[]{
    0x0f, 0x10, 0x8d, 0xc8, 0x12, 0x00, 0x00, 0x4c, 0x8d, 0x45, 0xc0,
};
constexpr std::uint8_t kGlobalSceneSkipTargetBytes[]{
    0x48, 0x8b, 0xce, 0xe8, 0xde, 0xdc, 0x1b, 0x00, 0x44, 0x8b, 0xc3,
};
constexpr std::uint8_t kViewParamReadBytes[]{
    0x48, 0x8b, 0x4d, 0xf0, 0x48, 0x83, 0xc1, 0x04, 0xe8, 0x55, 0xa8, 0x32, 0xfe,
};

struct PrimaryCameraClone {
    alignas(16) std::array<std::byte, kStackCameraSize> storage{};
    bool constructed{};

    void* EnsureConstructed(HMODULE image) noexcept {
        if (!constructed && image) {
            using Ctor = void (*)(void*);
            reinterpret_cast<Ctor>(reinterpret_cast<std::byte*>(image) + kStackCameraCtorRva)(storage.data());
            constructed = true;
        }
        return constructed ? storage.data() : nullptr;
    }

    ~PrimaryCameraClone() {
        if (constructed && owner) {
            using Dtor = void (*)(void*);
            reinterpret_cast<Dtor>(reinterpret_cast<std::byte*>(owner) + kStackCameraDtorRva)(storage.data());
            constructed = false;
        }
    }

    HMODULE owner{};
};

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
    std::uintptr_t primaryHdri{};
    std::uintptr_t primaryViewParam{};
    std::uint32_t shadowGroup{};
    std::uint32_t cameraMask{};
    std::uint32_t historyWrites{};
    std::uint32_t cullMask{};
    bool hasPrimaryCamera{};
    bool cullEntered{};
    bool rightOwnerReady{};
    bool rightEffectsOwnerReady{};
    bool captureRequested{};
};

struct RenderedCameraHistory {
    std::uintptr_t scene{};
    std::uint64_t trackingOrigin{};
    std::array<std::byte, KatanaCameraBasis{}.size() - kCameraPayload> camera{};
};

std::atomic<bool> ready{false};
std::atomic<std::uintptr_t> selectedScene{};
std::atomic<std::uint32_t> reportedStages{};
HMODULE imageModule{};
SRWLOCK handoff = SRWLOCK_INIT;
std::optional<Request> pending;
std::optional<Request> tracking;
std::array<std::optional<KatanaNativeViewPair>, 4> completedPairs{};
std::size_t nextCompletedPair{};
std::uint64_t highestRequestedSerial{};
std::uint64_t minValidSerial{1};
std::array<RenderedCameraHistory, 2> renderedCameraHistory{};
std::array<KatanaScenePackage, 16> preparedScenes{};
std::size_t nextPreparedScene{};
std::atomic<std::uint64_t> statPairsReady{};
std::atomic<std::uint64_t> statPairsUnculled{};
std::atomic<std::uint64_t> statPairsMissedHandoff{};
std::atomic<std::uint64_t> statPackagesMissing{};
std::atomic<std::uint64_t> statMonoSkippedRight{};
std::uint64_t nextSceneEpoch{};
thread_local Job job;
thread_local PrimaryCameraClone primaryCameraClone;

enum class Stage : std::uint32_t {
    SceneSelected,
    RightOwnerAttempt,
    RightOwnerLost,
    ScenePackageMissing,
    EyePairMissing,
    EyePairReady,
    PlaceableRegistration,
    WorldRegistration,
    StaticTerrainRegistration,
    SceneLightRegistration,
    SharedHdri,
    SharedSkyResource,
    SkyMaterialSource,
    CloudMaterialSource,
    EffectsViewsReady,
    LeftEyeCameraHistory,
    RightEyeCameraHistory,
    RightVisualParamsCloned,
    RightGlobalUpdateSkipped,
    UnculledStereoViewsReady,
};

bool FirstReport(Stage stage) noexcept {
    const auto bit = 1u << static_cast<std::uint32_t>(stage);
    return (reportedStages.fetch_or(bit, std::memory_order_relaxed) & bit) == 0;
}

template <typename T>
T Read(std::uintptr_t address) noexcept {
    T result{};
    std::memcpy(&result, reinterpret_cast<const void*>(address), sizeof(result));
    return result;
}

bool HasOwners(std::uintptr_t scene, std::uint32_t slot) noexcept {
    const auto owner = Read<std::uintptr_t>(scene + 0x10 + 16 * slot);
    const auto camera = Read<std::uintptr_t>(scene + 0x18 + 16 * slot);
    return owner && camera && Read<std::uintptr_t>(owner + 0x20) && Read<std::uintptr_t>(camera + 0x20);
}

bool IsFullViewRect(const std::byte* view) noexcept {
    constexpr std::array fullView{0.0f, 0.0f, 1.0f, 1.0f};
    return view && Read<std::array<float, 4>>(reinterpret_cast<std::uintptr_t>(view) + kViewRect) == fullView;
}

void BeginJob(SafetyHookContext& ctx) noexcept {
    if (!ready.load(std::memory_order_acquire) || job.stack || !ctx.rcx || !ctx.r8) {
        return;
    }
    const auto activePackage = Read<std::uintptr_t>(ctx.rcx + kActivePackage);
    const auto packageEnv = activePackage ? Read<std::uintptr_t>(activePackage + 0x288) : 0;
    const auto requestedSlots = Read<std::uint32_t>(ctx.rsp + 0x20) |
                                Read<std::uint32_t>(ctx.rcx + kSceneTaskMask0) |
                                Read<std::uint32_t>(ctx.rcx + kSceneTaskMask1) |
                                Read<std::uint32_t>(ctx.rcx + kSceneTaskMask2) |
                                (packageEnv ? Read<std::uint32_t>(packageEnv + 0x11c) : 0u);
    if (!(requestedSlots & 1u) || !(Read<std::uint32_t>(ctx.rcx + kRegisteredSlots) & 1u) || !HasOwners(ctx.rcx, 0)) {
        return;
    }
    job.stack = ctx.rsp;
    job.scene = ctx.rcx;
    job.manager = ctx.r8;
    if (selectedScene.load(std::memory_order_acquire) != ctx.rcx) {
        return;
    }
    AcquireSRWLockShared(&handoff);
    if (tracking && tracking->scene == job.scene && TrackingClock::now() - tracking->sampledAt <= kMaxTrackingAge) {
        job.request = tracking;
    }
    ReleaseSRWLockShared(&handoff);
    if (FirstReport(Stage::RightOwnerAttempt)) {
        char message[144]{};
        std::snprintf(message, sizeof(message), "Katana view job matched the selected battle scene (active package=%p).",
                      Read<void*>(ctx.rcx + kActivePackage));
        Log(message);
    }
    if (!EnsureKatanaRightSlot(imageModule, reinterpret_cast<void*>(ctx.rcx),
                              reinterpret_cast<void*>(ctx.rdx), reinterpret_cast<void*>(ctx.r8))) {
        return;
    }
    if ((Read<std::uint32_t>(ctx.rcx + kRegisteredSlots) & kEyeMask) != kEyeMask ||
        !HasOwners(ctx.rcx, kKatanaStereoRightSlot)) {
        if (FirstReport(Stage::RightOwnerLost)) {
            Log("Katana view job lost a registered camera owner before the native build.");
        }
        return;
    }
    job.rightOwnerReady = true;
    AcquireSRWLockExclusive(&handoff);
    if (pending && pending->scene == ctx.rcx) {
        job.request = pending;
        job.captureRequested = true;
        pending.reset();
    }
    ReleaseSRWLockExclusive(&handoff);
    if (!job.captureRequested && TrySupplyKatanaNativeViews(reinterpret_cast<const void*>(ctx.rcx))) {
        AcquireSRWLockExclusive(&handoff);
        if (pending && pending->scene == ctx.rcx) {
            job.request = pending;
            job.captureRequested = true;
            pending.reset();
        }
        ReleaseSRWLockExclusive(&handoff);
    }
    if (!job.captureRequested) {
        statMonoSkippedRight.fetch_add(1, std::memory_order_relaxed);
    }
    if (job.captureRequested) {
        job.rightEffectsOwnerReady = EnsureKatanaRightEffectsSlot(
            imageModule, reinterpret_cast<void*>(ctx.rcx), reinterpret_cast<void*>(ctx.rdx),
            reinterpret_cast<void*>(ctx.r8));
    }
}

void PrepareCameraHdri(SafetyHookContext& ctx) noexcept {
    if (!job.captureRequested || ctx.r14 != job.scene || !ctx.rsi ||
        Read<std::uintptr_t>(job.scene + kActivePackage) != ctx.rsi) {
        return;
    }
    const auto slot = Read<std::uint32_t>(ctx.rbp - 0x80);
    if (slot == 0) {
        const auto provider = ctx.rax ? Read<std::uintptr_t>(ctx.rax + 0x18) : 0;
        const auto hdri = reinterpret_cast<std::uintptr_t>(imageModule) + kHdriProviderVtable;
        if (provider && Read<std::uintptr_t>(provider) == hdri && Read<std::uintptr_t>(ctx.rax + 0x20)) {
            job.primaryHdri = ctx.rax;
        }
    } else if (slot == kKatanaStereoRightSlot && !ctx.rax && job.primaryHdri && job.package == ctx.rsi) {
        // The camera owner keeps the world HDRI alive during this native job.
        // Katana registers its inputs into the distinct view using slot 6.
        ctx.rax = job.primaryHdri;
        if (FirstReport(Stage::SharedHdri)) {
            Log("Katana prepared the primary camera's scene HDRI for the native right view.");
        }
    }
}

void SupplySkySource(std::byte* camera, const std::byte* leftView, std::size_t offset, Stage stage,
                     const char* message) noexcept {
    auto* binding = camera + offset;
    const auto current = Read<std::uintptr_t>(reinterpret_cast<std::uintptr_t>(binding));
    if (current && Read<std::uintptr_t>(current + 0x18) && Read<std::uintptr_t>(current + 0x20)) {
        return;
    }
    const auto resource = Read<std::uintptr_t>(reinterpret_cast<std::uintptr_t>(leftView) + offset);
    if (resource && Read<std::uintptr_t>(resource + 0x18) && Read<std::uintptr_t>(resource + 0x20)) {
        std::memcpy(binding, &resource, sizeof(resource));
        if (FirstReport(stage)) {
            Log(message);
        }
    }
}

void PrepareRightSkyResources(std::byte* camera, const std::byte* leftView) noexcept {
    if (!leftView) {
        return;
    }
    // Both are authored inputs retained by the frame package. Katana uses
    // +0x2408 to construct and cache its own writable material per view.
    SupplySkySource(camera, leftView, kKatanaSkyResourceOffset, Stage::SharedSkyResource,
                    "Katana supplied the primary camera's atmosphere source to the native right view.");
    SupplySkySource(camera, leftView, kSkyMaterialSource, Stage::SkyMaterialSource,
                    "Katana supplied the authored sky material source for the native right-view clone.");
    // Both authored material items have the same native handle layout.
    // The second may be absent in the scene; native cloud state stays per-eye.
    for (const auto offset : {kCloudMaterial, kCloudDetailMaterial}) {
        auto* cloud = camera + offset;
        if (Read<std::uintptr_t>(reinterpret_cast<std::uintptr_t>(cloud))) {
            continue;
        }
        const auto wrapper = Read<std::uintptr_t>(reinterpret_cast<std::uintptr_t>(leftView) + offset);
        const auto instance = wrapper ? Read<std::uintptr_t>(wrapper + 0x20) : 0;
        const auto item = instance ? Read<std::uintptr_t>(instance + 8) : 0;
        const auto payload = item && (Read<std::uint32_t>(item + 4) & 0x3f) == 0x14
            ? Read<std::uintptr_t>(item + 8) : 0;
        if (payload && Read<std::uintptr_t>(payload)) {
            std::memcpy(cloud, &wrapper, sizeof(wrapper));
            if (FirstReport(Stage::CloudMaterialSource)) {
                Log("Katana supplied authored cloud material inputs to the native right eye.");
            }
        }
    }
}

void PrepareEffectsCamera(SafetyHookContext& ctx) noexcept {
    if (!job.cameras || ctx.r14 != job.scene || ctx.rsi != job.package) {
        return;
    }
    const auto slot = static_cast<std::uint32_t>(ctx.r10);
    if (slot != kKatanaEffectsLeftSlot && (slot != kKatanaEffectsRightSlot || !job.rightEffectsOwnerReady)) {
        return;
    }
    const std::span camera{reinterpret_cast<std::byte*>(ctx.rbp + 0xd0), KatanaCameraBasis{}.size()};
    const auto& frame = job.request->frame;
    if (slot == kKatanaEffectsLeftSlot) {
        // This authored camera is head-relative and has its own depth range.
        // Apply only the per-eye displacement from the head and each lens.
        job.effectsCameras = KatanaEyeCameras::Build(camera, frame.head, frame.views, kUnitsPerMeter);
    }
    if (job.effectsCameras && job.effectsCameras->Write(slot == kKatanaEffectsLeftSlot ? 0 : 1, camera)) {
        constexpr float zeroRoll = 0.0f;
        std::memcpy(reinterpret_cast<std::byte*>(ctx.rbp + 0xd0) + kCameraRollOffset, &zeroRoll, sizeof(zeroRoll));
        job.cameraMask |= 1u << slot;
    }
}

void SkipRightGlobalSceneUpdate(SafetyHookContext& ctx) noexcept {
    if (!job.captureRequested || !job.hasPrimaryCamera || ctx.r14 != job.scene || !ctx.rsi ||
        ctx.rsi != job.package || Read<std::uintptr_t>(job.scene + kActivePackage) != ctx.rsi) {
        return;
    }
    const auto slot = Read<std::uint32_t>(ctx.rbp - 0x80);
    if (slot != kKatanaStereoRightSlot) {
        return;
    }
    // Slot 0 already wrote this frame's global lighting, wind, and environment
    // state to the scene and package. Skip slot 6's global write block so its
    // generic stock camera asset cannot overwrite slot 0's stage parameters.
    ctx.rdx = ctx.r15;
    ctx.rbx = kKatanaStereoRightSlot;
    ctx.r8 = kKatanaStereoRightSlot;
    ctx.rip = reinterpret_cast<std::uintptr_t>(imageModule) + kGlobalSceneSkipTargetRva;
    if (FirstReport(Stage::RightGlobalUpdateSkipped)) {
        Log("Katana skipped right-eye global scene-state clobber in the native view job.");
    }
}

void PrepareView(SafetyHookContext& ctx) noexcept {
    if (!job.request || ctx.r14 != job.request->scene || ctx.rsi == 0 ||
        Read<std::uintptr_t>(ctx.r14 + kActivePackage) != ctx.rsi) {
        return;
    }
    const auto slot = Read<std::uint32_t>(ctx.rbp - 0x80);
    if (slot != 0 && (slot != kKatanaStereoRightSlot || !job.captureRequested)) {
        return;
    }
    auto* camera = reinterpret_cast<std::byte*>(ctx.rbp + 0xd0);
    // Katana extracts the frustum planes from this camera immediately after
    // this site, then passes the same camera to its frame view constructor.
    const std::span storage{camera, KatanaCameraBasis{}.size()};
    if (slot == 0 && !job.cameras) {
        if (Read<float>(reinterpret_cast<std::uintptr_t>(camera) + 0x144) != 250000.0f) {
            return;
        }
        job.package = ctx.rsi;
        job.cameras = KatanaEyeCameras::Build(storage, job.request->anchor, job.request->frame.views,
                                             kUnitsPerMeter);
    }
    if (slot == kKatanaStereoRightSlot && job.cameras && job.package == ctx.rsi && job.hasPrimaryCamera) {
        primaryCameraClone.owner = imageModule;
        if (auto* clone = primaryCameraClone.EnsureConstructed(imageModule)) {
            using CopyCamera = void (*)(void*, const void*);
            reinterpret_cast<CopyCamera>(reinterpret_cast<std::byte*>(imageModule) + kStackCameraCopyRva)(
                camera, clone);
            if (job.primaryViewParam) {
                std::memcpy(reinterpret_cast<void*>(ctx.rbp - 0x10), &job.primaryViewParam,
                            sizeof(job.primaryViewParam));
            }
            if (FirstReport(Stage::RightVisualParamsCloned)) {
                Log("Katana cloned primary-eye stage visual parameters and ViewParam to the native right view.");
            }
        }
    }
    if (job.cameras && job.package == ctx.rsi && job.cameras->Write(slot == 0 ? 0 : 1, storage)) {
        constexpr float zeroRoll = 0.0f;
        std::memcpy(camera + kCameraRollOffset, &zeroRoll, sizeof(zeroRoll));
        job.cameraMask |= 1u << slot;
        if (slot == 0) {
            job.shadowGroup = Read<std::uint32_t>(reinterpret_cast<std::uintptr_t>(camera) + kCameraShadowGroup);
            if (job.captureRequested) {
                primaryCameraClone.owner = imageModule;
                if (auto* clone = primaryCameraClone.EnsureConstructed(imageModule)) {
                    using CopyCamera = void (*)(void*, const void*);
                    reinterpret_cast<CopyCamera>(reinterpret_cast<std::byte*>(imageModule) + kStackCameraCopyRva)(
                        clone, camera);
                    job.primaryViewParam = Read<std::uintptr_t>(ctx.rbp - 0x10);
                    job.hasPrimaryCamera = true;
                }
                // The original job removes the current view bit next, then its
                // remaining loop reads this local after constructing slot 0.
                // The scene registration and configured task masks stay intact.
                constexpr std::size_t remainingViewMaskOffset = 0x74;
                const auto address = ctx.rbp - remainingViewMaskOffset;
                auto remaining = Read<std::uint32_t>(address) | kRightEyeBit;
                if (job.rightEffectsOwnerReady && (remaining & kLeftEffectsBit)) {
                    remaining |= kRightEffectsBit;
                }
                std::memcpy(reinterpret_cast<void*>(address), &remaining, sizeof(remaining));
            }
        } else {
            // The right camera has its own lens pose but uses the primary
            // camera's shadow selection and visual parameters for this frame.
            std::memcpy(camera + kCameraShadowGroup, &job.shadowGroup, sizeof(job.shadowGroup));
            // Keep slot 0's live cascade bounds when it already uses type 11;
            // otherwise enforce type 11 so World View gets compatible bounds.
            if (Read<std::uint32_t>(reinterpret_cast<std::uintptr_t>(camera) + kShadowmapType) !=
                kWorldDrawShadowmapType) {
                constexpr std::array<std::uint32_t, 3> profile{1, 0x80, 0x200};
                std::memcpy(camera + kShadowmapType, &kWorldDrawShadowmapType, sizeof(kWorldDrawShadowmapType));
                std::memcpy(camera + 0xe5c, profile.data(), sizeof(profile));
            }
            PrepareRightSkyResources(camera, job.views[0]);
        }
    }
}

void ObserveNativeCameraHistoryWrite(SafetyHookContext& ctx) noexcept {
    if (!job.request || ctx.r14 != job.scene || !ctx.rsi ||
        Read<std::uintptr_t>(job.scene + kActivePackage) != ctx.rsi) {
        return;
    }
    const auto slot = Read<std::uint32_t>(ctx.rbp - 0x80);
    if ((slot == 0 || slot == kKatanaStereoRightSlot) && Read<std::uintptr_t>(ctx.rbp - 0x58) == slot) {
        job.historyWrites |= 1u << slot;
    }
}

void StoreRenderedCameraHistory(std::uint32_t slot, std::size_t eye, const std::byte* view) noexcept {
    if (!(job.historyWrites & (1u << slot))) {
        return;
    }
    const auto offset = slot * kCameraHistoryStride;
    auto* scene = reinterpret_cast<std::byte*>(job.scene);
    auto* package = reinterpret_cast<std::byte*>(job.package);
    auto* previous = package + kPackageCameraHistory + offset;
    const auto* current = view + kCameraPayload;
    const auto origin = job.request->frame.trackingOrigin;
    AcquireSRWLockExclusive(&handoff);
    auto& saved = renderedCameraHistory[eye];
    const auto size = saved.camera.size();
    // Katana has already rolled its two history records. Preserve that
    // timing when its previous pose belongs to this eye and tracking space.
    if (saved.scene != job.scene || saved.trackingOrigin != origin ||
        std::memcmp(previous, saved.camera.data(), size) != 0) {
        std::memcpy(previous, current, size);
        std::memcpy(package + kPackageOlderCameraHistory + offset, current, size);
        std::memcpy(scene + kSceneOlderCameraHistory + offset, current, size);
    }
    std::memcpy(scene + kSceneCameraHistory + offset, current, size);
    std::memcpy(saved.camera.data(), current, size);
    saved.scene = job.scene;
    saved.trackingOrigin = origin;
    ReleaseSRWLockExclusive(&handoff);
    if (FirstReport(eye == 0 ? Stage::LeftEyeCameraHistory : Stage::RightEyeCameraHistory)) {
        Log(eye == 0 ? "Katana camera history stored the rendered left OpenXR eye pose."
                     : "Katana camera history stored the rendered right OpenXR eye pose.");
    }
}

void VerifyConstructedView(SafetyHookContext& ctx) noexcept {
    if (!job.cameras || ctx.rcx != job.package || ctx.r14 != job.scene || !ctx.r8) {
        return;
    }
    const auto slot = static_cast<std::uint32_t>(ctx.rdx);
    if ((slot == kKatanaEffectsLeftSlot || slot == kKatanaEffectsRightSlot) &&
        (job.cameraMask & (1u << slot))) {
        const auto eye = slot == kKatanaEffectsLeftSlot ? 0u : 1u;
        const auto* view = reinterpret_cast<const std::byte*>(ctx.r8);
        if (job.effectsCameras->MatchesView(eye, {view, KatanaCameraBasis{}.size()})) {
            job.effectsViews[eye] = view;
        }
        return;
    }
    if ((slot != 0 && slot != kKatanaStereoRightSlot) || !(job.cameraMask & (1u << slot))) {
        return;
    }
    const auto eye = slot == 0 ? 0u : 1u;
    const auto* view = reinterpret_cast<const std::byte*>(ctx.r8);
    // Check the constructor output before the native renderer can add TAA
    // jitter. The rest of the job must publish these same view instances.
    if (job.cameras->MatchesView(eye, {view, KatanaCameraBasis{}.size()}) &&
        Read<std::uint32_t>(ctx.r8 + kCameraShadowGroup) == job.shadowGroup &&
        (eye == 0 || Read<std::uint32_t>(ctx.r8 + kShadowmapType) == kWorldDrawShadowmapType)) {
        if (eye == 1 && IsFullViewRect(job.views[0])) {
            // Normalize the right view's viewport immediately on publish so
            // scenes that bypass occlusion culling (such as the world map)
            // still publish a valid full-view right eye.
            constexpr std::array fullView{0.0f, 0.0f, 1.0f, 1.0f};
            std::memcpy(reinterpret_cast<std::byte*>(ctx.r8) + kViewRect, fullView.data(), sizeof(fullView));
        }
        StoreRenderedCameraHistory(slot, eye, view);
        job.views[eye] = view;
    }
}

void IncludeRightInCull(SafetyHookContext& ctx) noexcept {
    if (!job.request || ctx.rsp != job.stack || ctx.rsi != job.request->scene ||
        ctx.r14 != job.package) {
        return;
    }
    job.cullEntered = true;
    if ((job.cameraMask & kEyeMask) != kEyeMask || !(ctx.rbp & 1u) ||
        (Read<std::uint32_t>(ctx.rsi + kBuiltSlots) & kEyeMask) != kEyeMask) {
        return;
    }
    auto* rightView = Read<std::byte*>(job.package + kViewSlots + sizeof(void*) * kKatanaStereoRightSlot);
    if (!job.views[0] || !job.views[1] || job.views[0] == job.views[1] ||
        Read<const std::byte*>(job.package + kViewSlots) != job.views[0] || rightView != job.views[1]) {
        return;
    }
    constexpr std::array fullView{0.0f, 0.0f, 1.0f, 1.0f};
    const auto leftRect = Read<std::array<float, 4>>(reinterpret_cast<std::uintptr_t>(job.views[0]) + kViewRect);
    if (leftRect != fullView) {
        job.views = {};
        return;
    }
    // Use the full normalized viewport for each eye before native culling.
    std::memcpy(rightView + kViewRect, leftRect.data(), sizeof(leftRect));
    // Extend the original cull loop after it filters against the persistent
    // task mask. It still calls the engine once for each view and scene entry.
    ctx.rbp |= kRightEyeBit;
    if ((ctx.rbp & kLeftEffectsBit) && (Read<std::uint32_t>(ctx.rsi + kBuiltSlots) & kRightEffectsBit) &&
        job.effectsViews[0] && job.effectsViews[1] && job.effectsViews[0] != job.effectsViews[1] &&
        Read<const std::byte*>(job.package + kViewSlots + sizeof(void*) * kKatanaEffectsLeftSlot) == job.effectsViews[0] &&
        Read<const std::byte*>(job.package + kViewSlots + sizeof(void*) * kKatanaEffectsRightSlot) == job.effectsViews[1]) {
        ctx.rbp |= kRightEffectsBit;
    }
}

void ObserveCulledView(SafetyHookContext& ctx) noexcept {
    if (!job.request || ctx.rsp != job.stack || ctx.r14 != job.package || !job.views[0]) {
        return;
    }
    const auto slot = static_cast<std::uint32_t>(ctx.r12);
    if ((slot == 0 || slot == kKatanaStereoRightSlot) &&
        reinterpret_cast<const std::byte*>(ctx.rsi) == job.views[slot == 0 ? 0 : 1]) {
        // Both the empty-list branch and the completed per-entry cull join
        // here. The game has finished this view before clearing its mask bit.
        job.cullMask |= 1u << slot;
    } else if ((slot == kKatanaEffectsLeftSlot || slot == kKatanaEffectsRightSlot) &&
               reinterpret_cast<const std::byte*>(ctx.rsi) ==
                   job.effectsViews[slot == kKatanaEffectsLeftSlot ? 0 : 1]) {
        job.cullMask |= 1u << slot;
    }
}

void FinishJob(SafetyHookContext& ctx) noexcept {
    if (!job.stack || ctx.rsp != job.stack) {
        return;
    }
    const auto package = Read<std::uintptr_t>(job.scene + kActivePackage);
    const auto view = package ? Read<std::uintptr_t>(package + kViewSlots) : 0;
    bool publishedPair = false;
    bool currentRequest = false;
    if (view && Read<float>(view + 0x144) == 250000.0f) {
        AcquireSRWLockExclusive(&handoff);
        const auto epoch = ++nextSceneEpoch;
        const auto* scene = reinterpret_cast<const void*>(job.scene);
        const auto* manager = reinterpret_cast<const void*>(job.manager);
        const auto* framePackage = reinterpret_cast<const void*>(package);
        const bool publishedBothViews =
            (job.cameraMask & kEyeMask) == kEyeMask && package == job.package &&
            job.views[0] && job.views[1] && job.views[0] != job.views[1] &&
            Read<const std::byte*>(package + kViewSlots) == job.views[0] &&
            Read<const std::byte*>(package + kViewSlots + sizeof(void*) * kKatanaStereoRightSlot) == job.views[1] &&
            IsFullViewRect(job.views[0]) && IsFullViewRect(job.views[1]);
        const bool stereoViewsReady =
            publishedBothViews && (!job.cullEntered || (job.cullMask & kEyeMask) == kEyeMask);
        const auto* primaryView = reinterpret_cast<const std::byte*>(view);
        const auto* trackedPrimaryView = package == job.package && job.views[0] == primaryView ? primaryView : nullptr;
        const KatanaScenePackage prepared{
            scene, manager, framePackage, epoch, job.rightOwnerReady, stereoViewsReady, trackedPrimaryView,
        };
        bool reused = false;
        for (auto& entry : preparedScenes) {
            if (entry.package == framePackage && entry.manager == manager) {
                entry = prepared;
                reused = true;
                break;
            }
        }
        if (!reused) {
            preparedScenes[nextPreparedScene] = prepared;
            nextPreparedScene = (nextPreparedScene + 1) % preparedScenes.size();
        }
        const auto jobSerial = job.captureRequested && job.request ? job.request->frame.serial : 0u;
        currentRequest = jobSerial != 0 && jobSerial >= minValidSerial;
        if (currentRequest && stereoViewsReady) {
            const KatanaNativeViewPair produced{jobSerial, epoch, scene, framePackage, job.views};
            bool replaced = false;
            for (auto& entry : completedPairs) {
                if (entry && entry->package == framePackage) {
                    entry = produced;
                    replaced = true;
                    break;
                }
            }
            if (!replaced) {
                completedPairs[nextCompletedPair] = produced;
                nextCompletedPair = (nextCompletedPair + 1) % completedPairs.size();
            }
            publishedPair = true;
        } else if (currentRequest && !pending) {
            // An active XR sample may span several game Presents. Give its
            // scene another native view job if this one was incomplete.
            pending = job.request;
        }
        ReleaseSRWLockExclusive(&handoff);
    }
    if (publishedPair) {
        statPairsReady.fetch_add(1, std::memory_order_relaxed);
        if (!job.cullEntered) {
            statPairsUnculled.fetch_add(1, std::memory_order_relaxed);
            if (FirstReport(Stage::UnculledStereoViewsReady)) {
                Log("Katana published both eyes in a native view job without occlusion culling.");
            }
        } else if (FirstReport(Stage::EyePairReady)) {
            Log("Katana produced and culled both eyes in the same native view job.");
        }
    } else if (currentRequest) {
        statPairsMissedHandoff.fetch_add(1, std::memory_order_relaxed);
        if (FirstReport(Stage::EyePairMissing)) {
            char message[160]{};
            std::snprintf(message, sizeof(message),
                          "Katana view job missed the stereo handoff (cameras=%#x, verified=%u, cullEntered=%u, culled=%#x, package=%u).",
                          job.cameraMask,
                          static_cast<unsigned>(!!job.views[0]) | (static_cast<unsigned>(!!job.views[1]) << 1),
                          static_cast<unsigned>(job.cullEntered), job.cullMask,
                          static_cast<unsigned>(package == job.package));
            Log(message);
        }
    }
    constexpr auto effectsMask = kLeftEffectsBit | kRightEffectsBit;
    if (publishedPair && (job.cullMask & effectsMask) == effectsMask && FirstReport(Stage::EffectsViewsReady)) {
        Log("Katana prepared and culled independent auxiliary effects views for both eyes.");
    }
    job = {};
}

bool HasPreparedStereoViews(std::uintptr_t scene) noexcept {
    if (!ready.load(std::memory_order_acquire) || !scene || selectedScene.load(std::memory_order_acquire) != scene ||
        (Read<std::uint32_t>(scene + kBuiltSlots) & kEyeMask) != kEyeMask) {
        return false;
    }
    const auto* package = Read<const void*>(scene + kActivePackage);
    AcquireSRWLockShared(&handoff);
    // Geometry registration belongs to the native package. An OpenXR sample
    // can time out independently before those workers finish registering it.
    const bool matches = package && std::ranges::any_of(preparedScenes, [scene, package](const auto& entry) {
        return entry.stereoViewsReady && entry.package == package && entry.scene == reinterpret_cast<const void*>(scene);
    });
    ReleaseSRWLockShared(&handoff);
    return matches;
}

bool NeedsRightGeometry(std::uint32_t mask) noexcept {
    return (mask & kEyeMask) == 1u;
}

bool RegisterRightGeometry(std::uintptr_t scene, std::uintptr_t firstMask) noexcept {
    constexpr std::size_t argumentSize = 8;
    const std::array addresses{firstMask, firstMask + argumentSize, firstMask + 2 * argumentSize};
    const std::array masks{Read<std::uint32_t>(addresses[0]), Read<std::uint32_t>(addresses[1]),
                           Read<std::uint32_t>(addresses[2])};
    if (!std::ranges::any_of(masks, NeedsRightGeometry) || !HasPreparedStereoViews(scene)) {
        return false;
    }
    // Native providers still calculate each view's visibility and build its
    // geometry. Extend only the categories already targeting the primary view.
    for (std::size_t i = 0; i < masks.size(); ++i) {
        if (NeedsRightGeometry(masks[i])) {
            const auto mask = masks[i] | kRightEyeBit;
            std::memcpy(reinterpret_cast<void*>(addresses[i]), &mask, sizeof(mask));
        }
    }
    return true;
}

void RegisterRightPlaceables(SafetyHookContext& ctx) noexcept {
    if (RegisterRightGeometry(ctx.r9, ctx.rsp + 0x28) && FirstReport(Stage::PlaceableRegistration)) {
        Log("Katana included the native right view in effective scene provider registration.");
    }
}

void RegisterRightWorld(SafetyHookContext& ctx) noexcept {
    // The world traversal reads these three incoming masks for its own cull
    // loops and for nested providers, including the Static terrain provider.
    if (RegisterRightGeometry(Read<std::uintptr_t>(ctx.rbp + 0x70), ctx.rbp + 0x3ba0) &&
        FirstReport(Stage::WorldRegistration)) {
        Log("Katana included the native right view in world geometry traversal.");
    }
}

void RegisterRightStaticTerrain(SafetyHookContext& ctx) noexcept {
    const auto mask = static_cast<std::uint32_t>(ctx.r12);
    if (NeedsRightGeometry(mask) && HasPreparedStereoViews(ctx.r13) && ctx.rbx &&
        Read<std::uintptr_t>(ctx.rbx) == reinterpret_cast<std::uintptr_t>(imageModule) + kStaticTerrainVtable) {
        // Let the native Static provider allocate the right view's terrain
        // list with its own slot and camera in the same call as the left.
        ctx.r12 = mask | kRightEyeBit;
        if (FirstReport(Stage::StaticTerrainRegistration)) {
            Log("Katana included the native right view in Static terrain registration.");
        }
    }
}

void RegisterRightLights(std::uintptr_t scene, std::uintptr_t& effectiveMask) noexcept {
    if (NeedsRightGeometry(static_cast<std::uint32_t>(effectiveMask)) && HasPreparedStereoViews(scene)) {
        effectiveMask |= kRightEyeBit;
        if (FirstReport(Stage::SceneLightRegistration)) {
            Log("Katana included the native right view in effective scene light registration.");
        }
    }
}

struct Site {
    std::size_t rva;
    std::span<const std::uint8_t> bytes;
    void (*callback)(SafetyHookContext&) noexcept;
};

constexpr std::array kSites{
    Site{0x1ad8530, kBeginBytes, &BeginJob},
    Site{0x1cfdda7, kCameraHdriBytes, &PrepareCameraHdri},
    Site{0x1cff569, kSavedCameraHistoryBytes, &ObserveNativeCameraHistoryWrite},
    Site{kGlobalSceneUpdateRva, kGlobalSceneUpdateBytes, &SkipRightGlobalSceneUpdate},
    Site{0x1cffd77, kCameraBytes, &PrepareView},
    Site{0x1cfde94, kPrimarySlotsBytes, &PrepareEffectsCamera},
    Site{0x1cfff29, kPublishViewBytes, &VerifyConstructedView},
    Site{0x1ad85a7, kCullMaskBytes, &IncludeRightInCull},
    Site{0x1ad865b, kCulledBytes, &ObserveCulledView},
    Site{0x1ad8682, kFinishBytes, &FinishJob},
    Site{0x1ad7a05, kWorkerRegistrationBytes, &RegisterRightPlaceables},
    Site{0x1ada255, kListRegistrationBytes, &RegisterRightPlaceables},
    Site{0x1ada389, kListAltRegistrationBytes, &RegisterRightPlaceables},
    Site{0x1a012ef, kDynamicRegistrationBytes, &RegisterRightPlaceables},
    Site{0x19c7042, kWorldRegistrationBytes, &RegisterRightWorld},
    Site{0x1f554de, kStaticTerrainMaskBytes, &RegisterRightStaticTerrain},
    Site{0x1d04b30, kSceneLightMaskBytes, [](SafetyHookContext& ctx) noexcept { RegisterRightLights(ctx.rcx, ctx.rdi); }},
    Site{0x1dfe097, kDirectionalMaskBytes, [](SafetyHookContext& ctx) noexcept { RegisterRightLights(ctx.rbx, ctx.rdi); }},
    Site{0x1dfe225, kDirectionalAltMaskBytes, [](SafetyHookContext& ctx) noexcept { RegisterRightLights(ctx.rax, ctx.rdi); }},
};

}  // namespace

bool InstallKatanaNativeViewProducer(HMODULE game) noexcept {
    if (!game || ready.load(std::memory_order_acquire)) {
        return false;
    }
    auto* image = reinterpret_cast<std::byte*>(game);
    if (std::memcmp(image + 0x1c7dbd0, kViewRectBytes, sizeof(kViewRectBytes)) != 0) {
        Log("Native stereo view producer skipped due to a different viewport layout.");
        return false;
    }
    if (std::memcmp(image + 0x1cfde94, kPrimarySlotsBytes, sizeof(kPrimarySlotsBytes)) != 0 ||
        std::memcmp(image + 0x1d01481, kPrimaryEnvironmentMaskBytes, sizeof(kPrimaryEnvironmentMaskBytes)) != 0) {
        Log("Native stereo view producer skipped due to different primary-view and environment slots.");
        return false;
    }
    if (std::memcmp(image + 0x1abb40e, kStoreShadowGroupBytes, sizeof(kStoreShadowGroupBytes)) != 0 ||
        std::memcmp(image + 0x1a89d93, kCopyCameraParamsBytes, sizeof(kCopyCameraParamsBytes)) != 0 ||
        std::memcmp(image + 0x9d6a9c, kCopySkyResourceBytes, sizeof(kCopySkyResourceBytes)) != 0 ||
        std::memcmp(image + 0x1d00048, kRetainSkyResourceBytes, sizeof(kRetainSkyResourceBytes)) != 0 ||
        std::memcmp(image + 0x1d317e4, kCloneSkyMaterialSourceBytes, sizeof(kCloneSkyMaterialSourceBytes)) != 0 ||
        std::memcmp(image + 0x1d01e47, kCloneSkyMaterialCallBytes, sizeof(kCloneSkyMaterialCallBytes)) != 0 ||
        std::memcmp(image + 0x9d6a64, kCopyCloudMaterialBytes, sizeof(kCopyCloudMaterialBytes)) != 0 ||
        std::memcmp(image + 0x1cffff8, kRetainCloudMaterialBytes, sizeof(kRetainCloudMaterialBytes)) != 0 ||
        std::memcmp(image + 0x1e9f285, kCopyViewShadowGroupBytes, sizeof(kCopyViewShadowGroupBytes)) != 0 ||
        std::memcmp(image + 0x1dfe5d1, kWorldDrawShadowProfileBytes, sizeof(kWorldDrawShadowProfileBytes)) != 0 ||
        std::memcmp(image + 0x1e9f351, kCopyShadowmapTypeBytes, sizeof(kCopyShadowmapTypeBytes)) != 0 ||
        std::memcmp(image + kStackCameraCtorRva, kStackCameraCtorBytes, sizeof(kStackCameraCtorBytes)) != 0 ||
        std::memcmp(image + kStackCameraCopyRva + kStackCameraCopyBodyOffset, kStackCameraCopyBodyBytes,
                    sizeof(kStackCameraCopyBodyBytes)) != 0 ||
        std::memcmp(image + kStackCameraDtorRva, kStackCameraDtorBytes, sizeof(kStackCameraDtorBytes)) != 0 ||
        std::memcmp(image + kGlobalSceneSkipTargetRva, kGlobalSceneSkipTargetBytes,
                    sizeof(kGlobalSceneSkipTargetBytes)) != 0 ||
        std::memcmp(image + kViewParamReadRva, kViewParamReadBytes, sizeof(kViewParamReadBytes)) != 0) {
        Log("Native stereo view producer skipped due to different camera visual parameters.");
        return false;
    }
    if (Read<std::uintptr_t>(reinterpret_cast<std::uintptr_t>(image) + kHdriProviderVtable + 0x20) !=
        reinterpret_cast<std::uintptr_t>(image) + 0x725aa0) {
        Log("Native stereo view producer skipped due to a different scene HDRI provider.");
        return false;
    }
    if (Read<std::uintptr_t>(reinterpret_cast<std::uintptr_t>(image) + kStaticTerrainVtable + 0x30) !=
        reinterpret_cast<std::uintptr_t>(image) + 0x1f554b0) {
        Log("Native stereo view producer skipped due to a different Static terrain provider.");
        return false;
    }
    for (const auto& site : kSites) {
        if (std::memcmp(image + site.rva, site.bytes.data(), site.bytes.size()) != 0) {
            Log("Native stereo view producer skipped due to different game instructions.");
            return false;
        }
    }
    try {
        auto hooks = std::make_unique<std::array<SafetyHookMid, kSites.size()>>();
        for (std::size_t i = 0; i < kSites.size(); ++i) {
            (*hooks)[i] = safetyhook::create_mid(image + kSites[i].rva, kSites[i].callback);
            if (!(*hooks)[i]) {
                return false;
            }
        }
        // The module must be pinned by its owner before installation.
        imageModule = game;
        hooks.release();
        ready.store(true, std::memory_order_release);
        return true;
    } catch (...) {
        return false;
    }
}

void PrepareKatanaNativeScene(const void* scene) noexcept {
    selectedScene.store(reinterpret_cast<std::uintptr_t>(scene), std::memory_order_release);
    if (scene && FirstReport(Stage::SceneSelected)) {
        Log("Katana renderer selected a battle scene for native right-slot preparation.");
    }
}

bool RequestKatanaNativeViews(const StereoFrame& frame, const XrPosef& anchor, const void* scene) noexcept {
    if (!scene || frame.serial == 0 || !ready.load(std::memory_order_acquire)) {
        return false;
    }
    AcquireSRWLockExclusive(&handoff);
    if (frame.serial > highestRequestedSerial) {
        highestRequestedSerial = frame.serial;
    }
    tracking = Request{frame, anchor, reinterpret_cast<std::uintptr_t>(scene), TrackingClock::now()};
    pending = tracking;
    ReleaseSRWLockExclusive(&handoff);
    return true;
}

bool HasPendingKatanaNativeViews() noexcept {
    AcquireSRWLockShared(&handoff);
    const bool hasPending = pending.has_value();
    ReleaseSRWLockShared(&handoff);
    return hasPending;
}

void FinishKatanaNativeFrame(bool clearTracking) noexcept {
    AcquireSRWLockExclusive(&handoff);
    pending.reset();
    for (auto& entry : completedPairs) {
        entry.reset();
    }
    minValidSerial = highestRequestedSerial + 1;
    if (clearTracking) {
        tracking.reset();
    }
    ReleaseSRWLockExclusive(&handoff);
}

std::optional<KatanaScenePackage> TakeKatanaScenePackage(const void* manager, const void* package) noexcept {
    if (!manager || !package) {
        return std::nullopt;
    }
    std::optional<KatanaScenePackage> result;
    bool packageSeen = false;
    bool managerSeen = false;
    AcquireSRWLockShared(&handoff);
    for (const auto& entry : preparedScenes) {
        const bool matchesPackage = entry.package == package;
        const bool matchesManager = entry.manager == manager;
        if (matchesPackage && matchesManager) {
            result = entry;
            break;
        }
        packageSeen |= matchesPackage;
        managerSeen |= matchesManager;
    }
    ReleaseSRWLockShared(&handoff);
    if (!result) {
        const auto view = Read<std::uintptr_t>(reinterpret_cast<std::uintptr_t>(package) + kViewSlots);
        if (view && Read<float>(view + 0x144) == 250000.0f) {
            statPackagesMissing.fetch_add(1, std::memory_order_relaxed);
            if (FirstReport(Stage::ScenePackageMissing)) {
                char message[144]{};
                std::snprintf(message, sizeof(message),
                              "Katana battle view package missing from view jobs (packageSeen=%u, managerSeen=%u).",
                              static_cast<unsigned>(packageSeen), static_cast<unsigned>(managerSeen));
                Log(message);
            }
        }
    }
    return result;
}

std::optional<KatanaNativeViewPair> TakeKatanaNativeViews(std::uint64_t frameSerial,
                                                        const void* package) noexcept {
    std::optional<KatanaNativeViewPair> result;
    AcquireSRWLockExclusive(&handoff);
    for (auto& entry : completedPairs) {
        if (entry && entry->frameSerial == frameSerial && entry->package == package) {
            result = entry;
            entry.reset();
            break;
        }
    }
    ReleaseSRWLockExclusive(&handoff);
    return result;
}

std::optional<KatanaNativeViewPair> TakeKatanaNativeViewsForPackage(const void* package) noexcept {
    if (!package) {
        return std::nullopt;
    }
    std::optional<KatanaNativeViewPair> result;
    AcquireSRWLockExclusive(&handoff);
    std::optional<KatanaNativeViewPair>* best{};
    for (auto& entry : completedPairs) {
        if (entry && entry->package == package &&
            (!best || entry->frameSerial > (*best)->frameSerial)) {
            best = &entry;
        }
    }
    if (best) {
        result = *best;
        best->reset();
    }
    ReleaseSRWLockExclusive(&handoff);
    return result;
}

KatanaNativeViewStats GetKatanaNativeViewStats() noexcept {
    return KatanaNativeViewStats{
        statPairsReady.load(std::memory_order_relaxed),
        statPairsUnculled.load(std::memory_order_relaxed),
        statPairsMissedHandoff.load(std::memory_order_relaxed),
        statPackagesMissing.load(std::memory_order_relaxed),
        statMonoSkippedRight.load(std::memory_order_relaxed),
    };
}

}  // namespace dwvr
