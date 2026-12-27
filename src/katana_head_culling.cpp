#include "katana_native_views_internal.hpp"

#include "katana_stereo_ui.hpp"
#include "log.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>

namespace dwvr::native_views_detail {
namespace {

void ApplyHeadTrackedCullingFrustum(SafetyHookContext& ctx) noexcept {
    thread_local std::uintptr_t pendingTailDst{};
    thread_local std::uintptr_t pendingTailSrc{};
    const auto expectedTailDst = pendingTailDst;
    const auto expectedTailSrc = pendingTailSrc;
    pendingTailDst = 0;
    pendingTailSrc = 0;

    if (!ctx.rdx || !ctx.rsp) {
        return;
    }
    const bool matchedTailPair =
        expectedTailDst != 0u && ctx.rcx == expectedTailDst && ctx.rdx == expectedTailSrc;
    std::uintptr_t returnRva = 0u;
    if (!matchedTailPair) {
        const auto image = reinterpret_cast<std::uintptr_t>(GetNativeViewImage());
        if (!image) {
            return;
        }
        const auto returnAddr = Read<std::uintptr_t>(ctx.rsp);
        if (returnAddr < image) {
            return;
        }
        returnRva = returnAddr - image;
        // Verified visual culling-manager camera copy return sites ([cullMgr+0x30/0x1F0]).
        // Gameplay camera storage and stick-input heading remain completely untouched.
        constexpr std::array<std::uintptr_t, 28> kCullingCopyReturns{
            0x3689d0, 0x3691f1, 0x36c009, 0x3e857a, 0x3ee94a,
            0x4072b0, 0x4072c7, 0x40eff9, 0x40f010, 0x40fccb, 0x40fce2,
            0x9e3297, 0x9e3485, 0x9e373b, 0x9e5d2c,
            0x9efd18, 0x9efd2f, 0x9f02d9, 0x9f02f0, 0x9f112e, 0x9f1145,
            0xc62316, 0xc6232d, 0xc66ab1, 0xc66ac8, 0xc67199, 0xc671b0,
            0x108af32,
        };
        static_assert(std::ranges::is_sorted(kCullingCopyReturns));
        if (returnRva < kCullingCopyReturns.front() || returnRva > kCullingCopyReturns.back() ||
            !std::binary_search(kCullingCopyReturns.begin(), kCullingCopyReturns.end(), returnRva)) {
            return;
        }
    }
    XrPosef anchor{};
    std::array<XrView, 2> eyes{};
    if (!TryGetActiveHeadTracking(anchor, eyes)) {
        return;
    }
    const auto origSrc = ctx.rdx;
    if (!matchedTailPair && ctx.rcx) {
        // These 6 scene camera updaters write [cullMgr+0x30] via `call 0x3617e0` and then
        // immediately tail-call `jmp 0x3617e0` for [cullMgr+0x1F0] with the same source
        // camera (leaving the grandparent return address on [rsp]). Latch the expected
        // (dst+0x1C0, origSrc) pair so the tail-called [cullMgr+0x1F0] copy also tracks HMD.
        constexpr std::array<std::uintptr_t, 6> kTailCallPrimaryReturns{
            0x36c009, 0x3e857a, 0x3ee94a, 0x9e373b, 0x9e5d2c, 0x108af32,
        };
        static_assert(std::ranges::is_sorted(kTailCallPrimaryReturns));
        if (std::binary_search(kTailCallPrimaryReturns.begin(), kTailCallPrimaryReturns.end(),
                               returnRva)) {
            pendingTailDst = ctx.rcx + 0x1c0u;
            pendingTailSrc = origSrc;
        }
    }
    thread_local alignas(16) std::array<std::byte, 0x1c0> headCullCamera{};
    std::memcpy(headCullCamera.data(), reinterpret_cast<const void*>(origSrc), headCullCamera.size());
    if (ApplyKatanaHeadCullingCamera(headCullCamera, anchor, eyes, kUnitsPerMeter, 1.35f)) {
        ctx.rdx = reinterpret_cast<std::uintptr_t>(headCullCamera.data());
        if (FirstRegistrationReport(RegistrationStage::HeadCullingFrustum)) {
            Log("Katana updated visual frustum culling cameras ([cullMgr+0x30/+0x1F0]) to follow VR head pose.");
        }
    }
}

struct alignas(16) AlignedHeadCullCamera {
    std::array<std::byte, 0x1c0> bytes{};
};
static_assert(sizeof(AlignedHeadCullCamera) == 0x1c0);
static_assert(alignof(AlignedHeadCullCamera) == 16);

void RedirectReturnedCullingCamera(std::uintptr_t& camReg, RegistrationStage stage,
                                   const char* logMessage) noexcept {
    if (!camReg) {
        return;
    }
    XrPosef anchor{};
    std::array<XrView, 2> eyes{};
    if (!TryGetActiveHeadTracking(anchor, eyes)) {
        return;
    }
    thread_local std::array<AlignedHeadCullCamera, 4> headCullCameras{};
    thread_local std::size_t nextHeadCullCamera = 0;
    auto& scratch = headCullCameras[nextHeadCullCamera++ & 3u].bytes;
    std::memcpy(scratch.data(), reinterpret_cast<const void*>(camReg), scratch.size());
    if (ApplyKatanaHeadCullingCamera(scratch, anchor, eyes, kUnitsPerMeter, 1.35f)) {
        camReg = reinterpret_cast<std::uintptr_t>(scratch.data());
        if (FirstRegistrationReport(stage)) {
            Log(logMessage);
        }
    }
}

struct UnitCullCtxGuard {
    std::array<std::byte, 0x140> origCam{};
    std::array<std::byte, 0x10> headEye{};
    std::uintptr_t rbp{};
    std::uintptr_t cullCtx{};
    bool active{};
};

thread_local UnitCullCtxGuard unitCullCtxGuard{};

void BeforeUnitCullCtxWrite(SafetyHookContext& ctx) noexcept {
    unitCullCtxGuard.active = false;
    if (!ctx.rbp || !ctx.rax || static_cast<std::uint32_t>(ctx.rsi) != 0) {
        return;
    }
    XrPosef anchor{};
    std::array<XrView, 2> eyes{};
    if (!TryGetActiveHeadTracking(anchor, eyes)) {
        return;
    }
    // 0x141810930 writes per-unit frustum/occlusion culling context (cullCtx[0]:
    // viewProj +0x00, eye +0x50, player/target NDC +0x70/+0x80) from the stack
    // CameraFields at [rbp-0x80], then later feeds the same [rbp-0x80] to Katana's
    // main render camera. Temporarily swap [rbp-0x80] to the HMD culling camera
    // here and unconditionally restore the original 2D camera at 0x1810dd4.
    auto* stackCam = reinterpret_cast<std::byte*>(ctx.rbp - 0x80);
    alignas(16) std::array<std::byte, 0x140> savedOrig{};
    std::memcpy(savedOrig.data(), stackCam, savedOrig.size());
    if (!ApplyKatanaHeadCullingCameraNoHeader({stackCam, 0x140}, anchor, eyes, kUnitsPerMeter, 1.35f)) {
        return;
    }
    unitCullCtxGuard.active = true;
    unitCullCtxGuard.rbp = ctx.rbp;
    unitCullCtxGuard.cullCtx = ctx.rax;
    unitCullCtxGuard.origCam = savedOrig;
    std::memcpy(unitCullCtxGuard.headEye.data(), stackCam, unitCullCtxGuard.headEye.size());
}

void AfterUnitCullCtxWrite(SafetyHookContext& ctx) noexcept {
    if (!unitCullCtxGuard.active || ctx.rbp != unitCullCtxGuard.rbp) {
        return;
    }
    auto* stackCam = reinterpret_cast<std::byte*>(ctx.rbp - 0x80);
    std::memcpy(stackCam, unitCullCtxGuard.origCam.data(), unitCullCtxGuard.origCam.size());
    if (unitCullCtxGuard.cullCtx) {
        // 0x141810B0F copies cullCtx+0x50 (eye) from [r15]->vfunc(+0x38), which still
        // holds the 2D gameplay SceneCamera; keep cullCtx+0x50 consistent with the HMD
        // viewProj written into cullCtx+0x00..0x3F.
        std::memcpy(reinterpret_cast<void*>(unitCullCtxGuard.cullCtx + 0x50),
                    unitCullCtxGuard.headEye.data(), unitCullCtxGuard.headEye.size());
    }
    unitCullCtxGuard.active = false;
    if (FirstRegistrationReport(RegistrationStage::HeadCullingUnitModels)) {
        Log("Katana updated per-unit model culling context (cullCtx) to follow VR head pose.");
    }
}

void ApplyHeadTrackedCharPriority(SafetyHookContext& ctx) noexcept {
    // 0x1401E6380 scores every officer/unit for the on-screen display budget using
    // 0x1409EE0D0's SceneCamera* (marking off-screen units with priority 0x4B0).
    RedirectReturnedCullingCamera(ctx.rax, RegistrationStage::HeadCullingCharPriority,
                                  "Katana updated character on-screen display priority to follow VR head pose.");
}

void ApplyHeadTrackedBattleObjFade(SafetyHookContext& ctx) noexcept {
    if (static_cast<std::uint32_t>(ctx.rbx) != 0) {
        return;
    }
    // BattleObjVis Layer-4 (0x140FA3690) reads [camera+0x10] (eye) to fade obstacles
    // between the camera and player; align its eye origin with the VR headset.
    RedirectReturnedCullingCamera(ctx.rax, RegistrationStage::HeadCullingBattleObjects,
                                  "Katana updated 7-layer battlefield unit visibility & LOD to follow VR head pose.");
}

void ApplyHeadTrackedEffectsVisibility(SafetyHookContext& ctx) noexcept {
    // 0x14042AD10 -> 0x14042D950 performs view-Z visibility culling across up to 1024
    // battlefield VFX/object entries using [scene+0xB0]->vfunc(+0x40)(0).
    RedirectReturnedCullingCamera(ctx.rax, RegistrationStage::HeadCullingEffectsVisibility,
                                  "Katana updated battlefield VFX/object visibility manager to follow VR head pose.");
}

void ApplyHeadTrackedEffectInstanceFade(SafetyHookContext& ctx) noexcept {
    // 0x140431790 -> 0x140431A20 evaluates EffectInstance visibility/opacity against
    // [scene+0xB0]->vfunc(+0x38) and calls 0x1404411A0 to fade out off-view effects.
    RedirectReturnedCullingCamera(ctx.rax, RegistrationStage::HeadCullingEffectInstanceFade,
                                  "Katana updated EffectInstance visibility/fade checks to follow VR head pose.");
}

void ApplyHeadTrackedProjectileVfxCull(SafetyHookContext& ctx) noexcept {
    // 0x140051DB2 (0x52025 -> 0x521EC) checks projectile/arrow-rain world positions
    // against [scene+0xB0]->vfunc(+0x40)(0)'s eye, forward, and vfov cone to spawn or
    // despawn their EffectInstance VFX; 0x140057AA8 (0x57AD9) gates distance & elevation.
    RedirectReturnedCullingCamera(ctx.rax, RegistrationStage::HeadCullingProjectileVfx,
                                  "Katana updated battle projectile/arrow VFX cone & range culling to follow VR head pose.");
}

void ApplyHeadTrackedProjectileVfxScale(SafetyHookContext& ctx) noexcept {
    // 0x140051DB2 (0x52637 -> 0x52644 post-merge) computes distance from r12 (camera eye)
    // to scale active projectile/arrow EffectInstance matrices.
    RedirectReturnedCullingCamera(ctx.r12, RegistrationStage::HeadCullingProjectileVfx,
                                  "Katana updated battle projectile/arrow VFX cone & range culling to follow VR head pose.");
}

void ApplyHeadTrackedMasterSoldierFrustum(SafetyHookContext& ctx) noexcept {
    // Frustum_28af10 builds the master soldier/crowd frustum planes ([rbx+0x172420/+0x1724A0])
    // directly from [scene+0xB0]->vfunc(+0x40)(0) and 0x1409EE0D0 without going through CopyCam_3617e0.
    RedirectReturnedCullingCamera(ctx.rax, RegistrationStage::HeadCullingSoldiers,
                                  "Katana updated master soldier/crowd frustum culling to follow VR head pose.");
}

void ApplyHeadTrackedBattleObjectVis(SafetyHookContext& ctx) noexcept {
    // FC7B80 extracts frustum planes from [scene+0xB0]->vfunc(+0x38)(0) and dispatches
    // visibility/LOD updates to all 7 battlefield object/unit manager layers.
    RedirectReturnedCullingCamera(ctx.rax, RegistrationStage::HeadCullingBattleObjects,
                                  "Katana updated 7-layer battlefield unit visibility & LOD to follow VR head pose.");
}

void ApplyHeadTrackedSceneSecondaryFrustum(SafetyHookContext& ctx) noexcept {
    if (!ctx.rsp) {
        return;
    }
    XrPosef anchor{};
    std::array<XrView, 2> eyes{};
    if (!TryGetActiveHeadTracking(anchor, eyes)) {
        return;
    }
    // 0xD90DB9 fills a headerless CameraFields block on the stack at [rsp+0x90]
    // (viewProj at +0xF0 = [rsp+0x180]) right before ExtractFrustumPlanes into [rbx+0xAA0].
    auto* stackCam = reinterpret_cast<std::byte*>(ctx.rsp + 0x90);
    if (ApplyKatanaHeadCullingCameraNoHeader({stackCam, 0x140}, anchor, eyes, kUnitsPerMeter, 1.35f) &&
        FirstRegistrationReport(RegistrationStage::HeadCullingSceneFrustum)) {
        Log("Katana updated scene secondary frustum [scene+0xAA0] to follow VR head pose.");
    }
}

void ApplyHeadTrackedScreenChecks(SafetyHookContext& ctx) noexcept {
    if (!ctx.rsp) {
        return;
    }
    const auto camPtr = Read<std::uintptr_t>(ctx.rsp + 0x28);
    if (!camPtr) {
        return;
    }
    XrPosef anchor{};
    std::array<XrView, 2> eyes{};
    if (!TryGetActiveHeadTracking(anchor, eyes)) {
        return;
    }
    // ProjInt_184fb40 backs IsWorldPosOnScreen (0x14040A8D0/0x14040A9F0) and unit
    // screen-bounds checks; replace its 5th argument (SceneCamera*) with a head-tracked copy.
    thread_local alignas(16) std::array<std::byte, 0x1c0> headProjCam{};
    std::memcpy(headProjCam.data(), reinterpret_cast<const void*>(camPtr), headProjCam.size());
    if (ApplyKatanaHeadCullingCamera(headProjCam, anchor, eyes, kUnitsPerMeter, 1.25f)) {
        const auto replacement = reinterpret_cast<std::uintptr_t>(headProjCam.data());
        std::memcpy(reinterpret_cast<void*>(ctx.rsp + 0x28), &replacement, sizeof(replacement));
        if (FirstRegistrationReport(RegistrationStage::HeadCullingScreenChecks)) {
            Log("Katana updated IsWorldPosOnScreen visibility checks to follow VR head pose.");
        }
    }
}

void ApplyHeadTrackedUiDepthProjection(SafetyHookContext& ctx) noexcept {
    if (!ctx.rsp) {
        return;
    }
    const auto image = reinterpret_cast<std::uintptr_t>(GetNativeViewImage());
    if (!image) {
        return;
    }
    // ProjectWorldPoint (0x17B23F0) frame: push rdi (+8) + sub rsp, 0x3A40 => return at [rsp+0x3A48].
    // Match all verified overhead/world UI depth-sorting callers.
    constexpr std::size_t kReturnOffset = 0x3a48;
    const auto returnAddr = Read<std::uintptr_t>(ctx.rsp + kReturnOffset);
    if (returnAddr < image) {
        return;
    }
    const auto returnRva = returnAddr - image;
    constexpr std::array<std::uintptr_t, 6> kUiDepthReturns{
        0x10b3747, 0x10dbde8, 0x128e2f0, 0x12b3350, 0x17c5360, 0x17e87c3,
    };
    bool matched = false;
    for (const auto expected : kUiDepthReturns) {
        if (returnRva == expected) {
            matched = true;
            break;
        }
    }
    if (!matched) {
        return;
    }
    auto* localCamera = reinterpret_cast<std::byte*>(ctx.rsp + 0x80);
    const std::uintptr_t callerOwner = returnRva == 0x17e87c3 ? ctx.rsi
                                     : returnRva == 0x10b3747 ? ctx.rbp
                                                              : 0u;
    if (stock_stereo_detail::CopyKatanaUnitDepthProjection(returnRva, callerOwner,
                                                           ctx.rsp + kReturnOffset,
                                                           {localCamera, 0x1c0})) {
        return;
    }
    XrPosef anchor{};
    std::array<XrView, 2> eyes{};
    if (!TryGetActiveHeadTracking(anchor, eyes)) {
        return;
    }
    if (ApplyKatanaHeadCullingCamera({localCamera, 0x1c0}, anchor, eyes, kUnitsPerMeter, 1.0f) &&
        FirstRegistrationReport(RegistrationStage::HeadTrackedUiDepth)) {
        Log("Katana updated overhead UI depth-sorting projection to follow VR head pose.");
    }
}


constexpr std::uint8_t kFrustumCopyEntryBytes[]{
    0x48, 0x83, 0xec, 0x28, 0xe8, 0xb7, 0xf5, 0xff, 0xff, 0x0f, 0x28, 0x92, 0x70, 0x01, 0x00, 0x00,
};
constexpr std::uint8_t kMasterFrustumPrimaryBytes[]{
    0x48, 0x85, 0xc0, 0x0f, 0x84, 0x76, 0x01, 0x00, 0x00, 0x48, 0x8d, 0x8b, 0x20, 0x21, 0x17, 0x00,
};
constexpr std::uint8_t kMasterFrustumSecondaryBytes[]{
    0x48, 0x85, 0xc0, 0x0f, 0x84, 0xa3, 0x00, 0x00, 0x00, 0x48, 0x8d, 0x8b, 0xa0, 0x22, 0x17, 0x00,
};
constexpr std::uint8_t kBattleObjVisGetCamBytes[]{
    0x48, 0x8b, 0xf8, 0x48, 0x85, 0xc0, 0x0f, 0x84, 0x93, 0x01, 0x00, 0x00, 0x44, 0x8b, 0x80, 0x58,
};
constexpr std::uint8_t kUnitCullCtxBeforeBytes[]{
    0x85, 0xf6, 0x49, 0x8b, 0xcd, 0x48, 0x0f, 0x44, 0xce, 0x48, 0x8d, 0x1c, 0x49, 0x48, 0x8b, 0xcf,
};
constexpr std::uint8_t kUnitCullCtxAfterBytes[]{
    0x49, 0x8b, 0x07, 0x41, 0x8b, 0xd6, 0x49, 0x8b, 0xcf, 0xff, 0x50, 0x38, 0x48, 0x85, 0xc0, 0x74,
};
constexpr std::uint8_t kCharPrioGetCamBytes[]{
    0x4c, 0x8b, 0xe0, 0x48, 0x85, 0xc0, 0x74, 0x35, 0x0f, 0x28, 0x80, 0x00, 0x01, 0x00, 0x00, 0x0f,
};
constexpr std::uint8_t kBattleObjFadeABytes[]{
    0x48, 0x8b, 0x0f, 0x48, 0x8b, 0xf0, 0x48, 0x8b, 0x11, 0x4c, 0x8b, 0x42, 0x20, 0x49, 0x8b, 0x88,
};
constexpr std::uint8_t kBattleObjFadeBBytes[]{
    0x48, 0x8b, 0xe8, 0x48, 0x8b, 0x0f, 0x48, 0x8b, 0x11, 0x4c, 0x8b, 0x42, 0x20, 0x49, 0x8b, 0x88,
};
constexpr std::uint8_t kEffectsVisGetCamBytes[]{
    0x4c, 0x8b, 0xe8, 0x48, 0x8d, 0xbd, 0xc0, 0x50, 0x00, 0x00, 0x48, 0x89, 0x7c, 0x24, 0x40, 0x48,
};
constexpr std::uint8_t kEffectInstanceFadeCamBytes[]{
    0x48, 0x8b, 0xe8, 0x48, 0x85, 0xc0, 0x0f, 0x84, 0x06, 0x02, 0x00, 0x00, 0x48, 0x8b, 0x4b, 0x18,
};
constexpr std::uint8_t kProjectileVfxConeCamBytes[]{
    0x48, 0x8b, 0xf8, 0x48, 0x85, 0xc0, 0x0f, 0x84, 0xc4, 0x01, 0x00, 0x00, 0x0f, 0x28, 0xb3, 0x90,
};
constexpr std::uint8_t kProjectileVfxScaleCamBytes[]{
    0x48, 0x8b, 0x35, 0x3d, 0x3d, 0xbc, 0x03, 0x45, 0x0f, 0x57, 0xff, 0xf3, 0x0f, 0x10, 0x3d, 0xbd,
};
constexpr std::uint8_t kProjectileVfxRangeCamBytes[]{
    0x48, 0x8b, 0xf8, 0x48, 0x85, 0xc0, 0x0f, 0x84, 0xac, 0x00, 0x00, 0x00, 0x0f, 0x28, 0x93, 0x90,
};
constexpr std::uint8_t kSceneSecondaryFrustumBytes[]{
    0x44, 0x8b, 0x84, 0x24, 0xd8, 0x01, 0x00, 0x00, 0x41, 0xd1, 0xe8, 0x41, 0x80, 0xe0, 0x01, 0x48,
};
constexpr std::uint8_t kProjIntEntryBytes[]{
    0x48, 0x83, 0xec, 0x78, 0x4c, 0x8b, 0x94, 0x24, 0xa0, 0x00, 0x00, 0x00, 0x33, 0xc0, 0x0f, 0x29,
};
constexpr std::uint8_t kProjectWorldPtPostBytes[]{
    0x48, 0x8b, 0x05, 0x5e, 0x26, 0x44, 0x02, 0x48, 0x8b, 0x88, 0xf0, 0x00, 0x00, 0x00, 0x48, 0x8b,
};


constexpr std::array kHeadCullingSites{
    Site{0x3617e0, kFrustumCopyEntryBytes, &ApplyHeadTrackedCullingFrustum},
    Site{0x28af32, kMasterFrustumPrimaryBytes, &ApplyHeadTrackedMasterSoldierFrustum},
    Site{0x28affe, kMasterFrustumSecondaryBytes, &ApplyHeadTrackedMasterSoldierFrustum},
    Site{0xfc7c12, kBattleObjVisGetCamBytes, &ApplyHeadTrackedBattleObjectVis},
    Site{0x1810a94, kUnitCullCtxBeforeBytes, &BeforeUnitCullCtxWrite},
    Site{0x1810dd4, kUnitCullCtxAfterBytes, &AfterUnitCullCtxWrite},
    Site{0x1e6517, kCharPrioGetCamBytes, &ApplyHeadTrackedCharPriority},
    Site{0xfc7f45, kBattleObjFadeABytes, &ApplyHeadTrackedBattleObjFade},
    Site{0x1811345, kBattleObjFadeBBytes, &ApplyHeadTrackedBattleObjFade},
    Site{0x42ad1f, kEffectsVisGetCamBytes, &ApplyHeadTrackedEffectsVisibility},
    Site{0x4317ef, kEffectInstanceFadeCamBytes, &ApplyHeadTrackedEffectInstanceFade},
    Site{0x52028, kProjectileVfxConeCamBytes, &ApplyHeadTrackedProjectileVfxCull},
    Site{0x52644, kProjectileVfxScaleCamBytes, &ApplyHeadTrackedProjectileVfxScale},
    Site{0x57adc, kProjectileVfxRangeCamBytes, &ApplyHeadTrackedProjectileVfxCull},
    Site{0xd90dbf, kSceneSecondaryFrustumBytes, &ApplyHeadTrackedSceneSecondaryFrustum},
    Site{0x184fb40, kProjIntEntryBytes, &ApplyHeadTrackedScreenChecks},
    Site{0x17b2463, kProjectWorldPtPostBytes, &ApplyHeadTrackedUiDepthProjection},
};

}  // namespace

std::span<const Site> GetKatanaHeadCullingSites() noexcept {
    return kHeadCullingSites;
}

}  // namespace dwvr::native_views_detail
