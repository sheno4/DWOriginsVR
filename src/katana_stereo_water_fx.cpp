#include "katana_stereo_state.hpp"

#include "katana_stereo.hpp"
#include "katana_water_parity.hpp"
#include "log.hpp"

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
    // from the synced clock; copy the RNG-driven foam ring, UV scroll, timer
    // and CPU ripple pool so the right twin uploads identical data.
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

void PreserveOceanSimMeshProjection(SafetyHookContext& ctx) noexcept {
    const auto eye = ActiveStereoWaterEye();
    if (!eye || !ctx.rbp || !ctx.r14) {
        return;
    }
    if (ApplyKatanaAsymmetricFrustumLens({reinterpret_cast<std::byte*>(ctx.rbp + 0x100), 64},
                                         {reinterpret_cast<const std::byte*>(ctx.r14 + 0xc0), 64})) {
        static std::atomic<bool> loggedOceanMeshProj{};
        if (!loggedOceanMeshProj.exchange(true, std::memory_order_acq_rel)) {
            Log("Katana preserved stereo VR asymmetric frustum lens in OceanSim surface projection.");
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
constexpr std::uint8_t kOceanSimVirtualUpdateBytes[]{
    0x48, 0x89, 0x5c, 0x24, 0x08, 0x48, 0x89, 0x74, 0x24, 0x10, 0x57, 0x48, 0x83, 0xec, 0x30,
};
constexpr std::uint8_t kOceanSimUpdateTailBytes[]{
    0x48, 0x8b, 0x5c, 0x24, 0x40, 0xb0, 0x01, 0x48, 0x8b, 0x74, 0x24, 0x48,
};
constexpr std::uint8_t kOceanFftCreateSeedBytes[]{
    0x89, 0x83, 0xdc, 0x00, 0x00, 0x00, 0x45, 0x8b, 0xcd, 0x48, 0x8b, 0x94, 0x24, 0xb8, 0x00, 0x00, 0x00,
};
constexpr std::uint8_t kOceanSimMeshProjBytes[]{
    0x0f, 0x28, 0x85, 0xc0, 0x00, 0x00, 0x00, 0x48, 0x8d, 0x95, 0x00, 0x01, 0x00, 0x00,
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
    Site{0x26662b0, kOceanSimVirtualUpdateBytes, &SyncOceanSimUpdate},
    Site{0x26664cc, kOceanSimUpdateTailBytes, &CopyOceanSimUpdateTail},
    Site{0x26b9119, kOceanFftCreateSeedBytes, &SeedStereoOceanFft},
    Site{0x2668b13, kOceanSimMeshProjBytes, &PreserveOceanSimMeshProjection},
};

}  // namespace

std::span<const Site> GetKatanaStereoWaterFxSites() noexcept {
    return kWaterFxSites;
}

}  // namespace dwvr::stock_stereo_detail
