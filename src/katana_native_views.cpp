#include "katana_native_views.hpp"

#include "katana_right_slot.hpp"
#include "katana_stereo.hpp"
#include "log.hpp"

#include <safetyhook.hpp>

#include <atomic>
#include <cstdio>
#include <cstring>
#include <memory>
#include <span>

namespace dwvr {
namespace {

constexpr std::uint32_t kRightSlot = 4;
constexpr std::uint32_t kEyeMask = 1u | (1u << kRightSlot);
constexpr std::size_t kRegisteredSlots = 0x19860;
constexpr std::size_t kBuiltSlots = 0x19870;
constexpr std::size_t kActivePackage = 0x18610;
constexpr std::size_t kViewSlots = 0x158;
constexpr std::size_t kPrimaryViewMask = 0x60b8;
constexpr std::size_t kViewRect = 0x1e9c;
constexpr std::size_t kCameraShadowGroup = 0xdcc;
constexpr float kUnitsPerMeter = static_cast<float>(DWORIGINSVR_KATANA_UNITS_PER_METRE);
static_assert(kUnitsPerMeter > 0.0f);

// Five sites in the same native view-production job. The constructor site
// runs inside the job's synchronous view-build call, before any culling.
constexpr std::uint8_t kBeginBytes[]{0xe8, 0xeb, 0x55, 0x22, 0x00, 0x4c, 0x8b, 0xb6};
constexpr std::uint8_t kCameraBytes[]{0xe8, 0xe5, 0x34, 0x01, 0x00, 0x44, 0x8b, 0x6d, 0x88};
constexpr std::uint8_t kPublishViewBytes[]{0xe8, 0x92, 0x34, 0x01, 0x00, 0x48, 0x8b, 0x5d, 0xd0};
constexpr std::uint8_t kCullMaskBytes[]{0x4c, 0x89, 0xa4, 0x24, 0xf0, 0x00, 0x00, 0x00, 0x45, 0x33, 0xe4};
constexpr std::uint8_t kCulledBytes[]{0x8b, 0xc7, 0xf7, 0xd0, 0x23, 0xe8, 0x41, 0xff, 0xc4, 0xd1, 0xc7};
constexpr std::uint8_t kFinishBytes[]{0x48, 0x8b, 0x8c, 0x24, 0xe0, 0x00, 0x00, 0x00, 0x48, 0x33, 0xcc};
constexpr std::uint8_t kEnvironmentMaskBytes[]{0x89, 0x5c, 0x24, 0x50, 0x8b, 0xc3, 0x89, 0x5c, 0x24, 0x60};
// 0x1C7DBB0's native viewport accessor reads x, y, width and height as floats.
constexpr std::uint8_t kViewRectBytes[]{0xf3, 0x0f, 0x10, 0x8a, 0x9c, 0x1e, 0x00, 0x00};
// The stock camera stores ShadowLightGroupID in its cached frame parameters.
// Its getter copies the cache from owner+0x2e40, so +0x3c0c becomes +0xdcc.
constexpr std::uint8_t kStoreShadowGroupBytes[]{0x89, 0x87, 0x0c, 0x3c, 0x00, 0x00};
constexpr std::uint8_t kCopyCameraParamsBytes[]{0x48, 0x8d, 0x93, 0x40, 0x2e, 0x00, 0x00};
constexpr std::uint8_t kCopyViewShadowGroupBytes[]{0x8b, 0x83, 0xcc, 0x0d, 0x00, 0x00,
                                                  0x89, 0x86, 0xcc, 0x0d, 0x00, 0x00};

struct ViewResource {
    std::size_t stockCall;
    std::size_t allocator;
    std::size_t argument;
};

// The auxiliary camera path leaves these constructor arguments empty. Keep
// the stock order, including the two allocations from the same resource pool.
constexpr std::array kPrimaryViewResources{
    ViewResource{0x1cff92d, 0x1ebd610, 0x58},
    ViewResource{0x1cff93f, 0x1ebd6e0, 0x60},
    ViewResource{0x1cff954, 0x1ebd7b0, 0x68},
    ViewResource{0x1cff969, 0x1ebd880, 0x70},
    ViewResource{0x1cff97e, 0x1ebd950, 0x78},
    ViewResource{0x1cff990, 0x1ebd9f0, 0x80},
    ViewResource{0x1cff9a2, 0x1ebda40, 0x88},
    ViewResource{0x1cff9b4, 0x1ebdae0, 0x90},
    ViewResource{0x1cff9c6, 0x1ebdb80, 0x98},
    ViewResource{0x1cff9d8, 0x1ebdc20, 0xa0},
    ViewResource{0x1cff9ea, 0x1ebdcc0, 0xa8},
    ViewResource{0x1cff9fc, 0x1ebdd60, 0xb0},
    ViewResource{0x1cffa0e, 0x1ebde00, 0xb8},
    ViewResource{0x1cffa20, 0x1ebde00, 0xf8},
    ViewResource{0x1cffa32, 0x1ebdea0, 0xc0},
    ViewResource{0x1cffa44, 0x1ebdf40, 0xc8},
    ViewResource{0x1cffa56, 0x1ebdfe0, 0xd0},
    ViewResource{0x1cffa68, 0x1ebe080, 0xd8},
    ViewResource{0x1cffa7a, 0x1ebe120, 0xe0},
    ViewResource{0x1cffa8c, 0x1ebe1c0, 0xe8},
    ViewResource{0x1cffa9e, 0x1ebe2d0, 0xf0},
    ViewResource{0x1cffab0, 0x1ebe370, 0x100},
};

struct Request {
    StereoFrame frame;
    XrPosef anchor;
    std::uintptr_t scene;
};

struct Job {
    std::optional<Request> request;
    std::uintptr_t stack{};
    std::uintptr_t scene{};
    std::uintptr_t manager{};
    std::uintptr_t package{};
    std::optional<KatanaEyeCameras> cameras;
    std::array<const std::byte*, 2> views{};
    std::uint32_t shadowGroup{};
    std::uint32_t cameraMask{};
    std::uint32_t cullMask{};
    bool rightOwnerReady{};
};

std::atomic<bool> ready{false};
std::atomic<std::uintptr_t> selectedScene{};
std::atomic<std::uint32_t> reportedStages{};
HMODULE imageModule{};
SRWLOCK handoff = SRWLOCK_INIT;
std::optional<Request> pending;
std::optional<KatanaNativeViewPair> completed;
std::array<KatanaScenePackage, 8> preparedScenes{};
std::size_t nextPreparedScene{};
std::atomic<std::uint64_t> currentSerial{};
std::uint64_t nextSceneEpoch{};
thread_local Job job;

enum class Stage : std::uint32_t {
    SceneSelected,
    RightOwnerAttempt,
    RightOwnerLost,
    ScenePackageMissing,
    EyePairMissing,
    EyePairReady,
    RightEnvironment,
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

void PrepareRightViewResources(SafetyHookContext& ctx) noexcept {
    if (ctx.r8 != job.manager || ctx.r9 != job.package ||
        (Read<std::uint32_t>(job.package + kPrimaryViewMask) & (1u << kRightSlot))) {
        return;
    }
    using Allocate = void* (*)(void*, void*, std::uint32_t);
    const auto image = reinterpret_cast<std::uintptr_t>(imageModule);
    auto* package = reinterpret_cast<void*>(ctx.r9);
    auto* manager = reinterpret_cast<void*>(ctx.r8);
    // The package owns these resources. Each native allocator gets the real
    // right slot and uses the same lifetime as its primary-camera caller.
    for (const auto& binding : kPrimaryViewResources) {
        const auto argument = ctx.rsp + binding.argument;
        if (!Read<void*>(argument)) {
            const auto allocate = reinterpret_cast<Allocate>(image + binding.allocator);
            const auto value = allocate(package, manager, kRightSlot);
            std::memcpy(reinterpret_cast<void*>(argument), &value, sizeof(value));
        }
    }
}

bool HasOwners(std::uintptr_t scene, std::uint32_t slot) noexcept {
    const auto owner = Read<std::uintptr_t>(scene + 0x10 + 16 * slot);
    const auto camera = Read<std::uintptr_t>(scene + 0x18 + 16 * slot);
    return owner && camera && Read<std::uintptr_t>(owner + 0x20) && Read<std::uintptr_t>(camera + 0x20);
}

void BeginJob(SafetyHookContext& ctx) noexcept {
    if (!ready.load(std::memory_order_acquire) || job.stack ||
        !ctx.rcx || !ctx.r8 || !(Read<std::uint32_t>(ctx.rsp + 0x20) & 1u) ||
        !(Read<std::uint32_t>(ctx.rcx + kRegisteredSlots) & 1u) || !HasOwners(ctx.rcx, 0)) {
        return;
    }
    job.stack = ctx.rsp;
    job.scene = ctx.rcx;
    job.manager = ctx.r8;
    if (selectedScene.load(std::memory_order_acquire) != ctx.rcx) {
        return;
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
        !HasOwners(ctx.rcx, kRightSlot)) {
        if (FirstReport(Stage::RightOwnerLost)) {
            Log("Katana view job lost a registered camera owner before the native build.");
        }
        return;
    }
    job.rightOwnerReady = true;
    AcquireSRWLockExclusive(&handoff);
    if (pending && pending->scene == ctx.rcx) {
        job.request = pending;
        pending.reset();
    }
    ReleaseSRWLockExclusive(&handoff);
}

void PrepareView(SafetyHookContext& ctx) noexcept {
    if (!job.request || job.request->frame.serial != currentSerial.load(std::memory_order_acquire) ||
        ctx.r14 != job.request->scene || ctx.rsi == 0 ||
        Read<std::uintptr_t>(ctx.r14 + kActivePackage) != ctx.rsi) {
        return;
    }
    const auto slot = Read<std::uint32_t>(ctx.rbp - 0x80);
    auto* camera = Read<std::byte*>(ctx.rsp + 0x28);
    if ((slot != 0 && slot != kRightSlot) || camera != reinterpret_cast<std::byte*>(ctx.rbp + 0xd0)) {
        return;
    }
    const std::span storage{camera, KatanaCameraBasis{}.size()};
    if (slot == 0 && !job.cameras) {
        if (Read<float>(reinterpret_cast<std::uintptr_t>(camera) + 0x144) != 250000.0f) {
            return;
        }
        job.package = ctx.rsi;
        job.cameras = KatanaEyeCameras::Build(storage, job.request->anchor, job.request->frame.views,
                                             kUnitsPerMeter);
    }
    if (job.cameras && job.package == ctx.rsi && job.cameras->Write(slot == 0 ? 0 : 1, storage)) {
        job.cameraMask |= 1u << slot;
        if (slot == 0) {
            job.shadowGroup = Read<std::uint32_t>(reinterpret_cast<std::uintptr_t>(camera) + kCameraShadowGroup);
            // The original job has already removed the current view bit.
            // Its remaining loop reads this local after constructing slot 0.
            // The scene registration and configured task masks stay intact.
            constexpr std::size_t remainingViewMaskOffset = 0x74;
            const auto address = ctx.rbp - remainingViewMaskOffset;
            const auto remaining = Read<std::uint32_t>(address) | (1u << kRightSlot);
            std::memcpy(reinterpret_cast<void*>(address), &remaining, sizeof(remaining));
        } else {
            // The right camera has its own lens pose but uses the primary
            // camera's shadow selection for this frame.
            std::memcpy(camera + kCameraShadowGroup, &job.shadowGroup, sizeof(job.shadowGroup));
            PrepareRightViewResources(ctx);
        }
    }
}

void VerifyConstructedView(SafetyHookContext& ctx) noexcept {
    if (!job.cameras || ctx.rcx != job.package || ctx.r14 != job.scene || !ctx.r8) {
        return;
    }
    const auto slot = static_cast<std::uint32_t>(ctx.rdx);
    if ((slot != 0 && slot != kRightSlot) || !(job.cameraMask & (1u << slot))) {
        return;
    }
    const auto eye = slot == 0 ? 0u : 1u;
    const auto* view = reinterpret_cast<const std::byte*>(ctx.r8);
    // Check the constructor output before the native renderer can add TAA
    // jitter. The rest of the job must publish these same view instances.
    if (job.cameras->MatchesView(eye, {view, KatanaCameraBasis{}.size()}) &&
        Read<std::uint32_t>(ctx.r8 + kCameraShadowGroup) == job.shadowGroup) {
        job.views[eye] = view;
    }
}

void IncludeRightInCull(SafetyHookContext& ctx) noexcept {
    if (!job.request || ctx.rsp != job.stack || ctx.rsi != job.request->scene ||
        ctx.r14 != job.package || job.cameraMask != kEyeMask || !(ctx.rbp & 1u) ||
        (Read<std::uint32_t>(ctx.rsi + kBuiltSlots) & kEyeMask) != kEyeMask) {
        return;
    }
    auto* rightView = Read<std::byte*>(job.package + kViewSlots + sizeof(void*) * kRightSlot);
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
    // Slot 4 can be authored for a split viewport. Use the full normalized
    // viewport on this frame's new right-eye view before it goes to culling.
    std::memcpy(rightView + kViewRect, leftRect.data(), sizeof(leftRect));
    // Extend the original cull loop after it filters against the persistent
    // task mask. It still calls the engine once for each view and scene entry.
    ctx.rbp |= 1u << kRightSlot;
}

void ObserveCulledView(SafetyHookContext& ctx) noexcept {
    if (!job.request || ctx.rsp != job.stack || ctx.r14 != job.package || !job.views[0]) {
        return;
    }
    const auto slot = static_cast<std::uint32_t>(ctx.r12);
    if ((slot == 0 || slot == kRightSlot) &&
        reinterpret_cast<const std::byte*>(ctx.rsi) == job.views[slot == 0 ? 0 : 1]) {
        // Both the empty-list branch and the completed per-entry cull join
        // here. The game has finished this view before clearing its mask bit.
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
        bool reused = false;
        for (auto& entry : preparedScenes) {
            if (entry.package == framePackage && entry.manager == manager) {
                entry = {scene, manager, framePackage, epoch, job.rightOwnerReady};
                reused = true;
                break;
            }
        }
        if (!reused) {
            preparedScenes[nextPreparedScene] = {scene, manager, framePackage, epoch, job.rightOwnerReady};
            nextPreparedScene = (nextPreparedScene + 1) % preparedScenes.size();
        }
        const auto serial = currentSerial.load(std::memory_order_relaxed);
        currentRequest = job.request && serial == job.request->frame.serial;
        if (currentRequest && job.cullMask == kEyeMask && package == job.package) {
            completed = KatanaNativeViewPair{serial, epoch, scene, framePackage, job.views};
            publishedPair = true;
        } else if (currentRequest && !pending && !completed) {
            // An active XR sample may span several game Presents. Give its
            // scene another native view job if this one was incomplete.
            pending = job.request;
        }
        ReleaseSRWLockExclusive(&handoff);
    }
    if (publishedPair && FirstReport(Stage::EyePairReady)) {
        Log("Katana produced and culled both eyes in the same native view job.");
    } else if (currentRequest && !publishedPair && FirstReport(Stage::EyePairMissing)) {
        char message[144]{};
        std::snprintf(message, sizeof(message),
                      "Katana view job missed the stereo handoff (cameras=%#x, verified=%u, culled=%#x, package=%u).",
                      job.cameraMask, static_cast<unsigned>(!!job.views[0]) | (static_cast<unsigned>(!!job.views[1]) << 1),
                      job.cullMask, static_cast<unsigned>(package == job.package));
        Log(message);
    }
    job = {};
}

void IncludeRightEnvironment(SafetyHookContext& ctx) noexcept {
    if (!(ctx.rbx & 1u) || !ctx.rdi || !ctx.r15 || ctx.rsi != ctx.rdi + kViewSlots ||
        selectedScene.load(std::memory_order_acquire) != ctx.r15 ||
        Read<std::uintptr_t>(ctx.r15 + kActivePackage) != ctx.rdi ||
        (Read<std::uint32_t>(ctx.r15 + kBuiltSlots) & kEyeMask) != kEyeMask) {
        return;
    }
    AcquireSRWLockShared(&handoff);
    const bool matched = completed &&
        completed->frameSerial == currentSerial.load(std::memory_order_relaxed) &&
        completed->scene == reinterpret_cast<const void*>(ctx.r15) &&
        completed->package == reinterpret_cast<const void*>(ctx.rdi) &&
        completed->views[0] == Read<const std::byte*>(ctx.rsi) &&
        completed->views[1] == Read<const std::byte*>(ctx.rsi + sizeof(void*) * kRightSlot);
    ReleaseSRWLockShared(&handoff);
    if (matched) {
        // This is a separate native task after view production. Its normal
        // mask includes the left environment. Add the proven right view
        // only to the task's current iteration mask.
        ctx.rbx |= 1u << kRightSlot;
        if (FirstReport(Stage::RightEnvironment)) {
            Log("Katana scheduled the native sky and environment for the right eye.");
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
    Site{0x1cfff06, kCameraBytes, &PrepareView},
    Site{0x1cfff29, kPublishViewBytes, &VerifyConstructedView},
    Site{0x1ad85a7, kCullMaskBytes, &IncludeRightInCull},
    Site{0x1ad865b, kCulledBytes, &ObserveCulledView},
    Site{0x1ad8682, kFinishBytes, &FinishJob},
    Site{0x1d0148a, kEnvironmentMaskBytes, &IncludeRightEnvironment},
};

}  // namespace

bool InstallKatanaNativeViewProducer(HMODULE game) noexcept {
    if (!game || ready.load(std::memory_order_acquire)) {
        return false;
    }
    auto* image = reinterpret_cast<std::byte*>(game);
    for (const auto& binding : kPrimaryViewResources) {
        const auto expectedDisplacement = static_cast<std::int32_t>(binding.allocator) -
                                          static_cast<std::int32_t>(binding.stockCall + 5);
        const auto call = reinterpret_cast<std::uintptr_t>(image + binding.stockCall);
        if (Read<std::uint8_t>(call) != 0xe8 || Read<std::int32_t>(call + 1) != expectedDisplacement) {
            Log("Native stereo view producer skipped due to different view resource allocators.");
            return false;
        }
    }
    if (std::memcmp(image + 0x1c7dbd0, kViewRectBytes, sizeof(kViewRectBytes)) != 0) {
        Log("Native stereo view producer skipped due to a different viewport layout.");
        return false;
    }
    if (std::memcmp(image + 0x1abb40e, kStoreShadowGroupBytes, sizeof(kStoreShadowGroupBytes)) != 0 ||
        std::memcmp(image + 0x1a89d93, kCopyCameraParamsBytes, sizeof(kCopyCameraParamsBytes)) != 0 ||
        std::memcmp(image + 0x1e9f285, kCopyViewShadowGroupBytes, sizeof(kCopyViewShadowGroupBytes)) != 0) {
        Log("Native stereo view producer skipped due to different camera visual parameters.");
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
    currentSerial.store(frame.serial, std::memory_order_release);
    completed.reset();
    pending = Request{frame, anchor, reinterpret_cast<std::uintptr_t>(scene)};
    ReleaseSRWLockExclusive(&handoff);
    return true;
}

void CancelKatanaNativeViews() noexcept {
    AcquireSRWLockExclusive(&handoff);
    currentSerial.store(0, std::memory_order_release);
    pending.reset();
    completed.reset();
    ReleaseSRWLockExclusive(&handoff);
}

std::optional<KatanaScenePackage> TakeKatanaScenePackage(const void* manager, const void* package) noexcept {
    if (!manager || !package) {
        return std::nullopt;
    }
    std::optional<KatanaScenePackage> result;
    bool packageSeen = false;
    bool managerSeen = false;
    AcquireSRWLockExclusive(&handoff);
    for (auto& entry : preparedScenes) {
        const bool matchesPackage = entry.package == package;
        const bool matchesManager = entry.manager == manager;
        if (matchesPackage && matchesManager) {
            result = entry;
            entry = {};
            break;
        }
        packageSeen |= matchesPackage;
        managerSeen |= matchesManager;
    }
    ReleaseSRWLockExclusive(&handoff);
    if (!result) {
        const auto view = Read<std::uintptr_t>(reinterpret_cast<std::uintptr_t>(package) + kViewSlots);
        if (view && Read<float>(view + 0x144) == 250000.0f && FirstReport(Stage::ScenePackageMissing)) {
            char message[144]{};
            std::snprintf(message, sizeof(message),
                          "Katana battle view package missing from view jobs (packageSeen=%u, managerSeen=%u).",
                          static_cast<unsigned>(packageSeen), static_cast<unsigned>(managerSeen));
            Log(message);
        }
    }
    return result;
}

std::optional<KatanaNativeViewPair> TakeKatanaNativeViews(std::uint64_t frameSerial,
                                                        const void* package) noexcept {
    std::optional<KatanaNativeViewPair> result;
    AcquireSRWLockExclusive(&handoff);
    if (completed && completed->frameSerial == frameSerial && completed->package == package) {
        result = completed;
        completed.reset();
    }
    ReleaseSRWLockExclusive(&handoff);
    return result;
}

}  // namespace dwvr
