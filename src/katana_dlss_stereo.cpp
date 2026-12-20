#include "katana_dlss_stereo.hpp"

#include "katana_flash_probe.hpp"
#include "katana_native_views.hpp"
#include "log.hpp"

#include <safetyhook.hpp>

#include <atomic>
#include <cstring>
#include <cstdio>
#include <memory>
#include <span>

namespace dwvr {
namespace {

static_assert(kKatanaDlssRightSlot == kKatanaStereoRightSlot);

constexpr std::size_t kAdapterOutputPlaneOffset = 0x08;
constexpr std::size_t kAdapterDepthPlaneOffset = 0x10;
constexpr std::size_t kAdapterCallbackPayloadOffset = 0x40;
constexpr std::size_t kAdapterViewportOffset = 0x88;
constexpr std::size_t kAdapterDepthCopyPlaneOffset = 0x1b0;
constexpr std::size_t kPackageViewSlotsOffset = 0x158;
constexpr std::size_t kViewDrsRectOffset = 0x1e88;
constexpr std::size_t kViewRectOffset = 0x1e9c;
constexpr std::size_t kReleasePlaneRva = 0x1c4ba50;
constexpr std::uint64_t kEvalPayloadMagic = 0x44575652444c5353ull;  // "DWVRDLSS"

// Build 21711288 exact instruction signatures for DLSSAdapter and Streamline wrappers.
constexpr std::uint8_t kDlssgForceOffBytes[]{
    0x83, 0x4d, 0xef, 0x0a, 0x0f, 0x57, 0xdb, 0xf3, 0x0f, 0x10, 0x8b, 0xc0,
};
constexpr std::uint8_t kViewSettingEntryBytes[]{
    0x48, 0x8b, 0xc4, 0x55, 0x56, 0x57, 0x41, 0x54, 0x41, 0x55, 0x41, 0x56,
};
constexpr std::uint8_t kViewSettingResetBytes[]{
    0xf3, 0x0f, 0x10, 0x4e, 0x34, 0x8b, 0x46, 0x1c, 0x8b, 0x56, 0x18,
};
constexpr std::uint8_t kDlssSetOptionsCallBytes[]{
    0xff, 0x54, 0x24, 0x40, 0x85, 0xc0, 0x74, 0x0e, 0x8b, 0xd0,
};
constexpr std::uint8_t kDlssSetConstantsCallBytes[]{
    0x48, 0x8d, 0x4d, 0x30, 0xff, 0xd0, 0x48, 0x8b, 0xbc, 0x24, 0xd8, 0x03, 0x00, 0x00,
};
constexpr std::uint8_t kViewSettingExitBytes[]{
    0x48, 0x8b, 0x4d, 0x10, 0x48, 0x33, 0xcc, 0xe8, 0x47, 0x1a, 0x35, 0x01,
};
constexpr std::uint8_t kApplyEntryBytes[]{
    0x4c, 0x8b, 0xdc, 0x55, 0x56, 0x41, 0x57, 0x49, 0x8d, 0x6b, 0xa1,
};
constexpr std::uint8_t kApplyPayloadFillBytes[]{
    0x49, 0x89, 0x7d, 0x28, 0x48, 0x8d, 0x15, 0x53, 0x11, 0xc5, 0x01,
};
constexpr std::uint8_t kApplyDrsClearBytes[]{
    0x48, 0x8b, 0x06, 0x48, 0x8b, 0x88, 0x60, 0x01, 0x00, 0x00, 0xb0, 0x01,
};
constexpr std::uint8_t kDecodeEntryBytes[]{
    0x48, 0x89, 0x5c, 0x24, 0x08, 0x48, 0x89, 0x74, 0x24, 0x20,
};
constexpr std::uint8_t kDecodeTag1CallBytes[]{
    0x48, 0x8d, 0x95, 0xd0, 0x00, 0x00, 0x00, 0xff, 0xd0, 0x4c, 0x8b,
};
constexpr std::uint8_t kDecodeTag2CallBytes[]{
    0x48, 0x8d, 0x95, 0xe0, 0x00, 0x00, 0x00, 0xff, 0xd0, 0x4c, 0x8b,
};
constexpr std::uint8_t kDecodeTag3CallBytes[]{
    0x48, 0x8d, 0x55, 0xf7, 0xff, 0xd0, 0x85, 0xc0, 0x74, 0x0e,
};
constexpr std::uint8_t kDecodeEvaluateCallBytes[]{
    0x4c, 0x8d, 0x45, 0xa7, 0x41, 0xb9, 0x01, 0x00, 0x00, 0x00, 0x4c, 0x89, 0x74, 0x24, 0x20,
};
constexpr std::uint8_t kDecodeExitBytes[]{
    0x48, 0x8b, 0x4d, 0x37, 0x48, 0x33, 0xcc, 0xe8, 0xf1, 0x12, 0x35, 0x01,
};
constexpr std::uint8_t kFreeResourcesCallBytes[]{
    0xff, 0xd7, 0x85, 0xc0, 0x74, 0x0e, 0x8b, 0xd0, 0x48, 0x8d,
};
constexpr std::uint8_t kCleanupPlanesBytes[]{
    0x49, 0x8b, 0xbe, 0xf0, 0x00, 0x00, 0x00, 0x48, 0x8b, 0x93, 0x98, 0x01, 0x00, 0x00,
};
constexpr std::uint8_t kReleasePlaneBytes[]{
    0x48, 0x89, 0x5c, 0x24, 0x08, 0x48, 0x89, 0x74, 0x24, 0x10, 0x57, 0x48,
};

struct DlssEvalPayload {
    std::array<std::uintptr_t, 6> native{};  // +0x00..+0x2f written by 0x189e3b2..0x189e3e0
    std::uint64_t magic{};
    std::uintptr_t adapter{};
    std::uint32_t viewportId{};
    std::uint32_t slot{};
    KatanaDlssSnapshot snapshot{};
};

struct ViewSettingContext {
    std::uintptr_t adapter{};
    std::uint32_t slot{};
    bool active{};
};

struct DecodeWorkerContext {
    std::size_t payloadIndex{KatanaDlssPayloadSlots::capacity};
    std::uintptr_t adapter{};
    alignas(8) std::array<std::byte, 40> rightViewport{};
    KatanaDlssSnapshot snapshot{};
    std::uint32_t viewportId{};
    bool active{};
};

enum class Stage : std::uint32_t {
    FrameGenDisabled = 1u << 0,
    RightPlanesIsolated = 1u << 1,
    MultiViewportActive = 1u << 2,
    PayloadsExhausted = 1u << 3,
};

std::atomic<bool> ready{false};
std::atomic<std::uint32_t> reportedStages{0};
std::atomic<std::uint32_t> observedViewports{0};
std::atomic<std::uint64_t> statLeftEvals{0};
std::atomic<std::uint64_t> statRightEvals{0};
std::atomic<bool> statFrameGenForcedOff{false};
std::atomic<std::uint64_t> historyResetGeneration{}, tokenCorrections{}, extentCorrections{}, jitterReuses{};
std::array<std::atomic<std::uint64_t>, 2> resetCounts{};
KatanaDlssPayloadSlots payloadSlots;
const std::byte* gameImage{};

SRWLOCK stateLock = SRWLOCK_INIT;
std::array<KatanaDlssAdapterState, 8> adapterStates{};
std::array<DlssEvalPayload, KatanaDlssPayloadSlots::capacity> evalPayloads{};

thread_local ViewSettingContext viewSettingCtx{};
thread_local DecodeWorkerContext workerCtx{};

bool FirstReport(Stage stage) noexcept {
    const auto bit = static_cast<std::uint32_t>(stage);
    return (reportedStages.fetch_or(bit, std::memory_order_relaxed) & bit) == 0;
}

template <typename T>
T ReadAt(std::uintptr_t address) noexcept {
    T result{};
    std::memcpy(&result, reinterpret_cast<const void*>(address), sizeof(result));
    return result;
}

template <typename T>
void WriteAt(std::uintptr_t address, const T& value) noexcept {
    std::memcpy(reinterpret_cast<void*>(address), &value, sizeof(value));
}

KatanaDlssAdapterState* FindAdapterLocked(std::uintptr_t adapter) noexcept {
    for (auto& entry : adapterStates) {
        if (entry.adapter == adapter) {
            return &entry;
        }
    }
    return nullptr;
}

KatanaDlssAdapterState* GetOrCreateAdapterLocked(std::uintptr_t adapter) noexcept {
    if (!adapter) {
        return nullptr;
    }
    if (auto* existing = FindAdapterLocked(adapter)) {
        return existing;
    }
    for (auto& entry : adapterStates) {
        if (entry.adapter == 0) {
            entry = {};
            entry.adapter = adapter;
            return &entry;
        }
    }
    return nullptr;
}

void EnsureRightViewportLocked(KatanaDlssAdapterState& state, std::uintptr_t adapter) noexcept {
    if (!state.rightViewportInitialized && adapter) {
        const auto stockViewport = ReadAt<std::array<std::byte, 40>>(adapter + kAdapterViewportOffset);
        InitializeKatanaDlssRightViewport(state, stockViewport);
    }
}

const DlssEvalPayload* MatchEvalPayload(std::uintptr_t address) noexcept {
    const auto base = reinterpret_cast<std::uintptr_t>(evalPayloads.data());
    const auto end = base + evalPayloads.size() * sizeof(DlssEvalPayload);
    if (address < base || address >= end || (address - base) % sizeof(DlssEvalPayload) != 0) {
        return nullptr;
    }
    const auto* payload = reinterpret_cast<const DlssEvalPayload*>(address);
    return payload->magic == kEvalPayloadMagic ? payload : nullptr;
}

void ForceDlssFrameGenOff(SafetyHookContext& ctx) noexcept {
    if (!ready.load(std::memory_order_acquire)) {
        return;
    }
    const auto modeAddress = ctx.rbp - 0x19;
    const auto currentMode = ReadAt<std::uint32_t>(modeAddress);
    if (currentMode != 0) {
        constexpr std::uint32_t kDlssgModeOff = 0;
        WriteAt(modeAddress, kDlssgModeOff);
        statFrameGenForcedOff.store(true, std::memory_order_relaxed);
        if (FirstReport(Stage::FrameGenDisabled)) {
            Log("Katana forced DLSS Frame Generation off for OpenXR stereo compatibility.");
        }
    }
}

void EnterDlssViewSetting(SafetyHookContext& ctx) noexcept {
    viewSettingCtx = {};
    if (!ready.load(std::memory_order_acquire) || !ctx.rcx || !ctx.r8) {
        return;
    }
    const auto slot = ReadAt<std::uint32_t>(ctx.r8 + 8);
    if (slot != 0 && slot != kKatanaStereoRightSlot) {
        return;
    }
    viewSettingCtx = {ctx.rcx, slot, true};
    if (slot == kKatanaStereoRightSlot) {
        AcquireSRWLockExclusive(&stateLock);
        if (auto* state = GetOrCreateAdapterLocked(ctx.rcx)) {
            EnsureRightViewportLocked(*state, ctx.rcx);
        }
        ReleaseSRWLockExclusive(&stateLock);
    }
}

// The history projections at 189AEED and 189AF24 use a 0x150 slot stride.
std::array<std::uintptr_t, 3> ProjectionAddresses(std::uintptr_t package, std::uintptr_t view,
                                                   std::uint32_t slot) noexcept {
    const auto bank = package + slot * 0x150u;
    return {view + 0xc0, bank + 0xa00, bank + 0x3400};
}

KatanaDlssProjections ReadProjections(const std::array<std::uintptr_t, 3>& addresses) noexcept {
    KatanaDlssProjections result{};
    for (std::size_t i = 0; i < result.size(); ++i) {
        std::memcpy(result[i].data(), reinterpret_cast<const void*>(addresses[i]), result[i].size());
    }
    return result;
}

void PropagateDlssReset(SafetyHookContext& ctx) noexcept {
    if (!viewSettingCtx.active || ctx.rsi != viewSettingCtx.adapter) {
        return;
    }
    // R13 = render context (189DEAB), also used for the jitter index at 189E0B4.
    const auto frame = ReadAt<std::uint32_t>(ctx.r13 + 0x844);
    const auto generation = historyResetGeneration.load(std::memory_order_acquire);
    const auto slot = viewSettingCtx.slot;
    const auto eye = slot != 0;
    const auto package = ReadAt<std::uintptr_t>(ctx.r14);
    const auto addresses = ProjectionAddresses(package, ctx.r15, slot);
    AcquireSRWLockExclusive(&stateLock);
    if (auto* state = GetOrCreateAdapterLocked(viewSettingCtx.adapter)) {
        const auto& last = state->eyes[eye];
        const bool duplicate = last.valid && last.frame == frame && last.generation == generation;
        auto& jitter = state->jitter[eye];
        if (jitter.Begin(package, ctx.r15, duplicate, ReadProjections(addresses))) {
            for (std::size_t i = 0; i < addresses.size(); ++i) WriteAt(addresses[i], jitter.before[i]);
            jitterReuses.fetch_add(1, std::memory_order_relaxed);
        }
        const bool nativeReset = (ctx.rbx & 1u) != 0;
        if (PropagateKatanaDlssResetFlag(*state, slot, nativeReset, frame, generation)) {
            ctx.rbx = 1;
            resetCounts[eye].fetch_add(1, std::memory_order_relaxed);
        }
        RecordKatanaFlashProbeDlssReset(eye ? 1u : 0u, nativeReset, (ctx.rbx & 1u) != 0);
    }
    ReleaseSRWLockExclusive(&stateLock);
}

void RedirectDlssSetOptions(SafetyHookContext& ctx) noexcept {
    if (!viewSettingCtx.active || viewSettingCtx.slot != kKatanaStereoRightSlot ||
        ctx.rsi != viewSettingCtx.adapter || ctx.rcx != viewSettingCtx.adapter + kAdapterViewportOffset) {
        return;
    }
    AcquireSRWLockExclusive(&stateLock);
    if (auto* state = GetOrCreateAdapterLocked(viewSettingCtx.adapter)) {
        EnsureRightViewportLocked(*state, viewSettingCtx.adapter);
        state->rightViewportUsed = true;
        ctx.rcx = reinterpret_cast<std::uintptr_t>(state->rightViewport.data());
    }
    ReleaseSRWLockExclusive(&stateLock);
}

void RedirectDlssSetConstants(SafetyHookContext& ctx) noexcept {
    if (!viewSettingCtx.active || viewSettingCtx.slot != kKatanaStereoRightSlot ||
        ctx.r14 != viewSettingCtx.adapter || ctx.r8 != viewSettingCtx.adapter + kAdapterViewportOffset) {
        return;
    }
    AcquireSRWLockExclusive(&stateLock);
    if (auto* state = GetOrCreateAdapterLocked(viewSettingCtx.adapter)) {
        EnsureRightViewportLocked(*state, viewSettingCtx.adapter);
        state->rightViewportUsed = true;
        ctx.r8 = reinterpret_cast<std::uintptr_t>(state->rightViewport.data());
    }
    ReleaseSRWLockExclusive(&stateLock);
}

void LeaveDlssViewSetting(SafetyHookContext& ctx) noexcept {
    if (viewSettingCtx.active && ctx.rsi == viewSettingCtx.adapter) {
        AcquireSRWLockExclusive(&stateLock);
        if (auto* state = FindAdapterLocked(viewSettingCtx.adapter)) {
            auto& jitter = state->jitter[viewSettingCtx.slot != 0];
            if (jitter.package && jitter.view == ctx.r15) {
                jitter.after = ReadProjections(ProjectionAddresses(jitter.package, jitter.view, viewSettingCtx.slot));
            }
        }
        ReleaseSRWLockExclusive(&stateLock);
    }
    viewSettingCtx = {};
}

void EnterDlssApply(SafetyHookContext& ctx) noexcept {
    if (!ready.load(std::memory_order_acquire) || !ctx.rcx || !ctx.r8) {
        return;
    }
    const auto slot = ReadAt<std::uint32_t>(ctx.r8 + 0x34);
    if (slot != 0 && slot != kKatanaStereoRightSlot) {
        return;
    }
    AcquireSRWLockExclusive(&stateLock);
    if (auto* state = GetOrCreateAdapterLocked(ctx.rcx)) {
        EnsureRightViewportLocked(*state, ctx.rcx);
        std::array<std::uintptr_t, 3> planes{
            ReadAt<std::uintptr_t>(ctx.rcx + kAdapterOutputPlaneOffset),
            ReadAt<std::uintptr_t>(ctx.rcx + kAdapterDepthPlaneOffset),
            ReadAt<std::uintptr_t>(ctx.rcx + kAdapterDepthCopyPlaneOffset),
        };
        if (SyncKatanaDlssPlaneBank(*state, slot, planes)) {
            WriteAt(ctx.rcx + kAdapterOutputPlaneOffset, planes[0]);
            WriteAt(ctx.rcx + kAdapterDepthPlaneOffset, planes[1]);
            WriteAt(ctx.rcx + kAdapterDepthCopyPlaneOffset, planes[2]);
            if (slot == kKatanaStereoRightSlot && FirstReport(Stage::RightPlanesIsolated)) {
                Log("Katana isolated per-eye DLSS output and depth planes for stereo Apply.");
            }
        }
    }
    ReleaseSRWLockExclusive(&stateLock);
}

void AllocateDlssEvalPayload(SafetyHookContext& ctx) noexcept {
    if (!ready.load(std::memory_order_acquire) || !ctx.rdi || !ctx.rsi ||
        ctx.r13 != ctx.rdi + kAdapterCallbackPayloadOffset) {
        return;
    }
    const auto slot = ReadAt<std::uint32_t>(ctx.rsi + 0x34);
    if (slot != 0 && slot != kKatanaStereoRightSlot) {
        return;
    }
    const auto index = payloadSlots.Claim();
    if (index == evalPayloads.size()) {
        if (FirstReport(Stage::PayloadsExhausted)) {
            Log("Katana DLSS payload pool full. Falling back to native payload for this command.");
        }
        return;
    }
    auto& payload = evalPayloads[index];
    payload.magic = kEvalPayloadMagic;
    payload.adapter = ctx.rdi;
    payload.viewportId = slot == kKatanaStereoRightSlot ? 1u : 0u;
    payload.slot = slot;
    const auto adapter = ctx.rdi;
    const auto w = ReadAt<std::uint32_t>(adapter + 0x20);
    const auto h = ReadAt<std::uint32_t>(adapter + 0x24);
    const auto drsW = ReadAt<float>(adapter + 0x1c0);
    const auto drsH = ReadAt<float>(adapter + 0x1c4);
    payload.snapshot = SnapshotKatanaDlss(ReadAt<std::uintptr_t>(adapter + 0x80), w, h, drsW, drsH);
    RecordKatanaFlashProbeDlssEval(payload.viewportId, payload.viewportId,
                                   payload.snapshot.extent[2], payload.snapshot.extent[3]);
    static thread_local std::array<std::uint32_t, 5> lastParams{};
    const std::array params{w, h, ReadAt<std::uint32_t>(adapter + 0x18),
                            ReadAt<std::uint32_t>(adapter + 0x1c), ReadAt<std::uint32_t>(adapter + 0xb0)};
    if (params != lastParams) {
        lastParams = params;
        char msg[192]{};
        std::snprintf(msg, sizeof(msg), "Katana DLSS mode=%u input=%ux%u output=%ux%u drs=%.4fx%.4f "
                      "tags=%ux%u sharpness=%.3f.", params[4], w, h, params[2], params[3], drsW, drsH,
                      payload.snapshot.extent[2], payload.snapshot.extent[3], ReadAt<float>(adapter + 0x34));
        Log(msg);
    }
    ctx.r13 = reinterpret_cast<std::uintptr_t>(payload.native.data());
}

void ClearRightEffectsDrsRect(SafetyHookContext& ctx) noexcept {
    if (!ready.load(std::memory_order_acquire) || !ctx.rsi) {
        return;
    }
    const auto slot = ReadAt<std::uint32_t>(ctx.rsi + 0x34);
    if (slot != kKatanaStereoRightSlot) {
        return;
    }
    const auto package = ReadAt<std::uintptr_t>(ctx.rsi);
    if (!package) {
        return;
    }
    const auto rightView = ReadAt<std::uintptr_t>(package + kPackageViewSlotsOffset + sizeof(void*) * kKatanaStereoRightSlot);
    const auto rightEffectsView = ReadAt<std::uintptr_t>(
        package + kPackageViewSlotsOffset + sizeof(void*) * kKatanaEffectsRightSlot);
    if (rightView && rightEffectsView && rightView != rightEffectsView) {
        const auto drsRect = ReadAt<std::array<std::byte, 16>>(rightView + kViewDrsRectOffset);
        WriteAt(rightEffectsView + kViewDrsRectOffset, drsRect);
        constexpr std::array fullView{0.0f, 0.0f, 1.0f, 1.0f};
        WriteAt(rightEffectsView + kViewRectOffset, fullView);
    }
}

void EnterDlssDecode(SafetyHookContext& ctx) noexcept {
    workerCtx = {};
    if (!ready.load(std::memory_order_acquire) || !ctx.r8) {
        return;
    }
    const auto* payload = MatchEvalPayload(ctx.r8);
    if (!payload) {
        return;
    }
    workerCtx.payloadIndex = static_cast<std::size_t>(payload - evalPayloads.data());
    workerCtx.adapter = payload->adapter;
    workerCtx.viewportId = payload->viewportId;
    workerCtx.snapshot = payload->snapshot;
    workerCtx.active = true;
    if (payload->viewportId == 1) {
        AcquireSRWLockShared(&stateLock);
        if (const auto* state = FindAdapterLocked(payload->adapter); state && state->rightViewportInitialized) {
            workerCtx.rightViewport = state->rightViewport;
        } else {
            workerCtx.active = false;
        }
        ReleaseSRWLockShared(&stateLock);
    }
}

void CorrectInputTag(std::uintptr_t address) noexcept {
    auto extent = ReadAt<std::array<std::uint32_t, 4>>(address);
    if (workerCtx.snapshot.CorrectExtent(extent)) {
        WriteAt(address, extent);
        extentCorrections.fetch_add(1, std::memory_order_relaxed);
    }
}

void RedirectDlssTag1Or2(SafetyHookContext& ctx, bool first) noexcept {
    if (!workerCtx.active || ctx.rbx != workerCtx.adapter ||
        ctx.rcx != workerCtx.adapter + kAdapterViewportOffset) return;
    if (workerCtx.viewportId == 1) ctx.rcx = reinterpret_cast<std::uintptr_t>(workerCtx.rightViewport.data());
    CorrectInputTag(ctx.rbp + (first ? 0x100 : 0x110));
    if (first) CorrectInputTag(ctx.rbp + 0x140);  // Tag2's output extent comes from GetDesc.
}

void RedirectDlssTag1(SafetyHookContext& ctx) noexcept { RedirectDlssTag1Or2(ctx, true); }
void RedirectDlssTag2(SafetyHookContext& ctx) noexcept { RedirectDlssTag1Or2(ctx, false); }

void RedirectDlssTag3(SafetyHookContext& ctx) noexcept {
    if (workerCtx.active && workerCtx.viewportId == 1 && ctx.rdi == workerCtx.adapter &&
        ctx.rcx == workerCtx.adapter + kAdapterViewportOffset) {
        ctx.rcx = reinterpret_cast<std::uintptr_t>(workerCtx.rightViewport.data());
    }
}

void RedirectDlssEvaluate(SafetyHookContext& ctx) noexcept {
    if (!workerCtx.active || ctx.rdi != workerCtx.adapter) {
        return;
    }
    if (workerCtx.snapshot.CorrectToken(ctx.rdx)) {
        tokenCorrections.fetch_add(1, std::memory_order_relaxed);
    }
    if (workerCtx.viewportId == 1) {
        // 0x189e8dc copied the 40-byte ViewportHandle onto [rbp - 0x49]; its uint32_t value is at [rbp - 0x29].
        constexpr std::uint32_t kRightViewportId = 1;
        WriteAt(ctx.rbp - 0x29, kRightViewportId);
        statRightEvals.fetch_add(1, std::memory_order_relaxed);
    } else {
        statLeftEvals.fetch_add(1, std::memory_order_relaxed);
    }
    const auto mask = observedViewports.fetch_or(1u << workerCtx.viewportId, std::memory_order_relaxed) |
                      (1u << workerCtx.viewportId);
    if ((mask & 3u) == 3u && FirstReport(Stage::MultiViewportActive)) {
        Log("Katana DLSS multi-viewport isolated on decode worker: left=0 right=1.");
    }
}

void LeaveDlssDecode(SafetyHookContext&) noexcept {
    payloadSlots.Release(workerCtx.payloadIndex);
    workerCtx = {};
}

void FreeRightDlssResources(SafetyHookContext& ctx) noexcept {
    if (!ready.load(std::memory_order_acquire) || !ctx.rbx || !ctx.rdi) {
        return;
    }
    std::array<std::byte, 40> viewportCopy{};
    bool shouldFree = false;
    AcquireSRWLockExclusive(&stateLock);
    if (auto* state = FindAdapterLocked(ctx.rbx);
        state && state->rightViewportInitialized && state->rightViewportUsed) {
        viewportCopy = state->rightViewport;
        state->rightViewportUsed = false;
        shouldFree = true;
    }
    ReleaseSRWLockExclusive(&stateLock);
    if (shouldFree) {
        using FreeResourcesFn = int (*)(std::uint32_t, const void*);
        reinterpret_cast<FreeResourcesFn>(ctx.rdi)(0, viewportCopy.data());
    }
}

void CleanupRightDlssPlanes(SafetyHookContext& ctx) noexcept {
    if (!ready.load(std::memory_order_acquire) || !ctx.rbx || !ctx.r14 || !gameImage) {
        return;
    }
    std::array<std::uintptr_t, 3> rightPlanes{};
    bool hadState = false;
    AcquireSRWLockExclusive(&stateLock);
    if (auto* state = FindAdapterLocked(ctx.rbx)) {
        if (state->activeSlot != 0) {
            std::array<std::uintptr_t, 3> currentPlanes{
                ReadAt<std::uintptr_t>(ctx.rbx + kAdapterOutputPlaneOffset),
                ReadAt<std::uintptr_t>(ctx.rbx + kAdapterDepthPlaneOffset),
                ReadAt<std::uintptr_t>(ctx.rbx + kAdapterDepthCopyPlaneOffset),
            };
            SyncKatanaDlssPlaneBank(*state, 0, currentPlanes);
            WriteAt(ctx.rbx + kAdapterOutputPlaneOffset, currentPlanes[0]);
            WriteAt(ctx.rbx + kAdapterDepthPlaneOffset, currentPlanes[1]);
            WriteAt(ctx.rbx + kAdapterDepthCopyPlaneOffset, currentPlanes[2]);
        }
        rightPlanes = state->savedPlanes;
        *state = {};
        hadState = true;
    }
    ReleaseSRWLockExclusive(&stateLock);
    if (!hadState) {
        return;
    }
    const auto renderCore = ReadAt<std::uintptr_t>(ctx.r14 + 0xf0);
    if (!renderCore) {
        return;
    }
    const auto pool = renderCore + 0x880;
    using ReleasePlaneFn = void (*)(std::uintptr_t, std::uintptr_t);
    const auto releasePlane = reinterpret_cast<ReleasePlaneFn>(gameImage + kReleasePlaneRva);
    const auto outputPlane = rightPlanes[0];
    const auto depthPlane = rightPlanes[1];
    const auto depthCopyPlane = rightPlanes[2];
    if (depthCopyPlane) {
        releasePlane(pool, depthCopyPlane);
    }
    if (outputPlane) {
        releasePlane(pool, outputPlane);
    }
    if (depthPlane && depthPlane != depthCopyPlane && depthPlane != outputPlane) {
        releasePlane(pool, depthPlane);
    }
}

struct Site {
    std::size_t rva;
    std::span<const std::uint8_t> expected;
    void (*callback)(SafetyHookContext&) noexcept;
};

constexpr std::array kSites{
    Site{0x189fadf, kDlssgForceOffBytes, &ForceDlssFrameGenOff},
    Site{0x189de70, kViewSettingEntryBytes, &EnterDlssViewSetting},
    Site{0x189dfc9, kViewSettingResetBytes, &PropagateDlssReset},
    Site{0x189e09e, kDlssSetOptionsCallBytes, &RedirectDlssSetOptions},
    Site{0x18a043b, kDlssSetConstantsCallBytes, &RedirectDlssSetConstants},
    Site{0x189e1dd, kViewSettingExitBytes, &LeaveDlssViewSetting},
    Site{0x189e210, kApplyEntryBytes, &EnterDlssApply},
    Site{0x189e3b2, kApplyPayloadFillBytes, &AllocateDlssEvalPayload},
    Site{0x189e69f, kApplyDrsClearBytes, &ClearRightEffectsDrsRect},
    Site{0x189e700, kDecodeEntryBytes, &EnterDlssDecode},
    Site{0x18a0752, kDecodeTag1CallBytes, &RedirectDlssTag1},
    Site{0x18a09fb, kDecodeTag2CallBytes, &RedirectDlssTag2},
    Site{0x189e87f, kDecodeTag3CallBytes, &RedirectDlssTag3},
    Site{0x189e8fe, kDecodeEvaluateCallBytes, &RedirectDlssEvaluate},
    Site{0x189e933, kDecodeExitBytes, &LeaveDlssDecode},
    Site{0x189dcce, kFreeResourcesCallBytes, &FreeRightDlssResources},
    Site{0x189dd98, kCleanupPlanesBytes, &CleanupRightDlssPlanes},
};

}  // namespace

bool InstallKatanaDlssStereo(HMODULE game) noexcept {
    if (!game || ready.load(std::memory_order_acquire)) {
        return false;
    }
    auto* image = reinterpret_cast<std::byte*>(game);
    if (std::memcmp(image + kReleasePlaneRva, kReleasePlaneBytes, sizeof(kReleasePlaneBytes)) != 0) {
        Log("Native stereo DLSS isolation skipped due to a different plane release layout.");
        return false;
    }
    for (const auto& site : kSites) {
        if (std::memcmp(image + site.rva, site.expected.data(), site.expected.size()) != 0) {
            Log("Native stereo DLSS isolation skipped due to different DLSS adapter instructions.");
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
        gameImage = image;
        hooks.release();
        ready.store(true, std::memory_order_release);
        Log("Katana per-eye DLSS isolation and DLSS-G guard installed.");
        return true;
    } catch (...) {
        return false;
    }
}

void NotifyKatanaDlssHistoryReset() noexcept {
    historyResetGeneration.fetch_add(1, std::memory_order_release);
}

KatanaDlssStats GetKatanaDlssStats() noexcept {
    return KatanaDlssStats{
        statLeftEvals.load(std::memory_order_relaxed),
        statRightEvals.load(std::memory_order_relaxed),
        statFrameGenForcedOff.load(std::memory_order_relaxed),
        (observedViewports.load(std::memory_order_relaxed) & 3u) == 3u,
        tokenCorrections.load(std::memory_order_relaxed),
        extentCorrections.load(std::memory_order_relaxed),
        {resetCounts[0].load(std::memory_order_relaxed), resetCounts[1].load(std::memory_order_relaxed)},
        jitterReuses.load(std::memory_order_relaxed),
    };
}

}  // namespace dwvr
