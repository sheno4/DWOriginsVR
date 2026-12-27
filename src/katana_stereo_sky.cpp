#include "katana_stereo_state.hpp"

#include "katana_stereo.hpp"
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

void SupplyRightSkyLight(std::uintptr_t package, std::uintptr_t& lightRegister, bool skyConsumer = true) noexcept {
    const auto& work = recording;
    if (!work.pair || work.slot != kKatanaStereoRightSlot || work.colorEyes != 1 ||
        reinterpret_cast<const void*>(package) != work.scene.package ||
        (!skyConsumer && HasSkyLight(reinterpret_cast<const void*>(lightRegister)))) {
        return;
    }
    const auto* sun = Read<const void*>(work.pair->views[0], kSkyLight);
    if (HasSkyLight(sun) && sun != reinterpret_cast<const void*>(lightRegister)) {
        // These consumers read the world light's direction and radiance. The
        // right view, render context and writable texture bindings stay intact.
        lightRegister = reinterpret_cast<std::uintptr_t>(sun);
        if (FirstReport(Stage::SharedSkyLight)) {
            Log("Katana supplied the same-frame directional light to a right-eye sky or exposure pass.");
        }
    }
}

void ResolveRightSkyUpdate(SafetyHookContext& ctx) noexcept {
    if (ctx.rsi == kKatanaStereoRightSlot && reinterpret_cast<const void*>(ctx.r15) == recording.context) {
        SupplyRightSkyLight(ctx.r13, ctx.rax);
    }
}

void ResolveRightSkyDraw(SafetyHookContext& ctx) noexcept {
    if (ctx.rdi == kKatanaStereoRightSlot && reinterpret_cast<const void*>(ctx.r15) == recording.context) {
        SupplyRightSkyLight(ctx.rsi, ctx.rcx);
    }
}

void ResolveRightSkyAmbient(SafetyHookContext& ctx) noexcept {
    auto& work = recording;
    if (!work.pair || !ctx.rbp || !ctx.rsp ||
        reinterpret_cast<const void*>(ctx.rdi) != work.scene.package) {
        return;
    }
    const auto* outTex = ReadAt<const void*>(ctx.rsp + 0x78);
    if (work.slot == 0u && work.colorEyes == 0u &&
        reinterpret_cast<const void*>(ctx.rax) == work.pair->views[0]) {
        // SkyAmbient (#8, 0x1EE10B0) renders view-independent hemisphere ambient
        // lighting into a single shared target texture ([rsp+0x78]). Record it
        // once all four native pre-draw null checks (0x1EE11C2..0x1EE11DD) pass.
        if (outTex && ctx.r14 != 0u && ReadAt<const void*>(ctx.rbp + 0x150) != nullptr &&
            ReadAt<const void*>(ctx.rbp + 0x1be8) != nullptr &&
            ReadAt<const void*>(ctx.rbp + 0x1bf8) != nullptr) {
            work.leftSkyAmbientTexture = outTex;
        }
        return;
    }
    if (work.slot == kKatanaStereoRightSlot && work.colorEyes == 1u &&
        reinterpret_cast<const void*>(ctx.rax) == work.pair->views[1]) {
        if (outTex && work.leftSkyAmbientTexture == outTex) {
            // Both eyes write the exact same shared SkyAmbient texture from the
            // same world sun/sky parameters. Zero r14 to take Katana's native
            // je 0x1EE1C98 clean exit before pushing any RT or drawing.
            ctx.r14 = 0u;
            stereo_perf::skyAmbientShared.Add();
            static std::atomic<bool> loggedSharedSkyAmbient{};
            if (!loggedSharedSkyAmbient.exchange(true, std::memory_order_acq_rel)) {
                Log("Katana shared left-eye SkyAmbient precomputation texture with the native right eye.");
            }
            return;
        }
        // Fallback if left skipped or a scene supplies distinct per-eye targets.
        // At the join R14 already contains the light record's +8 payload.
        std::uintptr_t light{};
        SupplyRightSkyLight(ctx.rdi, light);
        if (light) ctx.r14 = ReadAt<std::uintptr_t>(light + 8);
    }
}

void ResolveRightLightingInput(SafetyHookContext& ctx) noexcept {
    if (static_cast<std::uint32_t>(ctx.rdx) != kKatanaStereoRightSlot || !recording.pair) {
        return;
    }
    // These sky/sun callers consume the primary sun even if both slots have
    // non-null records. Other lighting queries keep their own valid record.
    // 0x1fd2779 is Apply's sun clip-Z visibility check (call at 0x1fd2774).
    const auto caller = ReadAt<const std::byte*>(ctx.rsp);
    const bool sky = caller == gameImage + 0x1ee1f16 || caller == gameImage + 0x1edbff2 ||
                     caller == gameImage + 0x1edc3e5 || caller == gameImage + 0x1fd2779;
    // RAX is still the view at 1EF72FA. Only the next load consumes it.
    if (ctx.rax && reinterpret_cast<const void*>(ctx.rax) == recording.pair->views[1]) {
        const auto current = ReadAt<std::uintptr_t>(ctx.rax + kSkyLight);
        auto light = current;
        SupplyRightSkyLight(ctx.rcx, light, sky);
        if (light != current) ctx.rax = reinterpret_cast<std::uintptr_t>(recording.pair->views[0]);
    }
}

void RedirectRightApplySunLightList(std::uintptr_t& viewReg) noexcept {
    const auto& work = recording;
    if (!work.pair || work.slot != kKatanaStereoRightSlot || !work.pair->views[0] ||
        reinterpret_cast<const void*>(viewReg) != work.pair->views[1]) {
        return;
    }
    // Apply's three inlined light-list scans (+0x3A9C/+0x3A98/+0x3A90) read
    // the view's light list to compute vLightShaftLightPos, IntoSunLight,
    // SunProjPos, SunScale, SunColor, and WhitePoint for LensFlare2/LightShaft2.
    // views[1] has an empty light list, so read views[0]'s light list while
    // keeping the right-eye camera and ViewProj intact for projection.
    viewReg = reinterpret_cast<std::uintptr_t>(work.pair->views[0]);
    if (FirstReport(Stage::ApplySunLightFallback)) {
        Log("Katana redirected right-eye Apply sun light-list scans to primary view light list.");
    }
}

void FallbackApplyLightShaftSunList(SafetyHookContext& ctx) noexcept {
    RedirectRightApplySunLightList(ctx.rdx);
}

void FallbackApplySunGlareList(SafetyHookContext& ctx) noexcept {
    RedirectRightApplySunLightList(ctx.rcx);
}

void FallbackGetSkyLightByMask(SafetyHookContext& ctx) noexcept {
    const auto& work = recording;
    if (!work.pair || work.slot != kKatanaStereoRightSlot || !work.pair->views[0] ||
        reinterpret_cast<const void*>(ctx.rcx) != work.pair->views[1]) {
        return;
    }
    // GetSkyLightByMask (0x1EA5360) is a read-only light-list query used by
    // StaticNature HeightFog/SSFog, water, and atmospheric scattering passes.
    // Querying views[0] keeps L/R fog and water lighting identical.
    ctx.rcx = reinterpret_cast<std::uintptr_t>(work.pair->views[0]);
    if (FirstReport(Stage::GetSkyLightFallback)) {
        Log("Katana redirected right-eye GetSkyLightByMask queries to primary view light list.");
    }
}

void CenterSkyCopy(std::byte* camera, unsigned passBit) noexcept {
    auto& work = recording;
    if (!work.pair || (work.slot != 0 && work.slot != kKatanaStereoRightSlot)) {
        return;
    }
    const auto eye = work.slot == 0 ? 0u : 1u;
    const auto& views = work.pair->views;
    constexpr auto size = KatanaCameraBasis{}.size();
    if (!camera || !views[0] || !views[1]) return;
    auto& primary = work.primarySky[passBit == 1 ? 0 : passBit == 4 ? 1 : 2];
    const auto* paired = eye && (work.skyCenterMask & passBit) ? &primary : nullptr;
    if (CenterKatanaSkyCamera({camera, size}, {views[eye], size}, {views[1 - eye], size}, paired)) {
        if (!eye) std::memcpy(primary.data(), camera, size);
        work.skyCenterMask |= passBit << eye;
    }
}

void PreserveSkyProjection(SafetyHookContext& ctx) noexcept {
    auto& work = recording;
    const auto slot = ReadAt<std::uint32_t>(ctx.rbp - 0x7c);
    if (!work.scene.package || slot != work.slot ||
        reinterpret_cast<const void*>(ctx.r12) != work.context ||
        ReadAt<const void*>(ctx.rbp - 0x70) != work.scene.package ||
        Read<std::uint32_t>(work.context, 0x788) != (kNestedView | slot) ||
        ctx.rcx != ctx.rbp + 0x1d40 || (ctx.rdx & 0xff) != 1 || (ctx.r8 & 0xff) != 1) {
        return;
    }
    if (slot != 0 && (slot != kKatanaStereoRightSlot || !work.pair)) {
        return;
    }
    const auto* view = work.pair ? work.pair->views[slot == 0 ? 0 : 1] : work.scene.trackedPrimaryView;
    constexpr std::size_t projection = 0xc0;
    constexpr std::size_t projectionSize = 16 * sizeof(float);
    auto* localCamera = reinterpret_cast<std::byte*>(ctx.rcx);
    if (!view || view != View(work.scene.package, slot) ||
        !MatchesKatanaProjectionIgnoringJitter({localCamera + projection, projectionSize},
                                               {view + projection, projectionSize})) {
        return;
    }
    // Keep the eye's basis and frustum. The camera update can reconstruct
    // the look-at basis and apply the authored view angle a second time.
    constexpr std::size_t eyeHeight = 0x14;
    const auto* sourceCamera = reinterpret_cast<const std::byte*>(ctx.rbp + 0x1eb0);
    if (!PreserveKatanaSkyView({localCamera, KatanaCameraBasis{}.size()}, Read<float>(sourceCamera, eyeHeight))) {
        return;
    }
    CenterSkyCopy(localCamera, 1u);
    // The original update still runs and sees both matrices up to date.
    localCamera[0x160] = std::byte{0};
    localCamera[0x161] = std::byte{0};
    ctx.rdx &= ~std::uintptr_t{0xff};
    ctx.r8 &= ~std::uintptr_t{0xff};
    const auto returnSlot = ctx.rbp + kSkyDrawReturnOffset;
    if (!work.skyCameraPayload && ReadAt<const void*>(returnSlot) == gameImage + kSkyDrawResultRva) {
        work.skyCameraPayload = localCamera + kSkyCameraPayloadOffset;
        work.skyDrawCallerStack = returnSlot + sizeof(std::uintptr_t);
    }
    work.skyProjectionEyes |= slot == 0 ? 1u : 2u;
}

bool InSkyRayPass(const SafetyHookContext& ctx) noexcept {
    const auto& work = recording;
    return work.skyCameraPayload && ctx.rsp < work.skyDrawCallerStack &&
           reinterpret_cast<const std::byte*>(ctx.r14) == work.skyCameraPayload &&
           IsStereoPass(reinterpret_cast<std::uintptr_t>(work.context),
                        reinterpret_cast<std::uintptr_t>(work.scene.package), work.slot);
}

void AlignSkyRayCorners(SafetyHookContext& ctx) noexcept {
    // 2616c4c starts RCX at the Z component. The loop advances it by
    // 16 bytes for each completed vector. Both native inverse paths join here.
    if (!ctx.rbx || ctx.rcx != ctx.rbx + 0x1378 || ctx.rdx != 4 || !InSkyRayPass(ctx)) return;
    auto& work = recording;
    const unsigned eye = work.slot == 0 ? 0u : 1u;
    if (!(work.skyCenterMask & (1u << eye))) return;
    const auto* camera = work.skyCameraPayload - kSkyCameraPayloadOffset;
    work.skyRays.Align(eye, {camera, KatanaCameraBasis{}.size()},
                       std::span<std::byte, 64>{reinterpret_cast<std::byte*>(ctx.rbx + 0x1330), 64});
}

template <unsigned PassBit>
void PreserveSkyRayOptics(SafetyHookContext& ctx) noexcept {
    if (!InSkyRayPass(ctx)) return;
    auto& work = recording;
    // The sky material holds the first camera's payload. The native cloud
    // branch builds both an origin-relative ray camera and a second, shifted
    // camera. Restore this eye's orientation and lens before unprojection.
    constexpr auto cameraSize = KatanaCameraBasis{}.size();
    auto* rayCamera = reinterpret_cast<std::byte*>(ctx.rbp + 0x1b0);
    const auto* skyCamera = work.skyCameraPayload - kSkyCameraPayloadOffset;
    if (PreserveKatanaSkyRayOptics({rayCamera, cameraSize}, {skyCamera, cameraSize})) {
        work.skyRayOpticsEyes |= PassBit << (work.slot == 0 ? 0 : 1);
    }
}

void PreserveNatureSkyUpdateProjection(SafetyHookContext& ctx) noexcept {
    if (!ready.load(std::memory_order_acquire) || !ctx.rbp ||
        !IsStereoPass(ctx.r15, ctx.r13, recording.slot)) {
        return;
    }
    auto* localCamera = reinterpret_cast<std::byte*>(ctx.rbp + 0x1c70);
    const auto* sourceCamera = reinterpret_cast<const std::byte*>(ctx.rbp + 0x1de0);
    if (PreserveKatanaShiftedSkyView({localCamera, KatanaCameraBasis{}.size()},
                                     {sourceCamera, KatanaCameraBasis{}.size()})) {
        CenterSkyCopy(localCamera, 4u);
        if (FirstReport(Stage::NatureSkyUpdateOptics)) {
            Log("Katana preserved stereo VR optics in NatureSky aerial-perspective update.");
        }
    }
}

void PreserveBattleSkyDomeZeroOrigin(SafetyHookContext& ctx) noexcept {
    auto& work = recording;
    const auto slot = ReadAt<std::uint32_t>(ctx.rbp - 0x50);
    if (!work.scene.package || slot != work.slot ||
        ReadAt<const void*>(ctx.rbp - 0x60) != work.context ||
        ReadAt<const void*>(ctx.rbp - 0x68) != work.scene.package ||
        Read<std::uint32_t>(work.context, 0x788) != (kNestedView | slot) ||
        ctx.rcx != ctx.rbp + 0x2ea0 || (ctx.rdx & 0xff) != 1 || (ctx.r8 & 0xff) != 1) {
        return;
    }
    auto* localCamera = reinterpret_cast<std::byte*>(ctx.rcx);
    const auto* sourceCamera = reinterpret_cast<const std::byte*>(ctx.rbp + 0x3280);
    if (!PreserveKatanaZeroOriginSkyView({localCamera, KatanaCameraBasis{}.size()},
                                         {sourceCamera, KatanaCameraBasis{}.size()})) {
        return;
    }
    localCamera[0x160] = std::byte{0};
    localCamera[0x161] = std::byte{0};
    ctx.rdx &= ~std::uintptr_t{0xff};
    ctx.r8 &= ~std::uintptr_t{0xff};
    work.skyDomeOpticsEyes |= slot == 0 ? 1u : 2u;
    if (FirstReport(Stage::BattleSkyDomeOptics)) {
        Log("Katana preserved stereo VR optics in battle sky dome passes.");
    }
}

void PreserveBattleSkyDomeShifted(SafetyHookContext& ctx) noexcept {
    auto& work = recording;
    const auto slot = ReadAt<std::uint32_t>(ctx.rbp - 0x50);
    if (!work.scene.package || slot != work.slot ||
        ReadAt<const void*>(ctx.rbp - 0x60) != work.context ||
        ReadAt<const void*>(ctx.rbp - 0x68) != work.scene.package ||
        Read<std::uint32_t>(work.context, 0x788) != (kNestedView | slot) ||
        ctx.rcx != ctx.rbp + 0x3010 || (ctx.rdx & 0xff) != 1 || (ctx.r8 & 0xff) != 1) {
        return;
    }
    auto* localCamera = reinterpret_cast<std::byte*>(ctx.rcx);
    const auto* sourceCamera = reinterpret_cast<const std::byte*>(ctx.rbp + 0x3280);
    if (!PreserveKatanaShiftedSkyView({localCamera, KatanaCameraBasis{}.size()},
                                      {sourceCamera, KatanaCameraBasis{}.size()})) {
        return;
    }
    CenterSkyCopy(localCamera, 16u);
    localCamera[0x160] = std::byte{0};
    localCamera[0x161] = std::byte{0};
    ctx.rdx &= ~std::uintptr_t{0xff};
    ctx.r8 &= ~std::uintptr_t{0xff};
    work.skyDomeOpticsEyes |= slot == 0 ? 4u : 8u;
    if (FirstReport(Stage::BattleSkyDomeOptics)) {
        Log("Katana preserved stereo VR optics in battle sky dome passes.");
    }
}

void PreserveHorizonClipUp(SafetyHookContext& ctx, std::ptrdiff_t copiedUpOffset) noexcept {
    if (!recording.pair || !ctx.rbp) {
        return;
    }
    // 0x267C890 copies the eye camera onto the stack then overwrites xmm2 with
    // hardcoded (0,1,0,0) before LookAt, stripping headset roll from horizon /
    // water / fog scissor-clip calculations. Restore the copied camera's real up.
    const auto up = ReadAt<std::array<float, 4>>(ctx.rbp + copiedUpOffset);
    const float lenSq = up[0] * up[0] + up[1] * up[1] + up[2] * up[2];
    if (!std::isfinite(lenSq) || lenSq < 0.5f || lenSq > 1.5f) {
        return;
    }
    ctx.xmm2.f32[0] = up[0];
    ctx.xmm2.f32[1] = up[1];
    ctx.xmm2.f32[2] = up[2];
    ctx.xmm2.f32[3] = up[3];
    if (FirstReport(Stage::HorizonClipUpPreserved)) {
        Log("Katana preserved headset roll in horizon/water/fog clip-line camera rebuilds.");
    }
}

void PreserveHorizonClipUpA(SafetyHookContext& ctx) noexcept {
    PreserveHorizonClipUp(ctx, -0x80);
}

void PreserveHorizonClipUpB(SafetyHookContext& ctx) noexcept {
    PreserveHorizonClipUp(ctx, -0x30);
}

void FixHorizonClipAAsymmetricY(SafetyHookContext& ctx) noexcept {
    const auto& work = recording;
    if (!work.pair || !ctx.rbp ||
        (work.slot != 0u && work.slot != kKatanaStereoRightSlot)) {
        return;
    }
    const std::size_t eye = work.slot == kKatanaStereoRightSlot ? 1u : 0u;
    const auto* view = work.pair->views[eye];
    if (!view) {
        return;
    }
    // 0x267C890 computes symmetric horizon NDC Y = tan(theta) / tan(vfov / 2)
    // from the stack camera copy at [rbp-0xB0] (vfov at +0x98, aspect at +0x9C).
    // Verify this call matches the active stereo eye before shifting by -_32 / (-_34).
    const float copiedVfov = ReadAt<float>(ctx.rbp + 0x98);
    const float copiedAspect = ReadAt<float>(ctx.rbp + 0x9c);
    const float eyeVfov = Read<float>(view, 0x148);
    const float eyeAspect = Read<float>(view, 0x14c);
    const float p32 = Read<float>(view, 0xc0 + 9 * sizeof(float));
    const float p34 = Read<float>(view, 0xc0 + 11 * sizeof(float));
    if (!work.pair->symmetricProjection) {
        RecordKatanaAsymHorizonDiagnostic(copiedVfov, eyeVfov, copiedAspect, eyeAspect, p32, p34);
    }
    if (!std::isfinite(copiedVfov) || !std::isfinite(copiedAspect) ||
        std::fabs(copiedVfov - eyeVfov) > 1.0e-4f || std::fabs(copiedAspect - eyeAspect) > 1.0e-4f) {
        RecordKatanaAsymHookEvent(asym_probe::AsymHookId::HorizonClipA, false, true);
        return;
    }
    if (!std::isfinite(p32) || !std::isfinite(p34) || p34 >= -1.0e-4f || std::fabs(p32) <= 1.0e-5f) {
        RecordKatanaAsymHookEvent(asym_probe::AsymHookId::HorizonClipA, false, true);
        return;
    }
    ctx.xmm6.f32[0] -= p32 / (-p34);
    RecordKatanaAsymHookEvent(asym_probe::AsymHookId::HorizonClipA, true, false);
    static std::atomic<bool> loggedHorizonClipAsym{};
    if (!loggedHorizonClipAsym.exchange(true, std::memory_order_acq_rel)) {
        Log("Katana applied asymmetric vertical frustum offset to HorizonClipA.");
    }
}

void ObserveSkyDrawResult(SafetyHookContext& ctx) noexcept {
    if (recording.skyDrawCallerStack == ctx.rsp) {
        recording.skyCameraPayload = nullptr;
        recording.skyDrawCallerStack = 0;
        recording.cloudRenderers = {};
    }
    if (!recording.pair || reinterpret_cast<const void*>(ctx.rsi) != recording.scene.package) {
        return;
    }
    const auto slot = ReadAt<std::uint32_t>(ctx.rbp - 0x78);
    const auto arg = ReadAt<std::uintptr_t>(ctx.rbp - 0x60);
    if ((slot == 0 || slot == kKatanaStereoRightSlot) && arg &&
        IsStereoPass(ReadAt<std::uintptr_t>(arg + 0xf0), ctx.rsi, slot)) {
        const auto eye = slot == 0 ? 0u : 1u;
        recording.skyCallEyes |= 1u << eye;
        recording.skyResults[eye] = static_cast<std::uint32_t>(ctx.rax);
    }
}

void PreserveStaticNatureFlag4Projection(SafetyHookContext& ctx) noexcept {
    // 1ed85fc: right after Camera::BuildProjection (23bfcf0) in StaticNature_Flag4 (1ed73f0).
    // Preserves VR asymmetric/jittered lens (_11/_22/_31/_32) while keeping the
    // pass-local clamped far plane (_33/_34/_43) before View * Proj at 1ed861f.
    if (!ready.load(std::memory_order_acquire) || !ctx.rbp) {
        return;
    }
    const auto slot = ReadAt<std::uint32_t>(ctx.rbp - 0x1c);
    if ((slot != 0 && slot != kKatanaStereoRightSlot) ||
        !IsStereoPass(ReadAt<std::uintptr_t>(ctx.rbp - 0x68),
                      ReadAt<std::uintptr_t>(ctx.rbp + 0x20), slot)) {
        return;
    }
    const auto* sourceCamera = ReadAt<const std::byte*>(ctx.rbp + 0x68);
    if (!sourceCamera) {
        return;
    }
    const bool applied = ApplyKatanaAsymmetricFrustumLens(
        {reinterpret_cast<std::byte*>(ctx.rbp + 0x550), 64}, {sourceCamera + 0xc0, 64});
    RecordKatanaAsymHookEvent(asym_probe::AsymHookId::StaticNatureFlag4, applied, !applied);
    if (applied && FirstReport(Stage::StaticNatureFlag4Optics)) {
        Log("Katana preserved stereo VR frustum lens in StaticNature Flag4 pass.");
    }
}

template <std::size_t GlobalUvRvaA, std::size_t GlobalUvRvaB, unsigned Channel>
void LockStaticNatureGlobalUv(SafetyHookContext& ctx) noexcept {
    // StaticNature (1ed9710) updates process-global UV scroll accumulators once
    // per eye, causing 2x scroll speed and L/R phase drift. Snapshot before the
    // left eye advances them and restore before the right eye reads them.
    auto& work = recording;
    if (!ready.load(std::memory_order_acquire) || !gameImage || !ctx.rbp) {
        return;
    }
    const auto slot = ReadAt<std::uint32_t>(ctx.rbp - 0x50);
    if ((slot != 0 && slot != kKatanaStereoRightSlot) ||
        !IsStereoPass(ReadAt<std::uintptr_t>(ctx.rbp - 0x60),
                      ReadAt<std::uintptr_t>(ctx.rbp - 0x68), slot)) {
        return;
    }
    auto* uvA = const_cast<std::byte*>(gameImage) + GlobalUvRvaA;
    auto* uvB = const_cast<std::byte*>(gameImage) + GlobalUvRvaB;
    auto& saved = Channel == 1 ? work.staticNatureUv1 : work.staticNatureUv2;
    if (slot == 0) {
        saved = std::array<float, 2>{Read<float>(uvA), Read<float>(uvB)};
    } else if (saved) {
        std::memcpy(uvA, &(*saved)[0], sizeof(float));
        std::memcpy(uvB, &(*saved)[1], sizeof(float));
    }
}

void MatchCloudSample(SafetyHookContext& ctx) noexcept {
    // The compute (0x25e8ce0) and pixel (0x261a3a0/0x261ad40) paths both
    // consume +0x39c and two vectors at +0x3a0, then advance modulo 16.
    // Snapshot before either path clears them, even if the other eye was
    // skipped during loading. Each node keeps its own texture ping-pong.
    auto& work = recording;
    const auto slot = ReadAt<std::uint32_t>(ctx.rbp - 0x7c);
    if (!ctx.r13 || (slot != 0 && slot != kKatanaStereoRightSlot) ||
        !IsStereoPass(ReadAt<std::uintptr_t>(ctx.rbp + 0x1d30),
                      ReadAt<std::uintptr_t>(ctx.rbp - 0x70), slot)) {
        return;
    }
    const auto eye = slot == 0 ? 0u : 1u;
    const auto* environment = Read<const void*>(work.pair->views[eye], 0x3cf0);
    if (!environment || Read<std::uintptr_t>(environment, 0x1b38) != ctx.r13 ||
        ReadAt<std::uintptr_t>(ctx.rbp + 0x1c58) != ctx.r13) {
        return;
    }
    work.cloudSamples.Match(eye, {reinterpret_cast<std::byte*>(ctx.r13 + 0x39c), sizeof(KatanaCloudSample)});
    // Sync all 28 dynamic wind accumulators ticked by CloudWindTick (25e8800) on
    // CloudState (r13) before VCLOUD (2616880) derives layer, weather, and cirrus UVs.
    constexpr std::array<unsigned, KatanaCloudWindState::kCount> kWindOffset{
        0x120, 0x124, 0x128, 0x1b0, 0x1b4, 0x1b8, 0x23c, 0x240, 0x3e4, 0x3e8,
        0x130, 0x134, 0x138, 0x1c0, 0x1c4, 0x1c8, 0x244, 0x248, 0x3ec, 0x3f0,
        0x2a8, 0x2ac, 0x2c8, 0x2cc, 0x2f0, 0x2f4, 0x310, 0x314,
    };
    constexpr std::array<unsigned, KatanaCloudWindState::kCount> kWindPeriod{
        0x140, 0x144, 0x148, 0x1d0, 0x1d4, 0x1d8, 0x24c, 0x250, 0x3f4, 0x3f8,
        0x150, 0x154, 0x158, 0x1e0, 0x1e4, 0x1e8, 0x254, 0x258, 0x3fc, 0x400,
        0x2b0, 0x2b4, 0x2d0, 0x2d4, 0x2f8, 0x2fc, 0x318, 0x31c,
    };
    KatanaCloudWindState wind{};
    for (std::size_t i = 0; i < KatanaCloudWindState::kCount; ++i) {
        wind.offset[i] = ReadAt<float>(ctx.r13 + kWindOffset[i]);
        wind.period[i] = ReadAt<float>(ctx.r13 + kWindPeriod[i]);
    }
    if (work.cloudWind.Match(eye, ctx.r13, wind)) {
        for (std::size_t i = 0; i < KatanaCloudWindState::kCount; ++i) {
            if (std::isfinite(wind.period[i]) && wind.period[i] > 0.0f && std::isfinite(wind.offset[i])) {
                std::memcpy(reinterpret_cast<void*>(ctx.r13 + kWindOffset[i]), &wind.offset[i], sizeof(float));
            }
        }
        if (FirstReport(Stage::CloudWindStateSynced)) {
            Log("Katana synchronized CloudState dynamic wind accumulators across stereo eyes.");
        }
    }
    // R15 is the pixel renderer, RDI the optional compute renderer. Both
    // are live at this point, before any branch advances its VP history.
    // 261a590 copies +1290 to +1390 for the paired draw. 261a698, 261b1bc
    // and 1ee3175 subsequently write the active sky payload's VP to +1290.
    if (!(work.skyCenterMask & (1u << eye)) ||
        work.skyCameraPayload != reinterpret_cast<const std::byte*>(ctx.rbp + 0x1d40 + kSkyCameraPayloadOffset) ||
        ctx.rsp >= work.skyDrawCallerStack || !ctx.r15 ||
        ReadAt<std::uintptr_t>(ctx.rbp + 0x1c48) != ctx.r15) return;
    const auto current = std::span<const std::byte, 64>{work.skyCameraPayload + 0xf0, 64};
    const auto match = [&](unsigned path, std::uintptr_t renderer) {
        work.cloudRenderers[path] = renderer;
        work.cloudHistory.Match(eye, path, renderer, current,
            std::span<std::byte, 64>{reinterpret_cast<std::byte*>(renderer + 0x1290), 64});
    };
    match(0, ctx.r15);
    if (ctx.rdi && ctx.rdi != ctx.r15 && ReadAt<std::uintptr_t>(ctx.rbp + 0x1c50) == ctx.rdi)
        match(1, ctx.rdi);
}

void AlignCloudCoordinates(SafetyHookContext& ctx) noexcept {
    // 2616942 saves the sky payload before R14 becomes the layer cursor.
    // At 2617fbe all per-layer UVs (base3D, detail3D, distort2D, layerWeather2D)
    // and stack-local global UVs (cirrus, cirrusWarp, weatherMap1, weatherMap2)
    // are filled and ready before constant-buffer upload (26183df..26186a1).
    auto& work = recording;
    if (!work.skyCameraPayload || ctx.rsp >= work.skyDrawCallerStack || !ctx.rbx ||
        ReadAt<const std::byte*>(ctx.rbp - 0x70) != work.skyCameraPayload ||
        !IsStereoPass(reinterpret_cast<std::uintptr_t>(work.context),
                      reinterpret_cast<std::uintptr_t>(work.scene.package), work.slot)) return;
    const unsigned path = ctx.rbx == work.cloudRenderers[0] ? 0u : 1u;
    const auto layers = static_cast<unsigned>(ctx.r15);
    if (ctx.rbx != work.cloudRenderers[path] || layers > 2 ||
        ReadAt<unsigned>(ctx.rsp + 0x30) != layers) return;
    const unsigned eye = work.slot == 0 ? 0u : 1u;
    KatanaCloudCoordinates values{};
    values.layers = layers;
    constexpr std::array<unsigned, KatanaCloudCoordinates::kPerLayer> layerUv{
        0x13d0, 0x13d4, 0x13d8, 0x1408, 0x140c, 0x1410, 0x1438, 0x143c, 0x1518, 0x151c,
    };
    const auto coordAddr = [&](unsigned i) -> std::uintptr_t {
        if (i < KatanaCloudCoordinates::kGlobalStart) {
            const unsigned layer = i / KatanaCloudCoordinates::kPerLayer;
            const unsigned comp = i % KatanaCloudCoordinates::kPerLayer;
            const unsigned stride = comp < 6 ? 12u : comp < 8 ? 8u : 16u;
            return ctx.rbx + layerUv[comp] + layer * stride;
        }
        switch (i - KatanaCloudCoordinates::kGlobalStart) {
            case 0: return ctx.rbp + 0x30;  // cirrus.x
            case 1: return ctx.rbp + 0x2c;  // cirrus.y
            case 2: return ctx.rbp + 0x20;  // cirrusWarp.x
            case 3: return ctx.rbp + 0x44;  // cirrusWarp.y
            case 4: return ctx.rsp + 0x48;  // weatherMap1.x
            case 5: return ctx.rsp + 0x40;  // weatherMap1.y
            case 6: return ctx.rbp + 0x40;  // weatherMap2.x
            case 7: return ctx.rbp + 0x3c;  // weatherMap2.y
            default: return 0;
        }
    };
    const auto scaleAddr = [&](unsigned i) -> std::uintptr_t {
        if (i < KatanaCloudCoordinates::kGlobalStart) {
            const unsigned comp = i % KatanaCloudCoordinates::kPerLayer;
            const auto base = coordAddr(i);
            return comp < 6 ? base + 24u : comp < 8 ? base + 16u : base - 8u;
        }
        constexpr std::array<unsigned, KatanaCloudCoordinates::kGlobalCount> globalScale{
            0x28, 0x24, 0x18, 0x1c, 0x10, 0x14, 0x38, 0x34,
        };
        return ctx.rbp + globalScale[i - KatanaCloudCoordinates::kGlobalStart];
    };
    const unsigned activeLayerFloats = layers * KatanaCloudCoordinates::kPerLayer;
    for (unsigned i = 0; i < KatanaCloudCoordinates::kTotal; ++i) {
        if (i >= activeLayerFloats && i < KatanaCloudCoordinates::kGlobalStart) continue;
        values.offset[i] = ReadAt<float>(coordAddr(i));
        values.scale[i] = ReadAt<float>(scaleAddr(i));
    }
    if (!work.cloudCoordinates.Match(eye, path, values)) return;
    for (unsigned i = 0; i < KatanaCloudCoordinates::kTotal; ++i) {
        if (i >= activeLayerFloats && i < KatanaCloudCoordinates::kGlobalStart) continue;
        if (!std::isfinite(values.scale[i]) || !std::isfinite(values.offset[i])) continue;
        std::memcpy(reinterpret_cast<void*>(coordAddr(i)), &values.offset[i], sizeof(float));
    }
}

void ObserveSkyComposite(SafetyHookContext& ctx) noexcept {
    const auto slot = ReadAt<std::uint32_t>(ctx.rbp - 0x7c);
    if ((slot == 0 || slot == kKatanaStereoRightSlot) &&
        IsStereoPass(ReadAt<std::uintptr_t>(ctx.rbp + 0x1d30), ReadAt<std::uintptr_t>(ctx.rbp - 0x70), slot)) {
        recording.skyCompositeEyes |= slot == 0 ? 1u : 2u;
    }
}

constexpr std::uint8_t kSkyUpdate[]{0x48, 0x85, 0xc0, 0x0f, 0x84, 0x5a, 0x0f, 0x00, 0x00};
constexpr std::uint8_t kSkyDraw[]{0x48, 0x85, 0xc9, 0x0f, 0x84, 0xca, 0x01, 0x00, 0x00};
constexpr std::uint8_t kSkyAmbient[]{
    0x48, 0x8b, 0x85, 0x50, 0x01, 0x00, 0x00, 0x4c, 0x8b, 0xa5, 0xe8, 0x1b, 0x00, 0x00,
};
constexpr std::uint8_t kSkyProjection[]{0xe8, 0x77, 0xd0, 0x4d, 0x00, 0x41, 0x0f, 0x28, 0x45, 0x00};
constexpr std::uint8_t kSkyRayOptics[]{0x0f, 0x28, 0x85, 0x30, 0x02, 0x00, 0x00,
                                       0x48, 0x8d, 0x95, 0x70, 0x02, 0x00, 0x00};
constexpr std::uint8_t kSkyRayCorners[]{0x4c, 0x8b, 0x43, 0x30, 0x45, 0x0f, 0x57, 0xed,
                                        0xf3, 0x44, 0x0f, 0x10, 0x54, 0x24, 0x40};
constexpr std::uint8_t kSkyDrawResult[]{0x4c, 0x8b, 0x75, 0x90, 0x8b, 0xd8, 0x4c, 0x8b, 0x7d, 0xb0};
constexpr std::uint8_t kCloudCoordinates[]{0x8b, 0x87, 0xb0, 0x04, 0x00, 0x00, 0x41, 0x0f, 0x28, 0xe6,
                                           0x89, 0x83, 0xb8, 0x15, 0x00, 0x00};
constexpr std::uint8_t kCloudSample[]{0x39, 0xb5, 0x30, 0x1c, 0x00, 0x00, 0x49, 0x8b, 0xcf, 0x41, 0x0f, 0x95, 0xc0};
constexpr std::uint8_t kSkySplitComposite[]{0xe8, 0x36, 0x76, 0x73, 0x00, 0x44, 0x8b, 0x4d, 0x98};
constexpr std::uint8_t kSkySingleComposite[]{0xe8, 0xe3, 0x75, 0x73, 0x00, 0x44, 0x8b, 0x4d, 0x98};
constexpr std::uint8_t kLightingInput[]{
    0x48, 0x85, 0xc0, 0x74, 0x11, 0x48, 0x8b, 0x80, 0x70, 0x3c, 0x00, 0x00, 0x48, 0x85, 0xc0,
};
constexpr std::uint8_t kGetSkyLightByMaskBytes[]{
    0x45, 0x33, 0xc9, 0x44, 0x8b, 0xda, 0x33, 0xc0, 0xf0, 0x44, 0x0f, 0xb1, 0x89, 0x9c, 0x3a, 0x00,
};
constexpr std::uint8_t kApplyLightShaftSunListBytes[]{
    0x48, 0x85, 0xd2, 0x74, 0x7d, 0x33, 0xc0, 0xf0, 0x0f, 0xb1, 0x9a, 0x9c, 0x3a, 0x00, 0x00, 0x44,
};
constexpr std::uint8_t kApplySunGlareListPath1Bytes[]{
    0x48, 0x85, 0xc9, 0x0f, 0x84, 0xad, 0x00, 0x00, 0x00, 0x33, 0xc0, 0xf0, 0x44, 0x0f, 0xb1, 0xa1,
};
constexpr std::uint8_t kApplySunGlareListPath2Bytes[]{
    0x33, 0xc0, 0xf0, 0x0f, 0xb1, 0xb1, 0x9c, 0x3a, 0x00, 0x00, 0x44, 0x8b, 0xc8, 0x85, 0xc0, 0x79,
};
constexpr std::uint8_t kNatureSkyUpdateProj[]{
    0x0f, 0x28, 0x85, 0xf0, 0x1c, 0x00, 0x00, 0x48, 0x8d, 0x95, 0x30, 0x1d, 0x00, 0x00,
};
constexpr std::uint8_t kBattleSkyDomeZeroBytes[]{
    0xe8, 0xeb, 0x2e, 0x4e, 0x00, 0x48, 0x8d, 0x85, 0x30, 0x09, 0x00, 0x00,
};
constexpr std::uint8_t kBattleSkyDomeShiftBytes[]{
    0xe8, 0x82, 0x2b, 0x4e, 0x00, 0x41, 0x0f, 0x28, 0x45, 0x00, 0x48, 0x8d,
};
constexpr std::uint8_t kHorizonClipUpABytes[]{
    0x0f, 0x28, 0xc8, 0x0f, 0x5c, 0x4c, 0x24, 0x70, 0x0f, 0x29, 0x55, 0x80, 0xc7, 0x85, 0xa0, 0x00,
};
constexpr std::uint8_t kHorizonClipUpBBytes[]{
    0x0f, 0x28, 0xc8, 0x0f, 0x5c, 0x4d, 0xc0, 0x0f, 0x29, 0x55, 0xd0, 0xc7, 0x85, 0xf0, 0x00,
};
constexpr std::uint8_t kHorizonClipAExitBytes[]{
    0x0f, 0x28, 0xc6, 0x48, 0x8b, 0x8d, 0xc0, 0x00, 0x00, 0x00, 0x48, 0x33, 0xcc, 0xe8, 0xc1, 0x30,
};
constexpr std::uint8_t kStaticNatureFlag4ProjBytes[]{
    0x0f, 0x28, 0x85, 0x10, 0x05, 0x00, 0x00, 0x48, 0x8d, 0x95, 0x50, 0x05, 0x00, 0x00,
};
constexpr std::uint8_t kStaticNatureGlobalUv1Bytes[]{
    0xf3, 0x0f, 0x10, 0x05, 0x9b, 0xf3, 0xd4, 0x01, 0x0f, 0x28, 0xca,
};
constexpr std::uint8_t kStaticNatureGlobalUv2Bytes[]{
    0xf3, 0x0f, 0x10, 0x05, 0x46, 0xe8, 0xd4, 0x01, 0x48, 0x89, 0x47, 0x20,
};

constexpr std::array kSkySites{
    Site{0x1ee00bb, kSkyUpdate, &ResolveRightSkyUpdate},
    Site{0x1ee04a7, kNatureSkyUpdateProj, &PreserveNatureSkyUpdateProjection},
    Site{0x1fc941a, kSkyDraw, &ResolveRightSkyDraw},
    Site{0x1ee11a9, kSkyAmbient, &ResolveRightSkyAmbient},
    Site{0x1ee1fb4, kSkyProjection, &PreserveSkyProjection},
    Site{0x1ee2ba9, kCloudSample, &MatchCloudSample},
    Site{0x1ed85fc, kStaticNatureFlag4ProjBytes, &PreserveStaticNatureFlag4Projection},
    Site{0x1edacf1, kStaticNatureGlobalUv1Bytes, &LockStaticNatureGlobalUv<0x3c2a090, 0x3c2a094, 1>},
    Site{0x1edb83e, kStaticNatureGlobalUv2Bytes, &LockStaticNatureGlobalUv<0x3c2a088, 0x3c2a08c, 2>},
    Site{0x1edc140, kBattleSkyDomeZeroBytes, &PreserveBattleSkyDomeZeroOrigin},
    Site{0x1edc4a9, kBattleSkyDomeShiftBytes, &PreserveBattleSkyDomeShifted},
    Site{0x2616bbc, kSkyRayOptics, &PreserveSkyRayOptics<1>},
    Site{0x2616e91, kSkyRayCorners, &AlignSkyRayCorners},
    Site{0x2617fbe, kCloudCoordinates, &AlignCloudCoordinates},
    Site{0x261701a, kSkyRayOptics, &PreserveSkyRayOptics<4>},
    Site{0x267c908, kHorizonClipUpABytes, &PreserveHorizonClipUpA},
    Site{0x267cb5d, kHorizonClipAExitBytes, &FixHorizonClipAAsymmetricY},
    Site{0x267ccb6, kHorizonClipUpBBytes, &PreserveHorizonClipUpB},
    Site{kSkyDrawResultRva, kSkyDrawResult, &ObserveSkyDrawResult},
    Site{0x1ee4515, kSkySplitComposite, &ObserveSkyComposite},
    Site{0x1ee4568, kSkySingleComposite, &ObserveSkyComposite},
    Site{0x1ef72fa, kLightingInput, &ResolveRightLightingInput},
    Site{0x1ea5360, kGetSkyLightByMaskBytes, &FallbackGetSkyLightByMask},
    Site{0x1cb1d1b, kApplyLightShaftSunListBytes, &FallbackApplyLightShaftSunList},
    Site{0x1cb30d9, kApplySunGlareListPath1Bytes, &FallbackApplySunGlareList},
    Site{0x1cb4731, kApplySunGlareListPath2Bytes, &FallbackApplySunGlareList},
};

}  // namespace

std::span<const Site> GetKatanaStereoSkySites() noexcept {
    return kSkySites;
}

}  // namespace dwvr::stock_stereo_detail
