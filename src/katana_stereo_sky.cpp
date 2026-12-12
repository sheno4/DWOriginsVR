#include "katana_stereo_state.hpp"

#include "katana_stereo.hpp"
#include "log.hpp"

#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>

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
    if (recording.pair && reinterpret_cast<const void*>(ctx.rax) == recording.pair->views[1]) {
        SupplyRightSkyLight(ctx.rdi, ctx.r14);
    }
}

void ResolveRightLightingInput(SafetyHookContext& ctx) noexcept {
    if (static_cast<std::uint32_t>(ctx.rdx) != kKatanaStereoRightSlot || !recording.pair) {
        return;
    }
    // These three sky callers consume the sun even if both slots have
    // non-null records. Other lighting queries keep their own valid record.
    const auto caller = ReadAt<const std::byte*>(ctx.rsp);
    const bool sky = caller == gameImage + 0x1ee1f16 || caller == gameImage + 0x1edbff2 ||
                     caller == gameImage + 0x1edc3e5;
    SupplyRightSkyLight(ctx.rcx, ctx.rax, sky);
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
    if (CenterKatanaSkyCamera({camera, size}, {views[eye], size}, {views[1 - eye], size})) {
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

template <unsigned PassBit>
void PreserveSkyRayOptics(SafetyHookContext& ctx) noexcept {
    auto& work = recording;
    if (!work.skyCameraPayload || ctx.rsp >= work.skyDrawCallerStack ||
        reinterpret_cast<const std::byte*>(ctx.r14) != work.skyCameraPayload ||
        !IsStereoPass(reinterpret_cast<std::uintptr_t>(work.context),
                      reinterpret_cast<std::uintptr_t>(work.scene.package), work.slot)) {
        return;
    }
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

void ObserveSkyDrawResult(SafetyHookContext& ctx) noexcept {
    if (recording.skyDrawCallerStack == ctx.rsp) {
        recording.skyCameraPayload = nullptr;
        recording.skyDrawCallerStack = 0;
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
constexpr std::uint8_t kSkyAmbient[]{0x4d, 0x85, 0xf6, 0x74, 0x06, 0x4d, 0x8b, 0x76, 0x08};
constexpr std::uint8_t kSkyProjection[]{0xe8, 0x77, 0xd0, 0x4d, 0x00, 0x41, 0x0f, 0x28, 0x45, 0x00};
constexpr std::uint8_t kSkyRayOptics[]{0x0f, 0x28, 0x85, 0x30, 0x02, 0x00, 0x00,
                                       0x48, 0x8d, 0x95, 0x70, 0x02, 0x00, 0x00};
constexpr std::uint8_t kSkyDrawResult[]{0x4c, 0x8b, 0x75, 0x90, 0x8b, 0xd8, 0x4c, 0x8b, 0x7d, 0xb0};
constexpr std::uint8_t kCloudSample[]{0x39, 0xb5, 0x30, 0x1c, 0x00, 0x00, 0x49, 0x8b, 0xcf, 0x41, 0x0f, 0x95, 0xc0};
constexpr std::uint8_t kSkySplitComposite[]{0xe8, 0x36, 0x76, 0x73, 0x00, 0x44, 0x8b, 0x4d, 0x98};
constexpr std::uint8_t kSkySingleComposite[]{0xe8, 0xe3, 0x75, 0x73, 0x00, 0x44, 0x8b, 0x4d, 0x98};
constexpr std::uint8_t kLightingInput[]{0x48, 0x85, 0xc0, 0x74, 0x05, 0x48, 0x8b, 0x40, 0x08, 0xc3};
constexpr std::uint8_t kGetSkyLightByMaskBytes[]{
    0x45, 0x33, 0xc9, 0x44, 0x8b, 0xda, 0x33, 0xc0, 0xf0, 0x44, 0x0f, 0xb1, 0x89, 0x9c, 0x3a, 0x00,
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

constexpr std::array kSkySites{
    Site{0x1ee00bb, kSkyUpdate, &ResolveRightSkyUpdate},
    Site{0x1ee04a7, kNatureSkyUpdateProj, &PreserveNatureSkyUpdateProjection},
    Site{0x1fc941a, kSkyDraw, &ResolveRightSkyDraw},
    Site{0x1ee119b, kSkyAmbient, &ResolveRightSkyAmbient},
    Site{0x1ee1fb4, kSkyProjection, &PreserveSkyProjection},
    Site{0x1ee2ba9, kCloudSample, &MatchCloudSample},
    Site{0x1edc140, kBattleSkyDomeZeroBytes, &PreserveBattleSkyDomeZeroOrigin},
    Site{0x1edc4a9, kBattleSkyDomeShiftBytes, &PreserveBattleSkyDomeShifted},
    Site{0x2616bbc, kSkyRayOptics, &PreserveSkyRayOptics<1>},
    Site{0x261701a, kSkyRayOptics, &PreserveSkyRayOptics<4>},
    Site{0x267c908, kHorizonClipUpABytes, &PreserveHorizonClipUpA},
    Site{0x267ccb6, kHorizonClipUpBBytes, &PreserveHorizonClipUpB},
    Site{kSkyDrawResultRva, kSkyDrawResult, &ObserveSkyDrawResult},
    Site{0x1ee4515, kSkySplitComposite, &ObserveSkyComposite},
    Site{0x1ee4568, kSkySingleComposite, &ObserveSkyComposite},
    Site{0x1ef7306, kLightingInput, &ResolveRightLightingInput},
    Site{0x1ea5360, kGetSkyLightByMaskBytes, &FallbackGetSkyLightByMask},
};

}  // namespace

std::span<const Site> GetKatanaStereoSkySites() noexcept {
    return kSkySites;
}

}  // namespace dwvr::stock_stereo_detail
