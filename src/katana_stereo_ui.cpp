#include "katana_stereo_ui.hpp"

#include "katana_eye_capture.hpp"
#include "katana_native_views.hpp"
#include "katana_stereo.hpp"
#include "log.hpp"

#include <Windows.h>
#include <safetyhook.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <span>

namespace dwvr::stock_stereo_detail {
namespace {

constexpr float kUnitsPerMeter = static_cast<float>(DWORIGINSVR_KATANA_UNITS_PER_METRE);
static_assert(kUnitsPerMeter > 0.0f);

constexpr float kOverheadFallbackDistanceMeters = 2.5f;
constexpr float kOverheadFallbackHeightMeters =
    2.0f * kOverheadFallbackDistanceMeters * kKatanaOverheadTanHalfY;
constexpr float kOverheadFallbackWidthMeters =
    kOverheadFallbackHeightMeters * kKatanaOverheadCanvasAspect;
constexpr float kOverheadMinNudgeMeters = 0.18f;
constexpr float kOverheadMaxNudgeMeters = 3.0f;
constexpr ULONGLONG kOverheadMarkerTtlMs = 200;
constexpr std::size_t kMaxOverheadMarkers = 512;

constexpr std::size_t kSslUploadWorldMatRva = 0x9040a0;
constexpr std::size_t kHdrOutputMode3Rva = 0x1cadd8c;
constexpr std::size_t kSslDispatchRva = 0x1eee600;
constexpr std::size_t kSslViewIdRva = 0x1fe3556;
constexpr std::size_t kSslUploadVpRva = 0x2261983;
constexpr std::size_t kSslDrawBatchMainRva = 0x27f6fec;
constexpr std::size_t kSslBlurCompositeRva = 0x27f8350;
constexpr std::size_t kSslDrawBatchRva = 0x27fa07c;
constexpr std::size_t kSslUploadMat1Rva = 0x27fb802;
constexpr std::size_t kWorldToScreenRva = 0x184fdf0;

constexpr std::size_t kWriterScissorEnableOffset = 0x2b09;
constexpr std::size_t kWriterRingBeginOffset = 0x4070;
constexpr std::size_t kWriterRingEndOffset = 0x4078;
constexpr std::size_t kWriterCursorOffset = 0x4080;
constexpr std::uint32_t kDisableScissorOpcode = 0x00000014u;

constexpr std::uintptr_t kSslSetRootCamReturnRva = 0x27f1f86;
constexpr std::uintptr_t kSslRenderRootReturnRva = 0x27f2ea7;
constexpr std::uintptr_t kSslDrawListReturnRva = 0x27f3b6f;
constexpr std::uintptr_t kSslSubPopReturnRva = 0x27f5fb1;

constexpr std::uintptr_t kW2sDrawPriorityReturnRva = 0x1defeb;
constexpr std::uintptr_t kW2sOverheadFeetReturnRva = 0x17e88d0;
constexpr std::uintptr_t kW2sUnitAnchorReturnRva = 0x17e85bd;

constexpr std::uint8_t kSslDispatchBytes[]{
    0x48, 0x89, 0x5c, 0x24, 0x10, 0x4c, 0x89, 0x4c,
    0x24, 0x20, 0x55, 0x56, 0x57, 0x41, 0x54, 0x41,
};

constexpr std::uint8_t kHdrOutputMode3Bytes[]{
    0x0f, 0xb6, 0xca, 0x83, 0xe9, 0x01, 0x0f, 0x84,
    0x43, 0x02, 0x00, 0x00, 0x83, 0xf9, 0x02, 0x0f,
};
constexpr std::uint8_t kSslViewIdBytes[]{
    0x44, 0x89, 0x6c, 0x24, 0x50, 0x41, 0x83, 0xfd,
    0x20, 0x0f, 0x83, 0xf2, 0x05, 0x00, 0x00, 0x4b,
};
constexpr std::uint8_t kSslUploadVpBytes[]{
    0xe8, 0x98, 0x11, 0x1e, 0xfe, 0x84, 0xc0, 0x75,
    0x26, 0x49, 0x83, 0x08, 0x02, 0x0f, 0x28, 0x02,
};
constexpr std::uint8_t kSslDrawBatchMainBytes[]{
    0x48, 0x8b, 0x4f, 0x20, 0x8b, 0xd5, 0x48, 0x8b,
    0x49, 0x28, 0xe8, 0xa5, 0xd0, 0x10, 0xfe, 0x48,
};
constexpr std::uint8_t kSslBlurCompositeBytes[]{
    0x48, 0x8b, 0x83, 0x98, 0x04, 0x00, 0x00, 0x48,
    0x8d, 0x15, 0x92, 0xd2, 0x38, 0x01, 0x48, 0x8b,
};
constexpr std::uint8_t kSslDrawBatchBytes[]{
    0x48, 0x8b, 0x4e, 0x20, 0x8b, 0xd7, 0x48, 0x8b,
    0x49, 0x28, 0xe8, 0x15, 0xa0, 0x10, 0xfe, 0x48,
};
constexpr std::uint8_t kSslUploadMat1Bytes[]{
    0x48, 0x8b, 0x49, 0x28, 0xe8, 0x95, 0x88, 0x10,
    0xfe, 0x48, 0x8b, 0x5c, 0x24, 0x70, 0x48, 0x83,
};
constexpr std::uint8_t kWorldToScreenBytes[]{
    0x48, 0x83, 0xec, 0x48, 0x4c, 0x8b, 0x54, 0x24,
    0x70, 0x33, 0xc0, 0x41, 0x0f, 0x28, 0x21, 0x4c,
};

struct OverheadMarker {
    std::array<float, 3> worldPos{};
    float ndcX{};
    float ndcY{};
    ULONGLONG tickMs{};
    std::uintptr_t source{};
    std::uintptr_t owner{};
    std::uintptr_t scene{};
};

struct PassOverheadMarker {
    float ndcX{};
    float ndcY{};
    std::array<std::byte, 64> billboardAffine{};
    std::array<float, 3> pivotOrigin{};
    bool valid{};
};

struct StereoUiPass {
    bool active{};
    bool hasVpOrig{};
    bool hasRootColor{};
    bool isDepthTestedPass{};
    bool hasBlurElemMat{};
    std::uint32_t eye{};
    float vpOrigRefW{1.0f};
    ColorBinding rootColor{};
    std::array<std::byte, 64> eyeViewProj{};
    std::array<std::byte, 64> headToWorld{};
    std::array<std::byte, 64> vpOrig{};
    std::array<std::byte, 64> hudAffine{};
    std::array<float, 3> hudPlaneCenter{};
    std::array<std::byte, 64> lastBlurElemMat{};
    std::array<PassOverheadMarker, kMaxOverheadMarkers> markers{};
    std::size_t markerCount{};
};

using SslDispatchFn = int (*)(void*, void*, std::uint32_t, void*, std::uint32_t);
std::atomic<SslDispatchFn> originalSslDispatch{};

SRWLOCK markerLock = SRWLOCK_INIT;
std::array<OverheadMarker, kMaxOverheadMarkers> sharedMarkers{};

thread_local StereoUiPass uiPass{};
thread_local std::array<OverheadMarker, kMaxOverheadMarkers> tlFrameSnapshotMarkers{};
thread_local std::size_t tlFrameSnapshotCount{};
thread_local alignas(16) std::array<std::byte, 64> tlEyeViewProj{};
thread_local alignas(16) std::array<std::byte, 64> tlWorldElemMat{};

void DisableWriterScissorForClear(void* writer) noexcept {
    if (!writer || Read<std::uint8_t>(writer, kWriterScissorEnableOffset) == 0u) {
        return;
    }
    const auto begin = Read<std::uintptr_t>(writer, kWriterRingBeginOffset);
    const auto end = Read<std::uintptr_t>(writer, kWriterRingEndOffset);
    const auto cursor = Read<std::uintptr_t>(writer, kWriterCursorOffset);
    if (!begin || cursor < begin || end < cursor || end - cursor < sizeof(std::uint32_t) ||
        cursor % alignof(std::uint32_t) != 0) {
        return;
    }
    constexpr std::uint8_t kDisabled = 0u;
    std::memcpy(static_cast<std::byte*>(writer) + kWriterScissorEnableOffset, &kDisabled, sizeof(kDisabled));
    std::memcpy(reinterpret_cast<void*>(cursor), &kDisableScissorOpcode, sizeof(kDisableScissorOpcode));
    const auto nextCursor = cursor + sizeof(std::uint32_t);
    std::memcpy(static_cast<std::byte*>(writer) + kWriterCursorOffset, &nextCursor, sizeof(nextCursor));
}

int HookSslDispatch(void* package, void* renderMgr, std::uint32_t viewId, void* param4,
                    std::uint32_t isDepthTested) noexcept {
    const auto orig = originalSslDispatch.load(std::memory_order_acquire);
    if (!orig) {
        return 0;
    }
    auto& work = recording;
    const bool captureDualHud =
        ready.load(std::memory_order_acquire) && work.pair && work.slot == 0u && work.colorEyes == 1u &&
        !work.hudCaptured && isDepthTested == 0u && package == work.scene.package && work.writer &&
        work.context && gameImage;
    if (!captureDualHud) {
        return orig(package, renderMgr, viewId, param4, isDepthTested);
    }

    const auto startColor = GetColorBinding(work.writer);
    if (!startColor || startColor->depth != work.base.depth || startColor->surface != work.base.surface) {
        return orig(package, renderMgr, viewId, param4, isDepthTested);
    }

    using ClearFn = bool (*)(const void*, std::uint32_t, std::uint32_t, float, std::uint32_t);
    const auto clearBindings =
        reinterpret_cast<ClearFn>(const_cast<std::byte*>(gameImage) + kClearBindings);

    // Pass 1: Clear work.base.surface to opaque black (0xFF000000: RGB=0, A=1.0)
    // and execute #334 with 100% stock Katana PSOs and RT0.A alpha masks.
    DisableWriterScissorForClear(work.writer);
    const bool clearedBlack = clearBindings(work.context, 0x0fu, 0xff000000u, 1.0f, 0u);
    const int result = orig(package, renderMgr, viewId, param4, isDepthTested);
    if (!clearedBlack) {
        return result;
    }
    const auto afterBlackColor = GetColorBinding(work.writer);
    if (!afterBlackColor || afterBlackColor->depth != work.base.depth ||
        afterBlackColor->surface != work.base.surface) {
        return result;
    }
    if (!MarkKatanaHudCapturePass(*work.pair, 0u, work.writer, work.base.surface)) {
        return result;
    }

    // Pass 2: Clear work.base.surface to opaque mid-gray (0xFF808080: RGB=128/255, A=1.0)
    // and execute the exact same #334 draw list unmodified for exact difference matting.
    DisableWriterScissorForClear(work.writer);
    if (clearBindings(work.context, 0x0fu, 0xff808080u, 1.0f, 0u)) {
        orig(package, renderMgr, viewId, param4, isDepthTested);
        const auto afterGrayColor = GetColorBinding(work.writer);
        if (afterGrayColor && afterGrayColor->depth == work.base.depth &&
            afterGrayColor->surface == work.base.surface &&
            MarkKatanaHudCapturePass(*work.pair, 1u, work.writer, work.base.surface)) {
            work.hudCaptured = true;
            if (FirstReport(Stage::TransparentHudCaptureActive)) {
                Log("Katana enabled lossless dual-background (black/gray) 2D #334 HUD capture for curved 4:3 VR composition.");
            }
        }
    }
    return result;
}

bool SameColorBinding(const ColorBinding& a, const ColorBinding& b) noexcept {
    return a.depth == b.depth && a.surface == b.surface;
}

bool SyncSslGpuViewProj(std::uintptr_t sslCtx, std::span<const std::byte, 64> desiredVp) noexcept {
    if (!sslCtx) {
        return false;
    }
    const auto sslWrap = ReadAt<std::uintptr_t>(sslCtx + 0x20);
    if (!sslWrap) {
        return false;
    }
    const auto renderState = ReadAt<std::uintptr_t>(sslWrap + 0x28);
    if (!renderState) {
        return false;
    }
    const auto vpHolder = ReadAt<std::uintptr_t>(renderState + 0x78);
    if (!vpHolder) {
        return false;
    }
    const auto vpBuf = ReadAt<std::uintptr_t>(vpHolder + 0x190);
    if (!vpBuf) {
        return false;
    }
    auto* dst = reinterpret_cast<void*>(vpBuf);
    if (std::memcmp(dst, desiredVp.data(), desiredVp.size()) != 0) {
        std::memcpy(dst, desiredVp.data(), desiredVp.size());
        const auto flags = ReadAt<std::uint64_t>(vpHolder) | 2ull;
        std::memcpy(reinterpret_cast<void*>(vpHolder), &flags, sizeof(flags));
    }
    return true;
}

bool IsOverheadAnchorReturn(std::uintptr_t returnRva) noexcept {
    constexpr std::array<std::uintptr_t, 6> kAnchorReturns{
        0x10b36bc, 0x128e12f, 0x1385c93, 0x13869b2, 0x17c519f, kW2sUnitAnchorReturnRva,
    };
    for (const auto expected : kAnchorReturns) {
        if (returnRva == expected) {
            return true;
        }
    }
    return false;
}

void RecordOverheadMarker(const std::array<float, 3>& worldPos, float ndcX, float ndcY,
                          std::uintptr_t source, std::uintptr_t owner, std::uintptr_t scene) noexcept {
    const auto now = GetTickCount64();
    const OverheadMarker next{worldPos, ndcX, ndcY, now, source, owner, scene};
    constexpr float kDedupRadiusUnitsSq = 2500.0f;  // 50 cm at 100 units/m
    AcquireSRWLockExclusive(&markerLock);
    std::size_t fallbackSlot = 0;
    ULONGLONG oldestTick = UINT64_MAX;
    bool foundFree = false;
    for (std::size_t i = 0; i < sharedMarkers.size(); ++i) {
        auto& entry = sharedMarkers[i];
        const bool alive = entry.tickMs != 0 && now - entry.tickMs <= kOverheadMarkerTtlMs;
        if (alive) {
            const float dx = entry.worldPos[0] - worldPos[0];
            const float dy = entry.worldPos[1] - worldPos[1];
            const float dz = entry.worldPos[2] - worldPos[2];
            // At 0x17e85bd RSI holds the native layout owner (RCX at
            // 0x17e83b0). Compare its identity only, never dereference it.
            if (entry.scene == scene && entry.source == source && entry.owner == owner &&
                (owner || dx * dx + dy * dy + dz * dz <= kDedupRadiusUnitsSq)) {
                entry = next;
                ReleaseSRWLockExclusive(&markerLock);
                return;
            }
            if (!foundFree && entry.tickMs < oldestTick) {
                oldestTick = entry.tickMs;
                fallbackSlot = i;
            }
        } else if (!foundFree) {
            foundFree = true;
            fallbackSlot = i;
        }
    }
    sharedMarkers[fallbackSlot] = next;
    ReleaseSRWLockExclusive(&markerLock);
}

std::size_t SnapshotOverheadMarkers(std::span<OverheadMarker> out, const void* scene) noexcept {
    const auto now = GetTickCount64();
    std::size_t count = 0;
    AcquireSRWLockShared(&markerLock);
    for (const auto& entry : sharedMarkers) {
        if (entry.scene == reinterpret_cast<std::uintptr_t>(scene) && entry.tickMs != 0 &&
            now - entry.tickMs <= kOverheadMarkerTtlMs && count < out.size()) {
            out[count++] = entry;
        }
    }
    ReleaseSRWLockShared(&markerLock);
    return count;
}

void TrackWorldToScreenOverheadUi(SafetyHookContext& ctx) noexcept {
    if (!ready.load(std::memory_order_acquire) || !gameImage || !ctx.rsp || !ctx.r9) {
        return;
    }
    const auto camPtr = ReadAt<std::uintptr_t>(ctx.rsp + 0x28);
    if (!camPtr) {
        return;
    }
    const auto image = reinterpret_cast<std::uintptr_t>(gameImage);
    const auto returnAddr = ReadAt<std::uintptr_t>(ctx.rsp);
    if (returnAddr < image) {
        return;
    }
    const auto returnRva = returnAddr - image;
    // Both calls in 0x17e83b0 use the same R14 camera and stack. A pose
    // publication between them must not change the unit's layout bounds.
    struct UnitProjection {
        KatanaCameraBasis camera{};
        std::uintptr_t owner{}, stack{}, source{};
    };
    thread_local alignas(16) UnitProjection unit;
    const bool isUnit = returnRva == kW2sUnitAnchorReturnRva;
    if (isUnit) {
        unit.stack = 0;
    } else if (returnRva == kW2sOverheadFeetReturnRva) {
        if (unit.owner == ctx.rsi && unit.stack == ctx.rsp && unit.source == camPtr) {
            const auto replacement = reinterpret_cast<std::uintptr_t>(unit.camera.data());
            std::memcpy(reinterpret_cast<void*>(ctx.rsp + 0x28), &replacement, sizeof(replacement));
        }
        unit.stack = 0;
        return;
    }
    XrPosef anchor{};
    std::array<XrView, 2> eyes{};
    std::uintptr_t scene{};
    if (!TryGetKatanaHeadTracking(anchor, eyes, &scene)) {
        return;
    }
    // Officer draw-priority uses conservative visibility padding; UI callers
    // project against the exact cyclopean HMD FOV for true 3D overhead tracking.
    const float padding = returnRva == kW2sDrawPriorityReturnRva ? 1.25f : 1.0f;
    // W2S only reads the VP and near/far fields through camera+0x144.
    thread_local alignas(16) KatanaCameraBasis scratch{};
    auto& headW2sCam = isUnit ? unit.camera : scratch;
    std::memcpy(headW2sCam.data(), reinterpret_cast<const void*>(camPtr), headW2sCam.size());
    if (!ApplyKatanaHeadCullingCamera(headW2sCam, anchor, eyes, kUnitsPerMeter, padding)) {
        return;
    }
    if (isUnit) {
        unit.owner = ctx.rsi;
        unit.stack = ctx.rsp;
        unit.source = camPtr;
    }
    const auto replacement = reinterpret_cast<std::uintptr_t>(headW2sCam.data());
    std::memcpy(reinterpret_cast<void*>(ctx.rsp + 0x28), &replacement, sizeof(replacement));

    if (!IsOverheadAnchorReturn(returnRva)) {
        return;
    }
    std::array<float, 3> worldPos{};
    std::memcpy(worldPos.data(), reinterpret_cast<const void*>(ctx.r9), sizeof(worldPos));
    const std::span<const std::byte, 64> headVp{headW2sCam.data() + 0x100, 64};
    float ndcX{};
    float ndcY{};
    if (ProjectKatanaWorldToNdc(worldPos, headVp, ndcX, ndcY) &&
        std::fabs(ndcX) <= 1.05f && std::fabs(ndcY) <= 1.05f) {
        RecordOverheadMarker(worldPos, ndcX, ndcY, returnRva, isUnit ? ctx.rsi : 0, scene);
    }
}

void CaptureEyeBeforeHdrOutputMode3(SafetyHookContext& ctx) noexcept {
    auto& work = recording;
    if (!ready.load(std::memory_order_acquire) || static_cast<std::uint8_t>(ctx.rdx) != 3u) {
        return;
    }
    if (!IsStereoPass(ctx.rbx, ctx.rbp, work.slot)) {
        return;
    }
    const std::uint32_t eye = work.slot == kKatanaStereoRightSlot ? 1u : 0u;
    CaptureKatanaStereoEyeColor(work, eye);
    if (work.colorEyes == eye + 1u && FirstReport(Stage::PureEyeCaptureBeforeHdrOut)) {
        Log("Katana captured pure 5K stereo eye scene (+ #328 3D overhead UI) before HdrOutput Mode=3.");
    }
}

void EnterStaticScreenLayout(SafetyHookContext& ctx) noexcept {
    uiPass = {};
    auto& work = recording;
    if (!ready.load(std::memory_order_acquire) || !IsActiveStereoGraph(ctx.r15, ctx.r14, work.slot)) {
        return;
    }
    if (work.slot == kKatanaStereoRightSlot) {
        const auto viewId = static_cast<std::uint32_t>(ctx.r13);
        if (viewId >= kKatanaStereoRightSlot && viewId < 32u) {
            const auto rightSlotPtr = ReadAt<std::uintptr_t>(ctx.r14 + kSlotArray + viewId * sizeof(void*));
            const auto remappedId = viewId - kKatanaStereoRightSlot;
            const auto leftSlotPtr = ReadAt<std::uintptr_t>(ctx.r14 + kSlotArray + remappedId * sizeof(void*));
            if (rightSlotPtr == 0 && leftSlotPtr != 0) {
                ctx.r13 = (ctx.r13 & ~std::uintptr_t{0xffffffffu}) | remappedId;
                if (FirstReport(Stage::RightSslViewRemapped)) {
                    Log("Katana enabled native stereo right-eye StaticScreenLayout UI pass.");
                }
            }
        }
    }

    // Flag != 0 (#328 StaticScreenLayout) is the hardware depth-tested bucket
    // for 3D-anchored overhead unit UI inside the 5K stereo scene.
    // Flag == 0 (#334 StaticScreenLayout) is ALL regular 2D HUD and menus,
    // captured via lossless dual-background matting inside HookSslDispatch.
    const bool isDepthTestedPass = ctx.rsi && (ReadAt<std::uint32_t>(ctx.rsi + 0x134) & 0x0Fu) != 0u;
    if (!isDepthTestedPass) {
        return;
    }

    const std::uint32_t eye = work.slot == kKatanaStereoRightSlot ? 1u : 0u;
    const auto* eyeViewObj = work.pair->views[eye];
    if (!eyeViewObj || !work.pair->views[0]) {
        return;
    }
    // One snapshot for every #328 dispatch of this wrapper, even if the
    // frame serial is zero or a scene cut reuses the preceding serial.
    if (!work.overheadSnapshotReady) {
        XrPosef anchor{};
        std::array<XrView, 2> eyes{};
        if (work.pair->hasPose) {
            anchor = work.pair->anchor;
            eyes = work.pair->eyes;
        } else if (!TryGetKatanaHeadTracking(anchor, eyes)) {
            return;
        }
        std::array<std::byte, 64> anchorView{};
        const std::span<const std::byte, 64> firstView{work.pair->views[0] + 0x80, 64};
        if (!DeriveKatanaAnchorView(firstView, anchor, eyes[0].pose, kUnitsPerMeter, anchorView) ||
            !DeriveKatanaHeadToWorld(anchorView, anchor, eyes, kUnitsPerMeter, work.overheadHeadToWorld)) {
            return;
        }
        tlFrameSnapshotCount = SnapshotOverheadMarkers(tlFrameSnapshotMarkers, work.pair->scene);
        work.overheadSnapshotReady = true;
    }
    uiPass.headToWorld = work.overheadHeadToWorld;
    if (!work.pair->hasPose ||
        !BuildKatanaOverheadViewProjection({eyeViewObj, KatanaCameraBasis{}.size()},
                                           work.pair->eyes[eye].fov, uiPass.eyeViewProj)) {
        std::memcpy(uiPass.eyeViewProj.data(), eyeViewObj + 0x100, uiPass.eyeViewProj.size());
    }
    uiPass.eye = eye;
    uiPass.isDepthTestedPass = true;
    uiPass.markerCount = tlFrameSnapshotCount;
    uiPass.active = true;
}

void OverrideStaticScreenLayoutViewProj(SafetyHookContext& ctx) noexcept {
    if (!uiPass.active || !gameImage || !ctx.rdx || !ctx.rsp) {
        return;
    }
    const auto image = reinterpret_cast<std::uintptr_t>(gameImage);
    const auto returnAddr = ReadAt<std::uintptr_t>(ctx.rsp + 0x38);
    if (returnAddr < image) {
        return;
    }
    const auto returnRva = returnAddr - image;
    const bool isRootSetupCaller =
        returnRva == kSslSetRootCamReturnRva || returnRva == kSslRenderRootReturnRva;
    const bool isRootDrawListCaller =
        returnRva == kSslDrawListReturnRva && ctx.r15 && ReadAt<std::uint32_t>(ctx.r15 + 0x4a8) == 0u;
    // Verified at 0x27F5F8C: Katana only invokes 0x27F5FAC (ret 0x27F5FB1) when [ssl+0x4A8] == 0.
    const bool isRootSubPopCaller = returnRva == kSslSubPopReturnRva;
    if (!isRootSetupCaller && !isRootDrawListCaller && !isRootSubPopCaller) {
        return;
    }
    if (isRootSetupCaller || !uiPass.hasRootColor) {
        if (const auto binding = GetColorBinding(recording.writer)) {
            uiPass.rootColor = *binding;
            uiPass.hasRootColor = true;
        }
    }
    if (!uiPass.hasVpOrig ||
        std::memcmp(uiPass.vpOrig.data(), reinterpret_cast<const void*>(ctx.rdx), uiPass.vpOrig.size()) != 0) {
        std::memcpy(uiPass.vpOrig.data(), reinterpret_cast<const void*>(ctx.rdx), uiPass.vpOrig.size());
        std::array<float, 16> vpF{};
        std::memcpy(vpF.data(), uiPass.vpOrig.data(), sizeof(vpF));
        uiPass.vpOrigRefW = vpF[15];
        if (!BuildKatanaHeadAlignedPlaneTransform(uiPass.vpOrig, uiPass.headToWorld, kUnitsPerMeter,
                                                  kOverheadFallbackDistanceMeters, kOverheadFallbackWidthMeters,
                                                  kOverheadFallbackHeightMeters, uiPass.hudAffine,
                                                  &uiPass.hudPlaneCenter)) {
            uiPass.hasVpOrig = false;
            return;
        }
        std::array<float, 16> headF{};
        std::memcpy(headF.data(), uiPass.headToWorld.data(), sizeof(headF));
        for (std::size_t i = 0; i < uiPass.markerCount; ++i) {
            const auto& raw = tlFrameSnapshotMarkers[i];
            auto& baked = uiPass.markers[i];
            baked.ndcX = raw.ndcX;
            baked.ndcY = raw.ndcY;
            const float dx = raw.worldPos[0] - headF[12];
            const float dy = raw.worldPos[1] - headF[13];
            const float dz = raw.worldPos[2] - headF[14];
            const float distMeters = std::sqrt(dx * dx + dy * dy + dz * dz) / kUnitsPerMeter;
            const float nudgeMeters =
                std::clamp(distMeters * 0.02f, kOverheadMinNudgeMeters, kOverheadMaxNudgeMeters);
            baked.valid = BuildKatanaWorldBillboardTransform(
                uiPass.vpOrig, raw.ndcX, raw.ndcY, raw.worldPos, uiPass.headToWorld,
                kUnitsPerMeter, nudgeMeters, baked.billboardAffine, &baked.pivotOrigin);
        }
        uiPass.hasVpOrig = true;
    }
    tlEyeViewProj = uiPass.eyeViewProj;
    ctx.rdx = reinterpret_cast<std::uintptr_t>(tlEyeViewProj.data());
}

bool BuildWorldUiElementMatrix(std::span<const std::byte, 64> elemMat,
                               std::span<std::byte, 64> outWorldMat) noexcept {
    float elementW = uiPass.vpOrigRefW;
    float eNdcX{};
    float eNdcY{};
    const bool validEval = EvaluateKatanaUiElementWAndNdc(elemMat, uiPass.vpOrig, elementW, eNdcX, eNdcY);

    const std::array<std::byte, 64>* chosenAffine = &uiPass.hudAffine;
    const std::array<float, 3>* chosenPivot = &uiPass.hudPlaneCenter;

    // Overhead 3D world-space billboards run ONLY in the depth-tested #328 pass.
    // Regular #334 HUD/menus stay 100% locked to their exact original 16:9 layout.
    if (validEval && uiPass.isDepthTestedPass && uiPass.markerCount > 0) {
        constexpr float kMatchRadiusX = 0.16f;
        constexpr float kMatchRadiusY = 0.14f;
        float bestScore = 1.0f;
        const PassOverheadMarker* bestMarker = nullptr;
        for (std::size_t i = 0; i < uiPass.markerCount; ++i) {
            const auto& marker = uiPass.markers[i];
            if (!marker.valid) {
                continue;
            }
            const float dx = (eNdcX - marker.ndcX) / kMatchRadiusX;
            const float dy = (eNdcY - marker.ndcY) / kMatchRadiusY;
            const float score = dx * dx + dy * dy;
            if (score <= bestScore) {
                bestScore = score;
                bestMarker = &marker;
            }
        }
        if (bestMarker != nullptr) {
            chosenAffine = &bestMarker->billboardAffine;
            chosenPivot = &bestMarker->pivotOrigin;
            if (FirstReport(Stage::WorldSpaceOverheadUiActive)) {
                Log("Katana projected #328 depth-tested unit overhead UI into true 3D world space.");
            }
        }
    }

    if (!BuildKatanaOverheadElement(elemMat, *chosenAffine, *chosenPivot, uiPass.vpOrigRefW,
                                    validEval ? elementW : uiPass.vpOrigRefW, outWorldMat)) {
        return false;
    }
    auto& counts = chosenAffine == &uiPass.hudAffine ? recording.overheadFallback : recording.overheadMatched;
    ++counts[uiPass.eye];
    return true;
}

void TransformSslElementMatrix(std::uintptr_t sslCtx, std::uintptr_t& elemMatReg) noexcept {
    if (!uiPass.active || !uiPass.hasVpOrig || !sslCtx || !elemMatReg) {
        return;
    }
    // Never transform offscreen UI sub-RTs ([ssl+0x4A8] > 0) so masked minimaps,
    // gauges, and cached text stay pixel-exact 2D under Katana's sub-RT ortho VP.
    if (ReadAt<std::uint32_t>(sslCtx + 0x4a8) != 0u) {
        return;
    }
    bool onRootRt = true;
    if (uiPass.hasRootColor) {
        const auto cur = GetColorBinding(recording.writer);
        onRootRt = cur && SameColorBinding(*cur, uiPass.rootColor);
    }
    std::array<std::byte, 64> elemMat{};
    std::memcpy(elemMat.data(), reinterpret_cast<const void*>(elemMatReg), elemMat.size());

    if (!onRootRt) {
        // SSL_BlurWidget pushes a temp screen-sized RT without bumping [ssl+0x4A8]
        // or changing GPU VP. Temporarily restore 2D VP_orig and keep M_elem in 2D
        // so the blur intermediate RT captures crisp pixels, and remember M_elem for
        // the final composite onto the root RT at kSslBlurCompositeRva.
        SyncSslGpuViewProj(sslCtx, uiPass.vpOrig);
        uiPass.lastBlurElemMat = elemMat;
        uiPass.hasBlurElemMat = true;
        return;
    }

    uiPass.hasBlurElemMat = false;
    SyncSslGpuViewProj(sslCtx, uiPass.eyeViewProj);
    if (BuildWorldUiElementMatrix(elemMat, tlWorldElemMat)) {
        elemMatReg = reinterpret_cast<std::uintptr_t>(tlWorldElemMat.data());
    }
}

void RestoreSslBlurCompositeMatrix(SafetyHookContext& ctx) noexcept {
    if (!uiPass.active || !uiPass.hasVpOrig || !uiPass.hasBlurElemMat || !ctx.rbx || !gameImage) {
        return;
    }
    if (ReadAt<std::uint32_t>(ctx.rbx + 0x4a8) != 0u) {
        return;
    }
    if (uiPass.hasRootColor) {
        const auto cur = GetColorBinding(recording.writer);
        if (!cur || !SameColorBinding(*cur, uiPass.rootColor)) {
            return;
        }
    }
    const auto sslWrap = ReadAt<std::uintptr_t>(ctx.rbx + 0x20);
    if (!sslWrap) {
        return;
    }
    const auto renderState = ReadAt<std::uintptr_t>(sslWrap + 0x28);
    if (!renderState) {
        return;
    }
    SyncSslGpuViewProj(ctx.rbx, uiPass.eyeViewProj);
    if (BuildWorldUiElementMatrix(uiPass.lastBlurElemMat, tlWorldElemMat)) {
        using UploadWorldMatFn = void (*)(std::uintptr_t, std::uint32_t, const void*);
        reinterpret_cast<UploadWorldMatFn>(const_cast<std::byte*>(gameImage) + kSslUploadWorldMatRva)(
            renderState, 0u, tlWorldElemMat.data());
    }
    uiPass.hasBlurElemMat = false;
}

void TransformSslDrawBatchMainMatrix(SafetyHookContext& ctx) noexcept {
    TransformSslElementMatrix(ctx.rdi, ctx.r8);
}

void TransformSslDrawBatchMatrix(SafetyHookContext& ctx) noexcept {
    TransformSslElementMatrix(ctx.rsi, ctx.r8);
}

void TransformSslSingleMatrix(SafetyHookContext& ctx) noexcept {
    TransformSslElementMatrix(ctx.rbx, ctx.r8);
}

constexpr std::array kStereoUiSites{
    Site{kWorldToScreenRva, kWorldToScreenBytes, &TrackWorldToScreenOverheadUi},
    Site{kHdrOutputMode3Rva, kHdrOutputMode3Bytes, &CaptureEyeBeforeHdrOutputMode3},
    Site{kSslViewIdRva, kSslViewIdBytes, &EnterStaticScreenLayout},
    Site{kSslUploadVpRva, kSslUploadVpBytes, &OverrideStaticScreenLayoutViewProj},
    Site{kSslDrawBatchMainRva, kSslDrawBatchMainBytes, &TransformSslDrawBatchMainMatrix},
    Site{kSslBlurCompositeRva, kSslBlurCompositeBytes, &RestoreSslBlurCompositeMatrix},
    Site{kSslDrawBatchRva, kSslDrawBatchBytes, &TransformSslDrawBatchMatrix},
    Site{kSslUploadMat1Rva, kSslUploadMat1Bytes, &TransformSslSingleMatrix},
};

}  // namespace

void ClearKatanaStereoUiPass() noexcept {
    uiPass = {};
}

bool InstallKatanaStereoUiInlineHooks(HMODULE game) noexcept {
    if (!game) {
        return false;
    }
    if (originalSslDispatch.load(std::memory_order_acquire) != nullptr) {
        return true;
    }
    auto* image = reinterpret_cast<std::byte*>(game);
    if (std::memcmp(image + kSslDispatchRva, kSslDispatchBytes, sizeof(kSslDispatchBytes)) != 0) {
        Log("Katana dual-background HUD hook skipped due to different instructions at SSL_Dispatch.");
        return false;
    }
    try {
        auto hook = std::make_unique<SafetyHookInline>(safetyhook::create_inline(
            image + kSslDispatchRva, &HookSslDispatch, SafetyHookInline::StartDisabled));
        if (!*hook) {
            return false;
        }
        originalSslDispatch.store(hook->original<SslDispatchFn>(), std::memory_order_release);
        if (!hook->enable()) {
            originalSslDispatch.store(nullptr, std::memory_order_release);
            return false;
        }
        hook.release();
        Log("Installed Katana dual-background (black/gray) 2D #334 HUD matting hook.");
        return true;
    } catch (...) {
        originalSslDispatch.store(nullptr, std::memory_order_release);
        return false;
    }
}

std::span<const Site> GetKatanaStereoUiSites() noexcept {
    return kStereoUiSites;
}

}  // namespace dwvr::stock_stereo_detail
