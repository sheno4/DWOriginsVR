#include "katana_stereo_state.hpp"

#include "katana_menu_state.hpp"
#include "katana_stereo_sky_math.hpp"
#include "log.hpp"
#include "stereo_perf.hpp"

#include <array>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace dwvr::stock_stereo_detail {
namespace {

std::atomic<bool> loggedSsaoRadius{};
std::atomic<bool> loggedSsao2Ray{};
std::atomic<bool> loggedOldEffectProj{};
std::atomic<bool> loggedOldEffectFrustum{};
std::atomic<bool> loggedFrustumTwins{};
std::atomic<bool> loggedInvViewShear{};
std::atomic<bool> loggedClusterLightV2{};
std::atomic<bool> loggedStaticNature264{};
std::atomic<bool> loggedRadialBlurCenter{};
std::atomic<bool> loggedRadialLimbDarkenning{};
std::atomic<bool> loggedVerticalLimbDarkenning{};
std::atomic<bool> loggedLensFlareGhosts{};
std::atomic<bool> loggedLensFlareCb{};
std::atomic<bool> loggedWorldMapOldEffectCpuLock{};
std::atomic<bool> loggedWorldMapOldEffectGpuLock{};
std::atomic<bool> loggedWorldMapKatanaBillboardLock{};

void LogOnce(std::atomic<bool>& flag, const char* message) noexcept {
    if (!flag.exchange(true, std::memory_order_acq_rel)) {
        Log(message);
    }
}

void ShearInvViewRegs(SafetyHookContext& ctx, const std::byte* projection,
                      asym_probe::AsymHookId hookId) noexcept {
    if (!projection) {
        return;
    }
    const bool applied = ApplyKatanaAsymmetricInvViewShear(
        std::span<const float, 4>{ctx.xmm0.f32, 4},
        std::span<const float, 4>{ctx.xmm1.f32, 4},
        std::span<float, 4>{ctx.xmm2.f32, 4},
        {projection, 16 * sizeof(float)});
    RecordKatanaAsymHookEvent(hookId, applied, !applied);
    if (applied) {
        LogOnce(loggedInvViewShear,
                "Katana sheared View^-1 back-axis row for symmetric-ray asymmetric VR passes.");
    }
}

void ShearInvViewStack(std::uintptr_t invViewAddress, const std::byte* projection,
                       asym_probe::AsymHookId hookId) noexcept {
    if (!invViewAddress || !projection) {
        return;
    }
    const bool applied = ApplyKatanaAsymmetricInvViewShearMatrix(
        {reinterpret_cast<std::byte*>(invViewAddress), 16 * sizeof(float)},
        {projection, 16 * sizeof(float)});
    RecordKatanaAsymHookEvent(hookId, applied, !applied);
    if (applied) {
        LogOnce(loggedInvViewShear,
                "Katana sheared View^-1 back-axis row for symmetric-ray asymmetric VR passes.");
    }
}

const std::byte* ReadCameraFieldsFromHolder(std::uintptr_t holder) noexcept {
    if (!holder) {
        return nullptr;
    }
    const auto* container = ReadAt<const void*>(holder + 0x68);
    return container ? Read<const std::byte*>(container, 0xa0) : nullptr;
}

// ---------------------------------------------------------------------------
// Category 1: SSAO radius L/R parity & SSAO-2 UV-to-view ray
// ---------------------------------------------------------------------------

void FixSsaoRadiusScale(SafetyHookContext& ctx) noexcept {
    if (!ready.load(std::memory_order_acquire) || !ctx.rdi) {
        return;
    }
    // 0x236ECDF loads ray.z = (-1 + P._31) / P._11 assuming ray.z == -1 / P._11,
    // which scales the SSAO screen-space kernel radius asymmetrically across eyes.
    const float rayX = ReadAt<float>(ctx.rdi + 0x220);
    const float rayY = ReadAt<float>(ctx.rdi + 0x224);
    const float rayZ = ctx.xmm4.f32[0];
    float symmetricScale = 0.0f;
    const bool applied = ComputeKatanaAsymmetricSsaoRadiusScale(rayX, rayY, rayZ, symmetricScale);
    RecordKatanaAsymHookEvent(asym_probe::AsymHookId::SsaoRadiusScale, applied, !applied);
    if (applied) {
        ctx.xmm4.f32[0] = symmetricScale;
        LogOnce(loggedSsaoRadius,
                "Katana stabilized SSAO screen-space radius scale across asymmetric VR eyes.");
    }
}

void FixSsao2RayParam(SafetyHookContext& ctx) noexcept {
    if (!ready.load(std::memory_order_acquire) || !ctx.rdi || !ctx.rsi || ctx.r8 != ctx.rsi + 0x1340) {
        return;
    }
    const auto* projection = reinterpret_cast<const std::byte*>(ctx.rdi + 0xb0);
    std::array<float, 4> ray{};
    const bool applied = ComputeKatanaAsymmetricUvToViewRay({projection, 16 * sizeof(float)}, ray);
    RecordKatanaAsymHookEvent(asym_probe::AsymHookId::Ssao2RayParam, applied, !applied);
    if (applied) {
        std::memcpy(reinterpret_cast<void*>(ctx.rsi + 0x1340), ray.data(), sizeof(ray));
        LogOnce(loggedSsao2Ray, "Katana applied asymmetric VR projection rays to secondary SSAO pass.");
    }
}

// ---------------------------------------------------------------------------
// Category 2: OldEffect (#079 / #313) primary & far-normalized projections
// ---------------------------------------------------------------------------

void PreserveOldEffectProj1(SafetyHookContext& ctx) noexcept {
    if (!ready.load(std::memory_order_acquire) || !ctx.rbx || !ctx.rdi) {
        return;
    }
    const bool applied = ApplyKatanaAsymmetricFrustumLens(
        {reinterpret_cast<std::byte*>(ctx.rbx + 0xc0), 64},
        {reinterpret_cast<const std::byte*>(ctx.rdi + 0xb0), 64});
    RecordKatanaAsymHookEvent(asym_probe::AsymHookId::OldEffectProj1, applied, !applied);
    if (applied) {
        LogOnce(loggedOldEffectProj, "Katana preserved asymmetric VR projections in OldEffect passes.");
    }
}

void PreserveOldEffectProj2(SafetyHookContext& ctx) noexcept {
    if (!ready.load(std::memory_order_acquire) || !ctx.rbx || !ctx.rdi || ctx.rdx != ctx.rbx + 0x170) {
        return;
    }
    const bool applied = ApplyKatanaAsymmetricFarNormalizedLens(
        {reinterpret_cast<std::byte*>(ctx.rbx + 0x170), 64},
        {reinterpret_cast<const std::byte*>(ctx.rdi + 0xb0), 64});
    RecordKatanaAsymHookEvent(asym_probe::AsymHookId::OldEffectProj2, applied, !applied);
    if (applied) {
        LogOnce(loggedOldEffectProj, "Katana preserved asymmetric VR projections in OldEffect passes.");
    }
}

void WidenOldEffectFrustum(SafetyHookContext& ctx) noexcept {
    if (!ready.load(std::memory_order_acquire) || !ctx.rbx) {
        return;
    }
    // 0x2416590 (OldEffectFrustum, 10 callers) builds a symmetric culling cone from
    // CameraFields.verticalFov (+0x138) and aspect (+0x13C), ignoring P._31/P._32.
    // Under VR (including View 1 HUD-aligned morale VFX 0x280/0x281 and screen-edge
    // effects), widen (xmm6=tanX, xmm8=tanY) to the outer asymmetric tangents with
    // generous 1.50x padding so wide multi-particle emitters never pop off when their
    // emitter origin crosses the eye boundary while particles remain visible inside.
    constexpr float kOldEffectFrustumPad = 1.50f;
    constexpr float kMaxOldEffectTan = 5.6712818f;  // tan(80 degrees)
    float targetTanX = ctx.xmm6.f32[0];
    float targetTanY = ctx.xmm8.f32[0];
    if (!std::isfinite(targetTanX) || !std::isfinite(targetTanY) || targetTanX <= 0.0f || targetTanY <= 0.0f) {
        RecordKatanaAsymHookEvent(asym_probe::AsymHookId::OldEffectFrustum, false, true);
        return;
    }
    float maxTanX = 0.0f;
    float maxTanY = 0.0f;
    if (ComputeKatanaAsymmetricMaxTan({reinterpret_cast<const std::byte*>(ctx.rbx + 0xb0), 64},
                                      maxTanX, maxTanY)) {
        targetTanX = std::fmax(targetTanX, maxTanX);
        targetTanY = std::fmax(targetTanY, maxTanY);
    }
    targetTanX = std::fmin(targetTanX * kOldEffectFrustumPad, kMaxOldEffectTan);
    targetTanY = std::fmin(targetTanY * kOldEffectFrustumPad, kMaxOldEffectTan);
    bool widened = false;
    if (targetTanX > ctx.xmm6.f32[0]) {
        ctx.xmm6.f32[0] = targetTanX;
        widened = true;
    }
    if (targetTanY > ctx.xmm8.f32[0]) {
        ctx.xmm8.f32[0] = targetTanY;
        widened = true;
    }
    RecordKatanaAsymHookEvent(asym_probe::AsymHookId::OldEffectFrustum, widened, !widened);
    if (widened) {
        LogOnce(loggedOldEffectFrustum,
                "Katana widened OldEffect asymmetric culling frustum bounds.");
    }
}

// ---------------------------------------------------------------------------
// Category 3: Asymmetric frustum corner widening (non-CSM builders)
// (CSM/ShadowReg cameras are already stabilized to a symmetric wide bounding
//  lens by StabilizeShadowBuilderCamera, so the 6 CsmTanWiden hooks were 100%
//  no-op and have been removed to eliminate hot-path trampoline overhead.)
// ---------------------------------------------------------------------------

enum class CamReg : std::uint8_t { Rdi, Rsi, Rbx };

std::uintptr_t SelectCamReg(const SafetyHookContext& ctx, CamReg reg) noexcept {
    switch (reg) {
    case CamReg::Rdi: return ctx.rdi;
    case CamReg::Rsi: return ctx.rsi;
    case CamReg::Rbx: return ctx.rbx;
    }
    return 0;
}

template <CamReg SrcReg, bool MirrorSecondaryStackPair>
void WidenFrustumCornerTwin(SafetyHookContext& ctx) noexcept {
    if (!ready.load(std::memory_order_acquire) || !ctx.rsp) {
        return;
    }
    const auto cam = SelectCamReg(ctx, SrcReg);
    if (!cam) {
        return;
    }
    float maxTanX = 0.0f;
    float maxTanY = 0.0f;
    if (!ComputeKatanaAsymmetricMaxTan({reinterpret_cast<const std::byte*>(cam + 0xb0), 64},
                                       maxTanX, maxTanY)) {
        RecordKatanaAsymHookEvent(asym_probe::AsymHookId::FrustumCornerTwins, false, true);
        return;
    }
    const float tanX = ReadAt<float>(ctx.rsp + 0x38);
    const float tanY = ReadAt<float>(ctx.rsp + 0x40);
    bool widened = false;
    if (maxTanX > tanX) {
        std::memcpy(reinterpret_cast<void*>(ctx.rsp + 0x38), &maxTanX, sizeof(maxTanX));
        if constexpr (MirrorSecondaryStackPair) {
            std::memcpy(reinterpret_cast<void*>(ctx.rsp + 0x50), &maxTanX, sizeof(maxTanX));
        }
        widened = true;
    }
    if (maxTanY > tanY) {
        std::memcpy(reinterpret_cast<void*>(ctx.rsp + 0x40), &maxTanY, sizeof(maxTanY));
        if constexpr (MirrorSecondaryStackPair) {
            std::memcpy(reinterpret_cast<void*>(ctx.rsp + 0x54), &maxTanY, sizeof(maxTanY));
        }
        widened = true;
    }
    RecordKatanaAsymHookEvent(asym_probe::AsymHookId::FrustumCornerTwins, widened, !widened);
    if (widened) {
        LogOnce(loggedFrustumTwins,
                "Katana widened asymmetric shadow/culling frustum corner bounds across all builders.");
    }
}

void WidenFrustumClampRegs(SafetyHookContext& ctx) noexcept {
    if (!ready.load(std::memory_order_acquire) || !ctx.rbx) {
        return;
    }
    float maxTanX = 0.0f;
    float maxTanY = 0.0f;
    if (!ComputeKatanaAsymmetricMaxTan({reinterpret_cast<const std::byte*>(ctx.rbx + 0xb0), 64},
                                       maxTanX, maxTanY)) {
        RecordKatanaAsymHookEvent(asym_probe::AsymHookId::FrustumCornerTwins, false, true);
        return;
    }
    bool widened = false;
    if (maxTanX > ctx.xmm1.f32[0]) {
        ctx.xmm1.f32[0] = maxTanX;
        widened = true;
    }
    if (maxTanY > ctx.xmm0.f32[0]) {
        ctx.xmm0.f32[0] = maxTanY;
        widened = true;
    }
    RecordKatanaAsymHookEvent(asym_probe::AsymHookId::FrustumCornerTwins, widened, !widened);
    if (widened) {
        LogOnce(loggedFrustumTwins,
                "Katana widened asymmetric shadow/culling frustum corner bounds across all builders.");
    }
}

// ---------------------------------------------------------------------------
// Category 4: View^-1 row-2 shear for symmetric tanX/tanY ray rebuilders
// ---------------------------------------------------------------------------

void ShearHdrOutputInvView(SafetyHookContext& ctx) noexcept {
    if (!ready.load(std::memory_order_acquire) || !ctx.r13) {
        return;
    }
    ShearInvViewRegs(ctx, reinterpret_cast<const std::byte*>(ctx.r13 + 0xc0),
                     asym_probe::AsymHookId::HdrOutputInvView);
}

void ShearAtmosRampInvView(SafetyHookContext& ctx) noexcept {
    if (!ready.load(std::memory_order_acquire) || !ctx.r13) {
        return;
    }
    ShearInvViewRegs(ctx, reinterpret_cast<const std::byte*>(ctx.r13 + 0xc0),
                     asym_probe::AsymHookId::AtmosRampInvView);
}

template <asym_probe::AsymHookId HookId>
void ShearCameraFieldsRsiInvView(SafetyHookContext& ctx) noexcept {
    if (!ready.load(std::memory_order_acquire) || !ctx.rsi) {
        return;
    }
    ShearInvViewRegs(ctx, reinterpret_cast<const std::byte*>(ctx.rsi + 0xb0), HookId);
}

void ShearPostInvView1adc(SafetyHookContext& ctx) noexcept {
    if (!ready.load(std::memory_order_acquire) || !ctx.rbx || !ctx.rsi || !ctx.rsp) {
        return;
    }
    // 0x1adc751 only uploads symmetric (tanX, tanY) when byte [rbx+0x16C8] != 0;
    // skip InvView shear otherwise so non-ray view transforms stay orthogonal.
    if (ReadAt<std::uint8_t>(ctx.rbx + 0x16c8) == 0u) {
        RecordKatanaAsymHookEvent(asym_probe::AsymHookId::PostInvView, false, true);
        return;
    }
    const auto* camFields = ReadCameraFieldsFromHolder(ctx.rsi);
    if (camFields) {
        ShearInvViewStack(ctx.rsp + 0x30, camFields + 0xb0, asym_probe::AsymHookId::PostInvView);
    }
}

void ShearPostInvViewR14(SafetyHookContext& ctx) noexcept {
    if (!ready.load(std::memory_order_acquire) || !ctx.r14) {
        return;
    }
    const auto* camFields = ReadCameraFieldsFromHolder(ctx.r14);
    if (camFields) {
        ShearInvViewRegs(ctx, camFields + 0xb0, asym_probe::AsymHookId::PostInvView);
    }
}

void ShearPostInvView1ae0(SafetyHookContext& ctx) noexcept {
    if (!ready.load(std::memory_order_acquire) || !ctx.rbx || !ctx.rsp) {
        return;
    }
    // 0x1ae06e8 only uploads symmetric (tanX, tanY) when mode dword [rbx+0x17D0] == 1;
    // skip InvView shear in other modes so view-space normal/lighting transforms stay orthogonal.
    if (ReadAt<std::uint32_t>(ctx.rbx + 0x17d0) != 1u) {
        RecordKatanaAsymHookEvent(asym_probe::AsymHookId::PostInvView, false, true);
        return;
    }
    const auto holder = ReadAt<std::uintptr_t>(ctx.rbx + 0x28);
    const auto* camFields = ReadCameraFieldsFromHolder(holder);
    if (camFields) {
        ShearInvViewStack(ctx.rsp + 0x30, camFields + 0xb0, asym_probe::AsymHookId::PostInvView);
    }
}

void ShearPostInvView1ae9(SafetyHookContext& ctx) noexcept {
    if (!ready.load(std::memory_order_acquire) || !ctx.rbp) {
        return;
    }
    const auto* camFields = ReadCameraFieldsFromHolder(ctx.rbp);
    if (camFields) {
        ShearInvViewRegs(ctx, camFields + 0xb0, asym_probe::AsymHookId::PostInvView);
    }
}

void ShearApplySubInvView(SafetyHookContext& ctx) noexcept {
    if (!ready.load(std::memory_order_acquire) || !ctx.rdi) {
        return;
    }
    ShearInvViewRegs(ctx, reinterpret_cast<const std::byte*>(ctx.rdi + 0xc0),
                     asym_probe::AsymHookId::ApplySubInvView);
}

// ---------------------------------------------------------------------------
// Category 5: Clustered Light Culling v2 (point/spot lights)
// ---------------------------------------------------------------------------

void FixClusterLightV2Frustum(SafetyHookContext& ctx) noexcept {
    if (!ready.load(std::memory_order_acquire) || !ctx.rdi || !ctx.rbp || ctx.rdx != ctx.rbp - 0x29) {
        return;
    }
    const bool applied = ApplyKatanaAsymmetricFrustumLens(
        {reinterpret_cast<std::byte*>(ctx.rdx), 64},
        {reinterpret_cast<const std::byte*>(ctx.rdi + 0xb0), 64});
    RecordKatanaAsymHookEvent(asym_probe::AsymHookId::ClusterLightV2, applied, !applied);
    if (applied) {
        LogOnce(loggedClusterLightV2,
                "Katana preserved asymmetric VR frustum offsets in point/spot clustered light culling.");
    }
}

// ---------------------------------------------------------------------------
// Category 6: StaticNature / Nature BuildProjection copy restore
// ---------------------------------------------------------------------------

void PreserveStaticNature264Proj(SafetyHookContext& ctx) noexcept {
    if (!ready.load(std::memory_order_acquire) || !ctx.rbp || !ctx.rdi) {
        return;
    }
    const bool applied = ApplyKatanaAsymmetricFrustumLens(
        {reinterpret_cast<std::byte*>(ctx.rbp - 0x20), 64},
        {reinterpret_cast<const std::byte*>(ctx.rdi + 0xc0), 64});
    RecordKatanaAsymHookEvent(asym_probe::AsymHookId::StaticNature264Proj, applied, !applied);
    if (applied) {
        LogOnce(loggedStaticNature264,
                "Katana preserved asymmetric VR projection in StaticNature renderer camera setup.");
    }
}

// ---------------------------------------------------------------------------
// Category 7: RadialBlur asymmetric optical center
// ---------------------------------------------------------------------------

const std::byte* ActiveStereoEyeProjection(const Recording& work) noexcept {
    if (!work.pair) {
        return nullptr;
    }
    const std::size_t eye = work.slot == kKatanaStereoRightSlot ? 1u : 0u;
    const auto* view = work.pair->views[eye];
    return view ? view + 0xc0 : nullptr;
}

void FixComposite2RadialBlurCenter(SafetyHookContext& ctx) noexcept {
    const auto& work = recording;
    if (!ready.load(std::memory_order_acquire) || !ctx.rbx) {
        return;
    }
    const auto* projection = ActiveStereoEyeProjection(work);
    if (!projection) {
        return;
    }
    // At 0x28A675A both version < 4 (0x28A633D..0x28A6359) and version >= 4
    // (viewport-remapped overwrite at 0x28A6704..0x28A6752) have completed.
    // Shift cbComposite.g_vRadialBlurCenter ([rbx+0x80/+0x84]) by
    // (-P._31 * uScale, +P._32 * vScale) using the active viewport rect [rbp].
    float uScale = 1.0f;
    float vScale = 1.0f;
    if (ctx.r8 && ReadAt<std::uint32_t>(ctx.r8 + 0x358) >= 4u && ctx.rbp) {
        uScale = ReadAt<float>(ctx.rbp + 0x08);
        vScale = ReadAt<float>(ctx.rbp + 0x0c);
    }
    float centerX = ReadAt<float>(ctx.rbx + 0x80);
    float centerY = ReadAt<float>(ctx.rbx + 0x84);
    const bool applied = ShiftKatanaAsymmetricComposite2RadialBlurCenter(
        {projection, 64}, uScale, vScale, centerX, centerY);
    RecordKatanaAsymHookEvent(asym_probe::AsymHookId::RadialBlurCenter, applied, !applied);
    if (applied) {
        std::memcpy(reinterpret_cast<void*>(ctx.rbx + 0x80), &centerX, sizeof(centerX));
        std::memcpy(reinterpret_cast<void*>(ctx.rbx + 0x84), &centerY, sizeof(centerY));
        LogOnce(loggedRadialBlurCenter,
                "Katana aligned RadialBlur center to each eye's asymmetric VR optical axis.");
    }
    // 0x28A675A runs unconditionally on every Composite2 draw after
    // cbComposite.g_vLimbDarkenningInfo ([rbx+0x50..+0x5C], written at
    // 0x28A625F..0x28A626E). Composite2 PS evaluates radial vignette around
    // hardcoded UV (0.5, 0.5) gated by `0.0f < cb2[5].w`, so zeroing +0x5C
    // cleanly eliminates asymmetric nasal-edge darkening and peripheral rings.
    float limbWeight = ReadAt<float>(ctx.rbx + 0x5c);
    const bool limbNeutralized = NeutralizeKatanaStereoLimbDarkenningWeight(
        {projection, 64}, limbWeight);
    RecordKatanaAsymHookEvent(asym_probe::AsymHookId::LimbDarkenning, limbNeutralized,
                              !limbNeutralized);
    if (limbNeutralized) {
        std::memcpy(reinterpret_cast<void*>(ctx.rbx + 0x5c), &limbWeight, sizeof(limbWeight));
        LogOnce(loggedRadialLimbDarkenning,
                "Katana neutralized hardcoded-center radial LimbDarkenning vignette for VR stereo.");
    }
}

void FixComposite2VerticalLimbDarkenning(SafetyHookContext& ctx) noexcept {
    const auto& work = recording;
    if (!ready.load(std::memory_order_acquire) || !ctx.rbx) {
        return;
    }
    const auto* projection = ActiveStereoEyeProjection(work);
    if (!projection) {
        return;
    }
    // At 0x28A6B4E (`divss xmm9, xmm11`, version >= 0xB guaranteed),
    // g_vCompositeLastViewport ([rbx+0xB0..+0xBF]), TopInfo ([rbx+0x190..+0x19C]),
    // and BottomInfo weight/start/exp ([rbx+0x1A0/+0x1A4/+0x1AC]) are already
    // populated while xmm9 (1.0f) / xmm11 (botSpan + 1e-4) is about to produce
    // botInvSpan for [rbx+0x1A8].
    const float vOffset = ReadAt<float>(ctx.rbx + 0xb4);
    const float vScale = ReadAt<float>(ctx.rbx + 0xbc);
    const float topWeight = ReadAt<float>(ctx.rbx + 0x190);
    float topStart = ReadAt<float>(ctx.rbx + 0x194);
    float topInvSpan = ReadAt<float>(ctx.rbx + 0x198);
    const float botWeight = ReadAt<float>(ctx.rbx + 0x1a0);
    float botStart = ReadAt<float>(ctx.rbx + 0x1a4);
    const float botNum = ctx.xmm9.f32[0];
    const float botDenom = ctx.xmm11.f32[0];
    float botInvSpan = (std::isfinite(botNum) && std::isfinite(botDenom) && botDenom != 0.0f)
                           ? (botNum / botDenom)
                           : 0.0f;
    const bool applied = RemapKatanaAsymmetricComposite2VerticalLimbDarkenning(
        {projection, 64}, vOffset, vScale,
        topWeight, topStart, topInvSpan,
        botWeight, botStart, botInvSpan);
    RecordKatanaAsymHookEvent(asym_probe::AsymHookId::LimbDarkenning, applied, !applied);
    if (applied) {
        if (std::isfinite(topWeight) && topWeight > 0.0f) {
            std::memcpy(reinterpret_cast<void*>(ctx.rbx + 0x194), &topStart, sizeof(topStart));
            std::memcpy(reinterpret_cast<void*>(ctx.rbx + 0x198), &topInvSpan, sizeof(topInvSpan));
        }
        if (std::isfinite(botWeight) && botWeight > 0.0f &&
            std::isfinite(botDenom) && botDenom != 0.0f) {
            std::memcpy(reinterpret_cast<void*>(ctx.rbx + 0x1a4), &botStart, sizeof(botStart));
            ctx.xmm9.f32[0] = botInvSpan * botDenom;
        }
        LogOnce(loggedVerticalLimbDarkenning,
                "Katana remapped Composite2 vertical LimbDarkenning bounds to asymmetric VR elevation angles.");
    }
}

void FixLegacyRadialBlurCenter(SafetyHookContext& ctx) noexcept {
    const auto& work = recording;
    if (!ready.load(std::memory_order_acquire)) {
        return;
    }
    const auto* projection = ActiveStereoEyeProjection(work);
    if (!projection) {
        return;
    }
    float outNdcX = 0.0f;
    float outNdcY = 0.0f;
    const bool applied = ComputeKatanaAsymmetricRadialBlurCenterNdc(
        {projection, 64}, ctx.xmm0.f32[0], ctx.xmm0.f32[1], outNdcX, outNdcY);
    RecordKatanaAsymHookEvent(asym_probe::AsymHookId::RadialBlurCenter, applied, !applied);
    if (applied) {
        ctx.xmm0.f32[0] = outNdcX;
        ctx.xmm0.f32[1] = outNdcY;
        LogOnce(loggedRadialBlurCenter,
                "Katana aligned RadialBlur center to each eye's asymmetric VR optical axis.");
    }
}

void FixApplyVRadialBlurCenter(SafetyHookContext& ctx) noexcept {
    if (!ready.load(std::memory_order_acquire) || !ctx.r13) {
        return;
    }
    const auto* projection = reinterpret_cast<const std::byte*>(ctx.r13 + 0xc0);
    const float inNdcX = ReadAt<float>(ctx.r13 + 0x1988);
    const float inNdcY = ReadAt<float>(ctx.r13 + 0x198c);
    const float scaleX = ReadAt<float>(ctx.r13 + 0x1ea4);
    const float scaleY = ReadAt<float>(ctx.r13 + 0x1ea8);
    float outNdcX = 0.0f;
    float outNdcY = 0.0f;
    const bool applied = ComputeKatanaAsymmetricRadialBlurCenterNdc({projection, 64}, inNdcX, inNdcY,
                                                                    outNdcX, outNdcY);
    RecordKatanaAsymHookEvent(asym_probe::AsymHookId::RadialBlurCenter, applied, !applied);
    if (applied) {
        ctx.xmm0.f32[0] = (outNdcX + 1.0f) * 0.5f * scaleX;
        ctx.xmm6.f32[0] = (1.0f - outNdcY) * 0.5f * scaleY;
        LogOnce(loggedRadialBlurCenter,
                "Katana aligned RadialBlur center to each eye's asymmetric VR optical axis.");
    }
}

void FixHdrVRadialBlurCenter(SafetyHookContext& ctx) noexcept {
    if (!ready.load(std::memory_order_acquire) || !ctx.r13) {
        return;
    }
    // Main HDR pass (0x1CB2160) uploads vRadialBlurCenter from View r13 (+0x1988/+0x198C)
    // scaled by ViewRect (+0x1EA4/+0x1EA8) via xmm0 (U) and xmm10 (V).
    const auto* projection = reinterpret_cast<const std::byte*>(ctx.r13 + 0xc0);
    const float inNdcX = ReadAt<float>(ctx.r13 + 0x1988);
    const float inNdcY = ReadAt<float>(ctx.r13 + 0x198c);
    const float scaleX = ReadAt<float>(ctx.r13 + 0x1ea4);
    const float scaleY = ReadAt<float>(ctx.r13 + 0x1ea8);
    float outNdcX = 0.0f;
    float outNdcY = 0.0f;
    const bool applied = ComputeKatanaAsymmetricRadialBlurCenterNdc({projection, 64}, inNdcX, inNdcY,
                                                                    outNdcX, outNdcY);
    RecordKatanaAsymHookEvent(asym_probe::AsymHookId::RadialBlurCenter, applied, !applied);
    if (applied) {
        ctx.xmm0.f32[0] = (outNdcX + 1.0f) * 0.5f * scaleX;
        ctx.xmm10.f32[0] = (1.0f - outNdcY) * 0.5f * scaleY;
        LogOnce(loggedRadialBlurCenter,
                "Katana aligned RadialBlur center to each eye's asymmetric VR optical axis.");
    }
}

// ---------------------------------------------------------------------------
// Category 8: plLensFlare (LensFlare2) binocular halo & starburst parity
// ---------------------------------------------------------------------------

void SuppressStereoLensFlareGhosts(SafetyHookContext& ctx) noexcept {
    // 0x28948C1 (plLensFlare::vt[2]): DrawStarBurst* (0x20/0x100) has already been
    // OR'd into [rcx+0x100], and r9d == GhostSpriteNum gates ScatterLensGhostFromFunc*
    // (0x40/0x200) and ScatterLensGhostFromImage* (0x80/0x400), which place ghosts and
    // circular lens halos across hardcoded screen center (0, 0) instead of each eye's
    // asymmetric optical axis (-P._31, -P._32), causing 16-32 deg binocular double rings.
    const auto& work = recording;
    if (!ready.load(std::memory_order_acquire)) {
        return;
    }
    if (!ActiveStereoEyeProjection(work)) {
        return;
    }
    const bool hadGhosts = (ctx.r9 & 0xffffffffu) != 0u;
    if (hadGhosts) {
        ctx.r9 = 0;
        LogOnce(loggedLensFlareGhosts,
                "Katana suppressed screen-center LensFlare2 ghosts/halos for stereo VR while keeping sun-centered starburst.");
    }
    RecordKatanaAsymHookEvent(asym_probe::AsymHookId::LensFlare2, hadGhosts, !hadGhosts);
}

void FixStereoLensFlareCb(SafetyHookContext& ctx) noexcept {
    // 0x2893D53 (plLensFlare::UpdateCB): rcx = cbFlare2, xmm4.f32[0] = FlareScreenWhAspect
    // (about to write [rcx+0x20] = aspect and [rcx+0x24] = 1/aspect), and [rcx+0x30..0x3C]
    // holds LensHaloInfo0 (just written at 0x2893CD8..0x2893CF0).
    // Update FlareScreenWhAspect to the active VR eye's exact angular aspect ratio so
    // DrawStarBurstPS diffraction rays stay circular on portrait VR eyes, and zero
    // LensHaloInfo0 as belt-and-suspenders protection against screen-center halo rings.
    const auto& work = recording;
    if (!ready.load(std::memory_order_acquire) || !ctx.rcx) {
        return;
    }
    const auto* projection = ActiveStereoEyeProjection(work);
    if (!projection) {
        return;
    }
    bool applied = false;
    float eyeAspect = 0.0f;
    if (ComputeKatanaStereoLensFlareAspect({projection, 64}, eyeAspect)) {
        ctx.xmm4.f32[0] = eyeAspect;
        applied = true;
    }
    std::array<float, 4> haloInfo{};
    std::memcpy(haloInfo.data(), reinterpret_cast<const void*>(ctx.rcx + 0x30), sizeof(haloInfo));
    if (NeutralizeKatanaStereoLensHalo({projection, 64}, haloInfo)) {
        std::memcpy(reinterpret_cast<void*>(ctx.rcx + 0x30), haloInfo.data(), sizeof(haloInfo));
        applied = true;
    }
    RecordKatanaAsymHookEvent(asym_probe::AsymHookId::LensFlare2, applied, !applied);
    if (applied) {
        LogOnce(loggedLensFlareCb,
                "Katana updated LensFlare2 cbFlare2 eye aspect and neutralized stereo LensHaloInfo0.");
    }
}

// ---------------------------------------------------------------------------
// Category 9: All-scenes 3D mist/cloud/smoke/fire billboard stabilization
// - World Map (ContinentMap / ContinentMapStrategy): full gameplay camera lock.
// - All other 3D scenes (battlefields like Red Cliffs, inns, cutscenes):
//   upright cylindrical Plan-A billboarding (matching #328 overhead UI: 0 deg
//   roll, strictly upright 0 deg pitch, smooth 1:1 cyclopean horizontal yaw)
//   while preserving each eye's true stereo ViewProj.
// ---------------------------------------------------------------------------

bool ResolveStereoStabilizedBillboard(std::uintptr_t camViewAddress,
                                      std::uintptr_t viewMatrixAddress,
                                      std::array<std::byte, 48>& outStabilizedEyeAtUp,
                                      std::array<std::byte, 64>& outFixedView,
                                      std::array<std::byte, 64>& outFixedInvView) noexcept {
    if (!ready.load(std::memory_order_acquire) ||
        camViewAddress < 0x10000u || viewMatrixAddress < 0x10000u) {
        return false;
    }
    const std::span<const std::byte, 64> viewMatrix{
        reinterpret_cast<const std::byte*>(viewMatrixAddress), 64};
    std::array<std::byte, 48> gpEyeAtUp{};
    std::array<float, 3> headForward{};
    if (!TryGetKatanaBillboardCameraBasis(camViewAddress, viewMatrix, gpEyeAtUp, headForward)) {
        return false;
    }
    const bool fullLock = IsKatanaContinentMapActive();
    return BuildKatanaStabilizedBillboardViewPair(
        gpEyeAtUp, headForward, fullLock, outFixedView, outFixedInvView, outStabilizedEyeAtUp);
}

void LockWorldMapOldEffectCpuBillboard(SafetyHookContext& ctx) noexcept {
    // 0x2465546 (OldEffect_CPU_FrameSetup): immediately after Mat4_InvertRigid
    // (0xD89A40) wrote invView into [rbx+0x60..0x9F] from [r14+0x70] and right
    // before PackBillboard (0x246B8C0) packs CPU billboard axes from [rbx+0x60].
    // Leave r14 and [rbx+0xF0] untouched so OldEffect::SetCamera still builds
    // true per-eye stereo ViewProj (+0x100) and ViewProj2 (+0x1B0).
    if (ctx.rbx < 0x10000u || ctx.r14 < 0x10000u) {
        return;
    }
    std::array<std::byte, 48> stabEyeAtUp{};
    std::array<std::byte, 64> fixedView{};
    std::array<std::byte, 64> fixedInvView{};
    if (!ResolveStereoStabilizedBillboard(ctx.r14 - 0x10u, ctx.r14 + 0x70u,
                                          stabEyeAtUp, fixedView, fixedInvView)) {
        return;
    }
    std::memcpy(reinterpret_cast<void*>(ctx.rbx + 0x60), fixedInvView.data(), fixedInvView.size());
    stereo_perf::wmMistLocked.Add();
    LogOnce(loggedWorldMapOldEffectCpuLock,
            "Katana stabilized 3D OldEffect CPU mist/cloud billboard orientation (World Map full lock; battle upright yaw-only Plan-A).");
}

void LockWorldMapOldEffectGpuBillboard(SafetyHookContext& ctx) noexcept {
    // 0x246A88B (OldEffect::SetCamera epilogue): [rbx+0x100] (viewProj) and
    // xmm0..xmm3 (viewProj2, about to store to [rbx+0x1B0..0x1EF]) are ALREADY
    // computed from each eye's true stereo view & asymmetric projection, while
    // rdi still points to the original CameraFields* ([rdi+0x70] == View+0x80).
    // Overwriting [rbx+0x80..0xBF] with fixedView locks all 20 GPU CS matLookAt
    // & camera-axis uploads (0x2422878..0x2424A4B) to the stabilized frame.
    if (ctx.rbx < 0x10000u || ctx.rdi < 0x10000u) {
        return;
    }
    std::array<std::byte, 48> stabEyeAtUp{};
    std::array<std::byte, 64> fixedView{};
    std::array<std::byte, 64> fixedInvView{};
    if (!ResolveStereoStabilizedBillboard(ctx.rdi - 0x10u, ctx.rdi + 0x70u,
                                          stabEyeAtUp, fixedView, fixedInvView)) {
        return;
    }
    std::memcpy(reinterpret_cast<void*>(ctx.rbx + 0x80), fixedView.data(), fixedView.size());
    stereo_perf::wmMistLocked.Add();
    LogOnce(loggedWorldMapOldEffectGpuLock,
            "Katana stabilized 3D OldEffect GPU CS mist/cloud matLookAt orientation (World Map full lock; battle upright yaw-only Plan-A).");
}

void LockWorldMapKatanaBillboardFull(SafetyHookContext& ctx) noexcept {
    // 0x22703BD (Katana Billboard full-facing mesh handler 0x2270330): rdi points
    // to &cam->view (CameraFields+0x70) right before 0xD89A40 and 0x3BE230.
    if (ctx.rdi < 0x10000u) {
        return;
    }
    std::array<std::byte, 48> stabEyeAtUp{};
    std::array<std::byte, 64> fixedView{};
    std::array<std::byte, 64> fixedInvView{};
    if (!ResolveStereoStabilizedBillboard(ctx.rdi - 0x80u, ctx.rdi,
                                          stabEyeAtUp, fixedView, fixedInvView)) {
        return;
    }
    thread_local alignas(16) std::array<std::byte, 64> tlFixedView{};
    tlFixedView = fixedView;
    ctx.rdi = reinterpret_cast<std::uintptr_t>(tlFixedView.data());
    stereo_perf::wmMistLocked.Add();
    LogOnce(loggedWorldMapKatanaBillboardLock,
            "Katana stabilized 3D Katana Billboard mesh orientation (World Map full lock; battle upright yaw-only Plan-A).");
}

void LockWorldMapKatanaBillboardLookAt(SafetyHookContext& ctx) noexcept {
    // 0x22706A1 (Katana Billboard LookAt mesh handler 0x22705B0): rcx = &cam->eye
    // (CameraFields), rax = &cam->at (CameraFields+0x10).
    if (ctx.rcx < 0x10000u || ctx.rax != ctx.rcx + 0x10u) {
        return;
    }
    std::array<std::byte, 48> stabEyeAtUp{};
    std::array<std::byte, 64> fixedView{};
    std::array<std::byte, 64> fixedInvView{};
    if (!ResolveStereoStabilizedBillboard(ctx.rcx - 0x10u, ctx.rcx + 0x70u,
                                          stabEyeAtUp, fixedView, fixedInvView)) {
        return;
    }
    thread_local alignas(16) std::array<std::byte, 48> tlFixedEyeAtUp{};
    tlFixedEyeAtUp = stabEyeAtUp;
    ctx.rcx = reinterpret_cast<std::uintptr_t>(tlFixedEyeAtUp.data());
    ctx.rax = reinterpret_cast<std::uintptr_t>(tlFixedEyeAtUp.data() + 16);
    stereo_perf::wmMistLocked.Add();
    LogOnce(loggedWorldMapKatanaBillboardLock,
            "Katana stabilized 3D Katana Billboard mesh orientation (World Map full lock; battle upright yaw-only Plan-A).");
}

void LockWorldMapKatanaBillboardYAxis(SafetyHookContext& ctx) noexcept {
    // 0x2270999 (Katana Billboard Y-Axis mesh handler 0x2270900): rbx = CameraFields*
    // (subsequently read ONLY at [rbx+0x00/+0x04/+0x08] for eye position).
    if (ctx.rbx < 0x10000u) {
        return;
    }
    std::array<std::byte, 48> stabEyeAtUp{};
    std::array<std::byte, 64> fixedView{};
    std::array<std::byte, 64> fixedInvView{};
    if (!ResolveStereoStabilizedBillboard(ctx.rbx - 0x10u, ctx.rbx + 0x70u,
                                          stabEyeAtUp, fixedView, fixedInvView)) {
        return;
    }
    thread_local alignas(16) std::array<std::byte, 48> tlFixedYAxisEye{};
    tlFixedYAxisEye = stabEyeAtUp;
    ctx.rbx = reinterpret_cast<std::uintptr_t>(tlFixedYAxisEye.data());
    stereo_perf::wmMistLocked.Add();
    LogOnce(loggedWorldMapKatanaBillboardLock,
            "Katana stabilized 3D Katana Billboard mesh orientation (World Map full lock; battle upright yaw-only Plan-A).");
}

// ---------------------------------------------------------------------------
// Build 21711288 byte signatures (40 audited sites)
// ---------------------------------------------------------------------------

constexpr std::uint8_t kSsaoRadiusScaleBytes[]{
    0x45, 0x0f, 0x45, 0xce, 0x44, 0x89, 0x75, 0x50, 0x45, 0x8b, 0xd3, 0x41, 0x83, 0xf9, 0x04, 0x0f,
};
constexpr std::uint8_t kSsao2RayParamBytes[]{
    0x48, 0x8b, 0x5c, 0x24, 0x60, 0x48, 0x8b, 0x74, 0x24, 0x68, 0x0f, 0x28, 0x74, 0x24, 0x40, 0x0f,
};
constexpr std::uint8_t kOldEffectProj1Bytes[]{
    0x0f, 0x10, 0x83, 0x80, 0x00, 0x00, 0x00, 0x48, 0x8d, 0x93, 0xc0, 0x00, 0x00, 0x00, 0x0f, 0x10,
};
constexpr std::uint8_t kOldEffectProj2Bytes[]{
    0xe8, 0x84, 0xd2, 0xc7, 0xfd, 0x48, 0x8b, 0x74, 0x24, 0x58, 0x0f, 0x28, 0x74, 0x24, 0x30, 0x0f,
};
constexpr std::uint8_t kOldEffectFrustumBytes[]{
    0x0f, 0x28, 0xc6, 0xf3, 0x0f, 0x59, 0xc6, 0xf3, 0x41, 0x0f, 0x58, 0xc1, 0xe8, 0x66, 0xf0, 0x9e,
};
constexpr std::uint8_t kFrustumWiden2391585Bytes[]{
    0xe8, 0xc6, 0xaa, 0xff, 0xff, 0x44, 0x0f, 0x28, 0x84, 0x24, 0xb0, 0x05, 0x00, 0x00, 0x33, 0xf6,
};
constexpr std::uint8_t kFrustumWiden23a5f63Bytes[]{
    0xe8, 0xe8, 0x60, 0xfe, 0xff, 0x44, 0x0f, 0x28, 0x84, 0x24, 0xb0, 0x05, 0x00, 0x00, 0x45, 0x33,
};
constexpr std::uint8_t kFrustumWiden23a9a53Bytes[]{
    0xe8, 0xf8, 0x25, 0xfe, 0xff, 0x4d, 0x8b, 0xce, 0x48, 0x8d, 0x55, 0x00, 0x41, 0xb8, 0x08, 0x00,
};
constexpr std::uint8_t kFrustumWiden23a9f7eBytes[]{
    0xe8, 0xcd, 0x20, 0xfe, 0xff, 0x45, 0x33, 0xf6, 0x0f, 0x57, 0xff, 0x45, 0x0f, 0x57, 0xc0, 0x45,
};
constexpr std::uint8_t kFrustumWiden23ad751Bytes[]{
    0xe8, 0xfa, 0xe8, 0xfd, 0xff, 0x48, 0x8b, 0x86, 0x38, 0x02, 0x00, 0x00, 0x45, 0x33, 0xe4, 0xf3,
};
constexpr std::uint8_t kFrustumWiden23ae36cBytes[]{
    0xe8, 0xdf, 0xdc, 0xfd, 0xff, 0x4c, 0x8d, 0xb6, 0xc0, 0x00, 0x00, 0x00, 0x32, 0xdb, 0x41, 0xc7,
};
constexpr std::uint8_t kFrustumWiden23aff0bBytes[]{
    0x0f, 0x2f, 0xd1, 0x44, 0x0f, 0x28, 0xa4, 0x24, 0xe0, 0x01, 0x00, 0x00, 0x44, 0x0f, 0x28, 0x9c,
};
constexpr std::uint8_t kHdrOutputInvViewBytes[]{
    0x41, 0xb9, 0x10, 0x00, 0x00, 0x00, 0x0f, 0x29, 0x45, 0x20, 0x4c, 0x8d, 0x45, 0x20, 0x0f, 0x29,
};
constexpr std::uint8_t kAtmosRampInvViewBytes[]{
    0x49, 0x8b, 0x57, 0x30, 0x8b, 0xc3, 0x0f, 0x29, 0x45, 0x87, 0x0f, 0x29, 0x4d, 0x97, 0x0f, 0x29,
};
constexpr std::uint8_t kVolFogAInvViewBytes[]{
    0xf3, 0x0f, 0x10, 0x67, 0x1c, 0x45, 0x0f, 0x57, 0xdb, 0x41, 0x0f, 0x2e, 0xe3, 0x44, 0x0f, 0x28,
};
constexpr std::uint8_t kVolFogBInvViewBytes[]{
    0xf3, 0x0f, 0x10, 0x67, 0x1c, 0x45, 0x0f, 0x57, 0xdb, 0x41, 0x0f, 0x2e, 0xe3, 0x44, 0x0f, 0x28,
};
constexpr std::uint8_t kHeightFogInvViewBytes[]{
    0x0f, 0x29, 0x87, 0xc0, 0x12, 0x00, 0x00, 0x0f, 0x29, 0x8f, 0xd0, 0x12, 0x00, 0x00, 0x0f, 0x29,
};
constexpr std::uint8_t kFog2InvViewBytes[]{
    0x0f, 0x29, 0x87, 0x70, 0x12, 0x00, 0x00, 0x0f, 0x29, 0x8f, 0x80, 0x12, 0x00, 0x00, 0x0f, 0x29,
};
constexpr std::uint8_t kVolScatterInvViewBytes[]{
    0x0f, 0x29, 0x87, 0x50, 0x12, 0x00, 0x00, 0x0f, 0x29, 0x8f, 0x60, 0x12, 0x00, 0x00, 0x0f, 0x29,
};
constexpr std::uint8_t kPostInvView1adc709Bytes[]{
    0x48, 0x8b, 0x7b, 0x30, 0x48, 0x8d, 0x54, 0x24, 0x30, 0x48, 0x8b, 0x8f, 0x20, 0x02, 0x00, 0x00,
};
constexpr std::uint8_t kPostInvView1ade173Bytes[]{
    0x0f, 0x29, 0x83, 0xc0, 0x12, 0x00, 0x00, 0x0f, 0x29, 0x8b, 0xd0, 0x12, 0x00, 0x00, 0x0f, 0x29,
};
constexpr std::uint8_t kPostInvView1adf7a2Bytes[]{
    0x0f, 0x29, 0x83, 0x10, 0x13, 0x00, 0x00, 0x0f, 0x29, 0x8b, 0x20, 0x13, 0x00, 0x00, 0x0f, 0x29,
};
constexpr std::uint8_t kPostInvView1ae0859Bytes[]{
    0x48, 0x8b, 0x8f, 0x60, 0x04, 0x00, 0x00, 0x48, 0x8d, 0x54, 0x24, 0x30, 0xe8, 0xb6, 0x22, 0x96,
};
constexpr std::uint8_t kPostInvView1ae9bdbBytes[]{
    0x0f, 0x29, 0x87, 0xb0, 0x12, 0x00, 0x00, 0x0f, 0x29, 0x8f, 0xc0, 0x12, 0x00, 0x00, 0x0f, 0x29,
};
constexpr std::uint8_t kApplySubInvView1de3d63Bytes[]{
    0x4c, 0x8b, 0x8d, 0x50, 0x0c, 0x00, 0x00, 0x4d, 0x85, 0xc9, 0x74, 0x44, 0x48, 0x8b, 0x85, 0x20,
};
constexpr std::uint8_t kClusterLightV2ABytes[]{
    0xe8, 0xd5, 0x50, 0xd6, 0xfd, 0x48, 0x8d, 0x8b, 0x80, 0x13, 0x00, 0x00, 0x0f, 0x29, 0x45, 0xd7,
};
constexpr std::uint8_t kClusterLightV2BBytes[]{
    0xe8, 0x14, 0x4c, 0xd6, 0xfd, 0x48, 0x8d, 0x8b, 0x80, 0x13, 0x00, 0x00, 0x0f, 0x29, 0x45, 0xd7,
};
constexpr std::uint8_t kStaticNature264ProjBytes[]{
    0x0f, 0x28, 0x45, 0xe0, 0x4c, 0x8b, 0xc7, 0x0f, 0x28, 0x4d, 0xf0, 0x48, 0x8b, 0xd6, 0x0f, 0x11,
};
constexpr std::uint8_t kComposite2RadialBlurBytes[]{
    0x49, 0x81, 0x7b, 0x18, 0xe0, 0x00, 0x00, 0x00, 0x44, 0x0f, 0x28, 0xbc, 0x24, 0x50, 0x01, 0x00,
};
constexpr std::uint8_t kComposite2VertLimbBytes[]{
    0xf3, 0x45, 0x0f, 0x5e, 0xcb, 0xf3, 0x44, 0x0f, 0x11, 0x8b, 0xa8, 0x01, 0x00, 0x00, 0x44, 0x0f,
};
constexpr std::uint8_t kLegacyRadialBlurBytes[]{
    0x66, 0x0f, 0x7f, 0x46, 0x10, 0x4d, 0x85, 0xe4, 0x74, 0x06, 0xf3, 0x45, 0x0f, 0x10, 0x04, 0x24,
};
constexpr std::uint8_t kApplyVRadialBlurBytes[]{
    0xf3, 0x0f, 0x11, 0x45, 0x3f, 0xf3, 0x0f, 0x11, 0x75, 0x43, 0xe8, 0xb7, 0xbb, 0x62, 0x00, 0x4c,
};
constexpr std::uint8_t kHdrVRadialBlurBytes[]{
    0xf3, 0x0f, 0x11, 0x44, 0x24, 0x68, 0xf3, 0x44, 0x0f, 0x11, 0x54, 0x24, 0x6c, 0xe8, 0xb5, 0x5f,
};
constexpr std::uint8_t kLensFlareGhostGateBytes[]{
    0x45, 0x85, 0xc9, 0x74, 0x2d, 0x83, 0x7b, 0x10, 0x00, 0x75, 0x0d, 0xb8, 0x40, 0x00, 0x00, 0x00,
};
constexpr std::uint8_t kLensFlareCbAspectBytes[]{
    0xf3, 0x0f, 0x11, 0x61, 0x20, 0xf3, 0x44, 0x0f, 0x11, 0x49, 0x28, 0xf3, 0x0f, 0x11, 0x79, 0x2c,
};
constexpr std::uint8_t kOldEffectCpuBillboardBytes[]{
    0x48, 0x8d, 0x4b, 0x50, 0xe8, 0x71, 0x63, 0x00, 0x00, 0x48, 0x8d, 0x8f, 0xc0, 0x00, 0x00, 0x00,
};
constexpr std::uint8_t kOldEffectGpuBillboardBytes[]{
    0x0f, 0x29, 0x83, 0xb0, 0x01, 0x00, 0x00, 0x0f, 0x29, 0x8b, 0xc0, 0x01, 0x00, 0x00, 0x0f, 0x29,
};
constexpr std::uint8_t kKatanaBillboardFullBytes[]{
    0x48, 0x8d, 0x4c, 0x24, 0x30, 0x48, 0x8b, 0xd7, 0xe8, 0x76, 0x96, 0xb1, 0xfe, 0xf3, 0x41, 0x0f,
};
constexpr std::uint8_t kKatanaBillboardLookAtBytes[]{
    0xf3, 0x0f, 0x10, 0x46, 0x04, 0x4c, 0x8d, 0x45, 0x97, 0xf3, 0x0f, 0x10, 0x4e, 0x14, 0x48, 0x8d,
};
constexpr std::uint8_t kKatanaBillboardYAxisBytes[]{
    0xf3, 0x41, 0x0f, 0x10, 0x76, 0x04, 0xf3, 0x41, 0x0f, 0x10, 0x7e, 0x14, 0x0f, 0x28, 0xce, 0xf3,
};

constexpr std::array kAsymmetricFxSites{
    Site{0x236ece7, kSsaoRadiusScaleBytes, &FixSsaoRadiusScale},
    Site{0x236f85d, kSsao2RayParamBytes, &FixSsao2RayParam},
    Site{0x246a744, kOldEffectProj1Bytes, &PreserveOldEffectProj1},
    Site{0x246a877, kOldEffectProj2Bytes, &PreserveOldEffectProj2},
    Site{0x24166f1, kOldEffectFrustumBytes, &WidenOldEffectFrustum},
    Site{0x2391585, kFrustumWiden2391585Bytes, &WidenFrustumCornerTwin<CamReg::Rdi, false>},
    Site{0x23a5f63, kFrustumWiden23a5f63Bytes, &WidenFrustumCornerTwin<CamReg::Rdi, false>},
    Site{0x23a9a53, kFrustumWiden23a9a53Bytes, &WidenFrustumCornerTwin<CamReg::Rsi, false>},
    Site{0x23a9f7e, kFrustumWiden23a9f7eBytes, &WidenFrustumCornerTwin<CamReg::Rdi, false>},
    Site{0x23ad751, kFrustumWiden23ad751Bytes, &WidenFrustumCornerTwin<CamReg::Rbx, true>},
    Site{0x23ae36c, kFrustumWiden23ae36cBytes, &WidenFrustumCornerTwin<CamReg::Rbx, false>},
    Site{0x23aff0b, kFrustumWiden23aff0bBytes, &WidenFrustumClampRegs},
    Site{0x1cb2876, kHdrOutputInvViewBytes, &ShearHdrOutputInvView},
    Site{0x1e8c9f7, kAtmosRampInvViewBytes, &ShearAtmosRampInvView},
    Site{0x2661b5e, kVolFogAInvViewBytes, &ShearCameraFieldsRsiInvView<asym_probe::AsymHookId::VolFogInvView>},
    Site{0x2662143, kVolFogBInvViewBytes, &ShearCameraFieldsRsiInvView<asym_probe::AsymHookId::VolFogInvView>},
    Site{0x236b2a0, kHeightFogInvViewBytes, &ShearCameraFieldsRsiInvView<asym_probe::AsymHookId::HeightFogInvView>},
    Site{0x236c3aa, kFog2InvViewBytes, &ShearCameraFieldsRsiInvView<asym_probe::AsymHookId::HeightFogInvView>},
    Site{0x238327d, kVolScatterInvViewBytes, &ShearCameraFieldsRsiInvView<asym_probe::AsymHookId::VolScatterInvView>},
    Site{0x1adc709, kPostInvView1adc709Bytes, &ShearPostInvView1adc},
    Site{0x1ade173, kPostInvView1ade173Bytes, &ShearPostInvViewR14},
    Site{0x1adf7a2, kPostInvView1adf7a2Bytes, &ShearPostInvViewR14},
    Site{0x1ae0859, kPostInvView1ae0859Bytes, &ShearPostInvView1ae0},
    Site{0x1ae9bdb, kPostInvView1ae9bdbBytes, &ShearPostInvView1ae9},
    Site{0x1de3d63, kApplySubInvView1de3d63Bytes, &ShearApplySubInvView},
    Site{0x2382a26, kClusterLightV2ABytes, &FixClusterLightV2Frustum},
    Site{0x2382ee7, kClusterLightV2BBytes, &FixClusterLightV2Frustum},
    Site{0x264db68, kStaticNature264ProjBytes, &PreserveStaticNature264Proj},
    Site{0x28a675a, kComposite2RadialBlurBytes, &FixComposite2RadialBlurCenter},
    Site{0x28a6b4e, kComposite2VertLimbBytes, &FixComposite2VerticalLimbDarkenning},
    Site{0x289f864, kLegacyRadialBlurBytes, &FixLegacyRadialBlurCenter},
    Site{0x1e8c62a, kApplyVRadialBlurBytes, &FixApplyVRadialBlurCenter},
    Site{0x1cb2229, kHdrVRadialBlurBytes, &FixHdrVRadialBlurCenter},
    Site{0x28948c1, kLensFlareGhostGateBytes, &SuppressStereoLensFlareGhosts},
    Site{0x2893d53, kLensFlareCbAspectBytes, &FixStereoLensFlareCb},
    Site{0x2465546, kOldEffectCpuBillboardBytes, &LockWorldMapOldEffectCpuBillboard},
    Site{0x246a88b, kOldEffectGpuBillboardBytes, &LockWorldMapOldEffectGpuBillboard},
    Site{0x22703bd, kKatanaBillboardFullBytes, &LockWorldMapKatanaBillboardFull},
    Site{0x22706a1, kKatanaBillboardLookAtBytes, &LockWorldMapKatanaBillboardLookAt},
    Site{0x2270999, kKatanaBillboardYAxisBytes, &LockWorldMapKatanaBillboardYAxis},
};

}  // namespace

std::span<const Site> GetKatanaStereoAsymmetricFxSites() noexcept {
    return kAsymmetricFxSites;
}

}  // namespace dwvr::stock_stereo_detail
