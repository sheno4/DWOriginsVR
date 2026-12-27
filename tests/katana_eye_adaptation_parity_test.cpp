#include "katana_eye_adaptation_parity.hpp"

#include <cmath>
#include <cstdio>
#include <cstdlib>

namespace {

int failures = 0;

void Expect(bool condition, const char* expr, int line) {
    if (!condition) {
        std::fprintf(stderr, "FAIL line %d: %s\n", line, expr);
        ++failures;
    }
}

#define EXPECT(expr) Expect((expr), #expr, __LINE__)

void TestNativeEa2TextureValidation() {
    int texPublished2x1 = 0;
    int texNativeEa2 = 0;

    // Published 2x1 RTV-only texture (no UAV flag, or same pointer) must be rejected.
    EXPECT(!dwvr::IsValidNativeEa2ExposureTexture(nullptr, &texPublished2x1, 2, 1, true));
    EXPECT(!dwvr::IsValidNativeEa2ExposureTexture(&texPublished2x1, &texPublished2x1, 2, 1, true));
    EXPECT(!dwvr::IsValidNativeEa2ExposureTexture(&texNativeEa2, &texPublished2x1, 2, 1, false));
    EXPECT(!dwvr::IsValidNativeEa2ExposureTexture(&texNativeEa2, nullptr, 2, 1, false));
    EXPECT(!dwvr::IsValidNativeEa2ExposureTexture(&texNativeEa2, &texPublished2x1, 1, 1, true));
    EXPECT(!dwvr::IsValidNativeEa2ExposureTexture(&texNativeEa2, &texPublished2x1, 2, 0, true));

    // Native UAV EA2OutputExposureScale is 2x1 (or wider) with D3D12 UAV flag set.
    EXPECT(dwvr::IsValidNativeEa2ExposureTexture(&texNativeEa2, &texPublished2x1, 2, 1, true));
    EXPECT(dwvr::IsValidNativeEa2ExposureTexture(&texNativeEa2, nullptr, 2, 1, true));
    EXPECT(dwvr::IsValidNativeEa2ExposureTexture(&texNativeEa2, &texPublished2x1, 4, 1, true));
}

void TestRightEyeEa2SwapPlan() {
    int leftNativeEa2 = 0;

    // Non-right eye or non-stereo passes remain untouched.
    EXPECT(dwvr::PlanRightEyeEa2Swap(false, &leftNativeEa2) == dwvr::KatanaRightEa2Action::LeaveNative);
    EXPECT(dwvr::PlanRightEyeEa2Swap(false, nullptr) == dwvr::KatanaRightEa2Action::LeaveNative);

    // Right stereo eye with captured Left native EA2 binds Left read-only.
    EXPECT(dwvr::PlanRightEyeEa2Swap(true, &leftNativeEa2) == dwvr::KatanaRightEa2Action::UsePrimaryReadOnly);

    // Right stereo eye without captured Left native EA2 bypasses 2x1 non-UAV swap.
    EXPECT(dwvr::PlanRightEyeEa2Swap(true, nullptr) == dwvr::KatanaRightEa2Action::BypassToOwnUav);
}

void TestEa2ComputePassClassification() {
    constexpr std::uint32_t kClearHist = 0x1111u;
    constexpr std::uint32_t kCalcHist = 0x2222u;
    constexpr std::uint32_t kCalcExp = 0x3333u;
    constexpr std::uint32_t kCalcHistMask = 0x4444u;
    constexpr std::uint32_t kDrawBloomPrefilter = 0x5555u;
    constexpr std::uint32_t kDownBloom0 = 0x6666u;
    constexpr std::uint32_t kUpBloom = 0x7777u;

    EXPECT(dwvr::IsEa2ComputePassId(kClearHist, kClearHist, kCalcHist, kCalcExp, kCalcHistMask));
    EXPECT(dwvr::IsEa2ComputePassId(kCalcHist, kClearHist, kCalcHist, kCalcExp, kCalcHistMask));
    EXPECT(dwvr::IsEa2ComputePassId(kCalcExp, kClearHist, kCalcHist, kCalcExp, kCalcHistMask));
    EXPECT(dwvr::IsEa2ComputePassId(kCalcHistMask, kClearHist, kCalcHist, kCalcExp, kCalcHistMask));

    // Bloom passes and zero IDs must never be stripped.
    EXPECT(!dwvr::IsEa2ComputePassId(0u, kClearHist, kCalcHist, kCalcExp, kCalcHistMask));
    EXPECT(!dwvr::IsEa2ComputePassId(kDrawBloomPrefilter, kClearHist, kCalcHist, kCalcExp, kCalcHistMask));
    EXPECT(!dwvr::IsEa2ComputePassId(kDownBloom0, kClearHist, kCalcHist, kCalcExp, kCalcHistMask));
    EXPECT(!dwvr::IsEa2ComputePassId(kUpBloom, kClearHist, kCalcHist, kCalcExp, kCalcHistMask));
}

void TestEyeAdaptation4KCBSyncAcrossEyes() {
    int leftBloomDefault = 0, leftBloom4k = 0;
    int rightBloomDefault = 0, rightBloom4k = 0;
    const void* leftActive = &leftBloomDefault;
    const void* rightActive = &rightBloomDefault;
    std::uint8_t globalLastWant4k = 0;

    auto simulateNativePrePass = [&](bool want4k, const void*& active, const void* tex4k, const void* texDef) {
        if (const auto primed =
                dwvr::ResolveEyeAdaptation4KCBFlag(want4k, active, tex4k, texDef, globalLastWant4k)) {
            globalLastWant4k = *primed;
        }
        const std::uint8_t bl = want4k ? 1u : 0u;
        if (globalLastWant4k != bl) {
            if (want4k && tex4k != nullptr) {
                active = tex4k;
            } else {
                active = texDef;
            }
        }
        globalLastWant4k = bl;
    };

    // Frame 1 with Enable4KCBFix = 1: Left flips global 0 -> 1, then Right MUST ALSO switch to rightBloom4k!
    simulateNativePrePass(true, leftActive, &leftBloom4k, &leftBloomDefault);
    EXPECT(leftActive == &leftBloom4k);
    EXPECT(globalLastWant4k == 1u);

    simulateNativePrePass(true, rightActive, &rightBloom4k, &rightBloomDefault);
    EXPECT(rightActive == &rightBloom4k);
    EXPECT(globalLastWant4k == 1u);

    // Frame 2 with Enable4KCBFix = 1: both already match; Resolve returns nullopt (no redundant swap).
    EXPECT(!dwvr::ResolveEyeAdaptation4KCBFlag(true, leftActive, &leftBloom4k, &leftBloomDefault, globalLastWant4k)
                .has_value());
    EXPECT(!dwvr::ResolveEyeAdaptation4KCBFlag(true, rightActive, &rightBloom4k, &rightBloomDefault, globalLastWant4k)
                .has_value());

    // Frame 3 switches back to Enable4KCBFix = 0: Left flips 1 -> 0, Right MUST ALSO revert to rightBloomDefault!
    simulateNativePrePass(false, leftActive, &leftBloom4k, &leftBloomDefault);
    EXPECT(leftActive == &leftBloomDefault);
    EXPECT(globalLastWant4k == 0u);

    simulateNativePrePass(false, rightActive, &rightBloom4k, &rightBloomDefault);
    EXPECT(rightActive == &rightBloomDefault);
    EXPECT(globalLastWant4k == 0u);

    // Edge case: want4k = 1 but bloom4kTex is nullptr -> desired is default; must revert if currently on 4k.
    rightActive = &rightBloom4k;
    globalLastWant4k = 1u;
    const auto primedNull4k =
        dwvr::ResolveEyeAdaptation4KCBFlag(true, rightActive, nullptr, &rightBloomDefault, globalLastWant4k);
    EXPECT(primedNull4k.has_value() && *primedNull4k == 0u);
    simulateNativePrePass(true, rightActive, nullptr, &rightBloomDefault);
    EXPECT(rightActive == &rightBloomDefault);
}

void TestRightPointLightShadowSlotRemap() {
    EXPECT(dwvr::RemapRightPointLightShadowSlot(true, 6u, 6u) == 0u);
    EXPECT(dwvr::RemapRightPointLightShadowSlot(false, 6u, 6u) == 6u);
    EXPECT(dwvr::RemapRightPointLightShadowSlot(true, 0u, 0u) == 0u);
    EXPECT(dwvr::RemapRightPointLightShadowSlot(true, 0u, 6u) == 6u);
    EXPECT(dwvr::RemapRightPointLightShadowSlot(true, 6u, 1u) == 1u);
    EXPECT(dwvr::RemapRightPointLightShadowSlot(true, 6u, 0u) == 0u);
}

void TestLensSimulateModeBankPerEyeIsolation() {
    dwvr::KatanaLensModeBank bank{};

    // Initial transition 0 -> 1 must be observed independently by BOTH eyes.
    EXPECT(bank.SwapForEye(0u, 1u) == 0u);
    EXPECT(bank.SwapForEye(1u, 1u) == 0u);

    // Steady state mode=1 reports prev=1 for both eyes.
    EXPECT(bank.SwapForEye(0u, 1u) == 1u);
    EXPECT(bank.SwapForEye(1u, 1u) == 1u);

    // Mode drops to 0 then returns to 2: both eyes observe 0 -> 2.
    EXPECT(bank.SwapForEye(0u, 0u) == 1u);
    EXPECT(bank.SwapForEye(1u, 0u) == 1u);
    EXPECT(bank.SwapForEye(0u, 2u) == 0u);
    EXPECT(bank.SwapForEye(1u, 2u) == 0u);

    bank.Reset();
    EXPECT(bank.SwapForEye(1u, 3u) == 0u);
}

void TestRightBeginSceneClearSafety() {
    int baseSurface = 0;
    int sceneColorSurface = 0;
    int directOcclusionSurface = 0;

    // Valid push: BeginScene pushed DirectOcclusion (depth 1 -> 2, distinct offscreen surface).
    EXPECT(dwvr::ShouldClearRightBeginSceneTarget(
        true, true, 1, &baseSurface, 2, &directOcclusionSurface, 1, &baseSurface, &sceneColorSurface));

    // Skipped by CheckSkip ([context+0x780] < 0): must block 0xFFFFFFFF white clear!
    EXPECT(!dwvr::ShouldClearRightBeginSceneTarget(
        false, true, 1, &baseSurface, 2, &directOcclusionSurface, 1, &baseSurface, &sceneColorSurface));

    // BeginScene early-exited without pushing (depth remained 1, surface remained baseSurface): MUST block!
    EXPECT(!dwvr::ShouldClearRightBeginSceneTarget(
        true, true, 1, &baseSurface, 1, &baseSurface, 1, &baseSurface, &sceneColorSurface));

    // Current target is baseSurface or primarySceneColor even if depth differs: MUST block!
    EXPECT(!dwvr::ShouldClearRightBeginSceneTarget(
        true, true, 1, &sceneColorSurface, 2, &baseSurface, 1, &baseSurface, &sceneColorSurface));
    EXPECT(!dwvr::ShouldClearRightBeginSceneTarget(
        true, true, 1, &baseSurface, 2, &sceneColorSurface, 1, &baseSurface, &sceneColorSurface));

    // Unmatched BeginScene instance or null surface: MUST block!
    EXPECT(!dwvr::ShouldClearRightBeginSceneTarget(
        true, false, 1, &baseSurface, 2, &directOcclusionSurface, 1, &baseSurface, &sceneColorSurface));
    EXPECT(!dwvr::ShouldClearRightBeginSceneTarget(
        true, true, 1, &baseSurface, 2, nullptr, 1, &baseSurface, &sceneColorSurface));
}

void TestRightLensFirstExecResetTracker() {
    dwvr::KatanaRightLensResetTracker tracker{};
    int sceneA = 0;
    int sceneB = 0;
    int lensA = 0;
    int lensB = 0;

    // First right-eye stereo frame forces IsFirstExec=1 when native right was 0.
    EXPECT(tracker.ShouldForceRightFirstExec(10u, &sceneA, &lensA, false, false));

    // Consecutive steady-state stereo frames do NOT force reset.
    EXPECT(!tracker.ShouldForceRightFirstExec(11u, &sceneA, &lensA, false, false));
    EXPECT(!tracker.ShouldForceRightFirstExec(12u, &sceneA, &lensA, false, false));

    // Left eye camera cut (primaryFirstExec=true) propagates to Right.
    EXPECT(tracker.ShouldForceRightFirstExec(13u, &sceneA, &lensA, true, false));
    EXPECT(!tracker.ShouldForceRightFirstExec(14u, &sceneA, &lensA, false, false));

    // monoSkipped loading gap (frameSerial jumped 14 -> 420) forces Right reset ONCE.
    EXPECT(tracker.ShouldForceRightFirstExec(420u, &sceneA, &lensA, false, false));
    EXPECT(!tracker.ShouldForceRightFirstExec(421u, &sceneA, &lensA, false, false));

    // Scene pointer or LensSimulate instance change forces Right reset ONCE.
    EXPECT(tracker.ShouldForceRightFirstExec(422u, &sceneB, &lensA, false, false));
    EXPECT(!tracker.ShouldForceRightFirstExec(423u, &sceneB, &lensA, false, false));
    EXPECT(tracker.ShouldForceRightFirstExec(424u, &sceneB, &lensB, false, false));

    // If native right already has IsFirstExec=1, tracker updates state without overriding.
    EXPECT(!tracker.ShouldForceRightFirstExec(900u, &sceneA, &lensA, true, true));
    EXPECT(!tracker.ShouldForceRightFirstExec(901u, &sceneA, &lensA, false, false));
}

void TestRightApplyResetPlaneClearGuard() {
    int leftEa2 = 0, leftHistory = 0, rightPrivate = 0;
    int sharedTable = 0, rightTable = 0;

    // Shared LensSimulate plane table: Right must not wipe Left's persistent planes.
    EXPECT(dwvr::ShouldSkipRightApplyResetPlaneClear(true, &leftEa2, &sharedTable, &leftEa2, &sharedTable));
    EXPECT(dwvr::ShouldSkipRightApplyResetPlaneClear(true, &leftHistory, &sharedTable, &leftEa2, &sharedTable));
    // Primary EA2 texture bound into a private right table is still protected.
    EXPECT(dwvr::ShouldSkipRightApplyResetPlaneClear(true, &leftEa2, &rightTable, &leftEa2, &sharedTable));
    // Right's own planes in its own table still get the native reset clear.
    EXPECT(!dwvr::ShouldSkipRightApplyResetPlaneClear(true, &rightPrivate, &rightTable, &leftEa2, &sharedTable));
    // Left eye, flatscreen, and null candidates are never touched.
    EXPECT(!dwvr::ShouldSkipRightApplyResetPlaneClear(false, &leftEa2, &sharedTable, &leftEa2, &sharedTable));
    EXPECT(!dwvr::ShouldSkipRightApplyResetPlaneClear(true, nullptr, &sharedTable, &leftEa2, &sharedTable));
    EXPECT(!dwvr::ShouldSkipRightApplyResetPlaneClear(true, &rightPrivate, &rightTable, nullptr, nullptr));
    EXPECT(!dwvr::ShouldSkipRightApplyResetPlaneClear(true, &rightPrivate, nullptr, nullptr, nullptr));
}

void TestPreExposureSync() {
    int packageA = 0, packageB = 0;
    dwvr::KatanaPreExposureSyncState sync{};
    const float leftInv = 1.0f / 0.35f;

    // Poisoned right ring (0.0f -> 1 / 1e-7) is replaced by the primary value.
    sync.RecordPrimary(&packageA, leftInv);
    const auto first = sync.ConsumeRight(&packageA);
    EXPECT(first.has_value() && *first == leftInv);
    // Consumed once per primary record (no stale reuse on the next frame).
    EXPECT(!sync.ConsumeRight(&packageA).has_value());

    // Boot ring value (1e6 exposure) and flag_44E slot-0-only 10000 also sync.
    sync.RecordPrimary(&packageA, 1.0f / 10000.0f);
    const auto boot = sync.ConsumeRight(&packageA);
    EXPECT(boot.has_value() && *boot == 1.0f / 10000.0f);

    // Different package (stale frame) never consumes the primary value.
    sync.RecordPrimary(&packageA, leftInv);
    EXPECT(!sync.ConsumeRight(&packageB).has_value());
    EXPECT(!sync.ConsumeRight(&packageA).has_value());

    // Non-finite / non-positive primary values or null packages are rejected.
    sync.RecordPrimary(&packageA, std::nanf(""));
    EXPECT(!sync.ConsumeRight(&packageA).has_value());
    sync.RecordPrimary(&packageA, 0.0f);
    EXPECT(!sync.ConsumeRight(&packageA).has_value());
    sync.RecordPrimary(&packageA, -1.0f);
    EXPECT(!sync.ConsumeRight(&packageA).has_value());
    sync.RecordPrimary(nullptr, leftInv);
    EXPECT(!sync.ConsumeRight(nullptr).has_value());

    // Reset (primary package not stereo) drops the pending value.
    sync.RecordPrimary(&packageA, leftInv);
    sync.Reset();
    EXPECT(!sync.ConsumeRight(&packageA).has_value());
}

void TestStereoStaticShadowCacheState() {
    dwvr::StereoStaticShadowCacheState state{};

    // Shared shadows enabled: steady-state Left Eye preserves native static shadow cache (dirty=0).
    EXPECT(!state.ShouldInvalidateStaticCache(true, false));
    EXPECT(!state.ShouldIsolateWorldShadowKey(true, false));
    EXPECT(!state.ShouldInvalidateStaticCache(true, false));

    // If a non-standard scene falls back to per-eye Right Eye shadow update,
    // Right Eye invalidates once AND arms a one-shot resync on the next Left Eye frame.
    EXPECT(state.ShouldInvalidateStaticCache(true, true));
    EXPECT(state.ShouldIsolateWorldShadowKey(true, true));
    EXPECT(state.ShouldIsolateWorldShadowKey(true, false));
    EXPECT(state.ShouldInvalidateStaticCache(true, false));
    // Subsequent Left Eye frame returns immediately to warm static cache (dirty=0).
    EXPECT(!state.ShouldInvalidateStaticCache(true, false));
    EXPECT(!state.ShouldIsolateWorldShadowKey(true, false));

    // Shared shadows disabled (--vr-per-eye-shadows): legacy per-eye invalidation always active.
    EXPECT(state.ShouldInvalidateStaticCache(false, false));
    EXPECT(state.ShouldInvalidateStaticCache(false, true));
    EXPECT(state.ShouldIsolateWorldShadowKey(false, false));
    EXPECT(state.ShouldIsolateWorldShadowKey(false, true));
}

void TestStereoDirectionalShadowSwap() {
    alignas(16) std::array<std::byte, 0x90> leftWrapper{};
    alignas(16) std::array<std::byte, 0x90> rightWrapper{};

    int leftRendererObj = 1, rightRendererObj = 2, wrongRendererObj = 3;
    const void* leftHolder = &leftRendererObj;
    const void* rightHolder = &rightRendererObj;
    int leftParams = 10, rightParams = 20;
    int leftAux = 30, rightAux = 40;
    int leftSub[4] = {100, 101, 102, 103};
    int rightSub[4] = {200, 201, 202, 203};
    int leftTertiary = 300, rightTertiary = 400;

    const auto writePtr = [](std::array<std::byte, 0x90>& buf, std::size_t off, const void* p) {
        std::memcpy(buf.data() + off, &p, sizeof(p));
    };
    const auto readPtr = [](const std::array<std::byte, 0x90>& buf, std::size_t off) {
        const void* p{};
        std::memcpy(&p, buf.data() + off, sizeof(p));
        return p;
    };

    writePtr(leftWrapper, 0x08, &leftParams);
    writePtr(leftWrapper, 0x20, &leftHolder);
    writePtr(leftWrapper, 0x28, &leftAux);
    for (std::size_t i = 0; i < 4; ++i) {
        writePtr(leftWrapper, 0x30 + i * 8, &leftSub[i]);
    }
    writePtr(leftWrapper, 0x50, &leftTertiary);

    writePtr(rightWrapper, 0x08, &rightParams);
    writePtr(rightWrapper, 0x20, &rightHolder);
    writePtr(rightWrapper, 0x28, &rightAux);
    for (std::size_t i = 0; i < 4; ++i) {
        writePtr(rightWrapper, 0x30 + i * 8, &rightSub[i]);
    }
    writePtr(rightWrapper, 0x50, &rightTertiary);

    dwvr::StereoDirectionalShadowSwap swap{};

    // Reject invalid/mismatched inputs without mutating rightWrapper.
    EXPECT(!swap.Activate(nullptr, &leftRendererObj, rightWrapper.data()));
    EXPECT(!swap.Activate(leftWrapper.data(), &wrongRendererObj, rightWrapper.data()));
    EXPECT(!swap.Activate(leftWrapper.data(), &leftRendererObj, leftWrapper.data()));
    EXPECT(readPtr(rightWrapper, 0x08) == &rightParams);
    EXPECT(readPtr(rightWrapper, 0x20) == &rightHolder);

    // Valid activation swaps ONLY +0x08 (params) and +0x20 (directional sun CSM holder).
    EXPECT(swap.Activate(leftWrapper.data(), &leftRendererObj, rightWrapper.data()));
    EXPECT(swap.active);
    EXPECT(readPtr(rightWrapper, 0x08) == &leftParams);
    EXPECT(readPtr(rightWrapper, 0x20) == &leftHolder);
    // Aux (+0x28), SubLightShadow (+0x30..+0x48), and TertiaryShadow (+0x50) remain private to Right!
    EXPECT(readPtr(rightWrapper, 0x28) == &rightAux);
    for (std::size_t i = 0; i < 4; ++i) {
        EXPECT(readPtr(rightWrapper, 0x30 + i * 8) == &rightSub[i]);
    }
    EXPECT(readPtr(rightWrapper, 0x50) == &rightTertiary);

    // Restore puts Right's original +0x08 and +0x20 back cleanly.
    swap.Restore();
    EXPECT(!swap.active);
    EXPECT(readPtr(rightWrapper, 0x08) == &rightParams);
    EXPECT(readPtr(rightWrapper, 0x20) == &rightHolder);
    EXPECT(readPtr(rightWrapper, 0x28) == &rightAux);
    for (std::size_t i = 0; i < 4; ++i) {
        EXPECT(readPtr(rightWrapper, 0x30 + i * 8) == &rightSub[i]);
    }
    EXPECT(readPtr(rightWrapper, 0x50) == &rightTertiary);

    // Null left directional holder must fail cleanly.
    writePtr(leftWrapper, 0x20, nullptr);
    EXPECT(!swap.Activate(leftWrapper.data(), &leftRendererObj, rightWrapper.data()));
    EXPECT(readPtr(rightWrapper, 0x08) == &rightParams);
    EXPECT(readPtr(rightWrapper, 0x20) == &rightHolder);
}

void TestStereoLocalLightListSwap() {
    alignas(16) std::array<std::byte, 0x3e00> leftView{};
    alignas(16) std::array<std::byte, 0x3e00> rightView{};
    int leftPt = 1, leftSpot = 2, leftShadow = 3, leftSpecial = 4;
    int rightPt = 11, rightSpot = 12, rightShadow = 13, rightSpecial = 14;
    const auto writePtr = [](std::array<std::byte, 0x3e00>& buf, std::size_t off, const void* ptr) {
        std::memcpy(buf.data() + off, &ptr, sizeof(ptr));
    };
    const auto readPtr = [](const std::array<std::byte, 0x3e00>& buf, std::size_t off) {
        const void* ptr{};
        std::memcpy(&ptr, buf.data() + off, sizeof(ptr));
        return ptr;
    };
    writePtr(leftView, dwvr::kViewPointLightListOffset, &leftPt);
    writePtr(leftView, dwvr::kViewSpotLightListOffset, &leftSpot);
    writePtr(leftView, dwvr::kViewShadowLightListOffset, &leftShadow);
    writePtr(leftView, dwvr::kViewSpecialLightListOffset, &leftSpecial);
    writePtr(rightView, dwvr::kViewPointLightListOffset, &rightPt);
    writePtr(rightView, dwvr::kViewSpotLightListOffset, &rightSpot);
    writePtr(rightView, dwvr::kViewShadowLightListOffset, &rightShadow);
    writePtr(rightView, dwvr::kViewSpecialLightListOffset, &rightSpecial);

    dwvr::StereoLocalLightListSwap swap{};
    EXPECT(!swap.Activate(nullptr, rightView.data()));
    EXPECT(!swap.Activate(leftView.data(), leftView.data()));
    EXPECT(swap.Activate(leftView.data(), rightView.data()));
    EXPECT(swap.active);
    EXPECT(readPtr(rightView, dwvr::kViewPointLightListOffset) == &leftPt);
    EXPECT(readPtr(rightView, dwvr::kViewSpotLightListOffset) == &leftSpot);
    EXPECT(readPtr(rightView, dwvr::kViewShadowLightListOffset) == &leftShadow);
    EXPECT(readPtr(rightView, dwvr::kViewSpecialLightListOffset) == &leftSpecial);

    swap.Restore();
    EXPECT(!swap.active);
    EXPECT(readPtr(rightView, dwvr::kViewPointLightListOffset) == &rightPt);
    EXPECT(readPtr(rightView, dwvr::kViewSpotLightListOffset) == &rightSpot);
    EXPECT(readPtr(rightView, dwvr::kViewShadowLightListOffset) == &rightShadow);
    EXPECT(readPtr(rightView, dwvr::kViewSpecialLightListOffset) == &rightSpecial);

    // Null point+spot lists on left must fail cleanly without mutating right.
    writePtr(leftView, dwvr::kViewPointLightListOffset, nullptr);
    writePtr(leftView, dwvr::kViewSpotLightListOffset, nullptr);
    EXPECT(!swap.Activate(leftView.data(), rightView.data()));
    EXPECT(readPtr(rightView, dwvr::kViewPointLightListOffset) == &rightPt);
    EXPECT(readPtr(rightView, dwvr::kViewSpotLightListOffset) == &rightSpot);
}

void TestStereoSimMeshDedupSet() {
    dwvr::StereoSimMeshDedupSet set{};
    EXPECT(!set.Contains(0x1000u, 0x2000u));
    EXPECT(!set.Insert(0u, 0x2000u));
    EXPECT(!set.Insert(0x1000u, 0u));

    // Same (skinBinding, simObject) pair deduplicates; distinct instances sharing a
    // simObject template do NOT collide.
    EXPECT(set.Insert(0x1000u, 0x2000u));
    EXPECT(set.Contains(0x1000u, 0x2000u));
    EXPECT(!set.Contains(0x1008u, 0x2000u));
    EXPECT(!set.Contains(0x1000u, 0x2008u));

    // Duplicate insert does not inflate count.
    EXPECT(set.Insert(0x1000u, 0x2000u));
    EXPECT(set.count == 1u);

    // Multiple distinct instances all resolve accurately, and Reset clears cleanly.
    for (std::uintptr_t i = 1; i <= 128; ++i) {
        EXPECT(set.Insert(0x10000u + i * 0x40u, 0x20000u + (i & 7u) * 0x10u));
    }
    for (std::uintptr_t i = 1; i <= 128; ++i) {
        EXPECT(set.Contains(0x10000u + i * 0x40u, 0x20000u + (i & 7u) * 0x10u));
    }
    set.Reset();
    EXPECT(set.count == 0u);
    EXPECT(!set.Contains(0x1000u, 0x2000u));
}

void TestComputeTerrainAtlasSignature() {
    EXPECT(!dwvr::ComputeTerrainAtlasSignature(nullptr).has_value());

    alignas(16) std::array<std::byte, 0xf0> leftNode{};
    alignas(16) std::array<std::byte, 0xf0> rightNode{};
    alignas(16) std::array<std::byte, 0x78 * 2> leftRects{};
    alignas(16) std::array<std::byte, 0x78 * 2> rightRects{};

    int rt0 = 1, rt1 = 2, src0 = 3;
    const auto put = [](auto& buf, std::size_t off, auto val) {
        std::memcpy(buf.data() + off, &val, sizeof(val));
    };

    const auto fillRects = [&](std::array<std::byte, 0x78 * 2>& rects, std::uint32_t x1) {
        put(rects, 0x00, static_cast<const void*>(&src0));
        put(rects, 0x28, std::uint32_t{16});
        put(rects, 0x2c, std::uint32_t{32});
        put(rects, 0x30, x1);
        put(rects, 0x34, std::uint32_t{128});
    };
    fillRects(leftRects, 64u);
    fillRects(rightRects, 64u);

    // Separate per-slot node and cloned rect array addresses with identical RTs
    // and rect contents MUST produce the exact same signature.
    put(leftNode, 0x00, static_cast<const void*>(&rt0));
    put(leftNode, 0x08, static_cast<const void*>(&rt1));
    put(leftNode, 0x28, static_cast<const void*>(leftRects.data()));
    put(leftNode, 0x30, std::uint32_t{1});
    put(leftNode, 0xe8, std::uint32_t{1});

    put(rightNode, 0x00, static_cast<const void*>(&rt0));
    put(rightNode, 0x08, static_cast<const void*>(&rt1));
    put(rightNode, 0x28, static_cast<const void*>(rightRects.data()));
    put(rightNode, 0x30, std::uint32_t{1});
    put(rightNode, 0xe8, std::uint32_t{1});

    const auto leftSig = dwvr::ComputeTerrainAtlasSignature(leftNode.data());
    const auto rightSig = dwvr::ComputeTerrainAtlasSignature(rightNode.data());
    EXPECT(leftSig.has_value() && rightSig.has_value() && *leftSig == *rightSig);

    // Changing rect coordinates or target RT MUST change the signature so Right falls back.
    fillRects(rightRects, 96u);
    const auto diffRectSig = dwvr::ComputeTerrainAtlasSignature(rightNode.data());
    EXPECT(diffRectSig.has_value() && *diffRectSig != *leftSig);

    // Out-of-bounds entryCount (> 4) or null rect array with non-zero rectCount rejects cleanly.
    put(rightNode, 0xe8, std::uint32_t{5});
    EXPECT(!dwvr::ComputeTerrainAtlasSignature(rightNode.data()).has_value());
    put(rightNode, 0xe8, std::uint32_t{1});
    put(rightNode, 0x28, static_cast<const void*>(nullptr));
    EXPECT(!dwvr::ComputeTerrainAtlasSignature(rightNode.data()).has_value());
}

}  // namespace

int main() {
    TestRightApplyResetPlaneClearGuard();
    TestPreExposureSync();
    TestStereoStaticShadowCacheState();
    TestStereoDirectionalShadowSwap();
    TestStereoLocalLightListSwap();
    TestStereoSimMeshDedupSet();
    TestComputeTerrainAtlasSignature();
    TestNativeEa2TextureValidation();
    TestRightEyeEa2SwapPlan();
    TestEa2ComputePassClassification();
    TestEyeAdaptation4KCBSyncAcrossEyes();
    TestRightPointLightShadowSlotRemap();
    TestLensSimulateModeBankPerEyeIsolation();
    TestRightBeginSceneClearSafety();
    TestRightLensFirstExecResetTracker();
    if (failures != 0) {
        std::fprintf(stderr, "katana_eye_adaptation_parity_test FAILED (%d failures)\n", failures);
        return EXIT_FAILURE;
    }
    std::printf("katana_eye_adaptation_parity_test PASSED\n");
    return EXIT_SUCCESS;
}
