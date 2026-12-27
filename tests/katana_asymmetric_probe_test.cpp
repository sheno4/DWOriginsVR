#include "katana_asymmetric_probe.hpp"
#include "katana_stereo_camera.hpp"
#include "katana_stereo_ui_math.hpp"
#include "katana_test_helpers.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <vector>

namespace dwvr {
void Log(const char*) noexcept {}
}  // namespace dwvr

namespace {

using namespace dwvr;
using namespace dwvr::asym_probe;
using namespace dwvr_test;

std::uint16_t FloatToHalf(float value) noexcept {
    std::uint32_t bits{};
    std::memcpy(&bits, &value, sizeof(bits));
    const std::uint32_t sign = (bits >> 16) & 0x8000u;
    const int exp = static_cast<int>((bits >> 23) & 0xffu) - 127 + 15;
    const std::uint32_t mant = (bits >> 13) & 0x03ffu;
    if (exp <= 0) return static_cast<std::uint16_t>(sign);
    if (exp >= 31) return static_cast<std::uint16_t>(sign | 0x7c00u);
    return static_cast<std::uint16_t>(sign | (static_cast<std::uint32_t>(exp) << 10) | mant);
}

std::uint32_t PackR11G11B10(float r, float g, float b) noexcept {
    auto enc = [](float v, unsigned mantBits) noexcept -> std::uint32_t {
        if (v <= 0.0f) return 0u;
        std::uint32_t bits{};
        std::memcpy(&bits, &v, sizeof(bits));
        const int exp = static_cast<int>((bits >> 23) & 0xffu) - 127 + 15;
        if (exp <= 0) return 0u;
        if (exp >= 31) return (30u << mantBits) | ((1u << mantBits) - 1u);
        const std::uint32_t mant = (bits >> (23 - mantBits)) & ((1u << mantBits) - 1u);
        return (static_cast<std::uint32_t>(exp) << mantBits) | mant;
    };
    return enc(r, 6) | (enc(g, 6) << 11) | (enc(b, 5) << 22);
}

bool TestPixelDecoders() {
    // BGRA8
    {
        std::array<std::byte, 4> px{std::byte{51}, std::byte{102}, std::byte{204}, std::byte{255}};
        const auto rgb = DecodeProbePixel(px.data(), DXGI_FORMAT_B8G8R8A8_UNORM);
        if (!Near(rgb[0], 0.8f, 1e-3f) || !Near(rgb[1], 0.4f, 1e-3f) || !Near(rgb[2], 0.2f, 1e-3f)) {
            std::fprintf(stderr, "FAIL: BGRA8 decode mismatch\n");
            return false;
        }
    }
    // RGBA16F HDR tone compression x/(1+|x|)
    {
        std::array<std::uint16_t, 4> h{FloatToHalf(1.0f), FloatToHalf(3.0f), FloatToHalf(0.0f), FloatToHalf(1.0f)};
        const auto rgb = DecodeProbePixel(reinterpret_cast<const std::byte*>(h.data()), DXGI_FORMAT_R16G16B16A16_FLOAT);
        if (!Near(rgb[0], 0.5f, 1e-3f) || !Near(rgb[1], 0.75f, 1e-3f) || !Near(rgb[2], 0.0f, 1e-3f)) {
            std::fprintf(stderr, "FAIL: RGBA16F decode mismatch: %g %g %g\n", rgb[0], rgb[1], rgb[2]);
            return false;
        }
    }
    // R11G11B10F
    {
        const std::uint32_t packed = PackR11G11B10(1.0f, 3.0f, 0.25f);
        const auto rgb = DecodeProbePixel(reinterpret_cast<const std::byte*>(&packed), DXGI_FORMAT_R11G11B10_FLOAT);
        if (!Near(rgb[0], 0.5f, 2e-2f) || !Near(rgb[1], 0.75f, 2e-2f) || !Near(rgb[2], 0.2f, 2e-2f)) {
            std::fprintf(stderr, "FAIL: R11G11B10F decode mismatch: %g %g %g\n", rgb[0], rgb[1], rgb[2]);
            return false;
        }
    }
    // R8 SSAO
    {
        std::byte v{128};
        const auto rgb = DecodeProbePixel(&v, DXGI_FORMAT_R8_UNORM);
        if (!Near(rgb[0], 128.0f / 255.0f, 1e-3f) || rgb[0] != rgb[1] || rgb[1] != rgb[2]) {
            std::fprintf(stderr, "FAIL: R8 decode mismatch\n");
            return false;
        }
    }
    // Typeless format mapping
    if (DescribeProbeFormat(DXGI_FORMAT_B8G8R8A8_TYPELESS).copyFormat != DXGI_FORMAT_B8G8R8A8_UNORM ||
        DescribeProbeFormat(DXGI_FORMAT_R16G16B16A16_TYPELESS).copyFormat != DXGI_FORMAT_R16G16B16A16_FLOAT ||
        DescribeProbeFormat(DXGI_FORMAT_R8_TYPELESS).copyFormat != DXGI_FORMAT_R8_UNORM) {
        std::fprintf(stderr, "FAIL: typeless copy format mapping mismatch\n");
        return false;
    }
    return true;
}

// Synthetic world color as a smooth function of 3D view-space direction (tanX, tanY).
std::array<float, 3> SampleWorldPattern(float tanX, float tanY) noexcept {
    const float r = 0.5f + 0.45f * std::sin(tanX * 4.5f + tanY * 1.7f);
    const float g = 0.5f + 0.45f * std::cos(tanY * 5.2f - tanX * 1.3f);
    const float b = 0.5f + 0.45f * std::sin((tanX - tanY) * 3.8f);
    return {std::clamp(r, 0.0f, 1.0f), std::clamp(g, 0.0f, 1.0f), std::clamp(b, 0.0f, 1.0f)};
}

std::vector<std::byte> RenderSyntheticRows(std::uint32_t width, std::uint32_t height,
                                           std::uint32_t rowStride, const XrFovf& fov,
                                           bool symmetricRender, bool dropOffsetBug, bool leftEdgeClipBug,
                                           const XrBlitUvRect& drsRect, const XrBlitUvRect& sampleRect) {
    const float tL = std::tan(fov.angleLeft);
    const float tR = std::tan(fov.angleRight);
    const float tB = std::tan(fov.angleDown);
    const float tT = std::tan(fov.angleUp);
    const float maxX = std::fmax(std::fabs(tL), std::fabs(tR));
    const float maxY = std::fmax(std::fabs(tB), std::fabs(tT));

    std::vector<std::byte> buf(static_cast<std::size_t>(kProbeRows) * rowStride);
    for (std::uint32_t r = 0; r < kProbeRows; ++r) {
        const std::uint32_t y = ComputeProbeSampleRowY(r, height, sampleRect);
        const float vRt = (static_cast<float>(y) + 0.5f) / static_cast<float>(height);
        const float vViewport = (vRt - drsRect.vOffset) / drsRect.vScale;
        auto* rowPtr = buf.data() + static_cast<std::size_t>(r) * rowStride;
        for (std::uint32_t x = 0; x < width; ++x) {
            const float uRt = (static_cast<float>(x) + 0.5f) / static_cast<float>(width);
            const float uViewport = (uRt - drsRect.uOffset) / drsRect.uScale;
            float tanX = 0.0f, tanY = 0.0f;
            if (symmetricRender) {
                tanX = (2.0f * uViewport - 1.0f) * maxX;
                tanY = (1.0f - 2.0f * vViewport) * maxY;
            } else if (dropOffsetBug) {
                // Simulates a buggy pass that rebuilt symmetric projection from asymmetric (vfov, aspect):
                // keeps exact focal span (tR - tL)/2, (tT - tB)/2, but drops _31/_32 to 0!
                tanX = (2.0f * uViewport - 1.0f) * 0.5f * (tR - tL);
                tanY = (1.0f - 2.0f * vViewport) * 0.5f * (tT - tB);
            } else {
                tanX = tL + uViewport * (tR - tL);
                tanY = tT - vViewport * (tT - tB);
            }
            auto rgb = SampleWorldPattern(tanX, tanY);
            if (leftEdgeClipBug && uViewport < 0.16f) {
                rgb = {0.0f, 0.0f, 0.0f};
            }
            auto* px = rowPtr + static_cast<std::size_t>(x) * 4u;
            px[0] = static_cast<std::byte>(std::lround(rgb[2] * 255.0f));  // B
            px[1] = static_cast<std::byte>(std::lround(rgb[1] * 255.0f));  // G
            px[2] = static_cast<std::byte>(std::lround(rgb[0] * 255.0f));  // R
            px[3] = std::byte{255};
        }
    }
    return buf;
}

bool TestRayMatchedIdentityAndBugDetection() {
    const XrFovf leftFov{-52.0f * kDeg, 38.0f * kDeg, 40.0f * kDeg, -50.0f * kDeg};
    const XrBlitUvRect symUv = ComputeSymmetricFovUvRect(leftFov);
    // Test with DLSS Quality DRS (0.667x0.667) to verify DRS composition too!
    const XrBlitUvRect drs{0.0f, 0.0f, 0.667f, 0.667f};
    const XrBlitUvRect symSample = ComposeProbeUvRect(drs, symUv);
    const XrBlitUvRect asymSample = drs;

    constexpr std::uint32_t kW = 1024;
    constexpr std::uint32_t kH = 1024;
    constexpr std::uint32_t kStride = ((kW * 4u + 511u) & ~511u);

    const auto symRows = RenderSyntheticRows(kW, kH, kStride, leftFov, true, false, false, drs, symSample);
    const auto goodAsymRows = RenderSyntheticRows(kW, kH, kStride, leftFov, false, false, false, drs, asymSample);
    const auto symGrid = BuildProbeGridFromRows(symRows.data(), kStride, kW, DXGI_FORMAT_B8G8R8A8_UNORM, 4, symSample);
    const auto goodAsymGrid = BuildProbeGridFromRows(goodAsymRows.data(), kStride, kW, DXGI_FORMAT_B8G8R8A8_UNORM, 4, asymSample);

    // 1. Correct native asymmetric pass MUST match Symmetric reference to < 0.005!
    const auto goodCmp = CompareProbeGrids(symGrid, goodAsymGrid, kW, kH);
    if (!goodCmp.valid || goodCmp.meanDiff > 0.006f || std::fabs(goodCmp.bestDxPct) > 1.0f ||
        std::fabs(goodCmp.bestDyPct) > 1.0f) {
        std::fprintf(stderr, "FAIL: correct asymmetric pass had unexpected diff=%g dx=%g%% dy=%g%%\n",
                     goodCmp.meanDiff, goodCmp.bestDxPct, goodCmp.bestDyPct);
        return false;
    }

    // 2. Buggy pass that dropped _31/_32 MUST trigger huge meanDiff AND recover exact shift!
    const auto bugShiftRows = RenderSyntheticRows(kW, kH, kStride, leftFov, false, true, false, drs, asymSample);
    const auto bugShiftGrid = BuildProbeGridFromRows(bugShiftRows.data(), kStride, kW, DXGI_FORMAT_B8G8R8A8_UNORM, 4, asymSample);
    const auto shiftCmp = CompareProbeGrids(symGrid, bugShiftGrid, kW, kH);
    // Theoretical shift: p31 = (r+l)/(r-l) = -0.242 -> deltaU = +12.1% (Asym shifted right -> bestDxPct ~ -12% or +12%)
    if (!shiftCmp.valid || shiftCmp.meanDiff < 0.10f || shiftCmp.shiftedMeanDiff > shiftCmp.meanDiff * 0.25f ||
        std::fabs(shiftCmp.bestDxPct) < 8.0f || std::fabs(shiftCmp.bestDyPct) < 5.0f) {
        std::fprintf(stderr, "FAIL: shift bug not detected: mean=%g shifted=%g dx=%g%% dy=%g%%\n",
                     shiftCmp.meanDiff, shiftCmp.shiftedMeanDiff, shiftCmp.bestDxPct, shiftCmp.bestDyPct);
        return false;
    }

    // 3. Buggy pass with outer-left edge culling MUST trigger leftEdgeDiff >> centerDiff!
    const auto bugEdgeRows = RenderSyntheticRows(kW, kH, kStride, leftFov, false, false, true, drs, asymSample);
    const auto bugEdgeGrid = BuildProbeGridFromRows(bugEdgeRows.data(), kStride, kW, DXGI_FORMAT_B8G8R8A8_UNORM, 4, asymSample);
    const auto edgeCmp = CompareProbeGrids(symGrid, bugEdgeGrid, kW, kH);
    if (!edgeCmp.valid || edgeCmp.leftEdgeDiff < 0.25f || edgeCmp.centerDiff > 0.01f ||
        edgeCmp.rightEdgeDiff > 0.01f) {
        std::fprintf(stderr, "FAIL: edge clip bug not detected: L=%g C=%g R=%g\n",
                     edgeCmp.leftEdgeDiff, edgeCmp.centerDiff, edgeCmp.rightEdgeDiff);
        return false;
    }
    return true;
}

bool TestDualModeProjectionAndOverheadUi() {
    auto native = MakeNativeReverseDepthCamera();
    const XrPosef anchor{{0.0f, 0.0f, 0.0f, 1.0f}, {0.0f, 0.0f, 0.0f}};
    const std::array<XrView, 2> eyes{{
        {XR_TYPE_VIEW, nullptr, {{0.0f, 0.0f, 0.0f, 1.0f}, {-0.032f, 0.0f, 0.0f}},
         {-52.0f * kDeg, 38.0f * kDeg, 40.0f * kDeg, -50.0f * kDeg}},
        {XR_TYPE_VIEW, nullptr, {{0.0f, 0.0f, 0.0f, 1.0f}, {+0.032f, 0.0f, 0.0f}},
         {-38.0f * kDeg, 52.0f * kDeg, 40.0f * kDeg, -50.0f * kDeg}},
    }};

    const auto symBuilt = KatanaEyeCameras::Build(native, anchor, eyes, 100.0f, true);
    const auto asymBuilt = KatanaEyeCameras::Build(native, anchor, eyes, 100.0f, false);
    if (!symBuilt || !asymBuilt) {
        std::fprintf(stderr, "FAIL: dual-mode KatanaEyeCameras::Build failed\n");
        return false;
    }
    auto symCam = native;
    auto asymCam = native;
    if (!symBuilt->Write(0, symCam) || !asymBuilt->Write(0, asymCam)) {
        return false;
    }
    float symP31 = 1.0f, symP32 = 1.0f, asymP31 = 0.0f, asymP32 = 0.0f;
    std::memcpy(&symP31, symCam.data() + 0xe0, sizeof(float));
    std::memcpy(&symP32, symCam.data() + 0xe4, sizeof(float));
    std::memcpy(&asymP31, asymCam.data() + 0xe0, sizeof(float));
    std::memcpy(&asymP32, asymCam.data() + 0xe4, sizeof(float));
    if (symP31 != 0.0f || symP32 != 0.0f || std::fabs(asymP31) < 0.1f || std::fabs(asymP32) < 0.1f) {
        std::fprintf(stderr, "FAIL: symmetric vs asymmetric _31/_32 unexpected\n");
        return false;
    }

    // BuildKatanaOverheadViewProjection MUST accept BOTH symmetric and asymmetric eye cameras!
    std::array<std::byte, 64> vpSym{}, vpAsym{};
    if (!BuildKatanaOverheadViewProjection(symCam, eyes[0].fov, vpSym) ||
        !BuildKatanaOverheadViewProjection(asymCam, eyes[0].fov, vpAsym)) {
        std::fprintf(stderr, "FAIL: BuildKatanaOverheadViewProjection failed on dual-mode camera\n");
        return false;
    }
    return true;
}

bool TestBurstStateMachine() {
    BurstStateMachine sm;
    const void* sceneA = reinterpret_cast<const void*>(0x10000);
    const XrPosef initialAnchor{{0, 0, 0, 1}, {1.0f, 2.0f, 3.0f}};
    StereoFrame frame{};
    frame.head = {{0, 0, 0, 1}, {0.1f, 1.5f, 0.2f}};
    frame.views[0].fov = {-52.0f * kDeg, 38.0f * kDeg, 40.0f * kDeg, -50.0f * kDeg};
    frame.views[1].fov = {-38.0f * kDeg, 52.0f * kDeg, 40.0f * kDeg, -50.0f * kDeg};

    std::uint64_t t = 1000;
    for (std::uint32_t i = 0; i < kStableFramesBeforeProbe - 1; ++i) {
        frame.serial = i + 1;
        XrPosef a = initialAnchor;
        if (sm.ApplyToIssuedFrame(frame, a, sceneA, t += 16) || frame.symmetricProjection) {
            std::fprintf(stderr, "FAIL: burst triggered early at frame %u\n", i);
            return false;
        }
    }

    // Frame 120 triggers SymWarmup and locks pose.
    frame.serial = kStableFramesBeforeProbe;
    XrPosef anchor = initialAnchor;
    if (!sm.ApplyToIssuedFrame(frame, anchor, sceneA, t += 16) ||
        sm.Phase() != BurstPhase::SymWarmup || !frame.symmetricProjection) {
        std::fprintf(stderr, "FAIL: burst did not enter SymWarmup on frame 120\n");
        return false;
    }

    // Moving head during burst must be overridden by locked pose.
    StereoFrame moved = frame;
    moved.head.position.x = 99.0f;
    XrPosef movedAnchor = initialAnchor;
    movedAnchor.position.x = 77.0f;
    if (!sm.ApplyToIssuedFrame(moved, movedAnchor, sceneA, t += 16) ||
        moved.head.position.x != 0.1f || movedAnchor.position.x != 1.0f || !moved.symmetricProjection) {
        std::fprintf(stderr, "FAIL: locked pose was not enforced during SymWarmup\n");
        return false;
    }

    // kWarmupFramesPerMode SymWarmup frames enter, then next claims SymCapture.
    for (std::uint32_t i = 0; i < kWarmupFramesPerMode; ++i) {
        if (sm.OnEnterWorldFrame(sceneA, 200 + i, true, t) != CaptureRole::None) {
            std::fprintf(stderr, "FAIL: SymWarmup frame %u returned non-None\n", i);
            return false;
        }
    }
    if (sm.Phase() != BurstPhase::SymCapture) {
        std::fprintf(stderr, "FAIL: SymWarmup did not advance to SymCapture\n");
        return false;
    }
    if (sm.OnEnterWorldFrame(sceneA, 250, true, t) != CaptureRole::SymCapture ||
        sm.OnEnterWorldFrame(sceneA, 251, true, t) != CaptureRole::None) {
        std::fprintf(stderr, "FAIL: SymCapture claim mismatch\n");
        return false;
    }
    if (!sm.OnLeaveWorldFrame(CaptureRole::SymCapture, 250, true) ||
        sm.Phase() != BurstPhase::AsymWarmup) {
        std::fprintf(stderr, "FAIL: Leave SymCapture did not advance to AsymWarmup\n");
        return false;
    }

    // Now issued frames must have symmetricProjection == false while still locked!
    if (!sm.ApplyToIssuedFrame(moved, movedAnchor, sceneA, t += 16) || moved.symmetricProjection) {
        std::fprintf(stderr, "FAIL: AsymWarmup issued symmetric frame\n");
        return false;
    }

    // kWarmupFramesPerMode AsymWarmup frames enter, then next claims AsymCapture.
    for (std::uint32_t i = 0; i < kWarmupFramesPerMode; ++i) {
        if (sm.OnEnterWorldFrame(sceneA, 300 + i, false, t) != CaptureRole::None) {
            std::fprintf(stderr, "FAIL: AsymWarmup frame %u returned non-None\n", i);
            return false;
        }
    }
    if (sm.Phase() != BurstPhase::AsymCapture ||
        sm.OnEnterWorldFrame(sceneA, 350, false, t) != CaptureRole::AsymCapture) {
        std::fprintf(stderr, "FAIL: AsymCapture progression mismatch\n");
        return false;
    }
    if (!sm.OnLeaveWorldFrame(CaptureRole::AsymCapture, 350, true) ||
        sm.Phase() != BurstPhase::WaitingGpu || sm.IsPoseLocked()) {
        std::fprintf(stderr, "FAIL: Leave AsymCapture did not unlock pose and enter WaitingGpu\n");
        return false;
    }

    sm.CompleteWaitingGpu(true);
    if (sm.Phase() != BurstPhase::Idle || !sm.HasProbedScene(sceneA) ||
        sm.CompletedSceneCount() != 1 || sm.SceneEpoch() != 0) {
        std::fprintf(stderr, "FAIL: CompleteWaitingGpu did not record probed scene\n");
        return false;
    }

    // Same sceneA pointer in the same epoch must NOT re-trigger.
    for (std::uint32_t i = 0; i < kStableFramesBeforeProbe + 5; ++i) {
        if (sm.ApplyToIssuedFrame(frame, anchor, sceneA, t += 16) || sm.Phase() != BurstPhase::Idle) {
            std::fprintf(stderr, "FAIL: sceneA re-triggered within same epoch\n");
            return false;
        }
    }

    // Scene/loading reset after a completed burst bumps sceneEpoch once, allowing the engine's
    // reused singleton Scene* pointer (sceneA) to be probed again in subsequent scenes.
    sm.ResetStableCounter();
    if (sm.SceneEpoch() != 1 || sm.HasProbedScene(sceneA)) {
        std::fprintf(stderr, "FAIL: ResetStableCounter did not advance sceneEpoch for reused singleton Scene*\n");
        return false;
    }
    // Consecutive resets before completing a burst (e.g. loading-screen churn) must not burn epochs.
    sm.ResetStableCounter();
    sm.ResetStableCounter();
    if (sm.SceneEpoch() != 1) {
        std::fprintf(stderr, "FAIL: idle ResetStableCounter burned extra sceneEpoch\n");
        return false;
    }
    for (std::uint32_t i = 0; i < kStableFramesBeforeProbe; ++i) {
        sm.ApplyToIssuedFrame(frame, anchor, sceneA, t += 16);
    }
    if (sm.Phase() != BurstPhase::SymWarmup || !frame.symmetricProjection) {
        std::fprintf(stderr, "FAIL: reused singleton sceneA did not re-trigger in epoch 1\n");
        return false;
    }
    for (std::uint32_t i = 0; i < kWarmupFramesPerMode; ++i) {
        if (sm.OnEnterWorldFrame(sceneA, 400 + i, true, t) != CaptureRole::None) return false;
    }
    if (sm.OnEnterWorldFrame(sceneA, 450, true, t) != CaptureRole::SymCapture ||
        !sm.OnLeaveWorldFrame(CaptureRole::SymCapture, 450, true)) {
        return false;
    }
    for (std::uint32_t i = 0; i < kWarmupFramesPerMode; ++i) {
        if (sm.OnEnterWorldFrame(sceneA, 500 + i, false, t) != CaptureRole::None) return false;
    }
    if (sm.OnEnterWorldFrame(sceneA, 550, false, t) != CaptureRole::AsymCapture ||
        !sm.OnLeaveWorldFrame(CaptureRole::AsymCapture, 550, true)) {
        return false;
    }
    sm.CompleteWaitingGpu(true);
    if (sm.CompletedSceneCount() != 2 || !sm.HasProbedScene(sceneA)) {
        std::fprintf(stderr, "FAIL: epoch 1 completion on reused sceneA was not recorded\n");
        return false;
    }

    // Timeout safety test on sceneB:
    const void* sceneB = reinterpret_cast<const void*>(0x20000);
    for (std::uint32_t i = 0; i < kStableFramesBeforeProbe; ++i) {
        sm.ApplyToIssuedFrame(frame, anchor, sceneB, t += 16);
    }
    if (sm.Phase() != BurstPhase::SymWarmup) {
        std::fprintf(stderr, "FAIL: sceneB did not start burst\n");
        return false;
    }
    // Jump past kBurstTimeoutMs -> must abort cleanly and unlock pose!
    if (sm.ApplyToIssuedFrame(frame, anchor, sceneB, t + kBurstTimeoutMs + 100) ||
        sm.Phase() != BurstPhase::Idle || sm.IsPoseLocked() || frame.symmetricProjection) {
        std::fprintf(stderr, "FAIL: burst did not auto-abort on timeout\n");
        return false;
    }
    return true;
}

}  // namespace

int main() {
    if (!TestPixelDecoders() ||
        !TestRayMatchedIdentityAndBugDetection() ||
        !TestDualModeProjectionAndOverheadUi() ||
        !TestBurstStateMachine()) {
        return 1;
    }
    std::printf("PASS: katana_asymmetric_probe_test\n");
    return 0;
}
