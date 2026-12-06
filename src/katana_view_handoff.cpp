#include "katana_native_views_internal.hpp"

#include "log.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdio>
#include <cstring>

namespace dwvr {
namespace {

using namespace native_views_detail;

struct RenderedCameraHistory {
    std::uintptr_t scene{};
    std::uint64_t trackingOrigin{};
    std::array<std::byte, KatanaCameraBasis{}.size() - kCameraPayload> camera{};
};

enum class HandoffStage : std::uint32_t {
    SceneSelected,
    ScenePackageMissing,
    LeftEyeCameraHistory,
    RightEyeCameraHistory,
};

std::atomic<std::uint32_t> reportedHandoffStages{};
std::atomic<std::uint32_t> reportedRegStages{};
std::array<std::optional<KatanaNativeViewPair>, 4> completedPairs{};
std::size_t nextCompletedPair{};
std::uint64_t highestRequestedSerial{};
std::uint64_t minValidSerial{1};
std::array<RenderedCameraHistory, 2> renderedCameraHistory{};
std::array<KatanaScenePackage, 16> preparedScenes{};
std::size_t nextPreparedScene{};
std::atomic<std::uint64_t> statPackagesMissing{};
std::uint64_t nextSceneEpoch{};

bool FirstHandoffReport(HandoffStage stage) noexcept {
    const auto bit = 1u << static_cast<std::uint32_t>(stage);
    return (reportedHandoffStages.fetch_or(bit, std::memory_order_relaxed) & bit) == 0;
}

}  // namespace

namespace native_views_detail {

std::atomic<bool> ready{false};
std::atomic<std::uintptr_t> selectedScene{};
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

bool HasPreparedStereoViews(std::uintptr_t scene) noexcept {
    if (!ready.load(std::memory_order_acquire) || !scene || selectedScene.load(std::memory_order_acquire) != scene ||
        (Read<std::uint32_t>(scene + kBuiltSlots) & kEyeMask) != kEyeMask) {
        return false;
    }
    const auto packageAddress = Read<std::uintptr_t>(scene + kActivePackage);
    if (!packageAddress) {
        return false;
    }
    // PostBuild_1D00DE0 runs inside the active view job before FinishJob publishes
    // the package into preparedScenes. Recognize the live in-progress stereo pair.
    if (job.stack && job.scene == scene && job.captureRequested && job.package == packageAddress &&
        job.views[0] && job.views[1]) {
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
    return matches;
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
    if (FirstHandoffReport(eye == 0 ? HandoffStage::LeftEyeCameraHistory : HandoffStage::RightEyeCameraHistory)) {
        Log(eye == 0 ? "Katana camera history stored the rendered left OpenXR eye pose."
                     : "Katana camera history stored the rendered right OpenXR eye pose.");
    }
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
