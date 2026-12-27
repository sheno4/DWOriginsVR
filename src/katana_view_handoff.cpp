#include "katana_native_views_internal.hpp"

#include "katana_dlss_stereo.hpp"
#include "katana_stereo_hotpath.hpp"
#include "log.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdio>
#include <cstring>

namespace dwvr {
namespace {

using namespace native_views_detail;

struct CompletedPairRecord {
    KatanaNativeViewPair pair;
    std::uint64_t trackingOrigin{};
    std::array<KatanaCameraPayload, 2> eyeCameras{};
    bool hasEyeCameras{};
};

enum class HandoffStage : std::uint32_t {
    SceneSelected,
    ScenePackageMissing,
    LeftEyeCameraHistory,
    RightEyeCameraHistory,
};

std::atomic<std::uint32_t> reportedHandoffStages{};
std::atomic<std::uint32_t> reportedRegStages{};
std::array<std::optional<CompletedPairRecord>, 4> completedPairs{};
std::size_t nextCompletedPair{};
std::uint64_t highestRequestedSerial{};
std::uint64_t minValidSerial{1};
KatanaCommittedCameraHistory committedCameraHistory{};
std::array<KatanaScenePackage, 16> preparedScenes{};
std::size_t nextPreparedScene{};
std::atomic<std::uint64_t> statPackagesMissing{};
std::uint64_t nextSceneEpoch{};
PreparedStereoFastCache preparedFastCache{};
HeadTrackingFastSnapshot trackingFastSnapshot{};
SRWLOCK postBuildLightLock = SRWLOCK_INIT;
KatanaPostBuildLightCameraCache postBuildLightCache{};
SRWLOCK binocularCullVpLock = SRWLOCK_INIT;
KatanaBinocularCullVpCache binocularCullVpCache{};

void SeedCameraBanks(std::byte* package, std::size_t offset, const KatanaCameraPayload& previous) noexcept {
    // 0x18A25B0 and 0x189FE99 compensate for dropped simulation jobs via
    // +25E. Our history already skipped them. Leave +25E intact for skinning.
    SeedKatanaCameraBanks(package + kPackageCameraHistory + offset,
                          package + kPackageOlderCameraHistory + offset, previous);
}

void CommitClaimedPairLocked(const CompletedPairRecord& record) noexcept {
    if (!record.hasEyeCameras || !record.pair.package || !record.pair.scene) {
        return;
    }
    const auto sceneAddress = reinterpret_cast<std::uintptr_t>(record.pair.scene);
    auto* packageBytes = const_cast<std::byte*>(static_cast<const std::byte*>(record.pair.package));
    const auto historyOrigin =
        record.trackingOrigin ^ (record.pair.symmetricProjection ? (std::uint64_t{1} << 63) : 0ull);
    bool reset = false;
    for (std::size_t eye = 0; eye < 2; ++eye) {
        const std::uint32_t slot = eye == 0 ? 0u : kKatanaStereoRightSlot;
        const auto offset = slot * kCameraHistoryStride;
        KatanaCameraPayload previous{};
        reset |= committedCameraHistory.CommitClaimed(eye, sceneAddress, historyOrigin,
                                                      record.eyeCameras[eye], previous);
        SeedCameraBanks(packageBytes, offset, previous);
    }
    if (reset) NotifyKatanaDlssHistoryReset();
    static std::uint64_t claimed{}, dropped{};
    const auto count = std::to_integer<unsigned>(packageBytes[0x25e]);
    dropped += count != 0;
    if (++claimed == 1 || (count && dropped == 1) || claimed % 1024 == 0) {
        char msg[160]{};
        std::snprintf(msg, sizeof(msg), "Katana camera history pkg+25E=%u droppedPackages=%llu/%llu banks=previous.",
                      count, dropped, claimed);
        Log(msg);
    }
}

bool FirstHandoffReport(HandoffStage stage) noexcept {
    const auto bit = 1u << static_cast<std::uint32_t>(stage);
    return (reportedHandoffStages.fetch_or(bit, std::memory_order_relaxed) & bit) == 0;
}

}  // namespace

namespace native_views_detail {

std::atomic<bool> ready{false};
std::atomic<bool> flat2dPresentation{true};
std::atomic<std::uintptr_t> selectedScene{};
std::atomic<std::uintptr_t> inFlightStereoScene{};
std::atomic<std::uintptr_t> inFlightStereoPackage{};
HMODULE imageModule{};
SRWLOCK handoff = SRWLOCK_INIT;
std::optional<Request> pending;
std::optional<Request> tracking;
std::atomic<std::uint64_t> statPairsReady{};
std::atomic<std::uint64_t> statPairsUnculled{};
std::atomic<std::uint64_t> statPairsMissedHandoff{};
std::atomic<std::uint64_t> statMonoSkippedRight{};
thread_local Job job;

HMODULE GetNativeViewImage() noexcept {
    return imageModule;
}

void MarkInFlightStereoPackage(std::uintptr_t scene, std::uintptr_t package) noexcept {
    inFlightStereoScene.store(scene, std::memory_order_release);
    inFlightStereoPackage.store(package, std::memory_order_release);
}

void ClearInFlightStereoPackage(std::uintptr_t package) noexcept {
    if (!package) {
        return;
    }
    std::uintptr_t expected = package;
    inFlightStereoPackage.compare_exchange_strong(expected, 0, std::memory_order_acq_rel);
}

bool HasPreparedStereoViews(std::uintptr_t scene) noexcept {
    if (!ready.load(std::memory_order_acquire) || !scene || selectedScene.load(std::memory_order_acquire) != scene ||
        (Read<std::uint32_t>(scene + kBuiltSlots) & kEyeMask) != kEyeMask) {
        return false;
    }
    const auto packageAddress = Read<std::uintptr_t>(scene + kActivePackage);
    if (!packageAddress) {
        return false;
    }
    // PostBuild_1D00DE0 and worker-thread scene/light/geometry registrations run
    // concurrently across threads while the active view job is still in flight,
    // before FinishJob publishes the package into preparedScenes.
    if (job.stack && job.scene == scene && job.captureRequested && job.package == packageAddress &&
        job.views[0] && job.views[1]) {
        return true;
    }
    if (inFlightStereoScene.load(std::memory_order_acquire) == scene &&
        inFlightStereoPackage.load(std::memory_order_acquire) == packageAddress) {
        return true;
    }
    if (preparedFastCache.Matches(scene, packageAddress)) {
        return true;
    }
    const auto* package = reinterpret_cast<const void*>(packageAddress);
    AcquireSRWLockShared(&handoff);
    // Geometry registration belongs to the native package. An OpenXR sample
    // can time out independently before those workers finish registering it.
    const bool matches = std::ranges::any_of(preparedScenes, [scene, package](const auto& entry) {
        return entry.stereoViewsReady && entry.package == package && entry.scene == reinterpret_cast<const void*>(scene);
    });
    ReleaseSRWLockShared(&handoff);
    if (matches) {
        return true;
    }
    const auto leftView = Read<std::uintptr_t>(packageAddress + kViewSlots);
    const auto rightView = Read<std::uintptr_t>(packageAddress + kViewSlots + sizeof(void*) * kKatanaStereoRightSlot);
    return leftView != 0 && rightView != 0 && leftView != rightView &&
           IsKatanaGameplayDepthRange(Read<float>(leftView + 0x140), Read<float>(leftView + 0x144)) &&
           IsKatanaGameplayDepthRange(Read<float>(rightView + 0x140), Read<float>(rightView + 0x144));
}

bool HasPreparedStereoPackage(std::uintptr_t packageAddress) noexcept {
    // Never true without an active OpenXR stereo session (flatscreen untouched).
    if (!ready.load(std::memory_order_acquire) || !packageAddress) {
        return false;
    }
    if (job.stack && job.captureRequested && job.package == packageAddress && job.views[0] && job.views[1]) {
        return true;
    }
    if (inFlightStereoPackage.load(std::memory_order_acquire) == packageAddress) {
        return true;
    }
    if (preparedFastCache.MatchesPackage(packageAddress)) {
        return true;
    }
    const auto* package = reinterpret_cast<const void*>(packageAddress);
    AcquireSRWLockShared(&handoff);
    const bool matches = std::ranges::any_of(preparedScenes, [package](const auto& entry) {
        return entry.stereoViewsReady && entry.package == package;
    });
    ReleaseSRWLockShared(&handoff);
    if (matches) {
        return true;
    }
    const auto leftView = Read<std::uintptr_t>(packageAddress + kViewSlots);
    const auto rightView = Read<std::uintptr_t>(packageAddress + kViewSlots + sizeof(void*) * kKatanaStereoRightSlot);
    return leftView != 0 && rightView != 0 && leftView != rightView &&
           IsKatanaGameplayDepthRange(Read<float>(leftView + 0x140), Read<float>(leftView + 0x144)) &&
           IsKatanaGameplayDepthRange(Read<float>(rightView + 0x140), Read<float>(rightView + 0x144));
}

bool TryGetActiveHeadTracking(XrPosef& outAnchor, std::array<XrView, 2>& outEyes,
                              std::uintptr_t* outScene) noexcept {
    if (!ready.load(std::memory_order_acquire) || flat2dPresentation.load(std::memory_order_acquire)) {
        return false;
    }
    const auto activeScene = selectedScene.load(std::memory_order_acquire);
    if (activeScene == 0u) {
        return false;
    }
    const auto requiredScene = outScene ? activeScene : 0u;
    const auto fastStatus = trackingFastSnapshot.TryRead(
        GetTickCount64(), static_cast<std::uint64_t>(kMaxTrackingAge.count()),
        requiredScene, outAnchor, outEyes, outScene);
    if (fastStatus != FastReadStatus::Contended) {
        return fastStatus == FastReadStatus::Hit;
    }
    AcquireSRWLockShared(&handoff);
    const bool valid = tracking.has_value() && (TrackingClock::now() - tracking->sampledAt) <= kMaxTrackingAge &&
                       (!outScene || tracking->scene == selectedScene.load(std::memory_order_acquire));
    if (valid) {
        outAnchor = tracking->anchor;
        outEyes = tracking->frame.views;
        if (outScene) {
            *outScene = tracking->scene;
        }
    }
    ReleaseSRWLockShared(&handoff);
    return valid;
}

bool HasPreparedRightEffects(std::uintptr_t scene) noexcept {
    if (!scene) {
        return false;
    }
    const auto built = Read<std::uint32_t>(scene + kBuiltSlots);
    if ((built & kEffectsMask) != kEffectsMask) {
        return false;
    }
    const auto package = Read<std::uintptr_t>(scene + kActivePackage);
    return package != 0 &&
           Read<std::uintptr_t>(package + kViewSlots + sizeof(void*) * kKatanaEffectsLeftSlot) != 0 &&
           Read<std::uintptr_t>(package + kViewSlots + sizeof(void*) * kKatanaEffectsRightSlot) != 0;
}

bool FirstRegistrationReport(RegistrationStage stage) noexcept {
    const auto bit = 1u << static_cast<std::uint32_t>(stage);
    return (reportedRegStages.fetch_or(bit, std::memory_order_relaxed) & bit) == 0;
}

void StoreRenderedCameraHistory(std::uint32_t slot, std::size_t eye, const std::byte* view) noexcept {
    if (!job.request || eye >= 2) {
        return;
    }
    const auto origin = job.request->frame.trackingOrigin;
    const auto historyOrigin =
        origin ^ (job.request->frame.symmetricProjection ? (std::uint64_t{1} << 63) : 0ull);
    KatanaCameraPayload current{};
    std::memcpy(current.data(), view + kCameraPayload, current.size());
    job.eyeCameraPayloads[eye] = current;
    job.eyeCameraMask |= 1u << eye;
    job.eyeTrackingOrigin = origin;

    if (!(job.historyWrites & (1u << slot))) {
        return;
    }
    const auto offset = slot * kCameraHistoryStride;
    auto* scene = reinterpret_cast<std::byte*>(job.scene);
    auto* package = reinterpret_cast<std::byte*>(job.package);
    KatanaCameraPayload previous{};
    AcquireSRWLockShared(&handoff);
    committedCameraHistory.ResolvePrevious(eye, job.scene, historyOrigin, current, previous);
    ReleaseSRWLockShared(&handoff);

    SeedCameraBanks(package, offset, previous);
    std::memcpy(scene + kSceneOlderCameraHistory + offset, previous.data(), previous.size());
    std::memcpy(scene + kSceneCameraHistory + offset, current.data(), current.size());
    if (FirstHandoffReport(eye == 0 ? HandoffStage::LeftEyeCameraHistory : HandoffStage::RightEyeCameraHistory)) {
        Log(eye == 0 ? "Katana camera history stored the rendered left OpenXR eye pose."
                     : "Katana camera history stored the rendered right OpenXR eye pose.");
    }
}

void RecordPostBuildLightCamera(const std::byte* view, std::uintptr_t package, bool isPrimaryEye,
                                std::span<const std::byte, 48> gameplayEyeAtUp,
                                std::span<const std::byte, 64> renderedViewMatrix,
                                std::span<const float, 3> headForward) noexcept {
    if (!view || !package) {
        return;
    }
    AcquireSRWLockExclusive(&postBuildLightLock);
    postBuildLightCache.RecordView(reinterpret_cast<std::uintptr_t>(view), package, isPrimaryEye, gameplayEyeAtUp,
                                   renderedViewMatrix, headForward);
    ReleaseSRWLockExclusive(&postBuildLightLock);
}

void RecordBinocularCullViewProj(const KatanaEyeCameras& cameras, float fovPadding) noexcept {
    std::array<std::byte, 64> leftView{};
    std::array<std::byte, 64> rightView{};
    std::array<std::byte, 64> unionVp{};
    if (!cameras.CopyEyeViewMatrix(0, leftView) || !cameras.CopyEyeViewMatrix(1, rightView) ||
        !cameras.BuildBinocularCullingViewProj(unionVp, fovPadding)) {
        return;
    }
    AcquireSRWLockExclusive(&binocularCullVpLock);
    binocularCullVpCache.RecordPair(leftView, rightView, unionVp);
    ReleaseSRWLockExclusive(&binocularCullVpLock);
}

bool TryGetPostBuildLightCamera(std::uintptr_t view, std::array<std::byte, 48>& outGameplayEyeAtUp) noexcept {
    if (!view) {
        return false;
    }
    AcquireSRWLockShared(&postBuildLightLock);
    const bool found = postBuildLightCache.TryLookupView(view, outGameplayEyeAtUp);
    ReleaseSRWLockShared(&postBuildLightLock);
    return found;
}

bool TryGetPostBuildLightCameraOrMatrix(std::uintptr_t camera, std::span<const std::byte, 64> viewMatrix,
                                        std::array<std::byte, 48>& outGameplayEyeAtUp) noexcept {
    if (!camera) {
        return false;
    }
    AcquireSRWLockShared(&postBuildLightLock);
    const bool found = postBuildLightCache.TryLookupViewOrMatrix(camera, viewMatrix, outGameplayEyeAtUp);
    ReleaseSRWLockShared(&postBuildLightLock);
    return found;
}

bool TryGetBillboardCameraBasis(std::uintptr_t camera, std::span<const std::byte, 64> viewMatrix,
                                std::array<std::byte, 48>& outGameplayEyeAtUp,
                                std::array<float, 3>& outHeadForward) noexcept {
    if (!camera) {
        return false;
    }
    AcquireSRWLockShared(&postBuildLightLock);
    const bool found =
        postBuildLightCache.TryLookupBillboardBasis(camera, viewMatrix, outGameplayEyeAtUp, outHeadForward);
    ReleaseSRWLockShared(&postBuildLightLock);
    return found;
}

bool TryClaimPostBuildLightUpdate(std::uintptr_t view, std::uintptr_t lightPayload) noexcept {
    if (!view || !lightPayload) {
        return true;
    }
    AcquireSRWLockExclusive(&postBuildLightLock);
    const bool claimed = postBuildLightCache.TryClaimLightUpdate(view, lightPayload);
    ReleaseSRWLockExclusive(&postBuildLightLock);
    return claimed;
}

bool PublishCompletedJob(std::uintptr_t package, std::uintptr_t view, [[maybe_unused]] bool publishedBothViews,
                         bool stereoViewsReady, bool& currentRequest) noexcept {
    bool publishedPair = false;
    AcquireSRWLockExclusive(&handoff);
    const auto epoch = ++nextSceneEpoch;
    const auto* scene = reinterpret_cast<const void*>(job.scene);
    const auto* manager = reinterpret_cast<const void*>(job.manager);
    const auto* framePackage = reinterpret_cast<const void*>(package);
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
    if (stereoViewsReady) {
        preparedFastCache.Publish(job.scene, package);
    } else {
        preparedFastCache.InvalidateIfPackage(package);
    }
    const auto jobSerial = job.captureRequested && job.request ? job.request->frame.serial : 0u;
    currentRequest = jobSerial != 0 && jobSerial >= minValidSerial;
    if (currentRequest && stereoViewsReady) {
        const CompletedPairRecord produced{
            KatanaNativeViewPair{jobSerial, epoch, scene, framePackage, job.views,
                                 job.request->anchor, job.request->frame.views, true,
                                 job.request->frame.symmetricProjection},
            job.eyeTrackingOrigin,
            job.eyeCameraPayloads,
            (job.eyeCameraMask & 3u) == 3u,
        };
        bool replaced = false;
        for (auto& entry : completedPairs) {
            if (entry && entry->pair.package == framePackage) {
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
    return publishedPair;
}

}  // namespace native_views_detail

void PrepareKatanaNativeScene(const void* scene) noexcept {
    selectedScene.store(reinterpret_cast<std::uintptr_t>(scene), std::memory_order_release);
    if (scene && FirstHandoffReport(HandoffStage::SceneSelected)) {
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
    trackingFastSnapshot.Store(anchor, frame.views, reinterpret_cast<std::uintptr_t>(scene), GetTickCount64());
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
        trackingFastSnapshot.Clear();
        preparedFastCache.Clear();
        AcquireSRWLockExclusive(&postBuildLightLock);
        postBuildLightCache.Clear();
        ReleaseSRWLockExclusive(&postBuildLightLock);
        // A menu or loading interval can retain both the scene address and
        // tracking origin. Seed the next pair from its own poses and let the
        // first claim notify DLSS once. A skipped job alone is not a cut.
        committedCameraHistory.Reset();
    }
    ReleaseSRWLockExclusive(&handoff);
}

void SetKatanaFlat2dPresentation(bool flat2d) noexcept {
    flat2dPresentation.store(flat2d, std::memory_order_release);
}

bool IsKatanaFlat2dPresentation() noexcept {
    return flat2dPresentation.load(std::memory_order_acquire);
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
        if (view && IsKatanaGameplayDepthRange(Read<float>(view + 0x140), Read<float>(view + 0x144))) {
            statPackagesMissing.fetch_add(1, std::memory_order_relaxed);
            if (FirstHandoffReport(HandoffStage::ScenePackageMissing)) {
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
        if (entry && entry->pair.frameSerial == frameSerial && entry->pair.package == package) {
            CommitClaimedPairLocked(*entry);
            result = entry->pair;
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
    std::optional<CompletedPairRecord>* best{};
    for (auto& entry : completedPairs) {
        if (entry && entry->pair.package == package &&
            (!best || entry->pair.frameSerial > (*best)->pair.frameSerial)) {
            best = &entry;
        }
    }
    if (best) {
        CommitClaimedPairLocked(**best);
        result = (*best)->pair;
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

bool TryGetKatanaHeadTracking(XrPosef& outAnchor, std::array<XrView, 2>& outEyes,
                              std::uintptr_t* outScene) noexcept {
    return TryGetActiveHeadTracking(outAnchor, outEyes, outScene);
}

bool TryGetKatanaGameplayEyeAtUp(std::uintptr_t view,
                                 std::array<std::byte, 48>& outGameplayEyeAtUp) noexcept {
    return TryGetPostBuildLightCamera(view, outGameplayEyeAtUp);
}

bool TryGetKatanaGameplayEyeAtUpForCamera(std::uintptr_t camera, std::span<const std::byte, 64> viewMatrix,
                                          std::array<std::byte, 48>& outGameplayEyeAtUp) noexcept {
    return TryGetPostBuildLightCameraOrMatrix(camera, viewMatrix, outGameplayEyeAtUp);
}

bool TryGetKatanaBillboardCameraBasis(std::uintptr_t camera, std::span<const std::byte, 64> viewMatrix,
                                      std::array<std::byte, 48>& outGameplayEyeAtUp,
                                      std::array<float, 3>& outHeadForward) noexcept {
    return TryGetBillboardCameraBasis(camera, viewMatrix, outGameplayEyeAtUp, outHeadForward);
}

bool TryGetKatanaBinocularCullViewProj(std::span<const std::byte, 64> eyeViewMatrix,
                                       std::array<std::byte, 64>& outUnionViewProj) noexcept {
    if (!ready.load(std::memory_order_acquire) || flat2dPresentation.load(std::memory_order_acquire)) {
        return false;
    }
    AcquireSRWLockShared(&binocularCullVpLock);
    const bool found = binocularCullVpCache.TryLookupUnionViewProj(eyeViewMatrix, outUnionViewProj);
    ReleaseSRWLockShared(&binocularCullVpLock);
    return found;
}

}  // namespace dwvr
