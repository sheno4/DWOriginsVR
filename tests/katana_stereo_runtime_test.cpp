#include "color_formats.hpp"
#include "katana_capture_pool.hpp"
#include "katana_eye_capture.hpp"
#include "katana_menu_state.hpp"
#include "katana_stereo_hotpath.hpp"
#include "katana_test_helpers.hpp"
#include "katana_water_parity.hpp"
#include "xr_blit.hpp"
#include "xr_curved_hud.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <limits>
#include <memory>

namespace dwvr {
void Log(const char*) noexcept {}
}  // namespace dwvr

namespace {

using namespace dwvr_test;

bool TestHeadTrackedCullingAndFixedUiAndResolution() {
    auto native = MakeNativeReverseDepthCamera();
    std::array<std::byte, 0x1c0> cullCam{};
    std::memcpy(cullCam.data(), native.data(), native.size());
    cullCam[0x160] = std::byte{1};
    cullCam[0x161] = std::byte{1};

    const XrPosef anchor{{0.0f, 0.0f, 0.0f, 1.0f}, {0.0f, 0.0f, 0.0f}};
    // Rotate head 90 degrees left (+Y CCW) so head looks along -X instead of -Z.
    const float halfYaw = 45.0f * kDeg;
    const XrQuaternionf yaw90{0.0f, std::sin(halfYaw), 0.0f, std::cos(halfYaw)};
    const std::array<XrView, 2> eyes{{
        {XR_TYPE_VIEW, nullptr, {yaw90, {0.0f, 0.0f, +0.032f}},
         {-50.0f * kDeg, 40.0f * kDeg, 42.0f * kDeg, -48.0f * kDeg}},
        {XR_TYPE_VIEW, nullptr, {yaw90, {0.0f, 0.0f, -0.032f}},
         {-40.0f * kDeg, 50.0f * kDeg, 42.0f * kDeg, -48.0f * kDeg}},
    }};

    if (!ApplyKatanaHeadCullingCamera(cullCam, anchor, eyes, 100.0f, 1.30f)) {
        std::fprintf(stderr, "FAIL: ApplyKatanaHeadCullingCamera failed\n");
        return false;
    }
    XMFLOAT4 eyePos{}, atPos{};
    XMFLOAT4X4 proj{};
    std::memcpy(&eyePos, cullCam.data() + 0x10, sizeof(eyePos));
    std::memcpy(&atPos, cullCam.data() + 0x20, sizeof(atPos));
    std::memcpy(&proj, cullCam.data() + 0xc0, sizeof(proj));
    // Native forward was -Z; turning head +90 deg CCW around +Y makes head look toward -X.
    const float dx = atPos.x - eyePos.x;
    const float dz = atPos.z - eyePos.z;
    if (dx >= -50.0f || std::fabs(dz) > 1.0e-2f) {
        std::fprintf(stderr, "FAIL: head-tracked culling camera did not turn 90 deg left: dir=(%g, %g)\n", dx, dz);
        return false;
    }
    const float expectedTanX = std::tan(50.0f * kDeg) * 1.30f;
    if (proj._31 != 0.0f || proj._32 != 0.0f || !Near(proj._11, 1.0f / expectedTanX, 1.0e-4f)) {
        std::fprintf(stderr, "FAIL: head-tracked culling FOV padding mismatch: _11=%g expected=%g\n",
                     proj._11, 1.0f / expectedTanX);
        return false;
    }
    if (cullCam[0x160] != std::byte{0} || cullCam[0x161] != std::byte{0}) {
        std::fprintf(stderr, "FAIL: head-tracked culling camera did not clear dirty flags\n");
        return false;
    }

    // Verify ComputeFixedUiQuadPose strips pitch & roll and places quad straight ahead at anchor Y.
    const auto tiltedQ = XMQuaternionRotationRollPitchYaw(25.0f * kDeg, 90.0f * kDeg, -15.0f * kDeg);
    XMFLOAT4 tq{};
    XMStoreFloat4(&tq, tiltedQ);
    const XrPosef tiltedAnchor{{tq.x, tq.y, tq.z, tq.w}, {1.0f, 1.65f, 2.0f}};
    const auto uiPose = ComputeFixedUiQuadPose(tiltedAnchor, 2.0f);
    if (!Near(uiPose.orientation.x, 0.0f, 1.0e-5f) || !Near(uiPose.orientation.z, 0.0f, 1.0e-5f) ||
        !Near(uiPose.position.y, 1.65f, 1.0e-5f)) {
        std::fprintf(stderr, "FAIL: ComputeFixedUiQuadPose did not keep UI upright at anchor height\n");
        return false;
    }
    const float horizDist = std::hypot(uiPose.position.x - 1.0f, uiPose.position.z - 2.0f);
    if (!Near(horizDist, 2.0f, 1.0e-4f)) {
        std::fprintf(stderr, "FAIL: ComputeFixedUiQuadPose horizontal distance=%g expected 2.0\n", horizDist);
        return false;
    }

    // Verify ComputeXrRenderExtent aligns to 8, preserves 5K/6K extents, and clamps [640..8192].
    const auto aligned = ComputeXrRenderExtent({2211, 2405});
    if ((aligned.width % 8) != 0 || (aligned.height % 8) != 0 || aligned.width != 2208 || aligned.height != 2408) {
        std::fprintf(stderr, "FAIL: ComputeXrRenderExtent({2211,2405}) got %dx%d\n", aligned.width, aligned.height);
        return false;
    }
    const auto fiveK = ComputeXrRenderExtent({5120, 2880});
    const auto wideFiveK = ComputeXrRenderExtent({5376, 2880});
    const auto sixK = ComputeXrRenderExtent({6000, 5000});
    const auto clampedLow = ComputeXrRenderExtent({300, 400});
    const auto clampedHigh = ComputeXrRenderExtent({9000, 8500});
    const auto invalidExt = ComputeXrRenderExtent({0, 1080});
    if (fiveK.width != 5120 || fiveK.height != 2880 ||
        wideFiveK.width != 5376 || wideFiveK.height != 2880 ||
        sixK.width != 6000 || sixK.height != 5000 ||
        clampedLow.width != 640 || clampedLow.height != 640 ||
        clampedHigh.width != 8192 || clampedHigh.height != 8192 ||
        invalidExt.width != 0 || invalidExt.height != 0) {
        std::fprintf(stderr, "FAIL: ComputeXrRenderExtent 5K/6K/8K clamp checks failed\n");
        return false;
    }
    return true;
}


bool TestCaptureReuse() {
    using namespace capture_detail;
    CaptureTimeline queue;
    const auto first = queue.Submit([](auto value) { return value == 1; });
    const auto failed = queue.Submit([](auto) { return false; });
    const auto second = queue.Submit([](auto value) { return value == 2; });
    if (first != 1 || failed != 0 || second != 2 ||
        CaptureTimeline::Complete(0, 42) || !CaptureTimeline::Complete(first, 1) ||
        CaptureTimeline::Complete(second, 1) || !CaptureTimeline::Complete(0, UINT64_MAX)) return false;

    CapturePool<int, 2> pool;
    TextureKey key{3072, 3264, DXGI_FORMAT_B8G8R8A8_TYPELESS};
    unsigned allocations{};
    const auto create = [&] { return std::make_shared<int>(++allocations); };
    auto producer = pool.Acquire(key, create);
    auto pending = producer;
    producer.reset();
    auto xr = pool.Acquire(key, create);
    if (*xr != 2 || *pending != 1) return false;
    auto held = pending;
    pending.reset();
    auto spill = pool.Acquire(key, create);
    if (*spill != 3 || *held != 1 || *xr != 2) return false;
    held.reset();
    auto reused = pool.Acquire(key, create);
    if (*reused != 1 || allocations != 3) return false;
    key.width = 2112;
    if (pool.Acquire(key, [] { return std::shared_ptr<int>{}; })) return false;
    auto resized = pool.Acquire(key, create);
    if (*resized != 4 || *xr != 2 || *reused != 1) return false;
    resized.reset();
    if (*pool.Acquire(key, create) != 4) return false;
    key.format = DXGI_FORMAT_R32_TYPELESS;
    key.flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
    if (*pool.Acquire(key, create) != 5) return false;

    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    desc.MipLevels = desc.DepthOrArraySize = 1;
    desc.SampleDesc.Count = 1;
    desc.Format = EyeColorStorage(DXGI_FORMAT_B8G8R8A8_UNORM);
    const auto view = ColorSampleFormat(desc.Format, DXGI_FORMAT_R8G8B8A8_UNORM_SRGB);
    if (view != DXGI_FORMAT_B8G8R8A8_UNORM_SRGB || !CanSampleColorDirectly(desc, view) ||
        CanSampleColorDirectly(desc, DXGI_FORMAT_R8G8B8A8_UNORM_SRGB)) return false;
    desc.Flags = D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE;
    if (CanSampleColorDirectly(desc, view)) return false;
    desc.Flags = D3D12_RESOURCE_FLAG_NONE;
    desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    return !CanSampleColorDirectly(desc, view);
}

bool TestSplitCaptureLifetime() {
    // Distinct command lists for left, right, black and gray. Completion
    // and reclaim can run after any individual submission.
    std::array<unsigned, 4> order{0, 1, 2, 3};
    do {
        capture_detail::CaptureLifetime frame{};
        frame.markedHudMask = 3;
        std::array<bool, 4> submitted{};
        for (unsigned i = 0; i < order.size(); ++i) {
            submitted[order[i]] = true;
            if (frame.CanRetire(i == 0, 41, 41 + i)) return false;
            if (frame.CanPublish(submitted[0], submitted[1], submitted[2], submitted[3]) != (i == 3)) return false;
        }
        frame.published = true;
        if (!frame.CanRetire(false, 41, 44) || frame.CanPublish(true, true, true, true)) return false;
    } while (std::next_permutation(order.begin(), order.end()));
    capture_detail::CaptureLifetime missing{};
    if (!missing.CanPublish(true, true, false, false)) return false;
    missing.markedHudMask = 1;
    if (missing.CanPublish(true, true, true, false) || missing.CanPublish(true, true, false, false)) return false;
    missing.hudFailed = true;
    if (!missing.CanPublish(true, true, true, false) || missing.CanRetire(true, 41, 45)) return false;
    missing.markedHudMask = 3;
    if (!missing.CanPublish(true, true, true, false) || missing.CanRetire(true, 41, 45)) return false;
    return missing.CanRetire(false, 41, 45) && !missing.CanPublish(true, true, true, true);
}


bool TestUnitCullCtxHeadTurnAndRestore() {
    constexpr float kUnitsPerMeter = 100.0f;
    const auto native = MakeNativeReverseDepthCamera();

    // Anchor faces straight ahead (-Z); VR user turns 90 deg right (+X) and steps 0.3m right.
    const XrPosef anchor{{0.0f, 0.0f, 0.0f, 1.0f}, {0.0f, 0.0f, 0.0f}};
    const auto yawRight90 = XMQuaternionRotationRollPitchYaw(0.0f, -90.0f * kDeg, 0.0f);
    XMFLOAT4 hq{};
    XMStoreFloat4(&hq, yawRight90);
    const XrQuaternionf headOri{hq.x, hq.y, hq.z, hq.w};
    const XrVector3f headPos{0.30f, 0.0f, 0.0f};
    // Right eye is +Z in OpenXR space when facing +X; left eye is -Z.
    const std::array<XrView, 2> eyes{{
        {XR_TYPE_VIEW, nullptr, {headOri, {headPos.x, headPos.y, headPos.z - 0.032f}},
         {-48.0f * kDeg, 42.0f * kDeg, 44.0f * kDeg, -46.0f * kDeg}},
        {XR_TYPE_VIEW, nullptr, {headOri, {headPos.x, headPos.y, headPos.z + 0.032f}},
         {-42.0f * kDeg, 48.0f * kDeg, 44.0f * kDeg, -46.0f * kDeg}},
    }};

    // Simulate 0x141810930's headerless stack CameraFields [rbp-0x80] (0x140 bytes).
    std::array<std::byte, 0x140> stackCam{};
    std::memcpy(stackCam.data(), native.data() + 0x10, stackCam.size());
    const auto savedOrig = stackCam;

    // Unit standing 10m (1000 units) directly to the right of the 2D camera.
    const XMVECTOR sideUnit = XMVectorSet(1100.0f, 250.0f, -500.0f, 1.0f);

    // Original 2D viewProj (+0xF0) puts this side unit outside the frustum (w == 0).
    XMFLOAT4X4 origVp{};
    std::memcpy(&origVp, stackCam.data() + 0xf0, sizeof(origVp));
    XMFLOAT4 origClip{};
    XMStoreFloat4(&origClip, XMVector4Transform(sideUnit, XMLoadFloat4x4(&origVp)));
    if (origClip.w > 1.0e-3f) {
        std::fprintf(stderr, "FAIL: side unit unexpectedly in front of 2D camera (w=%f)\n", origClip.w);
        return false;
    }

    // BeforeUnitCullCtxWrite applies head-tracked culling to [rbp-0x80].
    if (!ApplyKatanaHeadCullingCameraNoHeader(stackCam, anchor, eyes, kUnitsPerMeter, 1.35f)) {
        std::fprintf(stderr, "FAIL: ApplyKatanaHeadCullingCameraNoHeader failed for 90-deg turn\n");
        return false;
    }

    // Simulate game writing cullCtx+0x00 (viewProj from [rbp+0x70]) and hook writing cullCtx+0x50 (eye from [rbp-0x80]).
    XMFLOAT4X4 cullVp{};
    XMFLOAT4 cullEye{};
    std::memcpy(&cullVp, stackCam.data() + 0xf0, sizeof(cullVp));
    std::memcpy(&cullEye, stackCam.data(), sizeof(cullEye));

    if (!Near(cullEye.x, 130.0f, 1.0e-2f) || !Near(cullEye.y, 250.0f, 1.0e-2f) ||
        !Near(cullEye.z, -500.0f, 1.0e-2f) || !Near(cullEye.w, 1.0f, 1.0e-5f)) {
        std::fprintf(stderr, "FAIL: cullCtx head eye mismatch (%f, %f, %f, %f)\n",
                     cullEye.x, cullEye.y, cullEye.z, cullEye.w);
        return false;
    }

    XMFLOAT4 headClip{};
    XMStoreFloat4(&headClip, XMVector4Transform(sideUnit, XMLoadFloat4x4(&cullVp)));
    if (!(headClip.w > 900.0f && headClip.w < 1050.0f)) {
        std::fprintf(stderr, "FAIL: side unit bad head-cull clip.w=%f\n", headClip.w);
        return false;
    }
    const float ndcX = headClip.x / headClip.w;
    const float ndcY = headClip.y / headClip.w;
    const float ndcZ = headClip.z / headClip.w;
    if (std::fabs(ndcX) > 1.0e-3f || std::fabs(ndcY) > 1.0e-3f || !(ndcZ > 0.0f && ndcZ < 1.0f)) {
        std::fprintf(stderr, "FAIL: side unit outside head-cull NDC (%f, %f, %f)\n", ndcX, ndcY, ndcZ);
        return false;
    }

    // AfterUnitCullCtxWrite restores [rbp-0x80] before Katana main render camera submission.
    std::memcpy(stackCam.data(), savedOrig.data(), savedOrig.size());
    if (std::memcmp(stackCam.data(), native.data() + 0x10, stackCam.size()) != 0) {
        std::fprintf(stderr, "FAIL: restored [rbp-0x80] did not match original 2D CameraFields\n");
        return false;
    }
    return true;
}


bool TestTransitionStatesAndFullFovHudFade() {
    // 1. Verify loading, transition, parent container, movie, ending, and menu AppState classifications.
    constexpr std::array<std::uintptr_t, 8> kLoadingStates{
        0x33ED508u,  // DlcResidentResource
        0x33ED6F8u,  // MainLoop (parent container exposed during scene transitions)
        0x33ED908u,  // Reset
        0x33ED978u,  // Initialize
        0x33EE480u,  // BattleOpen
        0x33EE540u,  // BattleClose
        0x33EE5A0u,  // BattleBriefingOpen
        0x33EE690u,  // Battle (parent container exposed between Battle sub-states)
    };
    for (const auto rva : kLoadingStates) {
        if (ClassifyKatanaStateVtable(rva) != KatanaAppStateKind::LoadingOrTransition) {
            std::fprintf(stderr, "FAIL: state 0x%zx not classified as LoadingOrTransition\n", rva);
            return false;
        }
        const auto p = BuildKatanaPresentationState(rva, {});
        if (!p.UseMenuQuad() || !p.IsLoadingOrMovie()) {
            std::fprintf(stderr, "FAIL: loading state 0x%zx did not request centered menu quad\n", rva);
            return false;
        }
    }
    if (ClassifyKatanaStateVtable(0x33ED698u) != KatanaAppStateKind::Movie) {
        std::fprintf(stderr, "FAIL: Movie state not classified as Movie\n");
        return false;
    }
    constexpr std::array<std::uintptr_t, 7> kAddedMenuStates{
        0x33ED3B0u,  // Select DlcInfluence
        0x33ED480u,  // DlcEnding
        0x33ED568u,  // ChapterEnding
        0x33ED5D0u,  // Ending
        0x33EE2F0u,  // BattleContinue
        0x33EE350u,  // BattleTutorial
        0x33ED768u,  // Title
    };
    for (const auto rva : kAddedMenuStates) {
        if (ClassifyKatanaStateVtable(rva) != KatanaAppStateKind::FullScreenMenu) {
            std::fprintf(stderr, "FAIL: menu/ending state 0x%zx not classified as FullScreenMenu\n", rva);
            return false;
        }
    }
    constexpr std::array<std::uintptr_t, 9> kGameplayStates{
        0x33EE4E0u,  // BattleMain
        0x33EE228u,  // ContinentMap
        0x33EE1C0u,  // ContinentMapStrategy
        0x33EE158u,  // Home
        0x33EDB10u,  // Tavern
        0x33ED9D8u,  // Tavern Training
        0x33ED418u,  // BattlePhotoMode
        0x33ED630u,  // Event
        0x33EE290u,  // BattleEvent
    };
    for (const auto rva : kGameplayStates) {
        if (ClassifyKatanaStateVtable(rva) != KatanaAppStateKind::Gameplay3D) {
            std::fprintf(stderr, "FAIL: 3D state 0x%zx misclassified as non-gameplay\n", rva);
            return false;
        }
    }

    // 2. Verify SystemTransitionMgr & MoviePlayer overlays during 3D gameplay states.
    const auto nowLoading = BuildKatanaPresentationState(0x33EE4E0u, {.nowLoadingActive = true});
    const auto battleLoading = BuildKatanaPresentationState(0x33EE4E0u, {.battleLoadingActive = true});
    const auto movieInEvent = BuildKatanaPresentationState(0x33ED630u, {.movieActive = true});
    const auto stayBlackFade = BuildKatanaPresentationState(
        0x33EE4E0u, {.fadeWidgetActive = true, .fadeWidgetFlags = 0x08u, .fadeWidgetMode = 4});
    const auto stayWhiteFade = BuildKatanaPresentationState(
        0x33EE4E0u, {.fadeWidgetActive = true, .fadeWidgetFlags = 0x08u, .fadeWidgetMode = 3});
    const auto rampingBlackFade = BuildKatanaPresentationState(
        0x33EE4E0u, {.fadeWidgetActive = true, .fadeWidgetFlags = 0x04u, .fadeWidgetMode = 4});
    const auto blurOverlay = BuildKatanaPresentationState(
        0x33EE4E0u, {.fadeWidgetActive = true, .fadeWidgetFlags = 0x08u, .fadeWidgetMode = 1});
    if (!nowLoading.UseMenuQuad() || !battleLoading.UseMenuQuad() || !movieInEvent.UseMenuQuad() ||
        !stayBlackFade.UseMenuQuad() || !stayWhiteFade.UseMenuQuad() ||
        rampingBlackFade.UseMenuQuad() || !rampingBlackFade.fadingTransition ||
        blurOverlay.UseMenuQuad()) {
        std::fprintf(stderr, "FAIL: system transition overlay classification mismatch\n");
        return false;
    }

    // 2b. Verify fullscreen FMV vs embedded UI preview video (MoviePlayer +0xA8 / +0x100).
    if (IsKatanaFullscreenMovieActive(false, 0u, 0u) ||
        !IsKatanaFullscreenMovieActive(true, 0u, 12u) ||
        IsKatanaFullscreenMovieActive(true, 0x12345678u, 12u) ||
        !IsKatanaFullscreenMovieActive(true, 0x12345678u, kKatanaFullscreenBoundMovieId)) {
        std::fprintf(stderr, "FAIL: fullscreen vs embedded UI MoviePlayer classification mismatch\n");
        return false;
    }

    // 3. Verify unified anchor recentering & stalled-stereo fallback policy.
    const auto initState = BuildKatanaPresentationState(kKatanaInitializeStateVtableRva, {});
    const auto resetState = BuildKatanaPresentationState(kKatanaResetStateVtableRva, {});
    const auto movieState = BuildKatanaPresentationState(0x33ED698u, {.movieActive = true});
    const auto titleLoading = BuildKatanaPresentationState(kKatanaTitleStateVtableRva, {.nowLoadingActive = true});
    const auto titleFade = BuildKatanaPresentationState(
        kKatanaTitleStateVtableRva, {.fadeWidgetActive = true, .fadeWidgetFlags = 0x08u, .fadeWidgetMode = 4});
    const auto titleMenu = BuildKatanaPresentationState(kKatanaTitleStateVtableRva, {});
    const auto pauseMenu = BuildKatanaPresentationState(0x33EE410u, {});
    const auto battleReadyMenu = BuildKatanaPresentationState(0x33EE088u, {.embeddedMovieActive = true});
    const auto optionMenu = BuildKatanaPresentationState(0x33EDD18u, {});
    const auto tavernStoryMenu = BuildKatanaPresentationState(0x33EDA40u, {});
    const auto tavernStoryLoading = BuildKatanaPresentationState(0x33EDA40u, {.nowLoadingActive = true});
    const auto battleMain = BuildKatanaPresentationState(0x33EE4E0u, {});

    if (!IsKatanaBootOrResetState(0u) || !IsKatanaBootOrResetState(kKatanaInitializeStateVtableRva) ||
        !IsKatanaBootOrResetState(kKatanaResetStateVtableRva) ||
        IsKatanaBootOrResetState(kKatanaTitleStateVtableRva) ||
        IsKatanaBootOrResetState(0x33EE410u) || IsKatanaBootOrResetState(0x33EE4E0u)) {
        std::fprintf(stderr, "FAIL: boot/reset state identification mismatch\n");
        return false;
    }
    // Initial capture and OpenXR runtime recenter must always update the unified anchor.
    if (!ShouldRecenterUnifiedAnchor({false, false, false, pauseMenu}) ||
        !ShouldRecenterUnifiedAnchor({true, true, false, pauseMenu}) ||
        !ShouldRecenterUnifiedAnchor({true, true, false, battleMain})) {
        std::fprintf(stderr, "FAIL: missing anchor or tracking origin change did not recenter\n");
        return false;
    }
    // Boot/Reset recenter waits until interactive Title (or first 3D gameplay) is visible.
    if (ShouldRecenterUnifiedAnchor({true, false, true, initState}) ||
        ShouldRecenterUnifiedAnchor({true, false, true, resetState}) ||
        ShouldRecenterUnifiedAnchor({true, false, true, movieState}) ||
        ShouldRecenterUnifiedAnchor({true, false, true, titleLoading}) ||
        ShouldRecenterUnifiedAnchor({true, false, true, titleFade}) ||
        !ShouldRecenterUnifiedAnchor({true, false, true, titleMenu}) ||
        !ShouldRecenterUnifiedAnchor({true, false, true, battleMain})) {
        std::fprintf(stderr, "FAIL: boot recenter timing mismatch\n");
        return false;
    }
    // Once established, menu entry, Squad <-> Skills / System tab switches, Tavern -> Story
    // NowLoading, and returning to 3D gameplay must NEVER silently recenter the anchor.
    if (ShouldRecenterUnifiedAnchor({true, false, false, titleMenu}) ||
        ShouldRecenterUnifiedAnchor({true, false, false, pauseMenu}) ||
        ShouldRecenterUnifiedAnchor({true, false, false, battleReadyMenu}) ||
        ShouldRecenterUnifiedAnchor({true, false, false, optionMenu}) ||
        ShouldRecenterUnifiedAnchor({true, false, false, tavernStoryLoading}) ||
        ShouldRecenterUnifiedAnchor({true, false, false, tavernStoryMenu}) ||
        ShouldRecenterUnifiedAnchor({true, false, false, battleMain})) {
        std::fprintf(stderr, "FAIL: steady-state menu/tab/loading/gameplay transition unexpectedly recentered anchor\n");
        return false;
    }
    if (ShouldFallbackStalledStereo(1u, std::chrono::milliseconds(90)) ||
        !ShouldFallbackStalledStereo(2u, std::chrono::milliseconds(170)) ||
        !ShouldFallbackStalledStereo(1u, std::chrono::milliseconds(180))) {
        std::fprintf(stderr, "FAIL: stalled stereo fallback threshold mismatch\n");
        return false;
    }

    // 4. Verify 13-probe fullscreen fade detection & exact HUD fade-subtraction parity.
    constexpr float kGray = 128.0f / 255.0f;
    std::array<std::array<float, 3>, 13> blackProbes{};
    std::array<std::array<float, 3>, 13> grayProbes{};
    for (std::size_t i = 0; i < 13; ++i) {
        blackProbes[i] = {0.0f, 0.0f, 0.0f};
        grayProbes[i] = {kGray, kGray, kGray};
    }
    blackProbes[8] = {0.0f, 1.0f, 0.0f};
    grayProbes[8] = {0.0f, 1.0f, 0.0f};
    if (DetectFullscreenHudFadeFromProbes(blackProbes, grayProbes).alpha != 0.0f) {
        std::fprintf(stderr, "FAIL: normal gameplay HUD falsely triggered fullscreen fade\n");
        return false;
    }

    // Cinematic letterbox bars (top/bottom black opaque, middle transparent -> alpha=0).
    for (std::size_t i = 0; i < 4; ++i) {
        blackProbes[i] = {0.0f, 0.0f, 0.0f};
        grayProbes[i] = {0.0f, 0.0f, 0.0f};
    }
    if (DetectFullscreenHudFadeFromProbes(blackProbes, grayProbes).alpha != 0.0f) {
        std::fprintf(stderr, "FAIL: letterbox bars falsely triggered fullscreen fade\n");
        return false;
    }

    // 50% black fade across the whole canvas with an opaque white subtitle on 1 probe.
    for (std::size_t i = 0; i < 13; ++i) {
        blackProbes[i] = {0.0f, 0.0f, 0.0f};
        grayProbes[i] = {0.5f * kGray, 0.5f * kGray, 0.5f * kGray};
    }
    blackProbes[11] = {1.0f, 1.0f, 1.0f};
    grayProbes[11] = {1.0f, 1.0f, 1.0f};
    const auto fade50 = DetectFullscreenHudFadeFromProbes(blackProbes, grayProbes);
    if (!Near(fade50.alpha, 0.5f, 1.0e-3f) || !Near(fade50.premulSrgb[0], 0.0f, 1.0e-3f)) {
        std::fprintf(stderr, "FAIL: 50%% black fade detection mismatch (a=%g r=%g)\n",
                     fade50.alpha, fade50.premulSrgb[0]);
        return false;
    }
    const auto hudEmpty = RecoverDualBackgroundHudSampleWithFade(
        {0.0f, 0.0f, 0.0f}, {0.5f * kGray, 0.5f * kGray, 0.5f * kGray}, fade50, false);
    if (!Near(hudEmpty[3], 0.0f, 1.0e-3f) || !Near(hudEmpty[0], 0.0f, 1.0e-3f)) {
        std::fprintf(stderr, "FAIL: 50%% black fade left opaque dark HUD rectangle (a=%g)\n", hudEmpty[3]);
        return false;
    }
    const std::array<float, 3> sceneRgb{0.9f, 0.7f, 0.3f};
    const float hudA = 0.6f;
    const std::array<float, 3> hudColor{0.8f, 0.4f, 0.2f};
    const std::array<float, 3> p0FadeHud{
        0.5f * hudColor[0] * hudA, 0.5f * hudColor[1] * hudA, 0.5f * hudColor[2] * hudA,
    };
    const float tCombined = 0.5f * (1.0f - hudA);
    const std::array<float, 3> p1FadeHud{
        p0FadeHud[0] + tCombined * kGray, p0FadeHud[1] + tCombined * kGray, p0FadeHud[2] + tCombined * kGray,
    };
    const auto pass1 = EvaluateFullscreenHudFadePass(fade50, false);
    const auto pass2 = RecoverDualBackgroundHudSampleWithFade(p0FadeHud, p1FadeHud, fade50, false);
    for (std::size_t c = 0; c < 3; ++c) {
        const float afterPass1 = sceneRgb[c] * (1.0f - pass1[3]) + pass1[c];
        const float twoPass = afterPass1 * (1.0f - pass2[3]) + pass2[c];
        const float flatscreen = sceneRgb[c] * tCombined + p0FadeHud[c];
        if (!Near(twoPass, flatscreen, 1.0e-3f)) {
            std::fprintf(stderr, "FAIL: two-pass fade+HUD ch %zu mismatch (%g vs %g)\n", c, twoPass, flatscreen);
            return false;
        }
    }

    // 100% black fade with crisp white text.
    for (std::size_t i = 0; i < 13; ++i) {
        blackProbes[i] = {0.0f, 0.0f, 0.0f};
        grayProbes[i] = {0.0f, 0.0f, 0.0f};
    }
    blackProbes[8] = {1.0f, 1.0f, 1.0f};
    grayProbes[8] = {1.0f, 1.0f, 1.0f};
    const auto fade100 = DetectFullscreenHudFadeFromProbes(blackProbes, grayProbes);
    const auto bg100 = RecoverDualBackgroundHudSampleWithFade({0.0f, 0.0f, 0.0f}, {0.0f, 0.0f, 0.0f}, fade100, false);
    const auto txt100 = RecoverDualBackgroundHudSampleWithFade({1.0f, 1.0f, 1.0f}, {1.0f, 1.0f, 1.0f}, fade100, false);
    if (!Near(fade100.alpha, 1.0f, 1.0e-3f) || !Near(bg100[3], 0.0f, 1.0e-3f) ||
        !Near(txt100[0], 1.0f, 1.0e-3f) || !Near(txt100[3], 1.0f, 1.0e-3f)) {
        std::fprintf(stderr, "FAIL: 100%% black fade + white text parity failed\n");
        return false;
    }

    // 80% white fade.
    for (std::size_t i = 0; i < 13; ++i) {
        blackProbes[i] = {0.8f, 0.8f, 0.8f};
        grayProbes[i] = {0.8f + 0.2f * kGray, 0.8f + 0.2f * kGray, 0.8f + 0.2f * kGray};
    }
    const auto fadeWhite = DetectFullscreenHudFadeFromProbes(blackProbes, grayProbes);
    const auto passWhite = EvaluateFullscreenHudFadePass(fadeWhite, false);
    const auto hudWhiteEmpty = RecoverDualBackgroundHudSampleWithFade(blackProbes[0], grayProbes[0], fadeWhite, false);
    if (!Near(fadeWhite.alpha, 0.8f, 1.0e-3f) || !Near(passWhite[0], 0.8f, 1.0e-3f) ||
        !Near(hudWhiteEmpty[3], 0.0f, 1.0e-3f)) {
        std::fprintf(stderr, "FAIL: 80%% white fade extraction failed\n");
        return false;
    }

    // Non-uniform full-screen textured artwork must NOT trigger uniform fade extraction.
    for (std::size_t i = 0; i < 13; ++i) {
        const float v = static_cast<float>(i) / 12.0f;
        blackProbes[i] = {v, 1.0f - v, std::fmod(v * 3.1f, 1.0f)};
        grayProbes[i] = blackProbes[i];
    }
    if (DetectFullscreenHudFadeFromProbes(blackProbes, grayProbes).alpha != 0.0f) {
        std::fprintf(stderr, "FAIL: non-uniform artwork falsely triggered uniform fade\n");
        return false;
    }
    return true;
}


bool TestWaterParityTrackers() {
    KatanaWaterParityState state{};
    constexpr std::uintptr_t kWaterA = 0x10002000u;
    constexpr std::uintptr_t kWaterB = 0x10004000u;
    constexpr std::uintptr_t kWaterRightOnly = 0x10006000u;

    // 1. WaterObjA update, DrawA upload gate, and DrawA GPU surface build deduplication.
    if (state.waterObjs.ShouldSkipUpdate(0u, kWaterA) || state.waterObjs.ShouldSkipUpdate(0u, kWaterB) ||
        state.waterObjs.ShouldSkipDrawUpload(0u, kWaterA) || state.waterObjs.ShouldSkipDrawGpuBuild(0u, kWaterA)) {
        std::fprintf(stderr, "FAIL: left eye water update/draw was erroneously skipped\n");
        return false;
    }
    if (!state.waterObjs.ShouldSkipUpdate(1u, kWaterA) || !state.waterObjs.ShouldSkipUpdate(1u, kWaterB) ||
        state.waterObjs.ShouldSkipUpdate(1u, kWaterRightOnly) ||
        !state.waterObjs.ShouldSkipDrawUpload(1u, kWaterA) ||
        !state.waterObjs.ShouldSkipDrawUpload(1u, kWaterB) ||
        state.waterObjs.ShouldSkipDrawUpload(1u, kWaterRightOnly) ||
        !state.waterObjs.ShouldSkipDrawGpuBuild(1u, kWaterA) ||
        state.waterObjs.ShouldSkipDrawGpuBuild(1u, kWaterB)) {
        std::fprintf(stderr, "FAIL: right eye water deduplication mismatch\n");
        return false;
    }
    if (state.waterObjs.UpdateSkips() != 2u || state.waterObjs.DrawUploadSkips() != 2u ||
        state.waterObjs.GpuBuildSkips() != 1u) {
        std::fprintf(stderr, "FAIL: water skip diagnostic counters mismatch\n");
        return false;
    }

    // 2. Reflection/water UV scroll (0x25E2EE0) called twice per eye ([174] + StaticNature).
    constexpr std::uintptr_t kReflObj = 0x20001000u;
    constexpr std::uintptr_t kUnseenObj = 0x20002000u;
    auto stepRefl = [](KatanaReflectionUvState s, float dt) noexcept {
        s.blend += dt * 0.5f;
        for (std::size_t i = 0; i < s.uv.size(); ++i) {
            s.uv[i] = std::fmod(s.uv[i] + dt * (0.1f * static_cast<float>(i + 1)) + 1.0f, 1.0f);
        }
        return s;
    };
    KatanaReflectionUvState curRefl{0.25f, {0.1f, 0.2f, 0.3f, 0.4f, 0.5f, 0.6f, 0.7f, 0.8f}};
    // Left eye pass 0 ([174]) and pass 1 (StaticNature).
    const auto l0 = state.reflectionUv.OnCall(0u, kReflObj, curRefl, 0.016f);
    if (l0.action != KatanaWaterUvReplayAction::PassThrough) {
        std::fprintf(stderr, "FAIL: left eye reflection UV pass 0 did not pass through\n");
        return false;
    }
    curRefl = stepRefl(curRefl, 0.016f);
    const auto leftAfterPass0 = curRefl;

    const auto l1 = state.reflectionUv.OnCall(0u, kReflObj, curRefl, 0.014f);
    if (l1.action != KatanaWaterUvReplayAction::PassThrough) {
        std::fprintf(stderr, "FAIL: left eye reflection UV pass 1 did not pass through\n");
        return false;
    }
    curRefl = stepRefl(curRefl, 0.014f);
    const auto leftAfterPass1 = curRefl;

    // Right eye pass 0 ([174]) with different dt -> must replay pass 0 bit-identically.
    const auto r0 = state.reflectionUv.OnCall(1u, kReflObj, curRefl, 0.025f);
    if (r0.action != KatanaWaterUvReplayAction::RestoreAndReplay || r0.dt != 0.016f) {
        std::fprintf(stderr, "FAIL: right eye reflection UV pass 0 did not restore pre-state/dt\n");
        return false;
    }
    curRefl = stepRefl(r0.stateBefore, r0.dt);
    if (!(curRefl == leftAfterPass0)) {
        std::fprintf(stderr, "FAIL: right eye reflection UV pass 0 diverged from left eye\n");
        return false;
    }

    // Right eye pass 1 (StaticNature) -> must replay pass 1 bit-identically and finish at 1x speed.
    const auto r1 = state.reflectionUv.OnCall(1u, kReflObj, curRefl, 0.025f);
    if (r1.action != KatanaWaterUvReplayAction::RestoreAndReplay || r1.dt != 0.014f) {
        std::fprintf(stderr, "FAIL: right eye reflection UV pass 1 did not restore pre-state/dt\n");
        return false;
    }
    curRefl = stepRefl(r1.stateBefore, r1.dt);
    if (!(curRefl == leftAfterPass1)) {
        std::fprintf(stderr, "FAIL: right eye reflection UV pass 1 diverged from left eye\n");
        return false;
    }

    // Extra right-eye call beyond left-eye count must zero dt rather than double-step.
    const auto rExtra = state.reflectionUv.OnCall(1u, kReflObj, curRefl, 0.016f);
    if (rExtra.action != KatanaWaterUvReplayAction::ZeroDelta || rExtra.dt != 0.0f) {
        std::fprintf(stderr, "FAIL: extra right-eye reflection UV call did not zero dt\n");
        return false;
    }
    // Right-eye-only object (left never stepped it) must pass through normally.
    const auto rUnseen = state.reflectionUv.OnCall(1u, kUnseenObj, curRefl, 0.016f);
    if (rUnseen.action != KatanaWaterUvReplayAction::PassThrough) {
        std::fprintf(stderr, "FAIL: unseen right-eye reflection UV object was blocked\n");
        return false;
    }

    // 3. Secondary UV scroll (0x25E7D10) replay + reset behavior.
    KatanaSecondaryUvState curSec{{0.35f, 0.75f}};
    auto stepSec = [](KatanaSecondaryUvState s, float dt) noexcept {
        s.uv[0] -= dt * 0.2f;
        s.uv[1] -= dt * 0.4f;
        return s;
    };
    (void)state.secondaryUv.OnCall(0u, kReflObj, curSec, 0.016f);
    curSec = stepSec(curSec, 0.016f);
    const auto leftSec = curSec;
    const auto rSec = state.secondaryUv.OnCall(1u, kReflObj, curSec, 0.032f);
    if (rSec.action != KatanaWaterUvReplayAction::RestoreAndReplay ||
        !(stepSec(rSec.stateBefore, rSec.dt) == leftSec)) {
        std::fprintf(stderr, "FAIL: secondary water UV replay diverged from left eye\n");
        return false;
    }
    if (state.secondaryUv.OnCall(1u, kReflObj, leftSec, 0.016f).action != KatanaWaterUvReplayAction::ZeroDelta) {
        std::fprintf(stderr, "FAIL: extra secondary UV call did not zero dt\n");
        return false;
    }

    // 4. StaticNature wrapper delta-time sync across separate L/R graph nodes.
    bool dtOverridden = false;
    const float leftDtWater = state.staticNatureDt.Sync(0u, 0x41u, 1u, 0.0083f, dtOverridden);
    if (dtOverridden || leftDtWater != 0.0083f) {
        std::fprintf(stderr, "FAIL: left StaticNature dt was unexpectedly altered\n");
        return false;
    }
    const float rightDtWater = state.staticNatureDt.Sync(1u, 0x41u, 1u, 14.5f, dtOverridden);
    if (!dtOverridden || rightDtWater != 0.0083f) {
        std::fprintf(stderr, "FAIL: right StaticNature dt did not match left eye\n");
        return false;
    }
    // Unseen right-eye StaticNature node falls back to primary frame dt.
    const float rightDtFallback = state.staticNatureDt.Sync(1u, 0x99u, 0u, 12.0f, dtOverridden);
    if (!dtOverridden || rightDtFallback != 0.0083f || state.staticNatureDt.Matches() != 2u) {
        std::fprintf(stderr, "FAIL: right StaticNature fallback dt failed\n");
        return false;
    }

    // 5. Live StaticNature OceanSim twins: each eye keeps its own OceanSim (own
    //    VB/fence/WaveRT/FFT rings); only inputs and CPU results flow L -> R.
    constexpr std::uintptr_t kOceanLeft = 0x20001000u;
    constexpr std::uintptr_t kOceanRight = 0x20002000u;
    constexpr std::uintptr_t kOceanLeftB = 0x20003000u;
    constexpr std::uintptr_t kOceanRightB = 0x20004000u;
    auto& ocean = state.oceanSims;
    if (ocean.MatchRipples(0u, kOceanLeft) != 0u || ocean.MatchRipples(1u, kOceanRight) != kOceanLeft ||
        ocean.MatchRipples(1u, kOceanRightB) != 0u) {
        std::fprintf(stderr, "FAIL: OceanSim ripple ordinal pairing mismatch\n");
        return false;
    }
    // Left records its pre-update clock; right gets exactly that clock and dt
    // even though its own clock drifted during a monoSkipped gap.
    double leftTime = 10.0;
    double rightTime = 3.25;
    const auto leftUpdate = ocean.OnUpdate(0u, kOceanLeft, leftTime, 0.016f);
    if (leftUpdate.action != KatanaOceanSimUpdateAction::PassThrough) {
        std::fprintf(stderr, "FAIL: left OceanSim update was altered\n");
        return false;
    }
    (void)ocean.OnUpdate(0u, kOceanLeftB, 77.0, 0.016f);
    leftTime += static_cast<double>(0.016f);
    const auto rightUpdate = ocean.OnUpdate(1u, kOceanRight, rightTime, 9.5f);
    if (rightUpdate.action != KatanaOceanSimUpdateAction::SyncFromLeft || rightUpdate.left != kOceanLeft ||
        rightUpdate.preTime != 10.0 || rightUpdate.dt != 0.016f) {
        std::fprintf(stderr, "FAIL: right OceanSim did not receive left pre-update clock/dt\n");
        return false;
    }
    rightTime = rightUpdate.preTime + static_cast<double>(rightUpdate.dt);
    if (rightTime != leftTime) {
        std::fprintf(stderr, "FAIL: right OceanSim FFT time diverged from left\n");
        return false;
    }
    ocean.BeginRightSync(kOceanRight, rightUpdate.left);
    if (ocean.TakeTailSource(0u, kOceanRight) != 0u || ocean.TakeTailSource(1u, kOceanRightB) != 0u ||
        ocean.TakeTailSource(1u, kOceanRight) != kOceanLeft || ocean.TakeTailSource(1u, kOceanRight) != 0u) {
        std::fprintf(stderr, "FAIL: OceanSim tail source pairing mismatch\n");
        return false;
    }
    // Second instance pairs by ordinal, never with the first left instance.
    const auto rightB = ocean.OnUpdate(1u, kOceanRightB, 1.0, 1.0f);
    if (rightB.action != KatanaOceanSimUpdateAction::SyncFromLeft || rightB.left != kOceanLeftB ||
        rightB.preTime != 77.0) {
        std::fprintf(stderr, "FAIL: second OceanSim twin paired with the wrong left instance\n");
        return false;
    }
    // A right call beyond the left count runs natively.
    if (ocean.OnUpdate(1u, 0x20005000u, 1.0, 1.0f).action != KatanaOceanSimUpdateAction::PassThrough ||
        ocean.Unmatched() != 1u || ocean.Syncs() != 1u || ocean.TailCopies() != 1u) {
        std::fprintf(stderr, "FAIL: OceanSim unmatched/counter mismatch\n");
        return false;
    }
    // The same object seen by both eyes is updated once per frame.
    state.Reset();
    (void)ocean.OnUpdate(0u, kOceanLeft, 5.0, 0.016f);
    if (ocean.OnUpdate(1u, kOceanLeft, 5.016, 0.016f).action != KatanaOceanSimUpdateAction::SkipShared ||
        ocean.SharedSkips() != 1u) {
        std::fprintf(stderr, "FAIL: shared OceanSim was updated twice\n");
        return false;
    }

    // 6. Byte-level twin checks and CPU result copies on mock OceanSim layouts.
    alignas(16) std::array<std::byte, kOceanSimMinSize> simL{};
    alignas(16) std::array<std::byte, kOceanSimMinSize> simR{};
    alignas(16) std::array<std::byte, 0x160> fftL{};
    alignas(16) std::array<std::byte, 0x160> fftR{};
    alignas(16) std::array<std::byte, 0x80> poolL{};
    alignas(16) std::array<std::byte, 0x80> poolR{};
    alignas(16) std::array<std::byte, 4 * kOceanRippleEntrySize> entriesL{};
    alignas(16) std::array<std::byte, 4 * kOceanRippleEntrySize> entriesR{};
    const auto put = [](auto& buffer, std::size_t offset, auto value) noexcept {
        std::memcpy(buffer.data() + offset, &value, sizeof(value));
    };
    for (std::size_t i = 0; i < simL.size(); ++i) {
        simL[i] = static_cast<std::byte>(i * 7u + 1u);
        simR[i] = static_cast<std::byte>(i * 13u + 5u);
    }
    for (auto* sim : {&simL, &simR}) {
        put(*sim, kOceanSimRingCapacity, std::uint32_t{2});
        put(*sim, kOceanSimFftPeriod, 200.0f);
        put(*sim, kOceanSimUvPeriod, 1.0f);
        put(*sim, kOceanSimUvPeriod + 4, 2.0f);
    }
    put(simL, kOceanSimFft, fftL.data());
    put(simR, kOceanSimFft, fftR.data());
    put(fftL, kOceanFftGridX, std::uint32_t{64});
    put(fftL, kOceanFftGridY, std::uint32_t{64});
    put(fftR, kOceanFftGridX, std::uint32_t{64});
    put(fftR, kOceanFftGridY, std::uint32_t{64});
    if (!AreOceanSimStereoTwins(simL.data(), simR.data()) || AreOceanSimStereoTwins(simL.data(), simL.data())) {
        std::fprintf(stderr, "FAIL: OceanSim twin detection rejected matching twins\n");
        return false;
    }
    put(fftR, kOceanFftGridX, std::uint32_t{128});
    if (AreOceanSimStereoTwins(simL.data(), simR.data())) {
        std::fprintf(stderr, "FAIL: OceanSim twin detection accepted a different water body\n");
        return false;
    }
    put(fftR, kOceanFftGridX, std::uint32_t{64});
    // Drifted smoothed FFT wind/wave parameters must sync and dirty both H0 slots.
    put(fftL, kOceanFftAmplitude, 0.75f);
    put(fftL, kOceanFftWaveParams, 3.5f);
    put(fftL, kOceanFftWaveParams + 0x10, 1.25f);
    put(fftR, kOceanFftAmplitude, 0.25f);
    put(fftR, kOceanFftWaveParams, -1.0f);
    const auto leftFftWave = ReadOceanFftWaveState(fftL.data());
    if (!SyncOceanFftWaveState(fftR.data(), leftFftWave) || !(ReadOceanFftWaveState(fftR.data()) == leftFftWave) ||
        std::to_integer<std::uint8_t>(fftR[kOceanFftDirtyFlags]) != 1u ||
        std::to_integer<std::uint8_t>(fftR[kOceanFftDirtyFlags + 1]) != 1u ||
        SyncOceanFftWaveState(fftR.data(), leftFftWave)) {
        std::fprintf(stderr, "FAIL: OceanSim FFT wave parameter sync mismatch\n");
        return false;
    }
    put(simL, kOceanSimWaveBounds, 1.5f);
    put(simL, kOceanSimWaveBounds + 0x1c, -2.25f);
    const auto rightBefore = simR;
    CopyOceanSimUpdateResults(simR.data(), simL.data());
    const auto same = [&](std::size_t offset, std::size_t size) noexcept {
        return std::memcmp(simL.data() + offset, simR.data() + offset, size) == 0;
    };
    const auto kept = [&](std::size_t offset, std::size_t size) noexcept {
        return std::memcmp(rightBefore.data() + offset, simR.data() + offset, size) == 0;
    };
    if (!same(kOceanSimTime, 8) || !same(kOceanSimUvScroll, 8) ||
        !same(kOceanSimWaveBounds, kOceanSimWaveBoundsSize) || !same(kOceanSimFoamTimer, 8) ||
        !same(kOceanSimFoamRing, kOceanSimFoamRingSize) || !same(kOceanSimEventTimer, 4)) {
        std::fprintf(stderr, "FAIL: OceanSim CPU results were not mirrored\n");
        return false;
    }
    // Per-eye GPU rings, ring index, FFT pointer, camera and ripple pointer stay owned by the right twin.
    if (!kept(0x140, 8) || !kept(0x158, 0x10) || !kept(kOceanSimFft, 8) || !kept(0x428, 0x38) ||
        !kept(0x500, 0x20) || !kept(kOceanSimRipple, 8)) {
        std::fprintf(stderr, "FAIL: OceanSim copy touched per-eye GPU ring or camera state\n");
        return false;
    }
    for (std::size_t i = 0; i < entriesL.size(); ++i) {
        entriesL[i] = static_cast<std::byte>(i + 3u);
    }
    put(poolL, kOceanRippleEntries, entriesL.data());
    put(poolR, kOceanRippleEntries, entriesR.data());
    put(poolL, kOceanRippleCapacity, std::uint32_t{4});
    put(poolR, kOceanRippleCapacity, std::uint32_t{4});
    put(poolL, kOceanRippleCursor, std::uint32_t{2});
    if (!CopyOceanRipplePool(poolR.data(), poolL.data()) ||
        std::memcmp(entriesL.data(), entriesR.data(), entriesL.size()) != 0 ||
        std::memcmp(poolL.data() + kOceanRippleCursor, poolR.data() + kOceanRippleCursor, 4) != 0) {
        std::fprintf(stderr, "FAIL: OceanRipple pool was not mirrored\n");
        return false;
    }
    put(poolR, kOceanRippleCapacity, std::uint32_t{8});
    if (CopyOceanRipplePool(poolR.data(), poolL.data()) || CopyOceanRipplePool(poolL.data(), poolL.data())) {
        std::fprintf(stderr, "FAIL: OceanRipple copy accepted mismatched pools\n");
        return false;
    }

    // 7. OceanSim GPU FFT & WaveRT read-only sharing across stereo twins.
    state.Reset();
    const KatanaOceanSimStereoSync::GpuBuildSnapshot leftSnapA{
        kOceanLeft, 1u, 0x30001000u, 0x30002000u, true, true,
    };
    const KatanaOceanSimStereoSync::GpuBuildSnapshot leftSnapB{
        kOceanLeftB, 0u, 0x30003000u, 0u, true, false,
    };
    const KatanaOceanSimStereoSync::GpuBuildSnapshot rightSnapA{
        kOceanRight, 0u, 0x40001000u, 0x40002000u, true, true,
    };
    const KatanaOceanSimStereoSync::GpuBuildSnapshot rightSnapB{
        kOceanRightB, 1u, 0x40003000u, 0u, true, false,
    };
    if (ocean.OnGpuBuild(0u, leftSnapA) != nullptr || ocean.OnGpuBuild(0u, leftSnapB) != nullptr) {
        std::fprintf(stderr, "FAIL: left OceanSim GPU build unexpectedly returned a share target\n");
        return false;
    }
    const auto* matchedA = ocean.OnGpuBuild(1u, rightSnapA);
    const auto* matchedB = ocean.OnGpuBuild(1u, rightSnapB);
    const auto* unmatchedC = ocean.OnGpuBuild(1u, {0x20009000u, 0u, 0x50001000u, 0u, true, false});
    if (!matchedA || matchedA->oceanSim != kOceanLeft || matchedA->ringIndex != 1u ||
        !matchedB || matchedB->oceanSim != kOceanLeftB || matchedB->buildsWaveRt ||
        unmatchedC != nullptr) {
        std::fprintf(stderr, "FAIL: OceanSim GPU build ordinal pairing mismatch\n");
        return false;
    }
    ocean.ActivateGpuShare(kOceanRight, *matchedA);
    ocean.ActivateGpuShare(kOceanRightB, *matchedB);
    const auto* bindA = ocean.FindGpuShare(kOceanRight);
    const auto* bindB = ocean.FindGpuShare(kOceanRightB);
    if (!bindA || !bindA->shareFft || !bindA->shareWaveRt ||
        bindA->leftRingIndex != 1u || bindA->leftFftTexArray != 0x30001000u || bindA->leftWaveRt != 0x30002000u ||
        !bindB || !bindB->shareFft || bindB->shareWaveRt || bindB->leftFftTexArray != 0x30003000u ||
        ocean.FindGpuShare(kOceanLeft) != nullptr || ocean.GpuShares() != 2u) {
        std::fprintf(stderr, "FAIL: OceanSim GPU share binding lookup mismatch\n");
        return false;
    }

    // 8. OceanSim CPU FFT upload & worker dispatch sharing + non-clobbering merge with WaveRT.
    state.Reset();
    const KatanaOceanSimStereoSync::FftUploadSnapshot leftUpload{kOceanLeft, 1u, 0x30001000u, true};
    const KatanaOceanSimStereoSync::FftUploadSnapshot rightUpload{kOceanRight, 0u, 0x40001000u, true};
    (void)ocean.OnUpdate(0u, kOceanLeft, 10.0, 0.016f);
    if (ocean.OnFftUpload(0u, leftUpload) != nullptr) {
        std::fprintf(stderr, "FAIL: left OceanSim FFT upload unexpectedly returned a share target\n");
        return false;
    }
    const auto rightUpd = ocean.OnUpdate(1u, kOceanRight, 11.0, 0.016f);
    if (rightUpd.action != KatanaOceanSimUpdateAction::SyncFromLeft) {
        std::fprintf(stderr, "FAIL: OceanSim right update did not match left twin\n");
        return false;
    }
    ocean.BeginRightSync(kOceanRight, kOceanLeft);
    const auto* matchedUpload = ocean.OnFftUpload(1u, rightUpload);
    if (!matchedUpload || matchedUpload->oceanSim != kOceanLeft || !matchedUpload->validFftSlot) {
        std::fprintf(stderr, "FAIL: OceanSim CPU FFT upload pairing mismatch\n");
        return false;
    }
    ocean.ActivateFftShare(kOceanRight, *matchedUpload);
    if (!ocean.ShouldSkipCpuFftDispatch(1u, kOceanRight) || ocean.ShouldSkipCpuFftDispatch(0u, kOceanLeft) ||
        ocean.ShouldSkipCpuFftDispatch(1u, kOceanRightB)) {
        std::fprintf(stderr, "FAIL: OceanSim CPU FFT dispatch skip decision mismatch\n");
        return false;
    }
    ocean.NoteCpuFftSkip();
    // Subsequent WaveRT-only GPU share must preserve the existing shareFft binding.
    const KatanaOceanSimStereoSync::GpuBuildSnapshot leftWaveOnly{kOceanLeft, 1u, 0x30001000u, 0x30002000u, false, true};
    (void)ocean.OnGpuBuild(0u, leftWaveOnly);
    const auto* matchedWaveOnly = ocean.OnGpuBuild(1u, {kOceanRight, 0u, 0x40001000u, 0x40002000u, false, true});
    if (!matchedWaveOnly) {
        std::fprintf(stderr, "FAIL: OceanSim WaveRT-only GPU build pairing failed\n");
        return false;
    }
    ocean.ActivateGpuShare(kOceanRight, *matchedWaveOnly);
    const auto* mergedBind = ocean.FindGpuShare(kOceanRight);
    if (!mergedBind || !mergedBind->shareFft || !mergedBind->shareWaveRt ||
        mergedBind->leftRingIndex != 1u || mergedBind->leftFftTexArray != 0x30001000u ||
        mergedBind->leftWaveRt != 0x30002000u || ocean.FftUploadShares() != 1u || ocean.CpuFftSkips() != 1u) {
        std::fprintf(stderr, "FAIL: OceanSim WaveRT merge clobbered CPU FFT share binding\n");
        return false;
    }

    // Frame reset allows next frame's left eye to step cleanly.
    state.Reset();
    if (state.waterObjs.ShouldSkipUpdate(1u, kWaterA) ||
        state.oceanSims.OnUpdate(1u, kOceanRight, 1.0, 1.0f).action != KatanaOceanSimUpdateAction::PassThrough ||
        state.oceanSims.MatchRipples(1u, kOceanRight) != 0u ||
        state.oceanSims.FindGpuShare(kOceanRight) != nullptr ||
        state.oceanSims.FftUploadShares() != 0u || state.oceanSims.CpuFftSkips() != 0u ||
        state.oceanSims.GpuShares() != 0u ||
        state.reflectionUv.OnCall(1u, kReflObj, leftAfterPass1, 0.016f).action !=
            KatanaWaterUvReplayAction::PassThrough) {
        std::fprintf(stderr, "FAIL: Reset() did not clear previous frame water parity state\n");
        return false;
    }
    return true;
}

bool TestStereoHotpathCaches() {
    // 1. PreparedStereoFastCache publish, match, selective invalidation, clear.
    PreparedStereoFastCache prepared{};
    constexpr std::uintptr_t kSceneA = 0x11110000u;
    constexpr std::uintptr_t kSceneB = 0x22220000u;
    constexpr std::uintptr_t kPkgA = 0x33330000u;
    constexpr std::uintptr_t kPkgB = 0x44440000u;
    if (prepared.Matches(kSceneA, kPkgA) || prepared.MatchesPackage(kPkgA)) {
        std::fprintf(stderr, "FAIL: empty PreparedStereoFastCache matched\n");
        return false;
    }
    prepared.Publish(kSceneA, kPkgA);
    if (!prepared.Matches(kSceneA, kPkgA) || prepared.Matches(kSceneB, kPkgA) ||
        prepared.Matches(kSceneA, kPkgB) || !prepared.MatchesPackage(kPkgA) || prepared.MatchesPackage(kPkgB)) {
        std::fprintf(stderr, "FAIL: PreparedStereoFastCache match check failed\n");
        return false;
    }
    prepared.InvalidateIfPackage(kPkgB);
    if (!prepared.Matches(kSceneA, kPkgA)) {
        std::fprintf(stderr, "FAIL: unrelated package invalidated PreparedStereoFastCache\n");
        return false;
    }
    prepared.InvalidateIfPackage(kPkgA);
    if (prepared.Matches(kSceneA, kPkgA) || prepared.MatchesPackage(kPkgA)) {
        std::fprintf(stderr, "FAIL: matching package did not invalidate PreparedStereoFastCache\n");
        return false;
    }

    // 2. HeadTrackingFastSnapshot lock-free pose/FOV roundtrip, scene filter, expiry, clear.
    HeadTrackingFastSnapshot tracking{};
    XrPosef outAnchor{};
    std::array<XrView, 2> outEyes{};
    std::uintptr_t outScene{};
    if (tracking.TryRead(1000u, 250u, 0u, outAnchor, outEyes, &outScene) != FastReadStatus::Miss) {
        std::fprintf(stderr, "FAIL: empty HeadTrackingFastSnapshot did not miss\n");
        return false;
    }
    const XrPosef anchor{{0.1f, 0.2f, -0.3f, 0.927362f}, {1.25f, 1.70f, -0.5f}};
    const std::array<XrView, 2> eyes{{
        {XR_TYPE_VIEW, nullptr, {{0.0f, 0.1f, 0.0f, 0.995f}, {-0.032f, 1.70f, 0.0f}}, {-0.85f, 0.72f, 0.76f, -0.80f}},
        {XR_TYPE_VIEW, nullptr, {{0.0f, 0.1f, 0.0f, 0.995f}, {+0.032f, 1.70f, 0.0f}}, {-0.72f, 0.85f, 0.76f, -0.80f}},
    }};
    tracking.Store(anchor, eyes, kSceneA, 1000u);
    if (tracking.TryRead(1200u, 250u, kSceneA, outAnchor, outEyes, &outScene) != FastReadStatus::Hit ||
        outScene != kSceneA ||
        !Near(outAnchor.position.x, anchor.position.x, 1.0e-6f) ||
        !Near(outAnchor.orientation.z, anchor.orientation.z, 1.0e-6f) ||
        !Near(outEyes[0].fov.angleLeft, eyes[0].fov.angleLeft, 1.0e-6f) ||
        !Near(outEyes[1].pose.position.x, eyes[1].pose.position.x, 1.0e-6f) ||
        outEyes[0].type != XR_TYPE_VIEW || outEyes[1].type != XR_TYPE_VIEW) {
        std::fprintf(stderr, "FAIL: HeadTrackingFastSnapshot roundtrip mismatch\n");
        return false;
    }
    if (tracking.TryRead(1200u, 250u, kSceneB, outAnchor, outEyes, &outScene) != FastReadStatus::Miss) {
        std::fprintf(stderr, "FAIL: HeadTrackingFastSnapshot accepted mismatched scene\n");
        return false;
    }
    if (tracking.TryRead(1251u, 250u, kSceneA, outAnchor, outEyes, &outScene) != FastReadStatus::Miss) {
        std::fprintf(stderr, "FAIL: HeadTrackingFastSnapshot did not expire after maxAgeMs\n");
        return false;
    }
    tracking.Clear();
    if (tracking.TryRead(1050u, 250u, 0u, outAnchor, outEyes) != FastReadStatus::Miss) {
        std::fprintf(stderr, "FAIL: cleared HeadTrackingFastSnapshot still hit\n");
        return false;
    }

    // 3. PacketAnchorFrameCache hit, cached-miss, collision probing, clear.
    struct DummyAnchor { int id{}; };
    DummyAnchor a1{1}, a2{2};
    PacketAnchorFrameCache<DummyAnchor, 16u> pktCache{};
    const DummyAnchor* foundAnchor{};
    bool foundHasPivot{};
    std::array<float, 3> foundPivot{};
    if (pktCache.Find(0x50001000u, foundAnchor, foundHasPivot, foundPivot)) {
        std::fprintf(stderr, "FAIL: empty PacketAnchorFrameCache hit\n");
        return false;
    }
    pktCache.Insert(0x50001000u, &a1, true, {10.0f, 20.0f, 30.0f});
    pktCache.Insert(0x50002000u, nullptr, false, {});
    pktCache.Insert(0x50003000u, &a2, false, {});
    if (!pktCache.Find(0x50001000u, foundAnchor, foundHasPivot, foundPivot) ||
        foundAnchor != &a1 || !foundHasPivot || foundPivot[1] != 20.0f) {
        std::fprintf(stderr, "FAIL: PacketAnchorFrameCache hit mismatch\n");
        return false;
    }
    if (!pktCache.Find(0x50002000u, foundAnchor, foundHasPivot, foundPivot) ||
        foundAnchor != nullptr || foundHasPivot) {
        std::fprintf(stderr, "FAIL: PacketAnchorFrameCache did not cache negative packet miss\n");
        return false;
    }
    if (!pktCache.Find(0x50003000u, foundAnchor, foundHasPivot, foundPivot) || foundAnchor != &a2 ||
        pktCache.Count() != 3u) {
        std::fprintf(stderr, "FAIL: PacketAnchorFrameCache second anchor lookup failed\n");
        return false;
    }
    pktCache.Clear();
    if (pktCache.Count() != 0u || pktCache.Find(0x50001000u, foundAnchor, foundHasPivot, foundPivot)) {
        std::fprintf(stderr, "FAIL: PacketAnchorFrameCache Clear() did not reset entries\n");
        return false;
    }

    // 4. KatanaPostBuildLightCameraCache: gameplay (eye, at, up) restoration,
    // cross-eye shared-light deduplication, order independence, and package-ring reuse.
    KatanaPostBuildLightCameraCache pbCache{};
    std::array<std::byte, 48> camFrame1{};
    std::array<std::byte, 48> camFrame2{};
    std::array<std::byte, 48> outCam{};
    const float vals1[12]{1.0f, 2.0f, 3.0f, 1.0f, 4.0f, 5.0f, 6.0f, 1.0f, 0.0f, 1.0f, 0.0f, 0.0f};
    const float vals2[12]{7.0f, 8.0f, 9.0f, 1.0f, 10.0f, 11.0f, 12.0f, 1.0f, 0.0f, 1.0f, 0.0f, 0.0f};
    std::memcpy(camFrame1.data(), vals1, sizeof(vals1));
    std::memcpy(camFrame2.data(), vals2, sizeof(vals2));

    constexpr std::uintptr_t kViewL = 0x60001000u;
    constexpr std::uintptr_t kViewR = 0x60002000u;
    constexpr std::uintptr_t kPkgRing0 = 0x70001000u;
    constexpr std::uintptr_t kLightSun = 0x80001000u;
    constexpr std::uintptr_t kLightRim = 0x80002000u;

    if (pbCache.TryLookupView(kViewL, outCam) || !pbCache.TryClaimLightUpdate(kViewL, kLightSun)) {
        std::fprintf(stderr, "FAIL: unregistered view should miss lookup and allow light update\n");
        return false;
    }
    pbCache.RecordView(kViewL, kPkgRing0, true, camFrame1);
    pbCache.RecordView(kViewR, kPkgRing0, false, camFrame1);
    if (!pbCache.TryLookupView(kViewL, outCam) || outCam != camFrame1 ||
        !pbCache.TryLookupView(kViewR, outCam) || outCam != camFrame1) {
        std::fprintf(stderr, "FAIL: PostBuildLightCameraCache eye lookup mismatch\n");
        return false;
    }
    if (!pbCache.TryClaimLightUpdate(kViewL, kLightSun) ||
        pbCache.TryClaimLightUpdate(kViewR, kLightSun)) {
        std::fprintf(stderr, "FAIL: PostBuildLightCameraCache failed to deduplicate shared sun light\n");
        return false;
    }
    // Worker-thread arrival order independence: right eye claims rim light first, left skips.
    if (!pbCache.TryClaimLightUpdate(kViewR, kLightRim) ||
        pbCache.TryClaimLightUpdate(kViewL, kLightRim)) {
        std::fprintf(stderr, "FAIL: PostBuildLightCameraCache order-independent claim failed\n");
        return false;
    }
    // Next frame reuses the exact same package pointer from Katana's ring buffer.
    pbCache.RecordView(kViewL, kPkgRing0, true, camFrame2);
    pbCache.RecordView(kViewR, kPkgRing0, false, camFrame2);
    if (!pbCache.TryLookupView(kViewL, outCam) || outCam != camFrame2 ||
        !pbCache.TryClaimLightUpdate(kViewL, kLightSun) ||
        pbCache.TryClaimLightUpdate(kViewR, kLightSun)) {
        std::fprintf(stderr, "FAIL: PostBuildLightCameraCache did not reset claims on reused package\n");
        return false;
    }
    pbCache.Clear();
    if (pbCache.TryLookupView(kViewL, outCam)) {
        std::fprintf(stderr, "FAIL: PostBuildLightCameraCache Clear() did not reset entries\n");
        return false;
    }

    // 5. Matrix-keyed billboard lookup (used by OldEffect & Katana Billboard hooks receiving
    // copied CameraFields) + cyclopean headForward + ContinentMap state vtable classification.
    std::array<std::byte, 64> leftViewMat{};
    std::array<std::byte, 64> rightViewMat{};
    std::array<std::byte, 64> shadowViewMat{};
    leftViewMat[0] = std::byte{0x11};
    rightViewMat[0] = std::byte{0x22};
    shadowViewMat[0] = std::byte{0x33};
    const std::array<float, 3> headFwd{-0.5f, 0.1f, -0.86f};
    pbCache.RecordView(kViewL, kPkgRing0, true, camFrame1, leftViewMat, headFwd);
    pbCache.RecordView(kViewR, kPkgRing0, false, camFrame1, rightViewMat, headFwd);
    constexpr std::uintptr_t kCopiedCamera = 0x90001000u;
    std::array<float, 3> outHeadFwd{};
    if (!pbCache.TryLookupBillboardBasis(kCopiedCamera, leftViewMat, outCam, outHeadFwd) ||
        outCam != camFrame1 || outHeadFwd != headFwd ||
        !pbCache.TryLookupBillboardBasis(kCopiedCamera, rightViewMat, outCam, outHeadFwd) ||
        outCam != camFrame1 || outHeadFwd != headFwd ||
        pbCache.TryLookupBillboardBasis(kCopiedCamera, shadowViewMat, outCam, outHeadFwd)) {
        std::fprintf(stderr, "FAIL: PostBuildLightCameraCache billboard basis lookup mismatch\n");
        return false;
    }
    if (!IsKatanaContinentMapVtable(kKatanaContinentMapStateVtableRva) ||
        !IsKatanaContinentMapVtable(kKatanaContinentMapStrategyStateVtableRva) ||
        IsKatanaContinentMapVtable(0x33EE4E0u) ||  // BattleMain
        IsKatanaContinentMapVtable(kKatanaTitleStateVtableRva) ||
        IsKatanaContinentMapVtable(0u)) {
        std::fprintf(stderr, "FAIL: IsKatanaContinentMapVtable classification mismatch\n");
        return false;
    }
    return true;
}


}  // namespace

int main() {
    if (!TestCaptureReuse()) { std::fprintf(stderr, "FAIL: TestCaptureReuse\n"); return 1; }
    if (!TestHeadTrackedCullingAndFixedUiAndResolution()) { std::fprintf(stderr, "FAIL: TestHeadTrackedCullingAndFixedUiAndResolution\n"); return 1; }
    if (!TestSplitCaptureLifetime()) { std::fprintf(stderr, "FAIL: TestSplitCaptureLifetime\n"); return 1; }
    if (!TestUnitCullCtxHeadTurnAndRestore()) { std::fprintf(stderr, "FAIL: TestUnitCullCtxHeadTurnAndRestore\n"); return 1; }
    if (!TestTransitionStatesAndFullFovHudFade()) { std::fprintf(stderr, "FAIL: TestTransitionStatesAndFullFovHudFade\n"); return 1; }
    if (!TestWaterParityTrackers()) { std::fprintf(stderr, "FAIL: TestWaterParityTrackers\n"); return 1; }
    if (!TestStereoHotpathCaches()) { std::fprintf(stderr, "FAIL: TestStereoHotpathCaches\n"); return 1; }
    std::printf("katana_stereo_runtime_test: all assertions passed\n");
    return 0;
}
