#include "katana_stereo_state.hpp"

#include "katana_stereo.hpp"
#include "katana_water_parity.hpp"
#include "log.hpp"
#include "stereo_perf.hpp"

#include <array>
#include <atomic>
#include <cstring>

namespace dwvr::stock_stereo_detail {
namespace {

std::optional<std::uint32_t> ActiveStereoWaterEye() noexcept {
    const auto& work = recording;
    if (!ready.load(std::memory_order_acquire) || !work.pair || !gameImage) {
        return std::nullopt;
    }
    if (work.slot != 0u && work.slot != kKatanaStereoRightSlot) {
        return std::nullopt;
    }
    const std::uint32_t eye = work.slot == kKatanaStereoRightSlot ? 1u : 0u;
    if (work.colorEyes != eye) {
        return std::nullopt;
    }
    return eye;
}

void SkipRightWaterObjAInlineUpdate(SafetyHookContext& ctx) noexcept {
    const auto eye = ActiveStereoWaterEye();
    if (!eye || !ctx.rdi) {
        return;
    }
    if (recording.waterParity.waterObjs.ShouldSkipUpdate(*eye, ctx.rdi)) {
        ctx.rip = reinterpret_cast<std::uintptr_t>(gameImage + kWaterRendererAInlineUpdateSkipRva);
        if (FirstReport(Stage::WaterObjAUpdateSynced)) {
            Log("Katana deduplicated shared WaterObjA FFT/ring simulation and GPU surface build across stereo eyes.");
        }
    }
}

void SkipRightWaterObjAVirtualUpdate(SafetyHookContext& ctx) noexcept {
    const auto eye = ActiveStereoWaterEye();
    if (!eye || !ctx.rcx) {
        return;
    }
    if (recording.waterParity.waterObjs.ShouldSkipUpdate(*eye, ctx.rcx)) {
        ctx.rax = 1;
        ctx.rip = reinterpret_cast<std::uintptr_t>(gameImage + kWaterObjAVirtualUpdateRetRva);
        if (FirstReport(Stage::WaterObjAUpdateSynced)) {
            Log("Katana deduplicated shared WaterObjA FFT/ring simulation and GPU surface build across stereo eyes.");
        }
    }
}

void SkipRightWaterObjADrawUpload(SafetyHookContext& ctx) noexcept {
    const auto eye = ActiveStereoWaterEye();
    if (!eye || !ctx.rcx) {
        return;
    }
    if (recording.waterParity.waterObjs.ShouldSkipDrawUpload(*eye, ctx.rcx)) {
        ctx.rip = reinterpret_cast<std::uintptr_t>(gameImage + kWaterObjADrawAUploadSkipRva);
        if (FirstReport(Stage::WaterObjAUpdateSynced)) {
            Log("Katana deduplicated shared WaterObjA FFT/ring simulation and GPU surface build across stereo eyes.");
        }
    }
}

void SkipRightWaterObjADrawGpuBuild(SafetyHookContext& ctx) noexcept {
    const auto eye = ActiveStereoWaterEye();
    if (!eye || !ctx.rdi) {
        return;
    }
    if (recording.waterParity.waterObjs.ShouldSkipDrawGpuBuild(*eye, ctx.rdi)) {
        ctx.rip = reinterpret_cast<std::uintptr_t>(gameImage + kWaterObjADrawAGpuBuildSkipRva);
        if (FirstReport(Stage::WaterObjAUpdateSynced)) {
            Log("Katana deduplicated shared WaterObjA FFT/ring simulation and GPU surface build across stereo eyes.");
        }
    }
}

void SyncStaticNatureReflectionUv(SafetyHookContext& ctx) noexcept {
    const auto eye = ActiveStereoWaterEye();
    if (!eye || !ctx.rcx) {
        return;
    }
    KatanaReflectionUvState current{};
    current.blend = ReadAt<float>(ctx.rcx + 0x74);
    current.uv = ReadAt<std::array<float, 8>>(ctx.rcx + 0xb0);
    const auto decision = recording.waterParity.reflectionUv.OnCall(*eye, ctx.rcx, current, ctx.xmm1.f32[0]);
    if (decision.action == KatanaWaterUvReplayAction::RestoreAndReplay) {
        std::memcpy(reinterpret_cast<void*>(ctx.rcx + 0x74), &decision.stateBefore.blend, sizeof(float));
        std::memcpy(reinterpret_cast<void*>(ctx.rcx + 0xb0), decision.stateBefore.uv.data(),
                    sizeof(decision.stateBefore.uv));
        ctx.xmm1.f32[0] = decision.dt;
        if (FirstReport(Stage::StaticNatureWaterUvSynced)) {
            Log("Katana synchronized StaticNature reflection/water UV scroll accumulators across stereo eyes.");
        }
    } else if (decision.action == KatanaWaterUvReplayAction::ZeroDelta) {
        ctx.xmm1.f32[0] = 0.0f;
        if (FirstReport(Stage::StaticNatureWaterUvSynced)) {
            Log("Katana synchronized StaticNature reflection/water UV scroll accumulators across stereo eyes.");
        }
    }
}

void SyncStaticNatureSecondaryUv(SafetyHookContext& ctx) noexcept {
    const auto eye = ActiveStereoWaterEye();
    if (!eye || !ctx.rcx) {
        return;
    }
    KatanaSecondaryUvState current{};
    current.uv = ReadAt<std::array<float, 2>>(ctx.rcx + 0xc8);
    const auto decision = recording.waterParity.secondaryUv.OnCall(*eye, ctx.rcx, current, ctx.xmm1.f32[0]);
    if (decision.action == KatanaWaterUvReplayAction::RestoreAndReplay) {
        std::memcpy(reinterpret_cast<void*>(ctx.rcx + 0xc8), decision.stateBefore.uv.data(),
                    sizeof(decision.stateBefore.uv));
        ctx.xmm1.f32[0] = decision.dt;
        if (FirstReport(Stage::StaticNatureWaterUvSynced)) {
            Log("Katana synchronized StaticNature reflection/water UV scroll accumulators across stereo eyes.");
        }
    } else if (decision.action == KatanaWaterUvReplayAction::ZeroDelta) {
        ctx.xmm1.f32[0] = 0.0f;
        if (FirstReport(Stage::StaticNatureWaterUvSynced)) {
            Log("Katana synchronized StaticNature reflection/water UV scroll accumulators across stereo eyes.");
        }
    }
}

void SyncStaticNatureDeltaTime(SafetyHookContext& ctx) noexcept {
    const auto eye = ActiveStereoWaterEye();
    if (!eye || !ctx.rsp) {
        return;
    }
    auto& work = recording;
    if (reinterpret_cast<const void*>(ctx.rcx) != work.scene.package ||
        static_cast<std::uint32_t>(ctx.r8) != work.slot) {
        return;
    }
    const auto flags = ReadAt<std::uint32_t>(ctx.rsp + 0x28);
    const auto mode = ReadAt<std::uint32_t>(ctx.rsp + 0x30);
    bool overridden = false;
    const float syncedDt = work.waterParity.staticNatureDt.Sync(*eye, flags, mode, ctx.xmm0.f32[0], overridden);
    if (overridden) {
        ctx.xmm0.f32[0] = syncedDt;
        static std::atomic<bool> loggedStaticNatureDt{};
        if (!loggedStaticNatureDt.exchange(true, std::memory_order_acq_rel)) {
            Log("Katana synchronized StaticNature per-node delta-time across stereo eyes.");
        }
    }
}

const std::byte* AsBytes(std::uintptr_t address) noexcept {
    return reinterpret_cast<const std::byte*>(address);
}

// Both pools missing, or both present with the same capacity.
bool OceanRipplePoolsCopyable(std::uintptr_t left, std::uintptr_t right) noexcept {
    const auto* leftPool = ReadAt<const std::byte*>(left + kOceanSimRipple);
    const auto* rightPool = ReadAt<const std::byte*>(right + kOceanSimRipple);
    if (!leftPool || !rightPool) {
        return !leftPool && !rightPool;
    }
    return leftPool != rightPool &&
           Read<std::uint32_t>(leftPool, kOceanRippleCapacity) == Read<std::uint32_t>(rightPool, kOceanRippleCapacity);
}

void SeedStereoOceanFft(SafetyHookContext& ctx) noexcept {
    // 0x26B9119 (FFT::Create): replace the QPC/clock() seed stored into
    // [FFT+0xDC] and drop Box-Muller's cached second sample, so the left and
    // right OceanEnv clones generate identical Gaussian wave spectra.
    if (!ready.load(std::memory_order_acquire) || !gameImage) {
        return;
    }
    ctx.rax = kStereoOceanFftSeed;
    *reinterpret_cast<volatile std::uint8_t*>(const_cast<std::byte*>(gameImage) + kOceanFftGaussianCachedFlagRva) = 0u;
    static std::atomic<bool> loggedSeed{};
    if (!loggedSeed.exchange(true, std::memory_order_acq_rel)) {
        Log("Katana seeded OceanSim FFT spectra deterministically for stereo twins.");
    }
}

void SyncOceanSimRipples(SafetyHookContext& ctx) noexcept {
    // 0x1EDAFA6: the spawn loop decrements process-global cooldowns. The right
    // eye skips it and receives the left pool at the Update tail instead.
    if (!ready.load(std::memory_order_acquire) || !gameImage || !ctx.rbp || !ctx.rbx) {
        return;
    }
    const auto slot = ReadAt<std::uint32_t>(ctx.rbp - 0x50);
    if ((slot != 0u && slot != kKatanaStereoRightSlot) ||
        !IsStereoPass(ReadAt<std::uintptr_t>(ctx.rbp - 0x60), ReadAt<std::uintptr_t>(ctx.rbp - 0x68), slot)) {
        return;
    }
    const std::uint32_t eye = slot == kKatanaStereoRightSlot ? 1u : 0u;
    auto& sync = recording.waterParity.oceanSims;
    const auto left = sync.MatchRipples(eye, ctx.rbx);
    if (eye == 0u || left == 0u) {
        return;
    }
    if (left != ctx.rbx &&
        (!AreOceanSimStereoTwins(AsBytes(left), AsBytes(ctx.rbx)) || !OceanRipplePoolsCopyable(left, ctx.rbx))) {
        return;
    }
    sync.NoteRippleSkip();
    ctx.rip = reinterpret_cast<std::uintptr_t>(gameImage + kStaticNatureOceanRippleSkipRva);
    static std::atomic<bool> loggedOceanRipples{};
    if (!loggedOceanRipples.exchange(true, std::memory_order_acq_rel)) {
        Log("Katana kept StaticNature ripple cooldowns single-stepped and mirrors the left ripple pool.");
    }
}

void SyncOceanSimUpdate(SafetyHookContext& ctx) noexcept {
    // 0x26662B0 (OceanSim::Update entry, rcx=OceanSim, xmm1=dt).
    const auto eye = ActiveStereoWaterEye();
    if (!eye || !ctx.rcx) {
        return;
    }
    auto& sync = recording.waterParity.oceanSims;
    const auto* fft = ReadAt<const std::byte*>(ctx.rcx + kOceanSimFft);
    const auto decision =
        sync.OnUpdate(*eye, ctx.rcx, ReadAt<double>(ctx.rcx + kOceanSimTime), ctx.xmm1.f32[0],
                      fft != nullptr, ReadOceanFftWaveState(fft));
    if (decision.action == KatanaOceanSimUpdateAction::SkipShared) {
        ctx.rax = 1;
        ctx.rip = reinterpret_cast<std::uintptr_t>(gameImage + kOceanSimVirtualUpdateRetRva);
        static std::atomic<bool> loggedShared{};
        if (!loggedShared.exchange(true, std::memory_order_acq_rel)) {
            Log("Katana kept a shared StaticNature OceanSim to one Update per stereo frame.");
        }
        return;
    }
    if (decision.action != KatanaOceanSimUpdateAction::SyncFromLeft) {
        return;
    }
    if (!AreOceanSimStereoTwins(AsBytes(decision.left), AsBytes(ctx.rcx))) {
        sync.NoteRejectedPair();
        return;
    }
    std::memcpy(reinterpret_cast<void*>(ctx.rcx + kOceanSimTime), &decision.preTime, sizeof(double));
    if (decision.hasFftWaveState) {
        (void)SyncOceanFftWaveState(ReadAt<std::byte*>(ctx.rcx + kOceanSimFft), decision.fftWaveState);
    }
    ctx.xmm1.f32[0] = decision.dt;
    sync.BeginRightSync(ctx.rcx, decision.left);
    static std::atomic<bool> loggedSync{};
    if (!loggedSync.exchange(true, std::memory_order_acq_rel)) {
        Log("Katana synchronized right-eye OceanSim time and dt to its left-eye twin.");
    }
}

void CopyOceanSimUpdateTail(SafetyHookContext& ctx) noexcept {
    // 0x26664CC (OceanSim::Update tail, rdi=OceanSim). FFT time already ran
    // from the synced clock; copy the RNG-driven foam ring, UV scroll, timer,
    // wave bounds and CPU ripple pool so the right twin stays bit-identical.
    const auto eye = ActiveStereoWaterEye();
    if (!eye || !ctx.rdi) {
        return;
    }
    auto& sync = recording.waterParity.oceanSims;
    const auto left = sync.TakeTailSource(*eye, ctx.rdi);
    if (left == 0u) {
        return;
    }
    CopyOceanSimUpdateResults(reinterpret_cast<std::byte*>(ctx.rdi), AsBytes(left));
    if (CopyOceanRipplePool(ReadAt<std::byte*>(ctx.rdi + kOceanSimRipple),
                            ReadAt<const std::byte*>(left + kOceanSimRipple))) {
        sync.NoteRippleCopy();
    }
}

void SkipRightOceanSimFftUpload(SafetyHookContext& ctx) noexcept {
    // 0x2665EF2 (inside 0x2665ED0, rcx=rdi=OceanSim):
    // When [OceanSim+0x9D] == 0 (CPU FFT mode, active on PC DX12), 0x2665ED0
    // locks [OceanSim+0x160][ringIndex], spin-waits (Sleep(0)) on CPU FFT
    // worker threads, memcpys the displacement grid, flips ping-pong and unlocks.
    // Left eye performs this upload once; right twin skips it cleanly via
    // 0x2665FE0 and binds left's finished FFT texture read-only in OceanSim::Draw.
    const auto eye = ActiveStereoWaterEye();
    if (!eye || !ctx.rdi || ReadAt<std::uint8_t>(ctx.rdi + kOceanSimEnableFft) != 0u) {
        return;
    }
    const auto ringCapacity = ReadAt<std::uint32_t>(ctx.rdi + kOceanSimRingCapacity);
    const auto ringIndex = ReadAt<std::uint32_t>(ctx.rdi + kOceanSimRingIndex);
    const auto fftTexArray = ReadAt<std::uintptr_t>(ctx.rdi + kOceanSimFftTexArray);
    const bool validFftSlot =
        fftTexArray != 0u && ringCapacity != 0u && ringIndex < ringCapacity &&
        ReadAt<std::uintptr_t>(fftTexArray + static_cast<std::size_t>(ringIndex) * sizeof(void*)) != 0u;
    const KatanaOceanSimStereoSync::FftUploadSnapshot snap{
        ctx.rdi,
        ringIndex,
        fftTexArray,
        validFftSlot,
    };
    auto& sync = recording.waterParity.oceanSims;
    const auto* left = sync.OnFftUpload(*eye, snap);
    if (*eye == 0u || !left || !left->validFftSlot || left->fftTexArray == 0u) {
        return;
    }
    if (left->oceanSim != ctx.rdi) {
        if (!AreOceanSimStereoTwins(AsBytes(left->oceanSim), AsBytes(ctx.rdi))) {
            return;
        }
        sync.ActivateFftShare(ctx.rdi, *left);
    } else {
        sync.NoteFftUploadShare();
    }
    ctx.rip = reinterpret_cast<std::uintptr_t>(gameImage + kOceanSimFftUploadExitRva);
    stereo_perf::oceanFftShared.Add();
    static std::atomic<bool> loggedOceanCpuFftShare{};
    if (!loggedOceanCpuFftShare.exchange(true, std::memory_order_acq_rel)) {
        Log("Katana shared left-eye OceanSim CPU FFT displacement texture read-only with the native right eye.");
    }
}

void SkipRightOceanSimCpuFftDispatch(SafetyHookContext& ctx) noexcept {
    // 0x2666456 (inside OceanSim::Update, rdi=OceanSim, rbx=FFT*):
    // Skip resetting right-twin's FFT AABB and waking right-twin's CPU FFT
    // worker threads (0x26BB000) when left twin's CPU FFT texture is already
    // shared for this frame; wave bounds (+0x3F0..+0x40F) are mirrored at tail.
    const auto eye = ActiveStereoWaterEye();
    if (!eye || *eye != 1u || !ctx.rdi || ReadAt<std::uint8_t>(ctx.rdi + kOceanSimEnableFft) != 0u) {
        return;
    }
    auto& sync = recording.waterParity.oceanSims;
    if (!sync.ShouldSkipCpuFftDispatch(*eye, ctx.rdi)) {
        return;
    }
    sync.NoteCpuFftSkip();
    ctx.rip = reinterpret_cast<std::uintptr_t>(gameImage + kOceanSimCpuFftDispatchSkipRva);
}

void SkipRightOceanSimGpuBuild(SafetyHookContext& ctx) noexcept {
    // 0x266746F (OceanSim pre-draw, rdi=OceanSim, sil==0):
    // Left eye runs WaveRT render (0x2667C30) + 3 GPU FFT compute dispatches +
    // displacement render into [left+0x160][[left+0x144]] and [left+0x2C0].
    // Right eye keeps its own tile/horizon VB & fence rings, skips the duplicate
    // GPU FFT/WaveRT build cleanly via 0x26676AE, and binds left's finished
    // textures read-only inside OceanSim::Draw.
    const auto eye = ActiveStereoWaterEye();
    if (!eye || !ctx.rdi) {
        return;
    }
    const auto ringCapacity = ReadAt<std::uint32_t>(ctx.rdi + kOceanSimRingCapacity);
    const auto ringIndex = ReadAt<std::uint32_t>(ctx.rdi + kOceanSimRingIndex);
    const auto fftTexArray = ReadAt<std::uintptr_t>(ctx.rdi + kOceanSimFftTexArray);
    const auto waveRt = ReadAt<std::uintptr_t>(ctx.rdi + kOceanSimWaveRt);
    const bool buildsFft = ReadAt<std::uint8_t>(ctx.rdi + kOceanSimEnableFft) != 0u;
    const bool buildsWaveRt = ReadAt<std::uint8_t>(ctx.rdi + kOceanSimEnableWaveRt) != 0u &&
                              Read<std::uint8_t>(gameImage + kOceanSimWaveRtGlobalEnableRva) != 0u;
    const bool validFftSlot =
        !buildsFft ||
        (fftTexArray != 0u && ringCapacity != 0u && ringIndex < ringCapacity &&
         ReadAt<std::uintptr_t>(fftTexArray + static_cast<std::size_t>(ringIndex) * sizeof(void*)) != 0u);
    const bool validWaveRt = !buildsWaveRt || waveRt != 0u;
    const KatanaOceanSimStereoSync::GpuBuildSnapshot snap{
        ctx.rdi,
        ringIndex,
        fftTexArray,
        waveRt,
        buildsFft && validFftSlot,
        buildsWaveRt && validWaveRt,
    };
    auto& sync = recording.waterParity.oceanSims;
    const auto* left = sync.OnGpuBuild(*eye, snap);
    if (*eye == 0u || !left || (!buildsFft && !buildsWaveRt)) {
        return;
    }
    if (left->buildsFft != buildsFft || left->buildsWaveRt != buildsWaveRt) {
        return;
    }
    if (left->oceanSim != ctx.rdi) {
        if (!AreOceanSimStereoTwins(AsBytes(left->oceanSim), AsBytes(ctx.rdi))) {
            return;
        }
        sync.ActivateGpuShare(ctx.rdi, *left);
    } else {
        sync.NoteGpuShare();
    }
    ctx.rip = reinterpret_cast<std::uintptr_t>(gameImage + kOceanSimGpuBuildSkipRva);
    stereo_perf::oceanFftShared.Add();
    static std::atomic<bool> loggedOceanGpuShare{};
    if (!loggedOceanGpuShare.exchange(true, std::memory_order_acq_rel)) {
        Log("Katana shared left-eye OceanSim GPU FFT and WaveRT textures read-only with the native right eye.");
    }
}

void BindLeftOceanFftTexture(SafetyHookContext& ctx) noexcept {
    // 0x2668610 (OceanSim::Draw, r12=OceanSim): immediately before
    // mov r8, [r8+rax*8]; call 0x141992AB0. Redirect right twin to left's
    // freshly rendered FFT displacement texture read-only.
    const auto eye = ActiveStereoWaterEye();
    if (!eye || *eye != 1u || !ctx.r12) {
        return;
    }
    const auto* share = recording.waterParity.oceanSims.FindGpuShare(ctx.r12);
    if (share && share->shareFft && share->leftFftTexArray != 0u) {
        ctx.rax = share->leftRingIndex;
        ctx.r8 = share->leftFftTexArray;
    }
}

void BindLeftOceanWaveRtTexture(SafetyHookContext& ctx) noexcept {
    // 0x26697A4 (OceanSim::Draw, r12=OceanSim): immediately before
    // test r9, r9; je ...; lea r8, [r9+0x10]; call [rax+0x118]. Redirect right
    // twin to left's freshly rendered WaveRT texture read-only.
    const auto eye = ActiveStereoWaterEye();
    if (!eye || *eye != 1u || !ctx.r12) {
        return;
    }
    const auto* share = recording.waterParity.oceanSims.FindGpuShare(ctx.r12);
    if (share && share->shareWaveRt && share->leftWaveRt != 0u) {
        ctx.r9 = share->leftWaveRt;
    }
}

void PreserveOceanSimMeshProjection(SafetyHookContext& ctx) noexcept {
    const auto eye = ActiveStereoWaterEye();
    if (!eye || !ctx.rbp || !ctx.r14) {
        return;
    }
    const bool applied = ApplyKatanaAsymmetricFrustumLens(
        {reinterpret_cast<std::byte*>(ctx.rbp + 0x100), 64},
        {reinterpret_cast<const std::byte*>(ctx.r14 + 0xc0), 64});
    RecordKatanaAsymHookEvent(asym_probe::AsymHookId::OceanSimMesh, applied, !applied);
    if (applied) {
        static std::atomic<bool> loggedOceanMeshProj{};
        if (!loggedOceanMeshProj.exchange(true, std::memory_order_acq_rel)) {
            Log("Katana preserved stereo VR asymmetric frustum lens in OceanSim surface projection.");
        }
    }
}

void PreserveOceanSimSecondaryProjection(SafetyHookContext& ctx) noexcept {
    const auto eye = ActiveStereoWaterEye();
    if (!eye || !ctx.rbp || !ctx.r15) {
        return;
    }
    const bool applied = ApplyKatanaAsymmetricFrustumLens(
        {reinterpret_cast<std::byte*>(ctx.rbp + 0xd0), 64},
        {reinterpret_cast<const std::byte*>(ctx.r15 + 0xc0), 64});
    RecordKatanaAsymHookEvent(asym_probe::AsymHookId::OceanSimSecondary, applied, !applied);
    if (applied) {
        static std::atomic<bool> loggedOceanSecondaryProj{};
        if (!loggedOceanSecondaryProj.exchange(true, std::memory_order_acq_rel)) {
            Log("Katana preserved stereo VR asymmetric frustum lens in OceanSim secondary projection.");
        }
    }
}


constexpr std::uint8_t kWaterRendererAInlineUpdateBytes[]{
    0x80, 0xbf, 0x01, 0x05, 0x00, 0x00, 0x00, 0x75, 0x52, 0x8b, 0x87, 0x44, 0x01, 0x00, 0x00, 0x33,
};
constexpr std::uint8_t kWaterObjAVirtualUpdateBytes[]{
    0x48, 0x89, 0x5c, 0x24, 0x08, 0x57, 0x48, 0x83, 0xec, 0x30, 0x80, 0xb9, 0x01, 0x05, 0x00, 0x00,
};
constexpr std::uint8_t kWaterObjADrawAUploadGateBytes[]{
    0x40, 0x38, 0xb1, 0x01, 0x05, 0x00, 0x00, 0x74, 0x4e, 0x8b, 0x81, 0x44, 0x01, 0x00, 0x00, 0x33,
};
constexpr std::uint8_t kWaterObjADrawAGpuBuildBytes[]{
    0x40, 0x38, 0xb7, 0x00, 0x05, 0x00, 0x00, 0x74, 0x14, 0x40, 0x38, 0x35, 0x71, 0x08, 0x5c, 0x01,
};
constexpr std::uint8_t kStaticNatureReflectionUvBytes[]{
    0x48, 0x83, 0xec, 0x38, 0xf3, 0x0f, 0x10, 0x59, 0x78, 0x0f, 0x28, 0xe1, 0xf3, 0x0f, 0x10, 0x49,
};
constexpr std::uint8_t kStaticNatureSecondaryUvBytes[]{
    0x0f, 0x57, 0x0d, 0x99, 0x46, 0xfd, 0x00, 0x0f, 0x28, 0xc1, 0xf3, 0x0f, 0x59, 0x81, 0xd0, 0x00,
};
constexpr std::uint8_t kStaticNatureExecDtBytes[]{
    0xf3, 0x0f, 0x11, 0x44, 0x24, 0x20, 0xe8, 0x59, 0x29, 0xf1, 0xff, 0x44, 0x8b, 0xd8, 0xf3, 0x0f, 0x11, 0xb3, 0xc8,
};
constexpr std::uint8_t kStaticNatureOceanRippleBytes[]{
    0x48, 0x8b, 0x45, 0x98, 0x4c, 0x8b, 0x45, 0xe0, 0x4a, 0x8b, 0x84, 0xc0, 0x58, 0x01, 0x00, 0x00,
};
constexpr std::uint8_t kOceanSimFftUploadGateBytes[]{
    0x80, 0xb9, 0x9d, 0x00, 0x00, 0x00, 0x00, 0x0f, 0x85, 0xd5, 0x00, 0x00, 0x00, 0x48, 0x8b, 0x87,
};
constexpr std::uint8_t kOceanSimVirtualUpdateBytes[]{
    0x48, 0x89, 0x5c, 0x24, 0x08, 0x48, 0x89, 0x74, 0x24, 0x10, 0x57, 0x48, 0x83, 0xec, 0x30,
};
constexpr std::uint8_t kOceanSimCpuFftDispatchBytes[]{
    0xc7, 0x40, 0x10, 0xff, 0xff, 0x7f, 0x7f, 0xc7, 0x40, 0x14, 0xff, 0xff, 0x7f, 0x7f, 0x48, 0xc7,
};
constexpr std::uint8_t kOceanSimUpdateTailBytes[]{
    0x48, 0x8b, 0x5c, 0x24, 0x40, 0xb0, 0x01, 0x48, 0x8b, 0x74, 0x24, 0x48,
};
constexpr std::uint8_t kOceanFftCreateSeedBytes[]{
    0x89, 0x83, 0xdc, 0x00, 0x00, 0x00, 0x45, 0x8b, 0xcd, 0x48, 0x8b, 0x94, 0x24, 0xb8, 0x00, 0x00, 0x00,
};
constexpr std::uint8_t kOceanSimGpuBuildGateBytes[]{
    0x40, 0x38, 0xb7, 0xc1, 0x07, 0x00, 0x00, 0x74, 0x14, 0x40, 0x38, 0x35, 0x2f, 0x48, 0x55, 0x01,
};
constexpr std::uint8_t kOceanSimDrawFftBindBytes[]{
    0x44, 0x8d, 0x4f, 0x10, 0x4d, 0x8b, 0x04, 0xc0, 0xe8, 0x93, 0xa4, 0x32, 0xff, 0x4d, 0x8b, 0x84,
};
constexpr std::uint8_t kOceanSimDrawWaveRtBindBytes[]{
    0x4d, 0x85, 0xc9, 0x74, 0x15, 0x48, 0x8b, 0x03, 0x4d, 0x8d, 0x41, 0x10, 0xba, 0x15, 0x00, 0x00,
};
constexpr std::uint8_t kOceanSimMeshProjBytes[]{
    0x0f, 0x28, 0x85, 0xc0, 0x00, 0x00, 0x00, 0x48, 0x8d, 0x95, 0x00, 0x01, 0x00, 0x00,
};
constexpr std::uint8_t kOceanSimSecondaryProjBytes[]{
    0x0f, 0x28, 0x85, 0x90, 0x00, 0x00, 0x00, 0x48, 0x8d, 0x95, 0xd0, 0x00, 0x00, 0x00, 0x0f, 0x28,
};


constexpr std::array kWaterFxSites{
    Site{0x21a6716, kWaterRendererAInlineUpdateBytes, &SkipRightWaterObjAInlineUpdate},
    Site{0x25fa630, kWaterObjAVirtualUpdateBytes, &SkipRightWaterObjAVirtualUpdate},
    Site{0x25fb37a, kWaterObjADrawAUploadGateBytes, &SkipRightWaterObjADrawUpload},
    Site{0x25fb42f, kWaterObjADrawAGpuBuildBytes, &SkipRightWaterObjADrawGpuBuild},
    Site{0x25e2ee0, kStaticNatureReflectionUvBytes, &SyncStaticNatureReflectionUv},
    Site{0x25e7d10, kStaticNatureSecondaryUvBytes, &SyncStaticNatureSecondaryUv},
    Site{0x1fc6dac, kStaticNatureExecDtBytes, &SyncStaticNatureDeltaTime},
    Site{0x1edafa6, kStaticNatureOceanRippleBytes, &SyncOceanSimRipples},
    Site{0x2665ef2, kOceanSimFftUploadGateBytes, &SkipRightOceanSimFftUpload},
    Site{0x26662b0, kOceanSimVirtualUpdateBytes, &SyncOceanSimUpdate},
    Site{0x2666456, kOceanSimCpuFftDispatchBytes, &SkipRightOceanSimCpuFftDispatch},
    Site{0x26664cc, kOceanSimUpdateTailBytes, &CopyOceanSimUpdateTail},
    Site{0x26b9119, kOceanFftCreateSeedBytes, &SeedStereoOceanFft},
    Site{0x266746f, kOceanSimGpuBuildGateBytes, &SkipRightOceanSimGpuBuild},
    Site{0x2668610, kOceanSimDrawFftBindBytes, &BindLeftOceanFftTexture},
    Site{0x26697a4, kOceanSimDrawWaveRtBindBytes, &BindLeftOceanWaveRtTexture},
    Site{0x2668b13, kOceanSimMeshProjBytes, &PreserveOceanSimMeshProjection},
    Site{0x266b4b2, kOceanSimSecondaryProjBytes, &PreserveOceanSimSecondaryProjection},
};

}  // namespace

std::span<const Site> GetKatanaStereoWaterFxSites() noexcept {
    return kWaterFxSites;
}

}  // namespace dwvr::stock_stereo_detail
