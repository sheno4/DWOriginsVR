#include "katana_stereo_state.hpp"

#include "katana_eye_adaptation_parity.hpp"
#include "katana_native_views.hpp"
#include "katana_stereo.hpp"
#include "katana_xr_resolution.hpp"
#include "log.hpp"
#include "stereo_perf.hpp"
#include "vr_launch_mode.hpp"

#include <windows.h>

#include <array>
#include <atomic>
#include <cmath>
#include <cstring>

namespace dwvr::stock_stereo_detail {
namespace {

thread_local std::uintptr_t rearmShadowSingleton{};
thread_local std::uint64_t rearmShadowFrameSerial{};
thread_local std::array<std::uint32_t, 2> eyeWorldShadowKeys{};
thread_local std::array<bool, 2> eyeWorldShadowKeyInit{};
thread_local StereoStaticShadowCacheState staticShadowCacheState{};
thread_local KatanaVolumetricFogTemporalController volFogTemporalController{};
struct StabilizedShadowMasterEntry {
    std::uintptr_t address{};
    std::array<std::byte, 64> viewMatrix{};
    bool valid{};
};
thread_local std::array<StabilizedShadowMasterEntry, 2> stabilizedShadowMasterCams{};
std::atomic<bool> loggedVolFogSharedStateFallback{};
std::atomic<bool> loggedOldEffectEmitterCullBinocular{};
std::atomic<bool> loggedSharedStereoShadows{};
std::atomic<bool> loggedSharedLocalLightShadows{};
std::atomic<bool> loggedSsaoAsymmetricRays{};
std::atomic<bool> loggedClusterAsymmetricFrustum{};
std::atomic<bool> loggedMotionBlurHistory{};
std::atomic<bool> loggedShadowCameraStabilized{};
std::atomic<bool> loggedSkinningDedup{};
std::atomic<bool> loggedSkinningShadowSkip{};
std::atomic<bool> loggedSimMeshDedup{};
std::atomic<bool> loggedTerrainAtlasShare{};
SRWLOCK sunProjLock = SRWLOCK_INIT;
KatanaSunProjBank sunProjBank{};
SRWLOCK motionBlurLock = SRWLOCK_INIT;
KatanaSunProjBank motionBlurBank{};

constexpr std::size_t kViewShadowWrapperOffset = 0x3d38;

const void* ReadViewShadowRenderer(const void* view) noexcept {
    const auto* wrapper = view ? Read<const void*>(view, kViewShadowWrapperOffset) : nullptr;
    const auto* holder = wrapper ? Read<const void*>(wrapper, 0x20) : nullptr;
    return holder ? Read<const void*>(holder, 0) : nullptr;
}

std::optional<float> ActiveStereoEyeAspect() noexcept {
    const auto& work = recording;
    if (!work.pair) {
        return std::nullopt;
    }
    const std::size_t eye = work.slot == kKatanaStereoRightSlot ? 1u : 0u;
    const auto* view = work.pair->views[eye];
    if (!view) {
        return std::nullopt;
    }
    constexpr std::size_t kCameraAspectOffset = 0x14c;
    const float aspect = Read<float>(view, kCameraAspectOffset);
    return (std::isfinite(aspect) && aspect >= 0.25f && aspect <= 4.0f) ? std::optional<float>{aspect}
                                                                        : std::nullopt;
}

void FixRightShadowCascadeCache(SafetyHookContext& ctx) noexcept {
    if (!ready.load(std::memory_order_acquire) || !ctx.rbp) {
        return;
    }
    // Engine array at +0x3c171a0 has 8 entries of 0x570 bytes (4 * 0x150
    // cascades each). At 0x1ef1408 Katana erroneously adds slot * 0x150 on
    // top of &table[slot], reading/writing 0x240 bytes OOB for slot 6.
    const auto slot = ReadAt<std::uint32_t>(ctx.rbp + 0xd0);
    if (slot == 0 || slot >= 8) {
        return;
    }
    constexpr std::size_t kShadowCascadeCacheTable = 0x3c171a0;
    constexpr std::size_t kShadowCascadeCacheStride = 0x570;
    constexpr std::size_t kShadowCascadeEntryStride = 0x150;
    const auto expectedEntry = reinterpret_cast<std::uintptr_t>(gameImage + kShadowCascadeCacheTable) +
                               static_cast<std::uintptr_t>(slot) * kShadowCascadeCacheStride;
    if (ctx.rbx == expectedEntry &&
        ctx.rdx == expectedEntry + static_cast<std::uintptr_t>(slot) * kShadowCascadeEntryStride) {
        ctx.rdx = ctx.rbx;
        if (FirstReport(Stage::RightShadowCacheFixed)) {
            Log("Katana fixed right-eye shadow cascade cache pointer overflow in World View.");
        }
    }
}

void EnableRightSubLightShadow(SafetyHookContext& ctx) noexcept {
    if (recording.pair && recording.slot == kKatanaStereoRightSlot &&
        static_cast<std::uint32_t>(ctx.r8) == kKatanaStereoRightSlot) {
        // Point- and spot-light shadow index getters disable slots 1..15.
        // Map the active stereo right eye back to slot 0's shared shadow atlas.
        ctx.r8 = 0;
        if (FirstReport(Stage::RightSubLightShadows)) {
            Log("Katana enabled point- and spot-light shadows for the native right eye.");
        }
    }
}

void InvalidateSharedStaticShadowCache(SafetyHookContext& ctx) noexcept {
    if (!recording.pair || !ctx.rcx) {
        return;
    }
    if (ReadAt<const void*>(ctx.rcx) != gameImage + kWorldShadowRendererVtable) {
        return;
    }
    const bool sharedEnabled = ActiveVrRuntimeOptions().sharedShadowsEnabled;
    const bool isRightEye = recording.slot == kKatanaStereoRightSlot;
    if (!staticShadowCacheState.ShouldInvalidateStaticCache(sharedEnabled, isRightEye)) {
        return;
    }
    // 0x3bb8f10 is a single global static shadow map array shared across Left
    // (slot 0) and Right (slot 6), while each eye owns its own WorldShadowRenderer.
    // Set the engine's built-in dirty flag (+0x1410) only when per-eye shadow
    // rendering is active (or recovering from a fallback frame).
    constexpr std::size_t kStaticShadowDirtyOffset = 0x1410;
    constexpr std::uint8_t kDirty = 1;
    std::memcpy(reinterpret_cast<void*>(ctx.rcx + kStaticShadowDirtyOffset), &kDirty, sizeof(kDirty));
    if (FirstReport(Stage::WorldShadowStaticCacheReset)) {
        Log("Katana invalidated the shared static shadow map cache per eye.");
    }
}

void ShareStereoLocalLightShadows(SafetyHookContext& ctx) noexcept {
    auto& work = recording;
    if (!work.pair || !work.context || !ctx.rbp || !ctx.rdx ||
        reinterpret_cast<const void*>(ctx.rdi) != work.scene.package ||
        ReadAt<const void*>(ctx.rbp - 0x48) != work.context) {
        return;
    }
    // LightPass #28 legacy path (0x1FA6190) renders point/spot local-light shadow
    // arrays into shared world-space shadow atlases already remapped to slot 0 for
    // the right eye. Skip Right only when StereoLocalLightListSwap unified both
    // eyes' world-space light lists (+0x3C78/+0x3C80/+0x3D50/+0x3D58) so every
    // light index matches Left's rendered shadow atlas slice bit-for-bit.
    if (work.slot == 0u && work.colorEyes == 0u &&
        reinterpret_cast<const void*>(ctx.rdx) == work.pair->views[0]) {
        work.leftLocalLightShadowRendered = true;
        work.leftLocalLightShadowFlags = 0u;
        return;
    }
    if (work.slot == kKatanaStereoRightSlot && work.colorEyes == 1u &&
        reinterpret_cast<const void*>(ctx.rdx) == work.pair->views[1] &&
        ActiveVrRuntimeOptions().sharedShadowsEnabled &&
        work.leftLocalLightShadowRendered && work.rightLocalLightsShared) {
        ctx.rdx = 0u;
        stereo_perf::localShadowsShared.Add();
        if (!loggedSharedLocalLightShadows.exchange(true, std::memory_order_acq_rel)) {
            Log("Katana shared left-eye LightPass local point/spot shadow maps with the native right eye (unified light lists).");
        }
    }
}

void ShareStereoLocalLightShadowsDx12(SafetyHookContext& ctx) noexcept {
    auto& work = recording;
    if (!work.pair || !work.context || !ctx.rbp || !ctx.rdx ||
        reinterpret_cast<const void*>(ctx.rdi) != work.scene.package ||
        ReadAt<const void*>(ctx.rbp + 0x8) != work.context) {
        return;
    }
    // LightPass #28 DX12 path (0x1FAA2C0, active when ([ctx+0x774] & 3) == 1)
    // renders point/spot local-light shadows into slot 0's shared shadow atlases
    // and populates renderContext+0xB0 shadow matrices for Left's light lists, then
    // ORs 0x800/0x1000 into [renderContext+0x780]. Right skips duplicate rendering
    // only after StereoLocalLightListSwap binds Left's exact light lists onto Right.
    if (work.slot == 0u && work.colorEyes == 0u &&
        reinterpret_cast<const void*>(ctx.rdx) == work.pair->views[0]) {
        work.leftLocalLightShadowRendered = true;
        work.leftLocalLightShadowFlags = 0u;
        return;
    }
    if (work.slot == kKatanaStereoRightSlot && work.colorEyes == 1u &&
        reinterpret_cast<const void*>(ctx.rdx) == work.pair->views[1] &&
        ActiveVrRuntimeOptions().sharedShadowsEnabled &&
        work.leftLocalLightShadowRendered && work.rightLocalLightsShared) {
        if (work.leftLocalLightShadowFlags != 0u) {
            constexpr std::size_t kRenderContextFlagsOffset = 0x780;
            auto flags = Read<std::uint32_t>(work.context, kRenderContextFlagsOffset);
            flags |= work.leftLocalLightShadowFlags;
            std::memcpy(const_cast<std::byte*>(static_cast<const std::byte*>(work.context)) +
                            kRenderContextFlagsOffset,
                        &flags, sizeof(flags));
        }
        ctx.rdx = 0u;
        stereo_perf::localShadowsShared.Add();
        if (!loggedSharedLocalLightShadows.exchange(true, std::memory_order_acq_rel)) {
            Log("Katana shared left-eye LightPass local point/spot shadow maps with the native right eye (unified light lists).");
        }
    }
}

void RecordLeftLocalLightShadowFlagsDx12(SafetyHookContext& ctx) noexcept {
    auto& work = recording;
    if (!work.pair || !work.context || !ctx.rbp || work.slot != 0u || work.colorEyes != 0u ||
        !work.leftLocalLightShadowRendered ||
        ReadAt<const void*>(ctx.rbp - 0x30) != work.scene.package ||
        ReadAt<const void*>(ctx.rbp + 0x8) != work.context) {
        return;
    }
    constexpr std::size_t kRenderContextFlagsOffset = 0x780;
    constexpr std::uint32_t kLocalLightShadowFlagMask = 0x1800u;
    work.leftLocalLightShadowFlags =
        Read<std::uint32_t>(work.context, kRenderContextFlagsOffset) & kLocalLightShadowFlagMask;
}

void ShareStereoDirectionalShadow(SafetyHookContext& ctx) noexcept {
    auto& work = recording;
    if (!work.pair || !work.context || !ctx.rax || !gameImage) {
        return;
    }
    if (work.slot == 0) {
        if (reinterpret_cast<const void*>(ctx.r15) != work.pair->views[0]) {
            return;
        }
        if (ReadAt<const void*>(ctx.rax) == gameImage + kWorldShadowRendererVtable) {
            work.leftShadowWrapper = Read<const void*>(work.pair->views[0], kViewShadowWrapperOffset);
            work.leftShadowRenderer = reinterpret_cast<const void*>(ctx.rax);
        }
        return;
    }
    if (work.slot == kKatanaStereoRightSlot && reinterpret_cast<const void*>(ctx.r15) == work.pair->views[1]) {
        if (work.rightShadowShared && reinterpret_cast<const void*>(ctx.rax) == work.leftShadowRenderer) {
            // [rbp+0x1C0] already holds the valid leftShadowRenderer stored at
            // 0x1EF10AA; zeroing rax takes Katana's native je 0x1EF1BBC branch
            // to skip duplicate right-eye Freeze (static) and Normal (dynamic)
            // directional sun CSM passes while allowing Right's private
            // SubLightShadow ([+0x30..+0x48]) and TertiaryShadow ([+0x50])
            // passes to run normally for slot 6.
            ctx.rax = 0;
            stereo_perf::shadowsShared.Add();
            if (!loggedSharedStereoShadows.exchange(true, std::memory_order_acq_rel)) {
                Log("Katana shared left-eye directional sun shadow maps with the native right eye (static shadow cache preserved; sub-light/local shadows remain per eye).");
            }
        } else {
            stereo_perf::shadowsPerEye.Add();
        }
    }
}

void RearmShadowGlobalReset(SafetyHookContext& ctx) noexcept {
    if (!recording.pair || !ctx.rcx) {
        return;
    }
    // 0xCBB5C0 checks global singleton [0x143C163B8]+0x1d and clears it to 0
    // after resetting shadow cascades on the left eye, starving the right eye.
    constexpr std::size_t kPendingResetOffset = 0x1d;
    const auto serial = recording.pair->frameSerial;
    if (recording.slot == 0) {
        if (ReadAt<std::uint8_t>(ctx.rcx + kPendingResetOffset) != 0) {
            rearmShadowSingleton = ctx.rcx;
            rearmShadowFrameSerial = serial;
        }
    } else if (recording.slot == kKatanaStereoRightSlot && serial != 0 &&
               rearmShadowFrameSerial == serial && ctx.rcx == rearmShadowSingleton) {
        constexpr std::uint8_t kPending = 1;
        std::memcpy(reinterpret_cast<void*>(ctx.rcx + kPendingResetOffset), &kPending, sizeof(kPending));
        rearmShadowFrameSerial = 0;
        if (FirstReport(Stage::ShadowGlobalResetRearmed)) {
            Log("Katana re-armed the global shadow cascade reset flag for the native right eye.");
        }
    }
}

void IsolateWorldShadowKey(SafetyHookContext& ctx) noexcept {
    if (!recording.pair || !ctx.rbx || !gameImage) {
        return;
    }
    // 0xCB752C compares [rbx+0xdb8] against one function-static key at
    // 0x3C42744 shared across eyes, causing the right eye to skip cascade
    // invalidation whenever the left eye just updated the static key.
    constexpr std::size_t kSharedShadowKeyRva = 0x3c42744;
    constexpr std::size_t kRendererShadowKeyOffset = 0xdb8;
    const bool isRightEye = recording.slot == kKatanaStereoRightSlot;
    const std::size_t eye = isRightEye ? 1u : 0u;
    const auto currentKey = ReadAt<std::uint32_t>(ctx.rbx + kRendererShadowKeyOffset);
    if (!staticShadowCacheState.ShouldIsolateWorldShadowKey(
            ActiveVrRuntimeOptions().sharedShadowsEnabled, isRightEye)) {
        eyeWorldShadowKeys[eye] = currentKey;
        eyeWorldShadowKeyInit[eye] = true;
        return;
    }
    const std::uint32_t previousKey = eyeWorldShadowKeyInit[eye] ? eyeWorldShadowKeys[eye] : (currentKey ^ 1u);
    auto* sharedKey = const_cast<std::byte*>(gameImage + kSharedShadowKeyRva);
    std::memcpy(sharedKey, &previousKey, sizeof(previousKey));
    eyeWorldShadowKeys[eye] = currentKey;
    eyeWorldShadowKeyInit[eye] = true;
    if (FirstReport(Stage::WorldShadowKeyIsolated)) {
        Log("Katana isolated the static world-shadow invalidation key per stereo eye.");
    }
}

void SupplyVolFogRightSkyLight(SafetyHookContext& ctx) noexcept {
    const auto& work = recording;
    if (!work.pair || work.slot != kKatanaStereoRightSlot ||
        static_cast<std::uint32_t>(ctx.rbx) != kKatanaStereoRightSlot || ctx.r12 != 0 ||
        reinterpret_cast<const void*>(ctx.rsi) != work.scene.package) {
        return;
    }
    // 0x1ED1790 aborts the entire volumetric fog pass if total light count == 0.
    // Supply slot 0's directional light when slot 6 has none yet.
    const auto* sunEntry = Read<const void*>(work.pair->views[0], kSkyLight);
    if (HasSkyLight(sunEntry)) {
        ctx.r12 = Read<std::uintptr_t>(sunEntry, 8);
        if (FirstReport(Stage::VolFogRightSkyLight)) {
            Log("Katana supplied the primary directional light to right-eye VolumetricFog.");
        }
    }
}

void EnableVolFogRightPointShadow(SafetyHookContext& ctx) noexcept {
    if (recording.pair && recording.slot == kKatanaStereoRightSlot &&
        static_cast<std::uint32_t>(ctx.rax) == kKatanaStereoRightSlot) {
        // 0x1CAB6E0 disables point-light shadows in VolumetricFog for slots 1..15.
        ctx.rax = 0;
        if (FirstReport(Stage::VolFogRightSubLightSlot)) {
            Log("Katana enabled right-eye point-light shadows in VolumetricFog.");
        }
    }
}

void ControlVolumetricFogStereoTemporal(SafetyHookContext& ctx) noexcept {
    if (!recording.pair || !ctx.rbx || !ctx.rsi || !ctx.r14) {
        return;
    }
    const std::size_t eye = recording.slot == kKatanaStereoRightSlot ? 1u : 0u;
    const std::span<const std::byte, 64> viewMatrix{
        reinterpret_cast<const std::byte*>(ctx.rsi + 0x70), 64};
    const std::span<const std::byte, 16> eyePosition{
        reinterpret_cast<const std::byte*>(ctx.rsi), 16};
    const auto decision = volFogTemporalController.Evaluate(
        eye, ctx.r14, recording.pair->frameSerial, viewMatrix, eyePosition, ctx.xmm12.f32[0]);
    ctx.xmm12.f32[0] = decision.temporalFactor;
    if (decision.disableJitter) {
        ctx.rbp = 0xffffffffu;
    }
    if (decision.sharedStateFallback) {
        if (!loggedVolFogSharedStateFallback.exchange(true, std::memory_order_acq_rel)) {
            Log("Katana detected shared VolumetricFogState across stereo eyes and fell back to fresh-frame mode.");
        }
    } else if (decision.temporalFactor > 0.0f) {
        if (FirstReport(Stage::VolFogSeparateStateKept)) {
            Log("Katana preserved per-eye motion-adaptive VolumetricFog temporal smoothing and 4x4 Halton jitter across independent stereo VolFogStates.");
        }
    } else if (FirstReport(Stage::VolumetricFogStereoFresh)) {
        Log("Katana reset VolumetricFog temporal history cleanly on rapid HMD turn or fresh frame to avoid border light ghosting.");
    }
}

void ClearCheckSkip10(SafetyHookContext& ctx) noexcept {
    if (!recording.pair) {
        return;
    }
    // CheckSkipType=10 sets bit 31 of r10d on frame 1 and permanently skips
    // SSSS, Refraction, TranslucentSpecular, and RLR clears on subsequent runs.
    if ((ctx.r10 & 0x80000000u) != 0) {
        ctx.r10 &= ~std::uintptr_t{0x80000000u};
        if (FirstReport(Stage::CheckSkip10Cleared)) {
            Log("Katana cleared CheckSkipType=10 one-shot latch so per-eye buffer clears always run.");
        }
    }
}

void BypassCheckSkip12(SafetyHookContext& ctx) noexcept {
    if (!recording.stack || !gameImage || reinterpret_cast<const void*>(ctx.r8) != recording.context) {
        return;
    }
    // CheckSkipType=12 skips HdrOutput Mode=3 and main UI_Node (0x0023cdd4)
    // whenever [context+0x788] has the nested DualView bit set. Jump to the
    // no-skip target (0x1CA0B78) on BOTH Frame 1 (mono warmup) and stereo eyes
    // so #318's 5K offscreen RT is always popped by #331 before LeaveWrapper.
    ctx.rip = reinterpret_cast<std::uintptr_t>(gameImage + 0x1ca0b78);
    if (FirstReport(Stage::CheckSkip12Bypassed)) {
        Log("Katana enabled HdrOutput Mode=3 and main HUD pass inside nested DualView.");
    }
}

void FallbackRightDecalRoad(SafetyHookContext& ctx) noexcept {
    const auto& work = recording;
    if (!work.pair || work.slot != kKatanaStereoRightSlot ||
        static_cast<std::uint32_t>(ctx.rdx) != kKatanaStereoRightSlot || !ctx.rcx) {
        return;
    }
    const auto kind = static_cast<std::uint32_t>(ctx.r8);
    if (kind > 3u) {
        return;
    }
    const auto* rightView = View(reinterpret_cast<const void*>(ctx.rcx), kKatanaStereoRightSlot);
    const std::size_t ptrOffset = 0x3c88u + static_cast<std::size_t>(kind) * sizeof(void*);
    if (!rightView || Read<const void*>(rightView, ptrOffset) == nullptr) {
        ctx.rdx = 0;
        if (FirstReport(Stage::DecalRoadFallback)) {
            Log("Katana fell back to slot 0 road/decal targets for the native right eye.");
        }
    }
}

void MirrorVfxSlotOpacity(SafetyHookContext& ctx, std::uint32_t slot, std::uintptr_t flagsPtr,
                          std::uintptr_t effectObj) noexcept {
    // 0x2190EA0 / 0x21913F0 run on scene job worker threads (called from
    // 0x1EA5D14 / 0x1EA63D8) where thread_local recording.pair is always null.
    // Gate on cross-thread ready + live 3D stereo state instead.
    if (!ready.load(std::memory_order_acquire) || IsKatanaFlat2dPresentation() ||
        !flagsPtr || !effectObj) {
        return;
    }
    if ((ReadAt<std::uint32_t>(flagsPtr + 0x24) & 0x80u) == 0) {
        return;
    }
    std::size_t sourceOffset = 0;
    if (slot == kKatanaStereoRightSlot) {
        sourceOffset = 0x648;
        ctx.xmm0.f32[0] = ReadAt<float>(effectObj + sourceOffset);
    } else if (slot == kKatanaEffectsRightSlot) {
        sourceOffset = 0x648 + sizeof(float);
        // Preserve right-eye View 1 opacity if left eye faded out at the nasal edge.
        ctx.xmm0.f32[0] = std::fmax(ctx.xmm0.f32[0], ReadAt<float>(effectObj + sourceOffset));
    } else {
        return;
    }
    if (FirstReport(Stage::VfxSlotOpacityMirrored)) {
        Log("Katana mirrored per-view-slot VFX opacity from primary eye to right eye.");
    }
}

void MirrorVfxSlotOpacityA(SafetyHookContext& ctx) noexcept {
    MirrorVfxSlotOpacity(ctx, static_cast<std::uint32_t>(ctx.rcx), ctx.rdx, ctx.r9);
}

void MirrorVfxSlotOpacityB(SafetyHookContext& ctx) noexcept {
    MirrorVfxSlotOpacity(ctx, static_cast<std::uint32_t>(ctx.rbp), ctx.rbx, ctx.rsi);
}

void WidenOldEffectEmitterCullFrustum(SafetyHookContext& ctx) noexcept {
    if (!ready.load(std::memory_order_acquire) || !ctx.rsp || ctx.rdx != ctx.rsp + 0x110) {
        return;
    }
    // 0x241F100 (OldEffect::IsEmitterCulled, called at 0x21902EA, 0x2190CE4,
    // 0x24656B3) copied headerless CameraFields onto [rsp+0x20..+0x16F] (view at
    // [rsp+0x90], viewProj at [rsp+0x110]) and is about to extract a tight
    // single-eye frustum via Frustum::SetFromViewProj (0x24D2740) at 0x241F23C.
    // Substitute the shared 1.60x binocular union ViewProjection for BOTH eyes
    // so arrow-rain barrages and wide VFX emitters never appear in only one eye
    // or get prematurely culled at asymmetric eye edges.
    std::array<std::byte, 64> unionVp{};
    const std::span<const std::byte, 64> eyeView{
        reinterpret_cast<const std::byte*>(ctx.rsp + 0x90), 64};
    if (!TryGetKatanaBinocularCullViewProj(eyeView, unionVp)) {
        return;
    }
    std::memcpy(reinterpret_cast<void*>(ctx.rdx), unionVp.data(), unionVp.size());
    if (!loggedOldEffectEmitterCullBinocular.exchange(true, std::memory_order_acq_rel)) {
        Log("Katana widened OldEffect::IsEmitterCulled (0x241F23C) to shared binocular union frustum for both eyes.");
    }
}

void EnableRightOldEffectPass(SafetyHookContext& ctx) noexcept {
    if (!recording.pair || recording.slot != kKatanaStereoRightSlot || !ctx.rbp || !ctx.r14 || !gameImage) {
        return;
    }
    // 0x1F9C415 gates the [r14+0x130]==2 OldEffect VFX pass on slot == 0 only.
    // Skip straight to 0x1F9C424 without disturbing rdi (0) or [rbp-0x68].
    if (ReadAt<std::uint32_t>(ctx.rbp - 0x68) == kKatanaStereoRightSlot &&
        ReadAt<std::uint32_t>(ctx.r14 + 0x130) == 2u) {
        ctx.rip = reinterpret_cast<std::uintptr_t>(gameImage + 0x1f9c424);
        if (FirstReport(Stage::OldEffectRightSlot)) {
            Log("Katana enabled slot-6 right-eye execution for OldEffect VFX pass.");
        }
    }
}

void FixApplyAspect(SafetyHookContext& ctx) noexcept {
    const auto& work = recording;
    constexpr float kSixteenByNine = 16.0f / 9.0f;
    if (!ctx.rbp) {
        return;
    }
    if (!work.pair) {
        if (!IsKatanaFlat2dPresentation()) {
            return;
        }
        const auto xr = GetKatanaXrRenderExtent();
        if (xr.width == 0u || xr.height == 0u) {
            return;
        }
        const auto rtWidth = ReadAt<std::uint32_t>(ctx.rbp + 0x1f88);
        const auto rtHeight = ReadAt<std::uint32_t>(ctx.rbp + 0x1f8c);
        if (rtWidth != xr.width || rtHeight != xr.height) {
            return;
        }
        const float rtAspect = static_cast<float>(rtWidth) / static_cast<float>(rtHeight);
        if (std::fabs(rtAspect - kSixteenByNine) <= 0.02f) {
            return;
        }
        const float current = ReadAt<float>(ctx.rbp - 0x0c);
        if (std::fabs(current - rtAspect) <= 1.0e-4f) {
            std::memcpy(reinterpret_cast<void*>(ctx.rbp - 0x0c), &kSixteenByNine, sizeof(kSixteenByNine));
        }
        return;
    }
    if (work.applyEyes == 0 || ReadAt<std::uint32_t>(ctx.rbp - 0x78) != work.slot) {
        return;
    }
    const auto aspect = ActiveStereoEyeAspect();
    if (!aspect) {
        return;
    }
    const auto rtWidth = ReadAt<std::uint32_t>(ctx.rbp + 0x1f88);
    const auto rtHeight = ReadAt<std::uint32_t>(ctx.rbp + 0x1f8c);
    if (rtWidth == 0 || rtHeight == 0) {
        return;
    }
    const float rtAspect = static_cast<float>(rtWidth) / static_cast<float>(rtHeight);
    const float current = ReadAt<float>(ctx.rbp - 0x0c);
    // Replace both RT_w/RT_h and hardcoded 16:9 viewport-aspect modes with the
    // true VR eye aspect, leaving constant modes (1.0f / 3.333f) intact.
    if (std::fabs(current - rtAspect) <= 1.0e-4f || std::fabs(current - kSixteenByNine) <= 1.0e-4f) {
        const float value = *aspect;
        std::memcpy(reinterpret_cast<void*>(ctx.rbp - 0x0c), &value, sizeof(value));
        if (FirstReport(Stage::ApplyAspectFixed)) {
            Log("Katana matched Apply post-process aspect parameter (0x6e) to the VR eye aspect.");
        }
    }
}

void FixGlareHardcodedAspect(SafetyHookContext& ctx) noexcept {
    const auto aspect = ActiveStereoEyeAspect();
    if (!aspect) {
        return;
    }
    constexpr float kSixteenByNine = 16.0f / 9.0f;
    if (std::fabs(ctx.xmm0.f32[0] - kSixteenByNine) <= 1.0e-4f) {
        ctx.xmm0.f32[0] = *aspect;
        if (FirstReport(Stage::GlareAspectFixed)) {
            Log("Katana replaced hardcoded 16:9 glare/lens-flare aspect ratio with the VR eye aspect.");
        }
    }
}

void IsolateSunProjPosHistory(SafetyHookContext& ctx) noexcept {
    const auto& work = recording;
    if (!work.pair || !ctx.rdi || !ctx.rsi || !ctx.rsp) {
        return;
    }
    const auto frameOwner = ReadAt<std::uintptr_t>(ctx.rsp + 0x38);
    if (!frameOwner) {
        return;
    }
    const auto currentFrame = ReadAt<std::uint32_t>(frameOwner + 0x1cd0);
    const std::size_t eye = work.slot == kKatanaStereoRightSlot ? 1u : 0u;

    auto liveLastFrame = ReadAt<std::uint32_t>(ctx.rdi + 0x54);
    std::array<std::byte, 64> livePrevVP{};
    std::array<std::byte, 64> liveCurVP{};
    std::array<std::byte, 64> incomingVP{};
    std::memcpy(livePrevVP.data(), reinterpret_cast<const void*>(ctx.rdi + 0x60), livePrevVP.size());
    std::memcpy(liveCurVP.data(), reinterpret_cast<const void*>(ctx.rdi + 0xa0), liveCurVP.size());
    std::memcpy(incomingVP.data(), reinterpret_cast<const void*>(ctx.rsi), incomingVP.size());

    AcquireSRWLockExclusive(&sunProjLock);
    const bool switched =
        sunProjBank.SwitchEye(ctx.rdi, eye, currentFrame, incomingVP, liveLastFrame, livePrevVP, liveCurVP);
    ReleaseSRWLockExclusive(&sunProjLock);
    if (!switched) {
        return;
    }
    std::memcpy(reinterpret_cast<void*>(ctx.rdi + 0x54), &liveLastFrame, sizeof(liveLastFrame));
    std::memcpy(reinterpret_cast<void*>(ctx.rdi + 0x60), livePrevVP.data(), livePrevVP.size());
    std::memcpy(reinterpret_cast<void*>(ctx.rdi + 0xa0), liveCurVP.data(), liveCurVP.size());
    if (FirstReport(Stage::SunProjPosIsolated)) {
        Log("Katana isolated per-eye temporal ViewProjection history for sun-glare/lens-flare passes.");
    }
}

void IsolateMotionBlurHistory(SafetyHookContext& ctx) noexcept {
    const auto& work = recording;
    if (!ready.load(std::memory_order_acquire) || !work.pair || !ctx.rsi || !ctx.rbp) {
        return;
    }
    // 0x289BDAA is plMotionBlur's singleton temporal ViewProjection update:
    //   [rsi+0x14] = lastFrame, [rsi+0x20..+0x5F] = prevVP, [rsi+0x60..+0x9F] = curVP,
    //   [rbp-0x79] = renderCtx (+0x1CD0 = currentFrame), [rbp+0x67] = incoming VP*.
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
    if (!loggedMotionBlurHistory.exchange(true, std::memory_order_acq_rel)) {
        Log("Katana isolated per-eye temporal ViewProjection history for plMotionBlur.");
    }
}

void MaskMeshletResolveLodSlot(SafetyHookContext& ctx) noexcept {
    if (!ready.load(std::memory_order_acquire) || !recording.context ||
        reinterpret_cast<const void*>(ctx.rdi) != recording.context) {
        return;
    }
    if ((ctx.r15 & kNestedView) != 0) {
        ctx.r15 &= ~std::uintptr_t{kNestedView};
        if (FirstReport(Stage::MeshletDualViewSlotFixed)) {
            Log("Katana masked the DualView nested-slot bit for meshlet LOD and HiZ passes.");
        }
    }
}

void MaskMeshletHiZSlot(SafetyHookContext& ctx) noexcept {
    if (!ready.load(std::memory_order_acquire) || !recording.context ||
        reinterpret_cast<const void*>(ctx.rdi) != recording.context) {
        return;
    }
    if ((ctx.rax & kNestedView) != 0) {
        ctx.rax &= ~std::uintptr_t{kNestedView};
        if (FirstReport(Stage::MeshletDualViewSlotFixed)) {
            Log("Katana masked the DualView nested-slot bit for meshlet LOD and HiZ passes.");
        }
    }
}


void EnableDeferredRightPointShadow(SafetyHookContext& ctx) noexcept {
    if (!recording.pair || recording.slot != kKatanaStereoRightSlot) {
        return;
    }
    const auto slot = static_cast<std::uint32_t>(ctx.rcx);
    const auto mapped = RemapRightPointLightShadowSlot(true, recording.slot, slot);
    if (mapped != slot) {
        ctx.rcx = mapped;
        if (FirstReport(Stage::DeferredPointLightShadowRight)) {
            Log("Katana enabled DeferredLighting point-light shadow atlas for the native right eye.");
        }
    }
}

void EnableHelperRightPointShadow(SafetyHookContext& ctx) noexcept {
    if (!recording.pair || recording.slot != kKatanaStereoRightSlot) {
        return;
    }
    const auto slot = static_cast<std::uint32_t>(ctx.rdx);
    const auto mapped = RemapRightPointLightShadowSlot(true, recording.slot, slot);
    if (mapped != slot) {
        ctx.rdx = mapped;
        if (FirstReport(Stage::DeferredPointLightShadowRight)) {
            Log("Katana enabled DeferredLighting point-light shadow atlas for the native right eye.");
        }
    }
}

void FixSsaoRayParam1(SafetyHookContext& ctx) noexcept {
    if (!ready.load(std::memory_order_acquire) || !ctx.rbp || !ctx.rdi || ctx.r8 != ctx.rdi + 0x1340) {
        return;
    }
    const auto* projection = reinterpret_cast<const std::byte*>(ctx.rbp + 0x320);
    std::array<float, 4> ray{};
    const bool applied = ComputeKatanaAsymmetricUvToViewRay({projection, 16 * sizeof(float)}, ray);
    RecordKatanaAsymHookEvent(asym_probe::AsymHookId::SsaoRay1, applied, !applied);
    if (applied) {
        std::memcpy(reinterpret_cast<void*>(ctx.r8), ray.data(), sizeof(ray));
        if (!loggedSsaoAsymmetricRays.exchange(true, std::memory_order_acq_rel)) {
            Log("Katana applied asymmetric VR projection rays to SSAO depth reconstruction.");
        }
    }
}

void FixSsaoRayParam2(SafetyHookContext& ctx) noexcept {
    if (!ready.load(std::memory_order_acquire) || !ctx.rbp) {
        return;
    }
    const auto* projection = reinterpret_cast<const std::byte*>(ctx.rbp + 0x320);
    std::array<float, 4> ray{};
    const bool applied = ComputeKatanaAsymmetricUvToViewRay({projection, 16 * sizeof(float)}, ray);
    RecordKatanaAsymHookEvent(asym_probe::AsymHookId::SsaoRay2, applied, !applied);
    if (applied) {
        std::memcpy(ctx.xmm9.f32, ray.data(), sizeof(ray));
        if (!loggedSsaoAsymmetricRays.exchange(true, std::memory_order_acq_rel)) {
            Log("Katana applied asymmetric VR projection rays to SSAO depth reconstruction.");
        }
    }
}

template <asym_probe::AsymHookId HookId>
void FixClusterLightFrustum(SafetyHookContext& ctx) noexcept {
    if (!ready.load(std::memory_order_acquire) || !ctx.rdi || !ctx.rbp || ctx.rdx != ctx.rbp - 0x29) {
        return;
    }
    auto* tempProjection = reinterpret_cast<std::byte*>(ctx.rdx);
    const auto* sourceProjection = reinterpret_cast<const std::byte*>(ctx.rdi + 0xb0);
    const bool applied = ApplyKatanaAsymmetricFrustumLens({tempProjection, 16 * sizeof(float)},
                                                          {sourceProjection, 16 * sizeof(float)});
    RecordKatanaAsymHookEvent(HookId, applied, !applied);
    if (applied && !loggedClusterAsymmetricFrustum.exchange(true, std::memory_order_acq_rel)) {
        Log("Katana preserved asymmetric VR frustum offsets for clustered light culling.");
    }
}

template <std::ptrdiff_t DstOffset>
void StabilizeShadowMasterCamera(SafetyHookContext& ctx) noexcept {
    if (!ready.load(std::memory_order_acquire) || !ctx.rbp || !ctx.rbx) {
        return;
    }
    constexpr std::size_t kSlotIndex = (DstOffset == 0x190) ? 0u : 1u;
    auto& slot = stabilizedShadowMasterCams[kSlotIndex];
    slot.valid = false;
    std::array<std::byte, 48> gameplayEyeAtUp{};
    if (!TryGetKatanaGameplayEyeAtUp(ctx.rbx, gameplayEyeAtUp)) {
        return;
    }
    const auto dstAddr = static_cast<std::uintptr_t>(ctx.rbp + DstOffset);
    auto* dstCam = reinterpret_cast<std::byte*>(dstAddr);
    if (StabilizeKatanaShadowCamera({dstCam, 0x162}, gameplayEyeAtUp, false)) {
        slot.address = dstAddr;
        std::memcpy(slot.viewMatrix.data(), dstCam + 0x80, slot.viewMatrix.size());
        slot.valid = true;
        if (!loggedShadowCameraStabilized.exchange(true, std::memory_order_acq_rel)) {
            Log("Katana stabilized ShadowMaster and CSM shadow cameras against HMD pitch, roll, and asymmetric frustum shifts.");
        }
    }
}

enum class ShadowSrcCamReg : std::uint8_t { Rdi, Rsi };

template <std::ptrdiff_t DstOffset, ShadowSrcCamReg SrcReg>
void StabilizeShadowBuilderCamera(SafetyHookContext& ctx) noexcept {
    if (!ready.load(std::memory_order_acquire) || !ctx.rbp) {
        return;
    }
    const std::uintptr_t srcView = SrcReg == ShadowSrcCamReg::Rdi ? ctx.rdi : ctx.rsi;
    if (!srcView) {
        return;
    }
    const std::span<const std::byte, 64> srcViewMatrix{reinterpret_cast<const std::byte*>(srcView + 0x80), 64};
    for (const auto& entry : stabilizedShadowMasterCams) {
        if (entry.valid && entry.address == srcView &&
            std::memcmp(srcViewMatrix.data(), entry.viewMatrix.data(), entry.viewMatrix.size()) == 0) {
            // srcView is ShadowMaster's already-stabilized stack copy ([rbp+0x190] or
            // [rbp+0x3c80]). Skip re-stabilizing so the yaw Hermite ramp and shadow
            // cuboid are never applied twice.
            return;
        }
    }
    std::array<std::byte, 48> gameplayEyeAtUp{};
    if (!TryGetKatanaGameplayEyeAtUpForCamera(srcView, srcViewMatrix, gameplayEyeAtUp)) {
        return;
    }
    auto* dstCam = reinterpret_cast<std::byte*>(ctx.rbp + DstOffset);
    if (StabilizeKatanaShadowCamera({dstCam, 0x162}, gameplayEyeAtUp) &&
        !loggedShadowCameraStabilized.exchange(true, std::memory_order_acq_rel)) {
        Log("Katana stabilized ShadowMaster and CSM shadow cameras against HMD pitch, roll, and asymmetric frustum shifts.");
    }
}

void DedupRightComputeSkinning(SafetyHookContext& ctx) noexcept {
    auto& work = recording;
    if (!work.pair || !work.context || !ctx.rsp) {
        return;
    }
    // #012 ComputeSkinning inner loop (0x1E8F560): main camera calls at 0x1EF6F21
    // pass arg5 ([rsp+0xB0]) = 0, disabling Katana's native per-mesh-part
    // lastSkinnedFrame[frame&1][part] == renderCtx->frameNumber check at 0x1E963D4.
    // Enabling arg5 = 1 on Right Eye skips duplicate GPU compute skinning for every
    // soldier/hero already skinned by Left Eye while still skinning right-edge-only
    // meshes absent from Left Eye's frustum.
    if (work.slot == 0u && work.colorEyes == 0u) {
        work.leftComputeSkinningRan = true;
        return;
    }
    if (work.slot == kKatanaStereoRightSlot && work.colorEyes == 1u && work.leftComputeSkinningRan) {
        constexpr std::size_t kCountStackOffset = 0xa8;
        constexpr std::size_t kSkipFlagStackOffset = 0xb0;
        if (ReadAt<std::uint32_t>(ctx.rsp + kCountStackOffset) == 0u) {
            return;
        }
        auto* skipFlag = reinterpret_cast<std::uint8_t*>(ctx.rsp + kSkipFlagStackOffset);
        if (*skipFlag == 0u) {
            *skipFlag = 1u;
            stereo_perf::skinningDeduped.Add();
            if (!loggedSkinningDedup.exchange(true, std::memory_order_acq_rel)) {
                Log("Katana enabled native per-mesh ComputeSkinning frame deduplication for the right eye.");
            }
        }
    }
}

void SkipRightShadowComputeSkinning(SafetyHookContext& ctx) noexcept {
    const auto& work = recording;
    if (!work.pair || !work.context || ctx.rax == 0u || work.slot != kKatanaStereoRightSlot ||
        work.colorEyes != 1u || !work.rightShadowShared ||
        reinterpret_cast<const void*>(ctx.rdi) != work.pair->views[1]) {
        return;
    }
    // 0x1EF6F60 gates #012's 4-cascade directional sun shadow-caster skinning loop
    // ([view+0x3A60] indices 2..5 and 15..18). When Right Eye shares Left's directional
    // sun CSM maps, skip this loop cleanly while preserving 0x2656EA0/0x1F31B10 cleanup.
    ctx.rax = 0u;
    stereo_perf::skinningShadowSkipped.Add();
    if (!loggedSkinningShadowSkip.exchange(true, std::memory_order_acq_rel)) {
        Log("Katana skipped redundant right-eye directional shadow-caster ComputeSkinning.");
    }
}

void DedupRightSimulationMesh(SafetyHookContext& ctx) noexcept {
    auto& work = recording;
    if (!work.pair || !work.context || ctx.rcx == 0u || ctx.r13 == 0u) {
        return;
    }
    // #013 SimulationMeshUpdate (0x1E96770 -> 0x25BDB90) checks only that the mesh
    // was skinned this frame and otherwise re-dispatches GPU cloth/hair simulation
    // a second time on Right Eye into the shared skinned vertex buffer. Deduplicate
    // per (rcx = skinned mesh instance binding, r13 = SimulationMesh object) so
    // shared characters simulate 1x/frame while right-edge-only meshes still run.
    if (work.slot == 0u && work.colorEyes == 0u) {
        work.leftSimulatedMeshes.Insert(ctx.rcx, ctx.r13);
        return;
    }
    if (work.slot == kKatanaStereoRightSlot && work.colorEyes == 1u &&
        work.leftSimulatedMeshes.Contains(ctx.rcx, ctx.r13)) {
        ctx.r13 = 0u;
        stereo_perf::simMeshesDeduped.Add();
        if (!loggedSimMeshDedup.exchange(true, std::memory_order_acq_rel)) {
            Log("Katana deduplicated right-eye SimulationMeshUpdate GPU cloth/hair compute dispatches.");
        }
    }
}

void ShareStereoTerrainAtlasA(SafetyHookContext& ctx) noexcept {
    auto& work = recording;
    if (!work.pair || !work.context || ctx.rax == 0u || ctx.r8 == 0u ||
        reinterpret_cast<const void*>(ctx.rdi) != work.scene.package) {
        return;
    }
    // #023 TerrainA (0x1EE9A10 -> 0x21A4350 -> 0x21A43E0) stamps world-space rect
    // updates into 5 shared terrain render targets ([entry+0x00..+0x20]) without
    // reading any eye camera matrix or draining the list. Skip Right Eye only when
    // its RT pointers and rect descriptors match Left Eye bit-for-bit.
    const auto slot = static_cast<std::uint32_t>(ctx.rsi);
    if (work.slot == 0u && work.colorEyes == 0u && slot == 0u &&
        reinterpret_cast<const void*>(ctx.rcx) == work.pair->views[0]) {
        work.leftTerrainAtlasSig = ComputeTerrainAtlasSignature(reinterpret_cast<const void*>(ctx.rax));
        return;
    }
    if (work.slot == kKatanaStereoRightSlot && work.colorEyes == 1u &&
        slot == kKatanaStereoRightSlot &&
        reinterpret_cast<const void*>(ctx.rcx) == work.pair->views[1] &&
        work.leftTerrainAtlasSig.has_value()) {
        const auto rightSig = ComputeTerrainAtlasSignature(reinterpret_cast<const void*>(ctx.rax));
        if (rightSig.has_value() && *rightSig == *work.leftTerrainAtlasSig) {
            ctx.r8 = 0u;
            stereo_perf::terrainAtlasShared.Add();
            if (!loggedTerrainAtlasShare.exchange(true, std::memory_order_acq_rel)) {
                Log("Katana shared left-eye #023 TerrainA world-space atlas updates with the native right eye.");
            }
        }
    }
}


constexpr std::uint8_t kLocalLightShadowGateBytes[]{
    0x48, 0x85, 0xd2, 0x0f, 0x84, 0xc1, 0x3f, 0x00, 0x00, 0x48, 0x8d, 0x8d, 0x80, 0x06, 0x00, 0x00,
};
constexpr std::uint8_t kLocalLightShadowDx12GateBytes[]{
    0x48, 0x85, 0xd2, 0x0f, 0x84, 0x12, 0x36, 0x00, 0x00, 0x48, 0x8d, 0x8d, 0x50, 0x05, 0x00, 0x00,
};
constexpr std::uint8_t kLocalLightShadowDx12TailBytes[]{
    0x48, 0x8b, 0x8d, 0xb0, 0x00, 0x00, 0x00, 0x41, 0x0f, 0x28, 0xc8, 0xe8, 0xde, 0x44, 0xf8, 0xff,
};
constexpr std::uint8_t kWorldShadowMainGateBytes[]{
    0x48, 0x85, 0xc0, 0x0f, 0x84, 0x02, 0x0b, 0x00, 0x00, 0x48, 0x05, 0x50, 0x02, 0x00, 0x00,
};
constexpr std::uint8_t kShadowCascadeCacheOob[]{
    0xe8, 0x88, 0x7f, 0xdc, 0xfe, 0x8b, 0x93, 0x60, 0x05, 0x00, 0x00, 0x4c, 0x8d, 0x83,
};
constexpr std::uint8_t kPointShadowSlot[]{
    0x48, 0x83, 0xec, 0x28, 0x41, 0x8d, 0x40, 0xff, 0x83, 0xf8, 0x0e, 0x76, 0x14,
};
constexpr std::uint8_t kSpotShadowSlot[]{
    0x41, 0x8d, 0x40, 0xff, 0x33, 0xd2, 0x4c, 0x8b, 0xc9, 0x83, 0xf8, 0x0e, 0x76, 0x14,
};
constexpr std::uint8_t kWorldShadowUpdateBytes[]{
    0x48, 0x89, 0x5c, 0x24, 0x10, 0x48, 0x89, 0x6c, 0x24, 0x18, 0x56, 0x57, 0x41, 0x56, 0x48, 0x83,
};
constexpr std::uint8_t kShadowGlobalObjBytes[]{
    0x48, 0x89, 0x5c, 0x24, 0x08, 0x48, 0x89, 0x6c, 0x24, 0x10, 0x48, 0x89, 0x74, 0x24, 0x18,
};
constexpr std::uint8_t kWorldShadowKeyBytes[]{
    0x8b, 0x05, 0x12, 0xb2, 0xf8, 0x02, 0x39, 0x83, 0xb8, 0x0d, 0x00, 0x00, 0x74, 0x3a,
};
constexpr std::uint8_t kVolFogSkyLightBytes[]{
    0x4c, 0x8b, 0xac, 0x24, 0x10, 0x01, 0x00, 0x00, 0x0f, 0x57, 0xf6, 0x4c, 0x89, 0x64, 0x24, 0x38,
};
constexpr std::uint8_t kVolFogHelperSlotBytes[]{
    0xff, 0xc8, 0x83, 0xf8, 0x0e, 0x76, 0x0d, 0x48, 0x85, 0xc9, 0x74, 0x08, 0x8b, 0x81,
};
constexpr std::uint8_t kOldEffectSlot0Bytes[]{
    0x39, 0x7d, 0x98, 0x75, 0x39, 0x41, 0x83, 0xbe, 0x30, 0x01, 0x00, 0x00, 0x02, 0x75, 0x2f,
};
constexpr std::uint8_t kApplyAspectBytes[]{
    0x48, 0x8b, 0x4d, 0x78, 0x4c, 0x8d, 0x45, 0xf4, 0x41, 0xb9, 0x04, 0x00, 0x00, 0x00,
};
constexpr std::uint8_t kLensFlareAspectBytes[]{
    0x48, 0x89, 0x85, 0xa0, 0x02, 0x00, 0x00, 0x33, 0xc0, 0xf3, 0x0f, 0x11, 0x85, 0x58, 0x02, 0x00, 0x00,
};
constexpr std::uint8_t kGlare2AspectBytes[]{
    0x4c, 0x8b, 0xf1, 0x48, 0x89, 0x44, 0x24, 0x40, 0x48, 0x89, 0x44, 0x24, 0x48, 0x48, 0x89, 0x44,
};
constexpr std::uint8_t kGlare3AspectBytes[]{
    0x48, 0x8d, 0x05, 0x7a, 0x9a, 0xc8, 0x00, 0x48, 0x89, 0x44, 0x24, 0x30, 0x4c, 0x8b, 0xea,
};
constexpr std::uint8_t kGlare4AspectBytes[]{
    0x48, 0x89, 0x8d, 0x68, 0x04, 0x00, 0x00, 0x33, 0xc9, 0xf3, 0x0f, 0x11, 0x85, 0xc8, 0x03, 0x00, 0x00,
};
constexpr std::uint8_t kSunProjPosEnterBytes[]{
    0x48, 0x8b, 0x44, 0x24, 0x38, 0x8b, 0x80, 0xd0, 0x1c, 0x00, 0x00, 0x39, 0x47, 0x54,
};
constexpr std::uint8_t kMotionBlurHistoryBytes[]{
    0x48, 0x8b, 0x45, 0x87, 0x8b, 0x80, 0xd0, 0x1c, 0x00, 0x00, 0x39, 0x46, 0x14, 0x74, 0x26, 0x0f,
};
constexpr std::uint8_t kVolumetricFogHistory1Bytes[]{
    0x48, 0x83, 0x7b, 0x28, 0x00, 0x75, 0x07, 0x32, 0xc0, 0xe9, 0xa5, 0x02, 0x00, 0x00, 0x0f, 0x28,
};
constexpr std::uint8_t kVolumetricFogHistory2Bytes[]{
    0x48, 0x83, 0x7b, 0x28, 0x00, 0x75, 0x07, 0x32, 0xc0, 0xe9, 0xa8, 0x02, 0x00, 0x00, 0x0f, 0x28,
};
constexpr std::uint8_t kMeshletResolveLodSlotBytes[]{
    0x41, 0x83, 0xff, 0x20, 0x0f, 0x83, 0x0f, 0x03, 0x00, 0x00, 0x4b, 0x8b, 0xb4, 0xf9, 0x58, 0x01,
};
constexpr std::uint8_t kMeshletHiZSlotBytes[]{
    0x89, 0x44, 0x24, 0x60, 0x83, 0xf8, 0x20, 0x0f, 0x83, 0x96, 0x03, 0x00, 0x00, 0x4d, 0x8b, 0xb4,
};
constexpr std::uint8_t kCheckSkip10Bytes[]{
    0x41, 0x8b, 0x80, 0xc0, 0x81, 0x16, 0x00, 0x41, 0x8b, 0xd2, 0x0f, 0xba, 0xf2, 0x1f, 0x24, 0x88,
};
constexpr std::uint8_t kCheckSkip12Bytes[]{
    0x41, 0x83, 0xb8, 0x88, 0x07, 0x00, 0x00, 0x00, 0x0f, 0x8d, 0xfe, 0x01, 0x00, 0x00, 0xe9, 0xee,
};
constexpr std::uint8_t kDecalRoadBytes[]{
    0x40, 0x53, 0x48, 0x83, 0xec, 0x20, 0x8b, 0xc2, 0x48, 0x8b, 0x9c, 0xc1, 0x58, 0x01, 0x00, 0x00,
};
constexpr std::uint8_t kVfxSlotOpacityABytes[]{
    0x49, 0x8b, 0x47, 0x18, 0xf3, 0x0f, 0x11, 0x80, 0x08, 0x03, 0x00, 0x00, 0x41, 0xc6, 0x06, 0x00,
};
constexpr std::uint8_t kVfxSlotOpacityBBytes[]{
    0x49, 0x8b, 0x47, 0x18, 0x48, 0x8d, 0xaf, 0x00, 0x01, 0x00, 0x00, 0xf3, 0x0f, 0x11, 0x80, 0x08,
};
constexpr std::uint8_t kOldEffectEmitterCullFrustumBytes[]{
    0xe8, 0xff, 0x34, 0x0b, 0x00, 0x48, 0x8d, 0x94, 0x24, 0xc0, 0x01, 0x00, 0x00, 0x48, 0x8d, 0x8c,
};
constexpr std::uint8_t kDeferredPointShadowGateBytes[]{
    0xff, 0xc9, 0x83, 0xf9, 0x0e, 0x76, 0x17, 0x48, 0x8b, 0x05, 0x3c, 0xb3, 0xc2, 0x01, 0x48, 0x85,
};
constexpr std::uint8_t kHelperPointShadowGateBytes[]{
    0x8d, 0x42, 0xff, 0x83, 0xf8, 0x0e, 0x76, 0x14, 0x48, 0x8b, 0x05, 0x3e, 0x49, 0xf0, 0x01, 0x48,
};
constexpr std::uint8_t kSsaoRayParam1Bytes[]{
    0xe8, 0x13, 0xe5, 0xc0, 0xfe, 0x48, 0x8b, 0x47, 0x20, 0x48, 0x85, 0xc0, 0x74, 0x51, 0x83, 0xb8,
};
constexpr std::uint8_t kSsaoRayParam2Bytes[]{
    0x44, 0x0f, 0x11, 0x49, 0x04, 0x48, 0x8b, 0xcf, 0x45, 0x0f, 0x57, 0xd7, 0xe8, 0x19, 0x5b, 0x54,
};
constexpr std::uint8_t kClusterCullFrustum1Bytes[]{
    0xe8, 0x07, 0x4d, 0xd7, 0xfd, 0x48, 0x8d, 0x8b, 0xa0, 0x13, 0x00, 0x00, 0x0f, 0x29, 0x45, 0xd7,
};
constexpr std::uint8_t kClusterCullFrustum2Bytes[]{
    0xe8, 0x75, 0x48, 0xd7, 0xfd, 0x48, 0x8d, 0x8b, 0xa0, 0x13, 0x00, 0x00, 0x0f, 0x29, 0x45, 0xd7,
};
constexpr std::uint8_t kShadowMasterCopy1Bytes[]{
    0x4d, 0x8b, 0xa6, 0x88, 0x02, 0x00, 0x00, 0x33, 0xff, 0xf3, 0x44, 0x0f, 0x10, 0x1d, 0x63, 0x6c,
};
constexpr std::uint8_t kShadowMasterCopy2Bytes[]{
    0x49, 0x8b, 0xbd, 0xd0, 0x00, 0x00, 0x00, 0x48, 0x85, 0xff, 0x74, 0x0f, 0x48, 0x8b, 0x47, 0x20,
};
constexpr std::uint8_t kShadowBuilderCsm1CopyBytes[]{
    0x83, 0xa5, 0x08, 0x01, 0x00, 0x00, 0xfd, 0xf3, 0x0f, 0x10, 0x97, 0x40, 0x01, 0x00, 0x00, 0xf3,
};
constexpr std::uint8_t kShadowBuilderRegBCopyBytes[]{
    0x83, 0xa5, 0x88, 0x00, 0x00, 0x00, 0xfd, 0x80, 0xbd, 0x90, 0x00, 0x00, 0x00, 0x00, 0xf3, 0x0f,
};
constexpr std::uint8_t kShadowBuilderCsm2aCopyBytes[]{
    0x83, 0xa5, 0x28, 0x01, 0x00, 0x00, 0xfd, 0xf3, 0x0f, 0x10, 0x96, 0x40, 0x01, 0x00, 0x00, 0xf3,
};
constexpr std::uint8_t kShadowBuilderCsm2cCopyBytes[]{
    0x83, 0xa5, 0x08, 0x01, 0x00, 0x00, 0xfd, 0xf3, 0x0f, 0x10, 0x96, 0x40, 0x01, 0x00, 0x00, 0xf3,
};
constexpr std::uint8_t kComputeSkinningDedupBytes[]{
    0x8b, 0xb4, 0x24, 0xa8, 0x00, 0x00, 0x00, 0x33, 0xc0, 0x45, 0x33, 0xff, 0x89, 0x84, 0x24, 0xa0,
};
constexpr std::uint8_t kComputeSkinningShadowGateBytes[]{
    0x48, 0x85, 0xc0, 0x0f, 0x84, 0x03, 0x01, 0x00, 0x00, 0x48, 0x8b, 0x48, 0x20, 0x48, 0x85, 0xc9,
};
constexpr std::uint8_t kSimMeshDedupBytes[]{
    0x4d, 0x85, 0xed, 0x0f, 0x84, 0xf5, 0x01, 0x00, 0x00, 0x4c, 0x8b, 0x41, 0x08, 0x48, 0x89, 0x9c,
};
constexpr std::uint8_t kTerrainAtlasAGateBytes[]{
    0x4d, 0x85, 0xc0, 0x74, 0x6a, 0x8b, 0xbb, 0x18, 0x2a, 0x00, 0x00, 0x83, 0xff, 0x01, 0x74, 0x26,
};

constexpr std::array kShadowFxSites{
    Site{0x1e8f57a, kComputeSkinningDedupBytes, &DedupRightComputeSkinning},
    Site{0x1ef6f60, kComputeSkinningShadowGateBytes, &SkipRightShadowComputeSkinning},
    Site{0x1e9682a, kSimMeshDedupBytes, &DedupRightSimulationMesh},
    Site{0x1ee9a92, kTerrainAtlasAGateBytes, &ShareStereoTerrainAtlasA},
    Site{0x1fa629d, kLocalLightShadowGateBytes, &ShareStereoLocalLightShadows},
    Site{0x1faa3ba, kLocalLightShadowDx12GateBytes, &ShareStereoLocalLightShadowsDx12},
    Site{0x1fad9a2, kLocalLightShadowDx12TailBytes, &RecordLeftLocalLightShadowFlagsDx12},
    Site{0x1ef10b1, kWorldShadowMainGateBytes, &ShareStereoDirectionalShadow},
    Site{0x1ef1433, kShadowCascadeCacheOob, &FixRightShadowCascadeCache},
    Site{0xcb7450, kWorldShadowUpdateBytes, &InvalidateSharedStaticShadowCache},
    Site{0xcbb5c0, kShadowGlobalObjBytes, &RearmShadowGlobalReset},
    Site{0xcb752c, kWorldShadowKeyBytes, &IsolateWorldShadowKey},
    Site{0x1e9b9ef, kShadowMasterCopy1Bytes, &StabilizeShadowMasterCamera<0x190>},
    Site{0x1e9c782, kShadowMasterCopy2Bytes, &StabilizeShadowMasterCamera<0x3c80>},
    Site{0x1ebb827, kShadowBuilderCsm1CopyBytes, &StabilizeShadowBuilderCamera<-0x50, ShadowSrcCamReg::Rdi>},
    Site{0x1efec24, kShadowBuilderRegBCopyBytes, &StabilizeShadowBuilderCamera<-0xd0, ShadowSrcCamReg::Rdi>},
    Site{0x1f09ec0, kShadowBuilderCsm2aCopyBytes, &StabilizeShadowBuilderCamera<-0x30, ShadowSrcCamReg::Rsi>},
    Site{0x1f0a41c, kShadowBuilderCsm2aCopyBytes, &StabilizeShadowBuilderCamera<-0x30, ShadowSrcCamReg::Rsi>},
    Site{0x1f0a986, kShadowBuilderCsm2cCopyBytes, &StabilizeShadowBuilderCamera<-0x50, ShadowSrcCamReg::Rsi>},
    Site{0x1f0b162, kShadowBuilderCsm2aCopyBytes, &StabilizeShadowBuilderCamera<-0x30, ShadowSrcCamReg::Rsi>},
    Site{0x1f267b2, kShadowBuilderCsm2aCopyBytes, &StabilizeShadowBuilderCamera<-0x30, ShadowSrcCamReg::Rsi>},
    Site{0x1a6ac70, kPointShadowSlot, &EnableRightSubLightShadow},
    Site{0x1a6acd0, kSpotShadowSlot, &EnableRightSubLightShadow},
    Site{0x1f90706, kDeferredPointShadowGateBytes, &EnableDeferredRightPointShadow},
    Site{0x1cb7103, kHelperPointShadowGateBytes, &EnableHelperRightPointShadow},
    Site{0x1cf5ad8, kSsaoRayParam1Bytes, &FixSsaoRayParam1},
    Site{0x1cf6f96, kSsaoRayParam2Bytes, &FixSsaoRayParam2},
    Site{0x2372df4, kClusterCullFrustum1Bytes, &FixClusterLightFrustum<asym_probe::AsymHookId::ClusterFrustum1>},
    Site{0x2373286, kClusterCullFrustum2Bytes, &FixClusterLightFrustum<asym_probe::AsymHookId::ClusterFrustum2>},
    Site{0x1ed182d, kVolFogSkyLightBytes, &SupplyVolFogRightSkyLight},
    Site{0x1cab78b, kVolFogHelperSlotBytes, &EnableVolFogRightPointShadow},
    Site{0x2661c2f, kVolumetricFogHistory1Bytes, &ControlVolumetricFogStereoTemporal},
    Site{0x2662214, kVolumetricFogHistory2Bytes, &ControlVolumetricFogStereoTemporal},
    Site{0x1f9c415, kOldEffectSlot0Bytes, &EnableRightOldEffectPass},
    Site{0x1fd2757, kApplyAspectBytes, &FixApplyAspect},
    Site{0x28942a4, kLensFlareAspectBytes, &FixGlareHardcodedAspect},
    Site{0x28a0e31, kGlare2AspectBytes, &FixGlareHardcodedAspect},
    Site{0x28a79d7, kGlare3AspectBytes, &FixGlareHardcodedAspect},
    Site{0x28af574, kGlare4AspectBytes, &FixGlareHardcodedAspect},
    Site{0x28969d9, kSunProjPosEnterBytes, &IsolateSunProjPosHistory},
    Site{0x289bdaa, kMotionBlurHistoryBytes, &IsolateMotionBlurHistory},
    Site{0x1cac166, kMeshletResolveLodSlotBytes, &MaskMeshletResolveLodSlot},
    Site{0x1cac6c1, kMeshletHiZSlotBytes, &MaskMeshletHiZSlot},
    Site{0x1ca0911, kCheckSkip10Bytes, &ClearCheckSkip10},
    Site{0x1ca096c, kCheckSkip12Bytes, &BypassCheckSkip12},
    Site{0x1ec7c00, kDecalRoadBytes, &FallbackRightDecalRoad},
    Site{0x2190f0a, kVfxSlotOpacityABytes, &MirrorVfxSlotOpacityA},
    Site{0x2191463, kVfxSlotOpacityBBytes, &MirrorVfxSlotOpacityB},
    Site{0x241f23c, kOldEffectEmitterCullFrustumBytes, &WidenOldEffectEmitterCullFrustum},
};

}  // namespace

std::span<const Site> GetKatanaStereoShadowFxSites() noexcept {
    return kShadowFxSites;
}

void TryActivateRightSharedShadowWrapper(Recording& work) noexcept {
    work.rightDirectionalShadowSwap.Restore();
    work.rightShadowShared = false;
    work.rightLocalLightListSwap.Restore();
    work.rightLocalLightsShared = false;
    if (!ActiveVrRuntimeOptions().sharedShadowsEnabled || !work.pair ||
        !work.pair->views[0] || !work.pair->views[1] ||
        work.pair->views[0] == work.pair->views[1] || !gameImage) {
        return;
    }
    if (work.leftShadowWrapper && work.leftShadowRenderer) {
        const auto* rightView = work.pair->views[1];
        auto* rightWrapper = Read<void*>(rightView, kViewShadowWrapperOffset);
        if (rightWrapper && rightWrapper != work.leftShadowWrapper) {
            const auto* rightRenderer = ReadViewShadowRenderer(rightView);
            if (rightRenderer && Read<const void*>(rightRenderer, 0) == gameImage + kWorldShadowRendererVtable) {
                work.rightShadowShared = work.rightDirectionalShadowSwap.Activate(
                    work.leftShadowWrapper, work.leftShadowRenderer, rightWrapper);
            }
        }
    }
    if (work.leftLocalLightShadowRendered) {
        work.rightLocalLightsShared = work.rightLocalLightListSwap.Activate(
            work.pair->views[0], const_cast<std::byte*>(work.pair->views[1]));
    }
}

void RestoreRightShadowWrapper(Recording& work) noexcept {
    work.rightLocalLightListSwap.Restore();
    work.rightLocalLightsShared = false;
    work.rightDirectionalShadowSwap.Restore();
    work.rightShadowShared = false;
}

}  // namespace dwvr::stock_stereo_detail
