#include "katana_stereo_ui.hpp"

#include "katana_native_views.hpp"
#include "katana_stereo.hpp"
#include "log.hpp"

#include <Windows.h>

#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <span>

namespace dwvr::stock_stereo_detail {
namespace {

constexpr float kUnitsPerMeter = static_cast<float>(DWORIGINSVR_KATANA_UNITS_PER_METRE);
static_assert(kUnitsPerMeter > 0.0f);

constexpr float kHudDistanceMeters = 2.2f;
constexpr float kHudWidthMeters = 2.4f;
constexpr float kHudHeightMeters = 1.35f;
constexpr float kOverheadNudgeTowardHeadMeters = 0.18f;
constexpr ULONGLONG kOverheadMarkerTtlMs = 100;

constexpr std::size_t kHdrOutputExecRva = 0x1cadd40;
constexpr std::size_t kHdrOutputMode3Rva = 0x1cadd8c;
constexpr std::size_t kSslViewIdRva = 0x1fe3556;
constexpr std::size_t kSslUploadVpRva = 0x2261983;
constexpr std::size_t kSslDrawBatchRva = 0x27fa07c;
constexpr std::size_t kSslUploadMat1Rva = 0x27fb802;
constexpr std::size_t kWorldToScreenRva = 0x184fdf0;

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
    bool valid{};
};

struct StereoUiPass {
    bool active{};
    bool hasVpOrig{};
    std::uint32_t eye{};
    std::array<std::byte, 64> eyeViewProj{};
    std::array<std::byte, 64> anchorView{};
    std::array<std::byte, 64> headToWorld{};
    std::array<std::byte, 64> vpOrig{};
    std::array<std::byte, 64> hudAffine{};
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
    uiPass.markerCount = SnapshotOverheadMarkers(uiPass.rawMarkers);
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
    const bool isRootSslCaller =
        returnRva == kSslRenderRootReturnRva ||
        returnRva == kSslSubPopReturnRva ||
        (returnRva == kSslDrawListReturnRva && ctx.r15 && ReadAt<std::uint32_t>(ctx.r15 + 0x4a8) == 0u);
    if (!isRootSslCaller) {
        return;
    }
    if (!uiPass.hasVpOrig ||
        std::memcmp(uiPass.vpOrig.data(), reinterpret_cast<const void*>(ctx.rdx), uiPass.vpOrig.size()) != 0) {
        std::memcpy(uiPass.vpOrig.data(), reinterpret_cast<const void*>(ctx.rdx), uiPass.vpOrig.size());
        if (!BuildKatanaInSceneHudTransform(uiPass.vpOrig, uiPass.anchorView, kUnitsPerMeter,
                                            kHudDistanceMeters, kHudWidthMeters, kHudHeightMeters,
                                            uiPass.hudAffine)) {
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
                kUnitsPerMeter, kOverheadNudgeTowardHeadMeters, baked.billboardAffine);
        }
        uiPass.hasVpOrig = true;
    }
    tlEyeViewProj = uiPass.eyeViewProj;
    ctx.rdx = reinterpret_cast<std::uintptr_t>(tlEyeViewProj.data());
    if (FirstReport(Stage::StereoInSceneHudActive)) {
        Log("Katana switched StaticScreenLayout root UI to native per-eye 3D ViewProjection.");
    }
}

void TransformSslElementMatrix(std::uintptr_t sslCtx, std::uintptr_t& elemMatReg) noexcept {
    if (!uiPass.active || !uiPass.hasVpOrig || !sslCtx || !elemMatReg) {
        return;
    }
    // Never transform offscreen UI sub-RTs ([ssl+0x4A8] > 0) so masked minimaps,
    // gauges, cached text, and blur targets stay pixel-exact 2D.
    if (ReadAt<std::uint32_t>(sslCtx + 0x4a8) != 0u) {
        return;
    }
    std::array<std::byte, 64> elemMat{};
    std::memcpy(elemMat.data(), reinterpret_cast<const void*>(elemMatReg), elemMat.size());

    std::array<float, 16> m{};
    std::array<float, 16> vp{};
    std::memcpy(m.data(), elemMat.data(), sizeof(m));
    std::memcpy(vp.data(), uiPass.vpOrig.data(), sizeof(vp));
    const float tx = m[12];
    const float ty = m[13];
    const float eNdcX = tx * vp[0] + ty * vp[4] + vp[12];
    const float eNdcY = tx * vp[1] + ty * vp[5] + vp[13];

    const std::array<std::byte, 64>* chosenAffine = &uiPass.hudAffine;
    if (uiPass.markerCount > 0 && std::isfinite(eNdcX) && std::isfinite(eNdcY)) {
        const bool isScreenCenterQuad = std::fabs(eNdcX) < 0.002f && std::fabs(eNdcY) < 0.002f;
        const bool isHudCornerZone =
            (eNdcX > 0.56f && eNdcY > 0.44f) ||
            (eNdcX < -0.46f && eNdcY < -0.54f) ||
            (eNdcX > 0.46f && eNdcY < -0.54f);
        const float radiusX = isScreenCenterQuad ? 0.025f : (isHudCornerZone ? 0.045f : 0.11f);
        const float radiusY = isScreenCenterQuad ? 0.025f : (isHudCornerZone ? 0.035f : 0.08f);

        float bestScore = 1.0f;
        const PassOverheadMarker* bestMarker = nullptr;
        for (std::size_t i = 0; i < uiPass.markerCount; ++i) {
            const auto& marker = uiPass.markers[i];
            if (!marker.valid) {
                continue;
            }
            const float dx = (eNdcX - marker.ndcX) / radiusX;
            const float dy = (eNdcY - marker.ndcY) / radiusY;
            const float score = dx * dx + dy * dy;
            if (score <= bestScore) {
                bestScore = score;
                bestMarker = &marker;
            }
        }
        if (bestMarker != nullptr) {
            chosenAffine = &bestMarker->billboardAffine;
            if (FirstReport(Stage::WorldSpaceOverheadUiActive)) {
                Log("Katana projected unit overhead UI into true 3D world space.");
            }
        }
    }

    if (MultiplyKatanaMatrix4x4(elemMat, *chosenAffine, tlWorldElemMat)) {
        elemMatReg = reinterpret_cast<std::uintptr_t>(tlWorldElemMat.data());
    }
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
