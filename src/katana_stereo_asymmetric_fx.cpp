#include "katana_stereo_state.hpp"

#include "katana_stereo_sky_math.hpp"
#include "log.hpp"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace dwvr::stock_stereo_detail {
namespace {

std::atomic<bool> loggedSsaoRadius{};
std::atomic<bool> loggedSsao2Ray{};
std::atomic<bool> loggedOldEffectProj{};
std::atomic<bool> loggedCsmProjRestore{};
std::atomic<bool> loggedCsmTanWiden{};
std::atomic<bool> loggedFrustumTwins{};
std::atomic<bool> loggedInvViewShear{};
std::atomic<bool> loggedClusterLightV2{};
std::atomic<bool> loggedStaticNature264{};
std::atomic<bool> loggedMotionBlurHistory{};
std::atomic<bool> loggedRadialBlurCenter{};

SRWLOCK motionBlurLock = SRWLOCK_INIT;
KatanaSunProjBank motionBlurBank;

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

// ---------------------------------------------------------------------------
// Category 3: CSM / ShadowReg BuildProjection restores, tanf & frustum widen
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

template <std::ptrdiff_t DstProjOffset, CamReg SrcReg>
void RestoreShadowProjLens(SafetyHookContext& ctx) noexcept {
    if (!ready.load(std::memory_order_acquire) || !ctx.rbp) {
        return;
    }
    const auto srcCam = SelectCamReg(ctx, SrcReg);
    if (!srcCam) {
        return;
    }
    const bool applied = ApplyKatanaAsymmetricFrustumLens(
        {reinterpret_cast<std::byte*>(ctx.rbp + DstProjOffset), 64},
        {reinterpret_cast<const std::byte*>(srcCam + 0xc0), 64});
    RecordKatanaAsymHookEvent(asym_probe::AsymHookId::CsmProjRestore, applied, !applied);
    if (applied) {
        LogOnce(loggedCsmProjRestore,
                "Katana preserved asymmetric VR frustum offsets across shadow cascade camera copies.");
    }
}

template <std::ptrdiff_t ProjOffset, std::ptrdiff_t AspectOffset>
void WidenShadowCasterTanY(SafetyHookContext& ctx) noexcept {
    if (!ready.load(std::memory_order_acquire) || !ctx.rbp) {
        return;
    }
    const float aspect = ReadAt<float>(ctx.rbp + AspectOffset);
    float widened = 0.0f;
    const bool applied = ComputeKatanaAsymmetricWidenTanY(
        {reinterpret_cast<const std::byte*>(ctx.rbp + ProjOffset), 64},
        aspect, ctx.xmm0.f32[0], widened);
    RecordKatanaAsymHookEvent(asym_probe::AsymHookId::CsmTanWiden, applied, !applied);
    if (applied) {
        ctx.xmm0.f32[0] = widened;
        LogOnce(loggedCsmTanWiden,
                "Katana widened shadow-caster culling tangents for asymmetric VR eye lenses.");
    }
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
    if (!ready.load(std::memory_order_acquire) || !ctx.rsi || !ctx.rsp) {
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
// Category 7: MotionBlur per-eye history & RadialBlur asymmetric optical center
// ---------------------------------------------------------------------------

const std::byte* ActiveStereoEyeProjection(const Recording& work) noexcept {
    if (!work.pair) {
        return nullptr;
    }
    const std::size_t eye = work.slot == kKatanaStereoRightSlot ? 1u : 0u;
    const auto* view = work.pair->views[eye];
    return view ? view + 0xc0 : nullptr;
}

void IsolateMotionBlurHistory(SafetyHookContext& ctx) noexcept {
    const auto& work = recording;
    if (!ready.load(std::memory_order_acquire) || !work.pair || !ctx.rsi || !ctx.rbp) {
        return;
    }
    const auto frameOwner = ReadAt<std::uintptr_t>(ctx.rbp - 0x79);
    const auto incomingVpAddr = ReadAt<std::uintptr_t>(ctx.rbp + 0x67);
    if (!frameOwner || !incomingVpAddr) {
        return;
    }
    const auto currentFrame = ReadAt<std::uint32_t>(frameOwner + 0x1cd0);
    const std::size_t eye = work.slot == kKatanaStereoRightSlot ? 1u : 0u;

    auto liveLastFrame = ReadAt<std::uint32_t>(ctx.rsi + 0x14);
    std::array<std::byte, 64> livePrevVp{};
    std::array<std::byte, 64> liveCurVp{};
    std::array<std::byte, 64> incomingVp{};
    std::memcpy(livePrevVp.data(), reinterpret_cast<const void*>(ctx.rsi + 0x20), livePrevVp.size());
    std::memcpy(liveCurVp.data(), reinterpret_cast<const void*>(ctx.rsi + 0x60), liveCurVp.size());
    std::memcpy(incomingVp.data(), reinterpret_cast<const void*>(incomingVpAddr), incomingVp.size());

    AcquireSRWLockExclusive(&motionBlurLock);
    const bool switched =
        motionBlurBank.SwitchEye(ctx.rsi, eye, currentFrame, incomingVp, liveLastFrame, livePrevVp, liveCurVp);
    ReleaseSRWLockExclusive(&motionBlurLock);
    RecordKatanaAsymHookEvent(asym_probe::AsymHookId::MotionBlurHistory, switched, !switched);
    if (!switched) {
        return;
    }
    std::memcpy(reinterpret_cast<void*>(ctx.rsi + 0x14), &liveLastFrame, sizeof(liveLastFrame));
    std::memcpy(reinterpret_cast<void*>(ctx.rsi + 0x20), livePrevVp.data(), livePrevVp.size());
    std::memcpy(reinterpret_cast<void*>(ctx.rsi + 0x60), liveCurVp.data(), liveCurVp.size());
    LogOnce(loggedMotionBlurHistory,
            "Katana isolated per-eye temporal ViewProjection history for plMotionBlur.");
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
    // 0x28A633D..0x28A6359 writes (RadialBlurCenter.x, -RadialBlurCenter.y) into cbComposite2[+0x80/+0x84].
    const float inNdcX = ReadAt<float>(ctx.rbx + 0x80);
    const float inNdcY = -ReadAt<float>(ctx.rbx + 0x84);
    float outNdcX = 0.0f;
    float outNdcY = 0.0f;
    const bool applied = ComputeKatanaAsymmetricRadialBlurCenterNdc({projection, 64}, inNdcX, inNdcY,
                                                                    outNdcX, outNdcY);
    RecordKatanaAsymHookEvent(asym_probe::AsymHookId::RadialBlurCenter, applied, !applied);
    if (applied) {
        const float negOutNdcY = -outNdcY;
        std::memcpy(reinterpret_cast<void*>(ctx.rbx + 0x80), &outNdcX, sizeof(outNdcX));
        std::memcpy(reinterpret_cast<void*>(ctx.rbx + 0x84), &negOutNdcY, sizeof(negOutNdcY));
        LogOnce(loggedRadialBlurCenter,
                "Katana aligned RadialBlur center to each eye's asymmetric VR optical axis.");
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
    const auto& work = recording;
    if (!ready.load(std::memory_order_acquire) || !ctx.r13) {
        return;
    }
    const auto* projection = ActiveStereoEyeProjection(work);
    if (!projection) {
        return;
    }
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

// ---------------------------------------------------------------------------
// Build 21711288 byte signatures (44 audited sites)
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
constexpr std::uint8_t kCsm1ProjBytes[]{
    0x0f, 0x28, 0x45, 0x30, 0x48, 0x8d, 0x55, 0x70, 0x0f, 0x28, 0x4d, 0x40, 0x0f, 0x28, 0x55, 0x50,
};
constexpr std::uint8_t kCsm2aProjBytes[]{
    0x0f, 0x28, 0x45, 0x50, 0x48, 0x8d, 0x95, 0x90, 0x00, 0x00, 0x00, 0x0f, 0x28, 0x4d, 0x60, 0x0f,
};
constexpr std::uint8_t kCsm2bProjBytes[]{
    0x0f, 0x28, 0x45, 0x50, 0x48, 0x8d, 0x95, 0x90, 0x00, 0x00, 0x00, 0x0f, 0x28, 0x4d, 0x60, 0x0f,
};
constexpr std::uint8_t kCsm2cProjBytes[]{
    0x0f, 0x28, 0x45, 0x30, 0x48, 0x8d, 0x55, 0x70, 0x0f, 0x28, 0x4d, 0x40, 0x0f, 0x28, 0x55, 0x50,
};
constexpr std::uint8_t kCsm2dProjBytes[]{
    0x0f, 0x28, 0x45, 0x50, 0x48, 0x8d, 0x95, 0x90, 0x00, 0x00, 0x00, 0x0f, 0x28, 0x4d, 0x60, 0x0f,
};
constexpr std::uint8_t kCsm3ProjBytes[]{
    0x0f, 0x28, 0x45, 0x50, 0x48, 0x8d, 0x95, 0x90, 0x00, 0x00, 0x00, 0x0f, 0x28, 0x4d, 0x60, 0x0f,
};
constexpr std::uint8_t kShadowRegBProjBytes[]{
    0x0f, 0x28, 0x45, 0xb0, 0x48, 0x8d, 0x55, 0xf0, 0x0f, 0x28, 0x4d, 0xc0, 0x0f, 0x28, 0x55, 0xd0,
};
constexpr std::uint8_t kCsm1TanWidenBytes[]{
    0x48, 0x8b, 0x36, 0x48, 0x8d, 0x44, 0x24, 0x70, 0xf3, 0x0f, 0x10, 0x15, 0xbf, 0x62, 0x6f, 0x01,
};
constexpr std::uint8_t kCsm2aTanWidenBytes[]{
    0x8b, 0x86, 0x10, 0x0e, 0x00, 0x00, 0x0f, 0x28, 0xe8, 0xf3, 0x0f, 0x10, 0xb5, 0x1c, 0x01, 0x00,
};
constexpr std::uint8_t kCsm2bTanWidenBytes[]{
    0x8b, 0x86, 0x10, 0x0e, 0x00, 0x00, 0x0f, 0x28, 0xe8, 0xf3, 0x0f, 0x10, 0xb5, 0x1c, 0x01, 0x00,
};
constexpr std::uint8_t kCsm2cTanWidenBytes[]{
    0x8b, 0x86, 0x10, 0x0e, 0x00, 0x00, 0x0f, 0x28, 0xd0, 0xf3, 0x0f, 0x10, 0x9d, 0xfc, 0x00, 0x00,
};
constexpr std::uint8_t kCsm2dTanWidenBytes[]{
    0x8b, 0x86, 0x10, 0x0e, 0x00, 0x00, 0x0f, 0x28, 0xd0, 0xf3, 0x0f, 0x10, 0x9d, 0x1c, 0x01, 0x00,
};
constexpr std::uint8_t kCsm3TanWidenBytes[]{
    0x8b, 0x86, 0x10, 0x0e, 0x00, 0x00, 0x0f, 0x28, 0xd0, 0xf3, 0x0f, 0x10, 0x9d, 0x1c, 0x01, 0x00,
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
constexpr std::uint8_t kMotionBlurHistoryBytes[]{
    0x48, 0x8b, 0x45, 0x87, 0x8b, 0x80, 0xd0, 0x1c, 0x00, 0x00, 0x39, 0x46, 0x14, 0x74, 0x26, 0x0f,
};
constexpr std::uint8_t kComposite2RadialBlurBytes[]{
    0xf3, 0x0f, 0x11, 0x8b, 0x88, 0x00, 0x00, 0x00, 0xf3, 0x0f, 0x11, 0x93, 0x8c, 0x00, 0x00, 0x00,
};
constexpr std::uint8_t kLegacyRadialBlurBytes[]{
    0x66, 0x0f, 0x7f, 0x46, 0x10, 0x4d, 0x85, 0xe4, 0x74, 0x06, 0xf3, 0x45, 0x0f, 0x10, 0x04, 0x24,
};
constexpr std::uint8_t kApplyVRadialBlurBytes[]{
    0xf3, 0x0f, 0x11, 0x45, 0x3f, 0xf3, 0x0f, 0x11, 0x75, 0x43, 0xe8, 0xb7, 0xbb, 0x62, 0x00, 0x4c,
};

constexpr std::array kAsymmetricFxSites{
    Site{0x236ece7, kSsaoRadiusScaleBytes, &FixSsaoRadiusScale},
    Site{0x236f85d, kSsao2RayParamBytes, &FixSsao2RayParam},
    Site{0x246a744, kOldEffectProj1Bytes, &PreserveOldEffectProj1},
    Site{0x246a877, kOldEffectProj2Bytes, &PreserveOldEffectProj2},
    Site{0x1ebb8e1, kCsm1ProjBytes, &RestoreShadowProjLens<0x70, CamReg::Rdi>},
    Site{0x1f09f81, kCsm2aProjBytes, &RestoreShadowProjLens<0x90, CamReg::Rsi>},
    Site{0x1f0a4dd, kCsm2bProjBytes, &RestoreShadowProjLens<0x90, CamReg::Rsi>},
    Site{0x1f0aa40, kCsm2cProjBytes, &RestoreShadowProjLens<0x70, CamReg::Rsi>},
    Site{0x1f0b21f, kCsm2dProjBytes, &RestoreShadowProjLens<0x90, CamReg::Rsi>},
    Site{0x1f2686f, kCsm3ProjBytes, &RestoreShadowProjLens<0x90, CamReg::Rsi>},
    Site{0x1efecda, kShadowRegBProjBytes, &RestoreShadowProjLens<-0x10, CamReg::Rdi>},
    Site{0x1ebb939, kCsm1TanWidenBytes, &WidenShadowCasterTanY<0x70, 0xfc>},
    Site{0x1f09fef, kCsm2aTanWidenBytes, &WidenShadowCasterTanY<0x90, 0x11c>},
    Site{0x1f0a54b, kCsm2bTanWidenBytes, &WidenShadowCasterTanY<0x90, 0x11c>},
    Site{0x1f0aa98, kCsm2cTanWidenBytes, &WidenShadowCasterTanY<0x70, 0xfc>},
    Site{0x1f0b27c, kCsm2dTanWidenBytes, &WidenShadowCasterTanY<0x90, 0x11c>},
    Site{0x1f268cc, kCsm3TanWidenBytes, &WidenShadowCasterTanY<0x90, 0x11c>},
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
    Site{0x289bdaa, kMotionBlurHistoryBytes, &IsolateMotionBlurHistory},
    Site{0x28a6361, kComposite2RadialBlurBytes, &FixComposite2RadialBlurCenter},
    Site{0x289f864, kLegacyRadialBlurBytes, &FixLegacyRadialBlurCenter},
    Site{0x1e8c62a, kApplyVRadialBlurBytes, &FixApplyVRadialBlurCenter},
};

}  // namespace

std::span<const Site> GetKatanaStereoAsymmetricFxSites() noexcept {
    return kAsymmetricFxSites;
}

}  // namespace dwvr::stock_stereo_detail
