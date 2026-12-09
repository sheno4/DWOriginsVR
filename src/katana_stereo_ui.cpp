#include "katana_stereo_ui.hpp"

#include "katana_native_views.hpp"
#include "katana_stereo.hpp"
#include "log.hpp"

#include <Windows.h>

#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <span>

namespace dwvr::stock_stereo_detail {
namespace {

constexpr float kUnitsPerMeter = static_cast<float>(DWORIGINSVR_KATANA_UNITS_PER_METRE);
static_assert(kUnitsPerMeter > 0.0f);

constexpr float kHudDistanceMeters = 2.0f;
constexpr float kHudWidthMeters = 1.36f;
constexpr float kHudHeightMeters = 0.765f;
constexpr float kOverheadNudgeTowardHeadMeters = 0.18f;
constexpr ULONGLONG kOverheadMarkerTtlMs = 100;

constexpr std::size_t kSslUploadWorldMatRva = 0x9040a0;
constexpr std::size_t kHdrOutputExecRva = 0x1cadd40;
constexpr std::size_t kHdrOutputMode3Rva = 0x1cadd8c;
constexpr std::size_t kSslViewIdRva = 0x1fe3556;
constexpr std::size_t kSslUploadVpRva = 0x2261983;
constexpr std::size_t kSslDrawBatchMainRva = 0x27f6fec;
constexpr std::size_t kSslBlurCompositeRva = 0x27f8350;
constexpr std::size_t kSslDrawBatchRva = 0x27fa07c;
constexpr std::size_t kSslUploadMat1Rva = 0x27fb802;
constexpr std::size_t kWorldToScreenRva = 0x184fdf0;

constexpr std::uintptr_t kSslSetRootCamReturnRva = 0x27f1f86;
constexpr std::uintptr_t kSslRenderRootReturnRva = 0x27f2ea7;
constexpr std::uintptr_t kSslDrawListReturnRva = 0x27f3b6f;
constexpr std::uintptr_t kSslSubPopReturnRva = 0x27f5fb1;

constexpr std::uintptr_t kW2sDrawPriorityReturnRva = 0x1defeb;
constexpr std::uintptr_t kW2sOverheadFeetReturnRva = 0x17e88d0;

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
    std::array<std::byte, 64> anchorView{};
    std::array<std::byte, 64> headToWorld{};
    std::array<std::byte, 64> vpOrig{};
    std::array<std::byte, 64> hudAffine{};
    std::array<float, 3> hudPlaneCenter{};
    std::array<std::byte, 64> lastBlurElemMat{};
    std::array<OverheadMarker, 128> rawMarkers{};
    std::array<PassOverheadMarker, 128> markers{};
    std::size_t markerCount{};
};

SRWLOCK markerLock = SRWLOCK_INIT;
std::array<OverheadMarker, 256> sharedMarkers{};
std::size_t nextMarkerSlot{};

thread_local StereoUiPass uiPass{};
thread_local alignas(16) std::array<std::byte, 64> tlEyeViewProj{};
thread_local alignas(16) std::array<std::byte, 64> tlWorldElemMat{};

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
        0x10b36bc, 0x128e12f, 0x1385c93, 0x13869b2, 0x17c519f, 0x17e85bd,
    };
    for (const auto expected : kAnchorReturns) {
        if (returnRva == expected) {
            return true;
        }
    }
    return false;
}

void RecordOverheadMarker(const std::array<float, 3>& worldPos, float ndcX, float ndcY) noexcept {
    const auto now = GetTickCount64();
    constexpr float kDedupRadiusUnitsSq = 100.0f;  // 10 cm at 100 units/m
    AcquireSRWLockExclusive(&markerLock);
    for (auto& entry : sharedMarkers) {
        if (entry.tickMs != 0 && now - entry.tickMs <= kOverheadMarkerTtlMs) {
            const float dx = entry.worldPos[0] - worldPos[0];
            const float dy = entry.worldPos[1] - worldPos[1];
            const float dz = entry.worldPos[2] - worldPos[2];
            if (dx * dx + dy * dy + dz * dz <= kDedupRadiusUnitsSq) {
                entry = {worldPos, ndcX, ndcY, now};
                ReleaseSRWLockExclusive(&markerLock);
                return;
            }
        }
    }
    sharedMarkers[nextMarkerSlot] = {worldPos, ndcX, ndcY, now};
    nextMarkerSlot = (nextMarkerSlot + 1) % sharedMarkers.size();
    ReleaseSRWLockExclusive(&markerLock);
}

std::size_t SnapshotOverheadMarkers(std::span<OverheadMarker> out) noexcept {
    const auto now = GetTickCount64();
    std::size_t count = 0;
    AcquireSRWLockShared(&markerLock);
    for (const auto& entry : sharedMarkers) {
        if (entry.tickMs != 0 && now - entry.tickMs <= kOverheadMarkerTtlMs && count < out.size()) {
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
    XrPosef anchor{};
    std::array<XrView, 2> eyes{};
    if (!TryGetKatanaHeadTracking(anchor, eyes)) {
        return;
    }
    // Officer draw-priority uses conservative visibility padding; UI callers
    // project against the exact cyclopean HMD FOV for true 3D overhead tracking.
    const float padding = returnRva == kW2sDrawPriorityReturnRva ? 1.25f : 1.0f;
    thread_local alignas(16) std::array<std::byte, 0x1c0> headW2sCam{};
    std::memcpy(headW2sCam.data(), reinterpret_cast<const void*>(camPtr), headW2sCam.size());
    if (!ApplyKatanaHeadCullingCamera(headW2sCam, anchor, eyes, kUnitsPerMeter, padding)) {
        return;
    }
    const auto replacement = reinterpret_cast<std::uintptr_t>(headW2sCam.data());
    std::memcpy(reinterpret_cast<void*>(ctx.rsp + 0x28), &replacement, sizeof(replacement));

    if (returnRva == kW2sDrawPriorityReturnRva || returnRva == kW2sOverheadFeetReturnRva ||
        !IsOverheadAnchorReturn(returnRva)) {
        return;
    }
    std::array<float, 3> worldPos{};
    std::memcpy(worldPos.data(), reinterpret_cast<const void*>(ctx.r9), sizeof(worldPos));
    const std::span<const std::byte, 64> headVp{headW2sCam.data() + 0x100, 64};
    float ndcX{};
    float ndcY{};
    if (ProjectKatanaWorldToNdc(worldPos, headVp, ndcX, ndcY) &&
        std::fabs(ndcX) <= 1.05f && std::fabs(ndcY) <= 1.05f) {
        RecordOverheadMarker(worldPos, ndcX, ndcY);
    }
}

void DeferHdrOutputMode3(SafetyHookContext& ctx) noexcept {
    auto& work = recording;
    if (!ready.load(std::memory_order_acquire) || work.flushingDeferredHdrOut ||
        static_cast<std::uint8_t>(ctx.rdx) != 3u) {
        return;
    }
    if (!IsStereoPass(ctx.rbx, ctx.rbp, work.slot)) {
        return;
    }
    if (!ctx.rbx || ReadAt<std::uintptr_t>(ctx.rbx + 0xb8) == 0) {
        return;
    }
    work.deferredHdrOut = {
        true,
        ctx.r14,
        ctx.r12,
        ctx.rbx,
        ctx.rbp,
        ReadAt<std::uint32_t>(ctx.rsp + 0x3a40),
    };
    // Jump cleanly to HdrOutput::Execute's early exit (0x1CAE0BC) so the 5K
    // offscreen RT [renderCtx+0xB8] stays bound for #334 StaticScreenLayout.
    ctx.rdx = (ctx.rdx & ~std::uintptr_t{0xff}) | 99u;
    if (FirstReport(Stage::DeferredHdrOutputMode3)) {
        Log("Katana deferred HdrOutput Mode=3 until after 5K stereo UI rendering.");
    }
}

void EnterStaticScreenLayout(SafetyHookContext& ctx) noexcept {
    uiPass = {};
    auto& work = recording;
    if (!ready.load(std::memory_order_acquire) || !IsStereoPass(ctx.r15, ctx.r14, work.slot)) {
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

    const std::uint32_t eye = work.slot == kKatanaStereoRightSlot ? 1u : 0u;
    const auto* eyeViewObj = work.pair->views[eye];
    if (!eyeViewObj) {
        return;
    }
    XrPosef anchor{};
    std::array<XrView, 2> eyes{};
    if (!TryGetKatanaHeadTracking(anchor, eyes)) {
        return;
    }
    std::array<std::byte, 64> eyeViewBytes{};
    std::memcpy(eyeViewBytes.data(), eyeViewObj + 0x80, eyeViewBytes.size());
    if (!DeriveKatanaAnchorView(eyeViewBytes, anchor, eyes[eye].pose, kUnitsPerMeter, uiPass.anchorView) ||
        !DeriveKatanaHeadToWorld(uiPass.anchorView, anchor, eyes, kUnitsPerMeter, uiPass.headToWorld)) {
        uiPass = {};
        return;
    }
    std::memcpy(uiPass.eyeViewProj.data(), eyeViewObj + 0x100, uiPass.eyeViewProj.size());
    uiPass.eye = eye;
    // Flag != 0 (#328 StaticScreenLayout) is the hardware depth-tested bucket
    // populated exclusively by 3D-anchored overhead unit UI; Flag == 0 (#334)
    // holds all regular 2D HUD and menus (must NEVER detach or hijack elements).
    uiPass.isDepthTestedPass = ctx.rsi && (ReadAt<std::uint32_t>(ctx.rsi + 0x134) & 0x0Fu) != 0u;
    uiPass.markerCount = uiPass.isDepthTestedPass ? SnapshotOverheadMarkers(uiPass.rawMarkers) : 0u;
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
        if (!BuildKatanaInSceneHudTransform(uiPass.vpOrig, uiPass.anchorView, uiPass.headToWorld,
                                            kUnitsPerMeter, kHudDistanceMeters, kHudWidthMeters,
                                            kHudHeightMeters, uiPass.hudAffine, &uiPass.hudPlaneCenter)) {
            uiPass.hasVpOrig = false;
            return;
        }
        for (std::size_t i = 0; i < uiPass.markerCount; ++i) {
            const auto& raw = uiPass.rawMarkers[i];
            auto& baked = uiPass.markers[i];
            baked.ndcX = raw.ndcX;
            baked.ndcY = raw.ndcY;
            baked.valid = BuildKatanaWorldBillboardTransform(
                uiPass.vpOrig, raw.ndcX, raw.ndcY, raw.worldPos, uiPass.headToWorld,
                kUnitsPerMeter, kOverheadNudgeTowardHeadMeters, baked.billboardAffine, &baked.pivotOrigin);
        }
        uiPass.hasVpOrig = true;
    }
    tlEyeViewProj = uiPass.eyeViewProj;
    ctx.rdx = reinterpret_cast<std::uintptr_t>(tlEyeViewProj.data());
    if (FirstReport(Stage::StereoInSceneHudActive)) {
        std::array<float, 16> vpF{};
        std::memcpy(vpF.data(), uiPass.vpOrig.data(), sizeof(vpF));
        char msg[256]{};
        std::snprintf(msg, sizeof(msg),
                      "Katana switched StaticScreenLayout root UI to centered upright 3D HUD "
                      "(dist=%.2fm size=%.2fx%.3fm vp11=%.5f vp22=%.5f vp34=%.2f vp44=%.2f).",
                      static_cast<double>(kHudDistanceMeters), static_cast<double>(kHudWidthMeters),
                      static_cast<double>(kHudHeightMeters), static_cast<double>(vpF[0]),
                      static_cast<double>(vpF[5]), static_cast<double>(vpF[11]),
                      static_cast<double>(vpF[15]));
        Log(msg);
    }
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

    std::array<std::byte, 64> effectiveAffine{};
    const std::array<std::byte, 64>* affineToApply = chosenAffine;
    if (validEval && std::fabs(elementW - uiPass.vpOrigRefW) > 1.0e-3f * uiPass.vpOrigRefW) {
        if (AdjustKatanaUiAffineForW(*chosenAffine, *chosenPivot, uiPass.vpOrigRefW, elementW, effectiveAffine)) {
            affineToApply = &effectiveAffine;
        }
    }
    return MultiplyKatanaMatrix4x4(elemMat, *affineToApply, outWorldMat);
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
    Site{kHdrOutputMode3Rva, kHdrOutputMode3Bytes, &DeferHdrOutputMode3},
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

void FlushDeferredHdrOutput(Recording& work) noexcept {
    if (!work.deferredHdrOut.active || !gameImage) {
        return;
    }
    const auto saved = work.deferredHdrOut;
    work.deferredHdrOut = {};
    work.flushingDeferredHdrOut = true;
    using HdrOutputExecuteFn = void (*)(std::uintptr_t, std::uintptr_t, std::uintptr_t, std::uintptr_t, std::uint32_t);
    reinterpret_cast<HdrOutputExecuteFn>(const_cast<std::byte*>(gameImage) + kHdrOutputExecRva)(
        saved.self, saved.arg2, saved.renderCtx, saved.package, saved.viewIdx);
    work.flushingDeferredHdrOut = false;
    // HdrOutput Mode=3 pops the render-target stack and blits [renderCtx+0xB8]
    // without clearing the raw non-owning pointer at [renderCtx+0xB8]. Clear it
    // now so the outer 0x4c54a89c wrapper's trailing Mode=3 node never double-pops
    // and the next frame's IsDefaultSdrColor sees a clean state.
    if (saved.renderCtx) {
        constexpr std::uintptr_t kNullPtr = 0;
        std::memcpy(reinterpret_cast<void*>(saved.renderCtx + 0xb8), &kNullPtr, sizeof(kNullPtr));
    }
}

std::span<const Site> GetKatanaStereoUiSites() noexcept {
    return kStereoUiSites;
}

}  // namespace dwvr::stock_stereo_detail
