#include "katana_native_views_internal.hpp"

#include "katana_asymmetric_probe.hpp"
#include "katana_right_slot.hpp"
#include "katana_xr_resolution.hpp"
#include "log.hpp"
#include "mod.hpp"

#include <array>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <memory>
#include <span>
#include <vector>

namespace dwvr {
namespace {

using namespace native_views_detail;

constexpr std::size_t kRegisteredSlots = 0x19860;
constexpr std::size_t kSceneTaskMask0 = 0x19864;
constexpr std::size_t kSceneTaskMask1 = 0x19868;
constexpr std::size_t kSceneTaskMask2 = 0x1986c;
constexpr std::size_t kStackCameraSize = 0x3980;
constexpr std::size_t kStackCameraCtorRva = 0x9d78c0;
constexpr std::size_t kStackCameraCopyRva = 0x9d05a0;
constexpr std::size_t kStackCameraCopyBodyOffset = 0x0a;
constexpr std::size_t kStackCameraDtorRva = 0x9d7640;
constexpr std::size_t kGlobalSceneUpdateRva = 0x1cff699;
constexpr std::size_t kGlobalSceneSkipTargetRva = 0x1cff92a;
constexpr std::size_t kViewParamReadRva = 0x1cffdae;
constexpr std::size_t kPostBuildViewParamRva = 0x1d00e01;
constexpr std::size_t kPostBuildLightCameraRva = 0x1ea47f9;
constexpr std::size_t kPostBuildLightMutateRva = 0x1ea4ada;
constexpr std::size_t kPostBuildLightMutateSkipTargetRva = 0x1ea4c0e;
constexpr std::size_t kOcclUpdateAllRva = 0x1eb8b80;
constexpr std::size_t kWrite3A7CAfterRva = 0x1cfff6c;
constexpr std::size_t kEffectSubmitViewSelectRva = 0x42b57c;
constexpr std::size_t kEffectInstanceFlagsOffset = 0x180;
constexpr std::size_t kEffectInstanceIdOffset = 0x1c8;
constexpr std::uint32_t kEffectView1FlagBit = 0x02u;
constexpr std::size_t kViewHdriFogMaskOffset = 0x3a7c;
constexpr std::size_t kViewCullingFrustumOffset = 0x3980;
constexpr std::size_t kCameraRollOffset = 0x150;
constexpr std::size_t kViewRect = 0x1e9c;
constexpr std::size_t kCameraShadowGroup = 0xdcc;
constexpr std::size_t kShadowmapType = 0xe10;
constexpr std::size_t kHdriProviderVtable = 0x3362d20;
constexpr std::size_t kSkyMaterialSource = 0x2408;
constexpr std::size_t kCloudMaterial = 0x23e0;
constexpr std::size_t kCloudDetailMaterial = 0x23e8;

// These sites are in the same native view-production job. The constructor
// runs inside the job's synchronous view-build call, before any culling.
constexpr std::uint8_t kBeginBytes[]{0xe8, 0xeb, 0x55, 0x22, 0x00, 0x4c, 0x8b, 0xb6};
constexpr std::uint8_t kCameraHdriBytes[]{0x48, 0x89, 0x45, 0xd0, 0x48, 0x8b, 0x43, 0x20};
constexpr std::uint8_t kSavedCameraHistoryBytes[]{0x4d, 0x85, 0xed, 0x0f, 0x84, 0x27, 0x01, 0x00, 0x00};
constexpr std::uint8_t kCameraBytes[]{0x8b, 0x45, 0x88, 0xf7, 0xd0, 0x21, 0x45, 0x8c};
constexpr std::uint8_t kPublishViewBytes[]{0xe8, 0x92, 0x34, 0x01, 0x00, 0x48, 0x8b, 0x5d, 0xd0};
constexpr std::uint8_t kWrite3A7CAfterBytes[]{0x48, 0x8b, 0x95, 0x78, 0x24, 0x00, 0x00, 0x48, 0x85, 0xd2, 0x74, 0x08, 0x48, 0x8b};
constexpr std::uint8_t kPostBuildViewParamBytes[]{0x48, 0x8b, 0x48, 0x20, 0x32, 0xc0, 0x8b, 0x51, 0x08};
constexpr std::uint8_t kPostBuildLightCameraBytes[]{
    0x8b, 0x8d, 0x4c, 0x0d, 0x00, 0x00, 0x33, 0xf6, 0x89, 0x74, 0x24, 0x40, 0x85, 0xc9, 0x7e, 0x0d,
};
constexpr std::uint8_t kPostBuildLightMutateBytes[]{
    0xf3, 0x44, 0x0f, 0x10, 0x85, 0x78, 0x01, 0x00, 0x00, 0x8b, 0xfe, 0xf3, 0x44, 0x0f, 0x10, 0x8d,
};
constexpr std::uint8_t kPostBuildLightMutateSkipTargetBytes[]{
    0x41, 0x8b, 0xfc, 0x44, 0x8b, 0x74, 0x24, 0x30, 0x4d, 0x8d, 0xa5, 0x90, 0x3a, 0x00, 0x00,
};
constexpr std::uint8_t kCullMaskBytes[]{0x4c, 0x89, 0xa4, 0x24, 0xf0, 0x00, 0x00, 0x00, 0x45, 0x33, 0xe4};
constexpr std::uint8_t kCulledBytes[]{
    0x48, 0x8b, 0x5c, 0x24, 0x48, 0x4b, 0x8b, 0x74, 0xe5, 0x00, 0x48, 0x85, 0xdb, 0x74, 0x20,
};
constexpr std::uint8_t kFinishBytes[]{0x48, 0x8b, 0x8c, 0x24, 0xe0, 0x00, 0x00, 0x00, 0x48, 0x33, 0xcc};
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
constexpr std::uint8_t kCopyShadowmapTypeBytes[]{
    0x8b, 0x83, 0x10, 0x0e, 0x00, 0x00, 0x89, 0x86, 0x10, 0x0e, 0x00, 0x00,
};
constexpr std::uint8_t kStackCameraCtorBytes[]{
    0x48, 0x89, 0x4c, 0x24, 0x08, 0x53, 0x56, 0x57, 0x48, 0x83, 0xec, 0x40, 0x48, 0xc7, 0x44, 0x24,
};
// Verify the camera-copy body past its 10-byte prologue at 0x9d05a0+0x0a.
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
// EffectManager::SubmitEffects: checks [rsi+0x180] bit 1 to route an effect
// instance to View 1 ([0x143bf4b20]) instead of View 0 ([0x143bf4b08]).
constexpr std::uint8_t kEffectSubmitViewSelectBytes[]{
    0x8b, 0x86, 0x80, 0x01, 0x00, 0x00, 0xd1, 0xe8, 0xa8, 0x01, 0x4c, 0x8b, 0x0d, 0x93, 0x95, 0x7c,
};
constexpr std::uint8_t kOcclUpdateAllBytes[]{
    0x48, 0x89, 0x6c, 0x24, 0x18, 0x57, 0x48, 0x83, 0xec, 0x20, 0x48, 0x8b, 0xea, 0x48, 0x8b, 0xf9,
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

std::atomic<std::uint32_t> reportedStages{};
std::atomic<std::uint64_t> moraleHudEffectLastTickMs{};
std::atomic<std::uint64_t> edgeHudEffectLastTickMs{};
constexpr std::uint32_t kEmptyEffectLogSlot = 0xffffffffu;
std::array<std::atomic<std::uint32_t>, 16> loggedView1EffectIds{
    kEmptyEffectLogSlot, kEmptyEffectLogSlot, kEmptyEffectLogSlot, kEmptyEffectLogSlot,
    kEmptyEffectLogSlot, kEmptyEffectLogSlot, kEmptyEffectLogSlot, kEmptyEffectLogSlot,
    kEmptyEffectLogSlot, kEmptyEffectLogSlot, kEmptyEffectLogSlot, kEmptyEffectLogSlot,
    kEmptyEffectLogSlot, kEmptyEffectLogSlot, kEmptyEffectLogSlot, kEmptyEffectLogSlot,
};
thread_local PrimaryCameraClone primaryCameraClone;

enum class Stage : std::uint32_t {
    RightOwnerAttempt,
    RightOwnerLost,
    EyePairMissing,
    EyePairReady,
    SharedHdri,
    SharedSkyResource,
    SkyMaterialSource,
    CloudMaterialSource,
    EffectsViewsReady,
    RightVisualParamsCloned,
    RightGlobalUpdateSkipped,
    UnculledStereoViewsReady,
    RightPostBuildViewParamSynced,
    RightHdriFogMaskSynced,
    MoraleHudEffectAligned,
    EdgeHudEffectAligned,
    BinocularCullFrustumWidened,
    BinocularEffectsFrustumWidened,
    OcclUpdateAllBinocularWidened,
    PostBuildLightCameraStabilized,
    PostBuildLightDeduped,
    Flat2dAspectNormalized,
};

void LogUniqueView1Effect(std::uint32_t effectId, bool hudAligned) noexcept {
    if (effectId == kEmptyEffectLogSlot) {
        return;
    }
    for (auto& slot : loggedView1EffectIds) {
        auto current = slot.load(std::memory_order_relaxed);
        if (current == effectId) {
            return;
        }
        if (current == kEmptyEffectLogSlot &&
            slot.compare_exchange_strong(current, effectId, std::memory_order_acq_rel, std::memory_order_relaxed)) {
            char message[128]{};
            std::snprintf(message, sizeof(message), "Katana View 1 effect observed: id=0x%x (hudAligned=%u).",
                          effectId, static_cast<unsigned>(hudAligned));
            Log(message);
            return;
        }
    }
}

void ObserveEffectViewSubmit(SafetyHookContext& ctx) noexcept {
    if (!ready.load(std::memory_order_acquire) || !ctx.rsi) {
        return;
    }
    const auto flags = Read<std::uint32_t>(ctx.rsi + kEffectInstanceFlagsOffset);
    if ((flags & kEffectView1FlagBit) == 0u) {
        return;
    }
    const auto effectId = Read<std::uint32_t>(ctx.rsi + kEffectInstanceIdOffset);
    const auto nowMs = GetTickCount64();
    if (IsKatanaMoraleHudEffectId(effectId)) {
        moraleHudEffectLastTickMs.store(nowMs, std::memory_order_release);
    } else {
        edgeHudEffectLastTickMs.store(nowMs, std::memory_order_release);
    }
    LogUniqueView1Effect(effectId, true);
}

bool FirstReport(Stage stage) noexcept {
    const auto bit = 1u << static_cast<std::uint32_t>(stage);
    return (reportedStages.fetch_or(bit, std::memory_order_relaxed) & bit) == 0;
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
    if (!IsKatanaFlat2dPresentation()) {
        AcquireSRWLockShared(&handoff);
        if (tracking && tracking->scene == job.scene && TrackingClock::now() - tracking->sampledAt <= kMaxTrackingAge) {
            job.request = tracking;
        }
        ReleaseSRWLockShared(&handoff);
    }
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
        ClearInFlightStereoPackage(activePackage);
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
        if (provider && Read<std::uintptr_t>(ctx.rax + 0x20)) {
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
        const auto nowMs = GetTickCount64();
        const bool moraleActive = IsKatanaMoraleHudEffectActive(
            nowMs, moraleHudEffectLastTickMs.load(std::memory_order_acquire));
        const bool edgeActive = IsKatanaMoraleHudEffectActive(
            nowMs, edgeHudEffectLastTickMs.load(std::memory_order_acquire));
        const auto layout = SelectKatanaView1HudEffectsLayout(moraleActive, edgeActive);
        // Route ALL View 1 (#322 OldEffect) screen-edge VFX (winter frost 0x1B77,
        // dizzy/status borders, speed lines 0x2CC/0x2CD/0x2DB, foreground VFX
        // 0x1F40/0x1F41, and morale 0x280/0x281) onto the world-locked 4:3 curved
        // HUD instead of head-locked eye space.
        job.effectsCameras = KatanaEyeCameras::BuildHudAligned(
            camera, job.request->anchor, frame.views, kUnitsPerMeter, layout,
            frame.symmetricProjection);
        if (job.effectsCameras) {
            if (moraleActive && !edgeActive) {
                if (FirstReport(Stage::MoraleHudEffectAligned)) {
                    Log("Katana aligned View 1 morale-change VFX (0x280/0x281) onto the world-locked 4:3 curved HUD.");
                }
            } else if (FirstReport(Stage::EdgeHudEffectAligned)) {
                Log("Katana aligned View 1 screen-edge VFX onto the world-locked 4:3 curved HUD (centered).");
            }
        }
        if (!job.effectsCameras) {
            // Defensive fallback if anchor orientation is temporarily invalid.
            job.effectsCameras = KatanaEyeCameras::BuildPreservingProjection(
                camera, frame.head, frame.views, kUnitsPerMeter, frame.symmetricProjection);
        }
        if (job.effectsCameras) {
            RecordBinocularCullViewProj(*job.effectsCameras, 1.65f);
        }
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
    if (!ready.load(std::memory_order_acquire) || !ctx.r14 || ctx.rsi == 0 ||
        Read<std::uintptr_t>(ctx.r14 + kActivePackage) != ctx.rsi) {
        return;
    }
    const auto slot = Read<std::uint32_t>(ctx.rbp - 0x80);
    const bool stereoJob =
        job.request && ctx.r14 == job.request->scene &&
        (job.captureRequested || !IsKatanaFlat2dPresentation());
    if (!stereoJob) {
        // 2D flat-screen mode (Title, Briefing, Pause, Result, Camp/HomeCommand,
        // Loading, Movie, stalled-stereo transitions): Katana builds mono 3D cameras
        // with the portrait XR render extent (e.g. 3072x3264), which HdrOutput Mode=3
        // then blits fullscreen onto the 16:9 desktop backbuffer. Normalize slot 0
        // and slot 1 symmetric 3D cameras to 16:9 for exact 1:1 square proportions.
        if (IsKatanaFlat2dPresentation() && (slot == 0 || slot == kKatanaEffectsLeftSlot)) {
            const auto xr = GetKatanaXrRenderExtent();
            if (xr.width != 0u && xr.height != 0u) {
                const float xrAspect = static_cast<float>(xr.width) / static_cast<float>(xr.height);
                constexpr float kFlat2dTargetAspect = 16.0f / 9.0f;
                if (std::fabs(xrAspect - kFlat2dTargetAspect) > 0.02f) {
                    auto* camera = reinterpret_cast<std::byte*>(ctx.rbp + 0xd0);
                    if (NormalizeKatanaFlat2dAspect({camera, 0x162}, kFlat2dTargetAspect, xrAspect) &&
                        FirstReport(Stage::Flat2dAspectNormalized)) {
                        Log("Katana normalized 2D flat-screen 3D camera aspect from XR render target to 16:9.");
                    }
                }
            }
        }
        return;
    }
    if (slot != 0 && (slot != kKatanaStereoRightSlot || !job.captureRequested)) {
        return;
    }
    auto* camera = reinterpret_cast<std::byte*>(ctx.rbp + 0xd0);
    // Katana extracts the frustum planes from this camera immediately after
    // this site, then passes the same camera to its frame view constructor.
    const std::span storage{camera, KatanaCameraBasis{}.size()};
    if (slot == 0 && !job.cameras) {
        if (!IsKatanaGameplayDepthRange(Read<float>(reinterpret_cast<std::uintptr_t>(camera) + 0x140),
                                        Read<float>(reinterpret_cast<std::uintptr_t>(camera) + 0x144))) {
            return;
        }
        job.package = ctx.rsi;
        std::memcpy(job.gameplayEyeAtUp.data(), camera + kCameraPayload, job.gameplayEyeAtUp.size());
        job.hasGameplayEyeAtUp = true;
        std::array<std::byte, 64> headToWorld{};
        if (DeriveKatanaHeadToWorld(std::span<const std::byte, 64>{camera + 0x80, 64},
                                    job.request->anchor, job.request->frame.views,
                                    kUnitsPerMeter, headToWorld)) {
            float bx{}, by{}, bz{};
            std::memcpy(&bx, headToWorld.data() + 0x20, sizeof(bx));
            std::memcpy(&by, headToWorld.data() + 0x24, sizeof(by));
            std::memcpy(&bz, headToWorld.data() + 0x28, sizeof(bz));
            job.cyclopeanHeadForward = {-bx, -by, -bz};
        } else {
            job.cyclopeanHeadForward = {};
        }
        job.cameras = KatanaEyeCameras::Build(storage, job.request->anchor, job.request->frame.views,
                                              kUnitsPerMeter, job.request->frame.symmetricProjection);
        if (job.cameras) {
            RecordBinocularCullViewProj(*job.cameras, 1.60f);
        }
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
    if (job.cameras && job.package == ctx.rsi && job.cameras->Write(slot == 0 ? 0 : 1, {camera, 0x162})) {
        constexpr float zeroRoll = 0.0f;
        std::memcpy(camera + kCameraRollOffset, &zeroRoll, sizeof(zeroRoll));
        job.cameraMask |= 1u << slot;
        if (slot == 0) {
            job.activeStackCamFields = reinterpret_cast<std::uintptr_t>(camera + kCameraPayload);
            job.shadowGroup = Read<std::uint32_t>(reinterpret_cast<std::uintptr_t>(camera) + kCameraShadowGroup);
            job.shadowmapType = Read<std::uint32_t>(reinterpret_cast<std::uintptr_t>(camera) + kShadowmapType);
            if (job.captureRequested) {
                MarkInFlightStereoPackage(job.scene, job.package);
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
            // Preserve the exact cloned shadow profile (ShadowLightGroupID,
            // ShadowmapType, and cascade bounds) from slot 0 so world-map and
            // battle scenes never fabricate an extra right-eye shadow layer.
            std::memcpy(camera + kCameraShadowGroup, &job.shadowGroup, sizeof(job.shadowGroup));
            PrepareRightSkyResources(camera, job.views[0]);
        }
    }
}

void SyncRightPostBuildViewParam(SafetyHookContext& ctx) noexcept {
    // PostBuild_1D00DE0 runs on worker threads where thread_local job is empty.
    // Gate on cross-thread HasPreparedStereoViews(scene) so 0x1EA46F0 always
    // receives slot 0's live ViewParam for slot 6 without touching rbx.
    if (static_cast<std::uint32_t>(ctx.rsi) != kKatanaStereoRightSlot || !HasPreparedStereoViews(ctx.r14)) {
        return;
    }
    const auto leftViewParam = Read<std::uintptr_t>(ctx.r14 + 0x10);
    if (leftViewParam && Read<std::uintptr_t>(leftViewParam + 0x20)) {
        ctx.rax = leftViewParam;
        if (FirstReport(Stage::RightPostBuildViewParamSynced)) {
            Log("Katana synced post-build ViewParam settings to the native right view.");
        }
    }
}

void StabilizePostBuildLightCamera(SafetyHookContext& ctx) noexcept {
    if (!ready.load(std::memory_order_acquire) || !ctx.r13 || !ctx.rbp) {
        return;
    }
    // 0x1EA46F0 copied view[slot] (r13, holding HMD pose) into stack camera
    // [rbp-0x80] and next computes camera pitch/yaw from [rbp-0x70] (eye) and
    // [rbp-0x60] (at) and passes [rbp-0x50] (up) to rotate camera-relative
    // directional lights (including shadow light [r13+0x3D38]). Restore the
    // original 2D gameplay (eye, at, up) so HMD head pitch/yaw never swings
    // world lighting or shadows.
    std::array<std::byte, 48> gameplayEyeAtUp{};
    if (!TryGetPostBuildLightCamera(ctx.r13, gameplayEyeAtUp)) {
        return;
    }
    std::memcpy(reinterpret_cast<void*>(ctx.rbp - 0x70), gameplayEyeAtUp.data(), gameplayEyeAtUp.size());
    if (FirstReport(Stage::PostBuildLightCameraStabilized)) {
        Log("Katana stabilized camera-relative directional lights and shadows to the gameplay camera.");
    }
}

void DeduplicatePostBuildLightMutation(SafetyHookContext& ctx) noexcept {
    if (!ready.load(std::memory_order_acquire) || !ctx.r13 || !ctx.rbx || !imageModule) {
        return;
    }
    // PostBuild_1EA46F0 runs for both slot 0 and slot 6 and mutates shared
    // directional-light payloads (rbx = [r15+8]) in place. Skip duplicate
    // rotation when another eye already updated rbx for this frame package.
    if (!TryClaimPostBuildLightUpdate(ctx.r13, ctx.rbx)) {
        ctx.rip = reinterpret_cast<std::uintptr_t>(imageModule) + kPostBuildLightMutateSkipTargetRva;
        if (FirstReport(Stage::PostBuildLightDeduped)) {
            Log("Katana prevented duplicate stereo in-place rotation of shared directional lights.");
        }
    }
}

void SyncRightViewHdriFogMask(SafetyHookContext& ctx) noexcept {
    if (!job.captureRequested || ctx.r14 != job.scene || ctx.rsi != job.package ||
        static_cast<std::uint32_t>(ctx.r12) != kKatanaStereoRightSlot || !job.views[0] || !job.views[1]) {
        return;
    }
    // 0x1EC1460 writes camera->vtable[+0x478]() into view[slot]+0x3a7c, which
    // FogSlotCheck (0x1CB8140) compares against (1 << slot) in sky, transparent,
    // deferred and forward lighting passes. Mirror slot 0's polarity to slot 6.
    const auto leftMask = Read<std::uint32_t>(reinterpret_cast<std::uintptr_t>(job.views[0]) + kViewHdriFogMaskOffset);
    const std::uint32_t desiredRightMask = (leftMask & 1u) != 0 ? kRightEyeBit : 0u;
    const auto currentRightMask =
        Read<std::uint32_t>(reinterpret_cast<std::uintptr_t>(job.views[1]) + kViewHdriFogMaskOffset);
    if (currentRightMask != desiredRightMask) {
        std::memcpy(const_cast<std::byte*>(job.views[1]) + kViewHdriFogMaskOffset, &desiredRightMask,
                    sizeof(desiredRightMask));
        if (FirstReport(Stage::RightHdriFogMaskSynced)) {
            Log("Katana synced the right eye's +0x3a7c HDRI/fog slot mask to match slot 0.");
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

void WidenOcclUpdateAllCamera(SafetyHookContext& ctx) noexcept {
    if (!ready.load(std::memory_order_acquire) || !job.stack || !job.captureRequested || !job.cameras ||
        !ctx.rdx || ctx.rdx != job.activeStackCamFields) {
        return;
    }
    // OcclUpdateAll (0x1EB8B80 -> 0x23FEF00) builds software occluder frustums
    // from slot 0's CameraFields ([rbp+0xE0], with reverse-Z flag at +0x148).
    // Feed a pulled-back binocular union camera (1.25x FOV padding) so software
    // occlusion never clips walls/props visible on the right eye's outer edge
    // or during rapid head rotation.
    thread_local alignas(16) std::array<std::byte, 0x160> binocularOcclCam{};
    std::memcpy(binocularOcclCam.data(), reinterpret_cast<const void*>(ctx.rdx), binocularOcclCam.size());
    if (job.cameras->BuildBinocularCullingCameraFields(
            std::span<std::byte, 0x140>{binocularOcclCam.data(), 0x140}, 1.25f)) {
        ctx.rdx = reinterpret_cast<std::uintptr_t>(binocularOcclCam.data());
        if (FirstReport(Stage::OcclUpdateAllBinocularWidened)) {
            Log("Katana widened OcclUpdateAll (0x1EB8B80) software occluder camera to binocular union for both eyes.");
        }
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
            if (job.captureRequested) {
                // Widen BOTH View 1 (slot 1 & slot 7) culling frustums (+0x3980) to
                // a generous 1.60x binocular union so HUD-aligned morale VFX (0x280/0x281)
                // and screen-edge VFX are never prematurely culled at either eye's nasal
                // or outer asymmetric boundary.
                const bool widened = job.effectsCameras->WriteBinocularCullingFrustum(
                    std::span<std::byte, 0x80>{const_cast<std::byte*>(view) + kViewCullingFrustumOffset, 0x80},
                    true, true, 1.60f);
                if (widened && FirstReport(Stage::BinocularEffectsFrustumWidened)) {
                    Log("Katana widened View 1 (slot 1/7) culling frustums to binocular union for morale/edge VFX coverage.");
                }
            }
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
        Read<std::uint32_t>(ctx.r8 + kShadowmapType) == job.shadowmapType) {
        if (job.captureRequested) {
            // Widen BOTH views[0]+0x3980 and views[6]+0x3980 to a pulled-back
            // binocular union (1.20x) so neither hardcoded slot-0 cullers nor
            // per-eye frustum cullers pop walls/models at the right eye's outer
            // asymmetric edge or during rapid head turns; render matrices stay exact.
            const bool widened = job.cameras->WriteBinocularCullingFrustum(
                std::span<std::byte, 0x80>{const_cast<std::byte*>(view) + kViewCullingFrustumOffset, 0x80},
                true, true, 1.20f);
            if (eye == 0) {
                RecordKatanaAsymHookEvent(asym_probe::AsymHookId::BinocularCullFrustum, widened, !widened);
            }
            if (widened && FirstReport(Stage::BinocularCullFrustumWidened)) {
                Log("Katana widened stereo views[0/6]+0x3980 culling frustums to binocular union for asymmetric VR coverage.");
            }
        }
        if (eye == 1 && IsFullViewRect(job.views[0])) {
            // Normalize the right view's viewport immediately on publish so
            // scenes that bypass occlusion culling (such as the world map)
            // still publish a valid full-view right eye.
            constexpr std::array fullView{0.0f, 0.0f, 1.0f, 1.0f};
            std::memcpy(reinterpret_cast<std::byte*>(ctx.r8) + kViewRect, fullView.data(), sizeof(fullView));
        }
        StoreRenderedCameraHistory(slot, eye, view);
        if (job.hasGameplayEyeAtUp) {
            RecordPostBuildLightCamera(view, job.package, eye == 0, job.gameplayEyeAtUp,
                                       std::span<const std::byte, 64>{view + 0x80, 64},
                                       job.cyclopeanHeadForward);
        }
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
    // Only selected mask bits enter 1AD862C. Read the operand of the upcoming
    // RSI load here. FinishJob consumes the mask after the entire loop returns.
    if (slot > kKatanaEffectsRightSlot || !ctx.r13) return;
    const auto* view = Read<const std::byte*>(ctx.r13 + slot * sizeof(void*));
    if (view && (((slot == 0 || slot == kKatanaStereoRightSlot) &&
                  view == job.views[slot == 0 ? 0 : 1]) ||
                 ((slot == kKatanaEffectsLeftSlot || slot == kKatanaEffectsRightSlot) &&
                  view == job.effectsViews[slot == kKatanaEffectsLeftSlot ? 0 : 1]))) {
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
    if (view && IsKatanaGameplayDepthRange(Read<float>(view + 0x140), Read<float>(view + 0x144))) {
        const bool publishedBothViews =
            (job.cameraMask & kEyeMask) == kEyeMask && package == job.package &&
            job.views[0] && job.views[1] && job.views[0] != job.views[1] &&
            Read<const std::byte*>(package + kViewSlots) == job.views[0] &&
            Read<const std::byte*>(package + kViewSlots + sizeof(void*) * kKatanaStereoRightSlot) == job.views[1] &&
            IsFullViewRect(job.views[0]) && IsFullViewRect(job.views[1]);
        const bool stereoViewsReady =
            publishedBothViews && (!job.cullEntered || (job.cullMask & kEyeMask) == kEyeMask);
        publishedPair = PublishCompletedJob(package, view, publishedBothViews, stereoViewsReady, currentRequest);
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
    if (publishedPair && (job.cullMask & kEffectsMask) == kEffectsMask && FirstReport(Stage::EffectsViewsReady)) {
        Log("Katana prepared and culled independent auxiliary effects views for both eyes.");
    }
    job = {};
}

constexpr std::array kViewJobSites{
    Site{kEffectSubmitViewSelectRva, kEffectSubmitViewSelectBytes, &ObserveEffectViewSubmit},
    Site{0x1ad8530, kBeginBytes, &BeginJob},
    Site{0x1cfdda7, kCameraHdriBytes, &PrepareCameraHdri},
    Site{0x1cff569, kSavedCameraHistoryBytes, &ObserveNativeCameraHistoryWrite},
    Site{kGlobalSceneUpdateRva, kGlobalSceneUpdateBytes, &SkipRightGlobalSceneUpdate},
    Site{0x1cffd77, kCameraBytes, &PrepareView},
    Site{kOcclUpdateAllRva, kOcclUpdateAllBytes, &WidenOcclUpdateAllCamera},
    Site{0x1cfde94, kPrimarySlotsBytes, &PrepareEffectsCamera},
    Site{0x1cfff29, kPublishViewBytes, &VerifyConstructedView},
    Site{kWrite3A7CAfterRva, kWrite3A7CAfterBytes, &SyncRightViewHdriFogMask},
    Site{kPostBuildViewParamRva, kPostBuildViewParamBytes, &SyncRightPostBuildViewParam},
    Site{kPostBuildLightCameraRva, kPostBuildLightCameraBytes, &StabilizePostBuildLightCamera},
    Site{kPostBuildLightMutateRva, kPostBuildLightMutateBytes, &DeduplicatePostBuildLightMutation},
    Site{0x1ad85a7, kCullMaskBytes, &IncludeRightInCull},
    Site{0x1ad862c, kCulledBytes, &ObserveCulledView},
    Site{0x1ad8682, kFinishBytes, &FinishJob},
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
        std::memcmp(image + 0x1e9f351, kCopyShadowmapTypeBytes, sizeof(kCopyShadowmapTypeBytes)) != 0 ||
        std::memcmp(image + kStackCameraCtorRva, kStackCameraCtorBytes, sizeof(kStackCameraCtorBytes)) != 0 ||
        std::memcmp(image + kStackCameraCopyRva + kStackCameraCopyBodyOffset, kStackCameraCopyBodyBytes,
                    sizeof(kStackCameraCopyBodyBytes)) != 0 ||
        std::memcmp(image + kStackCameraDtorRva, kStackCameraDtorBytes, sizeof(kStackCameraDtorBytes)) != 0 ||
        std::memcmp(image + kGlobalSceneSkipTargetRva, kGlobalSceneSkipTargetBytes,
                    sizeof(kGlobalSceneSkipTargetBytes)) != 0 ||
        std::memcmp(image + kPostBuildLightMutateSkipTargetRva, kPostBuildLightMutateSkipTargetBytes,
                    sizeof(kPostBuildLightMutateSkipTargetBytes)) != 0 ||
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
    const auto registrationSites = GetKatanaSceneRegistrationSites();
    const auto headCullingSites = GetKatanaHeadCullingSites();
    const std::array<std::span<const Site>, 3> siteGroups{
        std::span{kViewJobSites}, registrationSites, headCullingSites,
    };
    for (const auto group : siteGroups) {
        for (const auto& site : group) {
            if (std::memcmp(image + site.rva, site.bytes.data(), site.bytes.size()) != 0) {
                char message[128]{};
                std::snprintf(message, sizeof(message),
                              "Native stereo view producer skipped due to different instructions at RVA 0x%zx.",
                              site.rva);
                Log(message);
                return false;
            }
        }
    }
    try {
        auto hooks = std::make_unique<std::vector<SafetyHookMid>>();
        hooks->reserve(kViewJobSites.size() + registrationSites.size() + headCullingSites.size());
        for (const auto group : siteGroups) {
            for (const auto& site : group) {
                auto hook = safetyhook::create_mid(image + site.rva, site.callback);
                if (!hook) {
                    return false;
                }
                hooks->push_back(std::move(hook));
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

}  // namespace dwvr
