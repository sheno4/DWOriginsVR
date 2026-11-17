#include "katana_native_views.hpp"

#include "katana_right_slot.hpp"
#include "katana_stereo.hpp"
#include "log.hpp"

#include <safetyhook.hpp>

#include <atomic>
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
constexpr std::size_t kViewRect = 0x1e9c;
constexpr float kUnitsPerMeter = static_cast<float>(DWORIGINSVR_KATANA_UNITS_PER_METRE);
static_assert(kUnitsPerMeter > 0.0f);

// Five sites in the same native view-production job. The constructor site
// runs inside the job's synchronous view-build call, before any culling.
constexpr std::uint8_t kBeginBytes[]{0xe8, 0xeb, 0x55, 0x22, 0x00, 0x4c, 0x8b, 0xb6};
constexpr std::uint8_t kCameraBytes[]{0xe8, 0xe5, 0x34, 0x01, 0x00, 0x44, 0x8b, 0x6d, 0x88};
constexpr std::uint8_t kCullMaskBytes[]{0x4c, 0x89, 0xa4, 0x24, 0xf0, 0x00, 0x00, 0x00, 0x45, 0x33, 0xe4};
constexpr std::uint8_t kCulledBytes[]{0x48, 0x8b, 0x5b, 0x30, 0x48, 0x85, 0xdb, 0x75, 0xe5};
constexpr std::uint8_t kFinishBytes[]{0x48, 0x8b, 0x8c, 0x24, 0xe0, 0x00, 0x00, 0x00, 0x48, 0x33, 0xcc};
// 0x1C7DBB0's native viewport accessor reads x, y, width and height as floats.
constexpr std::uint8_t kViewRectBytes[]{0xf3, 0x0f, 0x10, 0x8a, 0x9c, 0x1e, 0x00, 0x00};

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
    std::uint32_t cameraMask{};
    std::uint32_t cullMask{};
    bool rightOwnerReady{};
};

std::atomic<bool> ready{false};
std::atomic<std::uintptr_t> selectedScene{};
HMODULE imageModule{};
SRWLOCK handoff = SRWLOCK_INIT;
std::optional<Request> pending;
std::optional<KatanaNativeViewPair> completed;
std::array<KatanaScenePackage, 8> preparedScenes{};
std::size_t nextPreparedScene{};
std::atomic<std::uint64_t> currentSerial{};
std::uint64_t nextSceneEpoch{};
thread_local Job job;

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

void BeginJob(SafetyHookContext& ctx) noexcept {
    if (!ready.load(std::memory_order_acquire) || job.stack ||
        !ctx.rcx || !ctx.r8 || !(Read<std::uint32_t>(ctx.rsp + 0x20) & 1u) ||
        !(Read<std::uint32_t>(ctx.rcx + kRegisteredSlots) & 1u) || !HasOwners(ctx.rcx, 0)) {
        return;
    }
    job.stack = ctx.rsp;
    job.scene = ctx.rcx;
    job.manager = ctx.r8;
    if (selectedScene.load(std::memory_order_acquire) != ctx.rcx ||
        !EnsureKatanaRightSlot(imageModule, reinterpret_cast<void*>(ctx.rcx),
                              reinterpret_cast<void*>(ctx.rdx), reinterpret_cast<void*>(ctx.r8)) ||
        (Read<std::uint32_t>(ctx.rcx + kRegisteredSlots) & kEyeMask) != kEyeMask ||
        !HasOwners(ctx.rcx, kRightSlot)) {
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
            // The original job has already removed the current view bit.
            // Its remaining loop reads this local after constructing slot 0.
            // The scene registration and configured task masks stay intact.
            constexpr std::size_t remainingViewMaskOffset = 0x74;
            const auto address = ctx.rbp - remainingViewMaskOffset;
            const auto remaining = Read<std::uint32_t>(address) | (1u << kRightSlot);
            std::memcpy(reinterpret_cast<void*>(address), &remaining, sizeof(remaining));
        }
    }
}

void IncludeRightInCull(SafetyHookContext& ctx) noexcept {
    if (!job.request || ctx.rsp != job.stack || ctx.rsi != job.request->scene ||
        ctx.r14 != job.package || job.cameraMask != kEyeMask || !(ctx.rbp & 1u) ||
        (Read<std::uint32_t>(ctx.rsi + kBuiltSlots) & kEyeMask) != kEyeMask) {
        return;
    }
    auto* rightView = Read<std::byte*>(job.package + kViewSlots + sizeof(void*) * kRightSlot);
    job.views = {Read<const std::byte*>(job.package + kViewSlots), rightView};
    constexpr auto viewBytes = KatanaCameraBasis{}.size();
    if (!job.views[0] || !job.views[1] || job.views[0] == job.views[1] ||
        !job.cameras->MatchesView(0, {job.views[0], viewBytes}) ||
        !job.cameras->MatchesView(1, {job.views[1], viewBytes})) {
        job.views = {};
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
        job.cullMask |= 1u << slot;
    }
}

void FinishJob(SafetyHookContext& ctx) noexcept {
    if (!job.stack || ctx.rsp != job.stack) {
        return;
    }
    const auto package = Read<std::uintptr_t>(job.scene + kActivePackage);
    const auto view = package ? Read<std::uintptr_t>(package + kViewSlots) : 0;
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
        if (job.request && serial == job.request->frame.serial && job.cullMask == kEyeMask &&
            package == job.package) {
            completed = KatanaNativeViewPair{serial, epoch, scene, framePackage, job.views};
        }
        ReleaseSRWLockExclusive(&handoff);
    }
    job = {};
}

struct Site {
    std::size_t rva;
    std::span<const std::uint8_t> bytes;
    void (*callback)(SafetyHookContext&) noexcept;
};

constexpr std::array kSites{
    Site{0x1ad8530, kBeginBytes, &BeginJob},
    Site{0x1cfff06, kCameraBytes, &PrepareView},
    Site{0x1ad85a7, kCullMaskBytes, &IncludeRightInCull},
    Site{0x1ad8652, kCulledBytes, &ObserveCulledView},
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
    AcquireSRWLockExclusive(&handoff);
    for (auto& entry : preparedScenes) {
        if (entry.manager == manager && entry.package == package) {
            result = entry;
            entry = {};
            break;
        }
    }
    ReleaseSRWLockExclusive(&handoff);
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
