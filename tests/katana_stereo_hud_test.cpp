#include "katana_test_helpers.hpp"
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

bool TestNoHeaderCullingAndStereo3dUi() {
    constexpr float kUnitsPerMeter = 100.0f;
    auto native = MakeNativeReverseDepthCamera();

    const auto anchorQ = XMQuaternionRotationRollPitchYaw(0.0f, 15.0f * kDeg, 0.0f);
    XMFLOAT4 aq{};
    XMStoreFloat4(&aq, anchorQ);
    const XrPosef anchor{{aq.x, aq.y, aq.z, aq.w}, {0.1f, 1.6f, -0.2f}};

    // Turn head 35 deg right and pitch slightly down while shifting slightly in space.
    const auto headQ = XMQuaternionRotationRollPitchYaw(-8.0f * kDeg, -20.0f * kDeg, 5.0f * kDeg);
    XMFLOAT4 hq{};
    XMStoreFloat4(&hq, headQ);
    const XrQuaternionf headOri{hq.x, hq.y, hq.z, hq.w};
    const auto eyeRightVec = XMVector3Rotate(XMVectorSet(0.032f, 0.0f, 0.0f, 0.0f), headQ);
    XMFLOAT3 er{};
    XMStoreFloat3(&er, eyeRightVec);
    const XrVector3f headPos{0.25f, 1.65f, -0.15f};
    const std::array<XrView, 2> eyes{{
        {XR_TYPE_VIEW, nullptr, {headOri, {headPos.x - er.x, headPos.y - er.y, headPos.z - er.z}},
         {-48.0f * kDeg, 42.0f * kDeg, 44.0f * kDeg, -46.0f * kDeg}},
        {XR_TYPE_VIEW, nullptr, {headOri, {headPos.x + er.x, headPos.y + er.y, headPos.z + er.z}},
         {-42.0f * kDeg, 48.0f * kDeg, 44.0f * kDeg, -46.0f * kDeg}},
    }};

    // 1) Verify headerless stack CameraFields culling matches full Camera culling exactly.
    auto fullCull = native;
    if (!ApplyKatanaHeadCullingCamera(fullCull, anchor, eyes, kUnitsPerMeter, 1.35f)) {
        std::fprintf(stderr, "FAIL: ApplyKatanaHeadCullingCamera failed\n");
        return false;
    }
    std::array<std::byte, 0x150> guardedNoHeader{};
    guardedNoHeader.fill(std::byte{0x5a});
    std::memcpy(guardedNoHeader.data(), native.data() + 0x10, 0x140);
    if (!ApplyKatanaHeadCullingCameraNoHeader(std::span{guardedNoHeader}.first(0x140),
                                              anchor, eyes, kUnitsPerMeter, 1.35f)) {
        std::fprintf(stderr, "FAIL: ApplyKatanaHeadCullingCameraNoHeader failed\n");
        return false;
    }
    if (std::memcmp(guardedNoHeader.data(), fullCull.data() + 0x10, 0x140) != 0) {
        std::fprintf(stderr, "FAIL: headerless culling camera did not match full culling camera\n");
        return false;
    }
    for (std::size_t i = 0x140; i < guardedNoHeader.size(); ++i) {
        if (guardedNoHeader[i] != std::byte{0x5a}) {
            std::fprintf(stderr, "FAIL: headerless culling camera overwrote guard byte %zu\n", i);
            return false;
        }
    }

    // 2) Verify DeriveKatanaAnchorView & DeriveKatanaHeadToWorld round-trip from both stereo eyes.
    const auto stereo = KatanaEyeCameras::Build(native, anchor, eyes, kUnitsPerMeter);
    if (!stereo) {
        std::fprintf(stderr, "FAIL: KatanaEyeCameras::Build failed in 3D UI test\n");
        return false;
    }
    std::array<KatanaCameraBasis, 2> eyeCams{native, native};
    std::array<std::array<std::byte, 64>, 2> derivedAnchorViews{};
    std::array<std::array<std::byte, 64>, 2> derivedHeads{};
    for (std::size_t i = 0; i < 2; ++i) {
        if (!stereo->Write(i, eyeCams[i])) {
            return false;
        }
        const std::span<const std::byte, 64> eyeViewSpan{eyeCams[i].data() + 0x80, 64};
        if (!DeriveKatanaAnchorView(eyeViewSpan, anchor, eyes[i].pose, kUnitsPerMeter, derivedAnchorViews[i]) ||
            !DeriveKatanaHeadToWorld(derivedAnchorViews[i], anchor, eyes, kUnitsPerMeter, derivedHeads[i])) {
            std::fprintf(stderr, "FAIL: DeriveKatanaAnchorView/HeadToWorld failed for eye %zu\n", i);
            return false;
        }
        XMFLOAT4X4 expectedNative{}, recoveredNative{};
        std::memcpy(&expectedNative, native.data() + 0x80, sizeof(expectedNative));
        std::memcpy(&recoveredNative, derivedAnchorViews[i].data(), sizeof(recoveredNative));
        for (int r = 0; r < 4; ++r) {
            for (int c = 0; c < 4; ++c) {
                if (!Near(expectedNative.m[r][c], recoveredNative.m[r][c], 1.0e-3f)) {
                    std::fprintf(stderr, "FAIL: eye %zu anchor view round-trip mismatch at (%d,%d)\n", i, r, c);
                    return false;
                }
            }
        }
    }
    XMFLOAT4X4 headL{}, headR{};
    std::memcpy(&headL, derivedHeads[0].data(), sizeof(headL));
    std::memcpy(&headR, derivedHeads[1].data(), sizeof(headR));
    for (int r = 0; r < 4; ++r) {
        for (int c = 0; c < 4; ++c) {
            if (!Near(headL.m[r][c], headR.m[r][c], 1.0e-3f)) {
                std::fprintf(stderr, "FAIL: left/right derived headToWorld diverged at (%d,%d)\n", r, c);
                return false;
            }
        }
    }

    // 3) Verify BuildKatanaInSceneHudTransform for BOTH Mode 1 (Ortho) and Mode 0 (Perspective):
    //    - Anchored at headPos (NOT anchorPos)
    //    - Strictly upright horizontal gameplay forward yaw (invariant to camera pitch AND HMD yaw/pitch/roll)
    //    - Exact compact 1.36m x 0.765m 16:9 sizing at 2.0m with NO 1300x scale explosion in Mode 0!
    XMFLOAT4X4 vpOrthoF{};
    vpOrthoF._11 = 2.0f / 1920.0f;
    vpOrthoF._22 = -2.0f / 1080.0f;
    vpOrthoF._33 = 1.0f;
    vpOrthoF._41 = -1.0f;
    vpOrthoF._42 = 1.0f;
    vpOrthoF._44 = 1.0f;
    std::array<std::byte, 64> vpOrthoBytes{};
    std::memcpy(vpOrthoBytes.data(), &vpOrthoF, sizeof(vpOrthoBytes));

    // Katana SSL Mode 0 (default): 45 deg vertical FOV perspective from eye=(0,0,+eyeZ) looking at (0,0,0).
    constexpr float kCanvasW = 1920.0f;
    constexpr float kCanvasH = 1080.0f;
    const float kEyeZ = (0.5f * kCanvasH) / std::tan(22.5f * kDeg);  // ~1303.68
    XMFLOAT4X4 vpPerspF{};
    vpPerspF._11 = (2.0f * kEyeZ) / kCanvasW;
    vpPerspF._22 = (2.0f * kEyeZ) / kCanvasH;
    vpPerspF._34 = -1.0f;
    vpPerspF._44 = kEyeZ;
    std::array<std::byte, 64> vpPerspBytes{};
    std::memcpy(vpPerspBytes.data(), &vpPerspF, sizeof(vpPerspBytes));

    // Also build a pitched-down 3rd-person gameplay anchor camera (-22 deg pitch around X, looking along -Z)
    // to prove the HUD stays strictly vertical & horizontal instead of tilting into the floor!
    XMFLOAT4X4 pitchedAnchorViewF{};
    std::memcpy(&pitchedAnchorViewF, derivedAnchorViews[0].data(), sizeof(pitchedAnchorViewF));
    const XMMATRIX anchorToWorldBase = XMMatrixInverse(nullptr, XMLoadFloat4x4(&pitchedAnchorViewF));
    const XMMATRIX pitchedAnchorToWorld = XMMatrixRotationX(-22.0f * kDeg) * anchorToWorldBase;
    XMFLOAT4X4 pitchedAnchorViewOut{};
    XMStoreFloat4x4(&pitchedAnchorViewOut, XMMatrixInverse(nullptr, pitchedAnchorToWorld));
    std::array<std::byte, 64> pitchedAnchorViewBytes{};
    std::memcpy(pitchedAnchorViewBytes.data(), &pitchedAnchorViewOut, sizeof(pitchedAnchorViewBytes));

    constexpr float kHudDistM = 2.0f;
    constexpr float kHudWidthM = 1.36f;
    constexpr float kHudHeightM = 0.765f;
    std::array<std::byte, 64> hudOrthoAffineBytes{};
    std::array<float, 3> hudOrthoCenter{};
    if (!BuildKatanaInSceneHudTransform(vpOrthoBytes, pitchedAnchorViewBytes, derivedHeads[0],
                                        kUnitsPerMeter, kHudDistM, kHudWidthM, kHudHeightM,
                                        hudOrthoAffineBytes, &hudOrthoCenter)) {
        std::fprintf(stderr, "FAIL: BuildKatanaInSceneHudTransform (Mode 1 Ortho) failed\n");
        return false;
    }
    XMFLOAT4X4 hudOrthoAffine{};
    std::memcpy(&hudOrthoAffine, hudOrthoAffineBytes.data(), sizeof(hudOrthoAffine));
    const XMMATRIX hudOrthoMat = XMLoadFloat4x4(&hudOrthoAffine);

    // Expected HUD center is headPos + (0, 0, -kHudDistM * kUnitsPerMeter) because gameplay
    // horizontal forward is -Z regardless of the -22 deg camera pitch and HMD yaw/pitch/roll!
    const float expCenterX = headL._41;
    const float expCenterY = headL._42;
    const float expCenterZ = headL._43 - kHudDistM * kUnitsPerMeter;
    const auto centerWorld = XMVector4Transform(XMVectorSet(960.0f, 540.0f, 0.0f, 1.0f), hudOrthoMat);
    const auto topRightWorld = XMVector4Transform(XMVectorSet(1920.0f, 0.0f, 0.0f, 1.0f), hudOrthoMat);
    const auto bottomLeftWorld = XMVector4Transform(XMVectorSet(0.0f, 1080.0f, 0.0f, 1.0f), hudOrthoMat);
    if (!Near(XMVectorGetX(centerWorld), expCenterX, 1.0e-2f) ||
        !Near(XMVectorGetY(centerWorld), expCenterY, 1.0e-2f) ||
        !Near(XMVectorGetZ(centerWorld), expCenterZ, 1.0e-2f)) {
        std::fprintf(stderr, "FAIL: HUD center not upright 2.0m ahead of headPos: (%g,%g,%g) expected (%g,%g,%g)\n",
                     XMVectorGetX(centerWorld), XMVectorGetY(centerWorld), XMVectorGetZ(centerWorld),
                     expCenterX, expCenterY, expCenterZ);
        return false;
    }
    if (!Near(XMVectorGetX(topRightWorld), expCenterX + 0.5f * kHudWidthM * kUnitsPerMeter, 1.0e-2f) ||
        !Near(XMVectorGetY(topRightWorld), expCenterY + 0.5f * kHudHeightM * kUnitsPerMeter, 1.0e-2f) ||
        !Near(XMVectorGetZ(topRightWorld), expCenterZ, 1.0e-2f) ||
        !Near(XMVectorGetZ(bottomLeftWorld), expCenterZ, 1.0e-2f)) {
        std::fprintf(stderr, "FAIL: HUD corners tilted or mis-scaled: TR=(%g,%g,%g) BL.z=%g expZ=%g\n",
                     XMVectorGetX(topRightWorld), XMVectorGetY(topRightWorld), XMVectorGetZ(topRightWorld),
                     XMVectorGetZ(bottomLeftWorld), expCenterZ);
        return false;
    }

    // Verify Katana SSL Mode 0 Perspective (vp._44 = eyeZ ~ 1303.68, vp._34 = -1) maps exact
    // centered canvas (-960..+960, -540..+540, z=0) to the IDENTICAL 1.36m x 0.765m HUD plane!
    std::array<std::byte, 64> hudPerspAffineBytes{};
    std::array<float, 3> hudPerspCenter{};
    if (!BuildKatanaInSceneHudTransform(vpPerspBytes, pitchedAnchorViewBytes, derivedHeads[0],
                                        kUnitsPerMeter, kHudDistM, kHudWidthM, kHudHeightM,
                                        hudPerspAffineBytes, &hudPerspCenter)) {
        std::fprintf(stderr, "FAIL: BuildKatanaInSceneHudTransform (Mode 0 Perspective) failed\n");
        return false;
    }
    XMFLOAT4X4 hudPerspAffine{};
    std::memcpy(&hudPerspAffine, hudPerspAffineBytes.data(), sizeof(hudPerspAffine));
    const XMMATRIX hudPerspMat = XMLoadFloat4x4(&hudPerspAffine);
    const auto perspCenterW = XMVector4Transform(XMVectorSet(0.0f, 0.0f, 0.0f, 1.0f), hudPerspMat);
    const auto perspTopRightW = XMVector4Transform(XMVectorSet(960.0f, 540.0f, 0.0f, 1.0f), hudPerspMat);
    if (!Near(XMVectorGetX(perspCenterW), expCenterX, 1.0e-2f) ||
        !Near(XMVectorGetY(perspCenterW), expCenterY, 1.0e-2f) ||
        !Near(XMVectorGetZ(perspCenterW), expCenterZ, 1.0e-2f) ||
        !Near(XMVectorGetX(perspTopRightW), expCenterX + 0.5f * kHudWidthM * kUnitsPerMeter, 1.0e-2f) ||
        !Near(XMVectorGetY(perspTopRightW), expCenterY + 0.5f * kHudHeightM * kUnitsPerMeter, 1.0e-2f) ||
        !Near(XMVectorGetZ(perspTopRightW), expCenterZ, 1.0e-2f)) {
        std::fprintf(stderr, "FAIL: Mode 0 Perspective HUD scale/center mismatch: C=(%g,%g,%g) TR=(%g,%g,%g)\n",
                     XMVectorGetX(perspCenterW), XMVectorGetY(perspCenterW), XMVectorGetZ(perspCenterW),
                     XMVectorGetX(perspTopRightW), XMVectorGetY(perspTopRightW), XMVectorGetZ(perspTopRightW));
        return false;
    }

    // Verify non-zero element canvas Z (tz = -500 in Mode 0 Perspective -> w0 = eyeZ + 500)
    // evaluates exact perspective-divided NDC and adjusts affine without scale error!
    XMFLOAT4X4 depthElemF{};
    depthElemF._11 = 1.0f;
    depthElemF._22 = 1.0f;
    depthElemF._33 = 1.0f;
    depthElemF._41 = 960.0f;
    depthElemF._42 = 540.0f;
    depthElemF._43 = -500.0f;
    depthElemF._44 = 1.0f;
    std::array<std::byte, 64> depthElemBytes{};
    std::memcpy(depthElemBytes.data(), &depthElemF, sizeof(depthElemF));
    float evalW{}, evalNdcX{}, evalNdcY{};
    if (!EvaluateKatanaUiElementWAndNdc(depthElemBytes, vpPerspBytes, evalW, evalNdcX, evalNdcY) ||
        !Near(evalW, kEyeZ + 500.0f, 1.0e-2f) ||
        !Near(evalNdcX, kEyeZ / (kEyeZ + 500.0f), 1.0e-4f) ||
        !Near(evalNdcY, kEyeZ / (kEyeZ + 500.0f), 1.0e-4f)) {
        std::fprintf(stderr, "FAIL: EvaluateKatanaUiElementWAndNdc failed for Mode 0 tz=-500: w=%g ndc=(%g,%g)\n",
                     evalW, evalNdcX, evalNdcY);
        return false;
    }
    std::array<std::byte, 64> adjHudAffineBytes{};
    std::array<std::byte, 64> adjDepthWorldBytes{};
    if (!AdjustKatanaUiAffineForW(hudPerspAffineBytes, hudPerspCenter, kEyeZ, evalW, adjHudAffineBytes) ||
        !MultiplyKatanaMatrix4x4(depthElemBytes, adjHudAffineBytes, adjDepthWorldBytes)) {
        std::fprintf(stderr, "FAIL: AdjustKatanaUiAffineForW failed for Mode 0 tz=-500\n");
        return false;
    }
    XMFLOAT4X4 adjDepthWorld{};
    std::memcpy(&adjDepthWorld, adjDepthWorldBytes.data(), sizeof(adjDepthWorld));
    const float expectedDepthScale = kEyeZ / (kEyeZ + 500.0f);
    if (!Near(adjDepthWorld._41, expCenterX + 0.5f * kHudWidthM * kUnitsPerMeter * expectedDepthScale, 1.0e-2f) ||
        !Near(adjDepthWorld._42, expCenterY + 0.5f * kHudHeightM * kUnitsPerMeter * expectedDepthScale, 1.0e-2f) ||
        !Near(adjDepthWorld._43, expCenterZ, 1.0e-2f)) {
        std::fprintf(stderr, "FAIL: Mode 0 tz=-500 world pos mismatch: (%g,%g,%g)\n",
                     adjDepthWorld._41, adjDepthWorld._42, adjDepthWorld._43);
        return false;
    }

    // Verify arbitrary 3D world perspective VP (non-zero _14/_24) is cleanly rejected.
    const std::span<const std::byte, 64> vpLeft{eyeCams[0].data() + 0x100, 64};
    const std::span<const std::byte, 64> vpRight{eyeCams[1].data() + 0x100, 64};
    std::array<std::byte, 64> dummyOut{};
    if (BuildKatanaInSceneHudTransform(vpLeft, derivedAnchorViews[0], derivedHeads[0],
                                       kUnitsPerMeter, kHudDistM, kHudWidthM, kHudHeightM, dummyOut)) {
        std::fprintf(stderr, "FAIL: arbitrary rotated 3D world VP was erroneously accepted as SSL UI VP\n");
        return false;
    }

    // Check binocular stereo parallax on HUD center between left & right eye VPs.
    const std::array<float, 3> hudCenterArr{
        XMVectorGetX(centerWorld), XMVectorGetY(centerWorld), XMVectorGetZ(centerWorld),
    };
    float hudLeftX{}, hudLeftY{}, hudRightX{}, hudRightY{};
    if (!ProjectKatanaWorldToNdc(hudCenterArr, vpLeft, hudLeftX, hudLeftY) ||
        !ProjectKatanaWorldToNdc(hudCenterArr, vpRight, hudRightX, hudRightY) ||
        !(hudLeftX > hudRightX + 0.005f) || !Near(hudLeftY, hudRightY, 1.0e-2f)) {
        std::fprintf(stderr, "FAIL: HUD stereo disparity invalid: L=(%g,%g) R=(%g,%g)\n",
                     hudLeftX, hudLeftY, hudRightX, hudRightY);
        return false;
    }

    // 4) Verify BuildKatanaWorldBillboardTransform pins unit overhead UI onto 3D unit head
    //    in both eyes with roll-free upright basis, for BOTH Mode 1 Ortho AND Mode 0 Perspective!
    auto headW2s = native;
    if (!ApplyKatanaHeadCullingCamera(headW2s, anchor, eyes, kUnitsPerMeter, 1.0f)) {
        return false;
    }
    const std::span<const std::byte, 64> headVp{headW2s.data() + 0x100, 64};
    // Place an enemy officer's head 10m ahead and 3m right in world space.
    const std::array<float, 3> unitHead{100.0f + 300.0f, 250.0f + 120.0f, -500.0f - 1000.0f};
    float pivotNdcX{};
    float pivotNdcY{};
    if (!ProjectKatanaWorldToNdc(unitHead, headVp, pivotNdcX, pivotNdcY)) {
        std::fprintf(stderr, "FAIL: unit head failed cyclopean projection\n");
        return false;
    }

    for (int mode = 0; mode < 2; ++mode) {
        const auto& vpBytes = mode == 0 ? vpOrthoBytes : vpPerspBytes;
        const auto& vpF = mode == 0 ? vpOrthoF : vpPerspF;
        std::array<std::byte, 64> billboardAffineBytes{};
        std::array<float, 3> billboardPivotOrigin{};
        if (!BuildKatanaWorldBillboardTransform(vpBytes, pivotNdcX, pivotNdcY, unitHead,
                                                derivedHeads[0], kUnitsPerMeter, 0.18f,
                                                billboardAffineBytes, &billboardPivotOrigin)) {
            std::fprintf(stderr, "FAIL: BuildKatanaWorldBillboardTransform failed (mode=%d)\n", mode);
            return false;
        }
        // Build a row-vector SSL element matrix M_elem placing the HP bar at canvas coords matching pivotNdc.
        const float canvasPivotX = (pivotNdcX * vpF._44 - vpF._41) / vpF._11;
        const float canvasPivotY = (pivotNdcY * vpF._44 - vpF._42) / vpF._22;
        XMFLOAT4X4 elemMatF{};
        elemMatF._11 = 1.0f;
        elemMatF._22 = 1.0f;
        elemMatF._33 = 1.0f;
        elemMatF._41 = canvasPivotX;
        elemMatF._42 = canvasPivotY;
        elemMatF._44 = 1.0f;
        std::array<std::byte, 64> elemMatBytes{};
        std::memcpy(elemMatBytes.data(), &elemMatF, sizeof(elemMatF));

        std::array<std::byte, 64> worldElemBytes{};
        if (!MultiplyKatanaMatrix4x4(elemMatBytes, billboardAffineBytes, worldElemBytes)) {
            std::fprintf(stderr, "FAIL: MultiplyKatanaMatrix4x4 failed (mode=%d)\n", mode);
            return false;
        }
        XMFLOAT4X4 worldElem{};
        std::memcpy(&worldElem, worldElemBytes.data(), sizeof(worldElem));
        const std::array<float, 3> uiPivotWorld{worldElem._41, worldElem._42, worldElem._43};
        const float pivotShiftUnits = std::hypot(
            uiPivotWorld[0] - unitHead[0],
            std::hypot(uiPivotWorld[1] - unitHead[1], uiPivotWorld[2] - unitHead[2]));
        if (!Near(pivotShiftUnits, 18.0f, 1.0e-1f)) {
            std::fprintf(stderr, "FAIL: mode=%d overhead UI pivot shift=%g units expected 18.0\n",
                         mode, pivotShiftUnits);
            return false;
        }
        // Verify the 3D overhead UI lands directly on the unit's 3D head in BOTH left and right eyes!
        float unitLeftX{}, unitLeftY{}, unitRightX{}, unitRightY{};
        float uiLeftX{}, uiLeftY{}, uiRightX{}, uiRightY{};
        if (!ProjectKatanaWorldToNdc(unitHead, vpLeft, unitLeftX, unitLeftY) ||
            !ProjectKatanaWorldToNdc(unitHead, vpRight, unitRightX, unitRightY) ||
            !ProjectKatanaWorldToNdc(uiPivotWorld, vpLeft, uiLeftX, uiLeftY) ||
            !ProjectKatanaWorldToNdc(uiPivotWorld, vpRight, uiRightX, uiRightY)) {
            std::fprintf(stderr, "FAIL: mode=%d binocular projection of unit/overhead UI failed\n", mode);
            return false;
        }
        if (!Near(uiLeftX, unitLeftX, 2.0e-3f) || !Near(uiLeftY, unitLeftY, 2.0e-3f) ||
            !Near(uiRightX, unitRightX, 2.0e-3f) || !Near(uiRightY, unitRightY, 2.0e-3f)) {
            std::fprintf(stderr, "FAIL: mode=%d overhead UI did not match 3D unit head in both eyes\n", mode);
            return false;
        }
        // Verify 16:9 pixel aspect preservation AND roll-free horizontal right axis (dy == 0 along +X)!
        const XMMATRIX worldElemMat = XMLoadFloat4x4(&worldElem);
        const auto p0 = XMVector4Transform(XMVectorSet(0.0f, 0.0f, 0.0f, 1.0f), worldElemMat);
        const auto px = XMVector4Transform(XMVectorSet(100.0f, 0.0f, 0.0f, 1.0f), worldElemMat);
        const auto py = XMVector4Transform(XMVectorSet(0.0f, 100.0f, 0.0f, 1.0f), worldElemMat);
        const auto dxVec = XMVectorSubtract(px, p0);
        const float worldDx = XMVectorGetX(XMVector3Length(dxVec));
        const float worldDy = XMVectorGetX(XMVector3Length(XMVectorSubtract(py, p0)));
        if (!Near(worldDx, worldDy, 1.0e-2f) || worldDx <= 0.0f ||
            !Near(XMVectorGetY(dxVec), 0.0f, 1.0e-3f)) {
            std::fprintf(stderr, "FAIL: mode=%d overhead billboard aspect or roll-free check failed: dx=%g dy=%g rightY=%g\n",
                         mode, worldDx, worldDy, XMVectorGetY(dxVec));
            return false;
        }
        // In Mode 0 Perspective, verify non-zero element tz (-300) preserves exact 3D head pivot with zero drift!
        if (mode == 1) {
            constexpr float kTestTz = -300.0f;
            const float wAtTz = kEyeZ - kTestTz;
            XMFLOAT4X4 depthBbElemF{};
            depthBbElemF._11 = 1.0f;
            depthBbElemF._22 = 1.0f;
            depthBbElemF._33 = 1.0f;
            depthBbElemF._41 = (pivotNdcX * wAtTz - vpF._41) / vpF._11;
            depthBbElemF._42 = (pivotNdcY * wAtTz - vpF._42) / vpF._22;
            depthBbElemF._43 = kTestTz;
            depthBbElemF._44 = 1.0f;
            std::array<std::byte, 64> depthBbElemBytes{};
            std::memcpy(depthBbElemBytes.data(), &depthBbElemF, sizeof(depthBbElemF));
            float bbW{}, bbNdcX{}, bbNdcY{};
            std::array<std::byte, 64> adjBbAffineBytes{};
            std::array<std::byte, 64> adjBbWorldBytes{};
            if (!EvaluateKatanaUiElementWAndNdc(depthBbElemBytes, vpBytes, bbW, bbNdcX, bbNdcY) ||
                !Near(bbW, wAtTz, 1.0e-2f) || !Near(bbNdcX, pivotNdcX, 1.0e-4f) || !Near(bbNdcY, pivotNdcY, 1.0e-4f) ||
                !AdjustKatanaUiAffineForW(billboardAffineBytes, billboardPivotOrigin, kEyeZ, bbW, adjBbAffineBytes) ||
                !MultiplyKatanaMatrix4x4(depthBbElemBytes, adjBbAffineBytes, adjBbWorldBytes)) {
                std::fprintf(stderr, "FAIL: Mode 0 billboard tz=-300 adjustment failed\n");
                return false;
            }
            XMFLOAT4X4 adjBbWorld{};
            std::memcpy(&adjBbWorld, adjBbWorldBytes.data(), sizeof(adjBbWorld));
            if (!Near(adjBbWorld._41, uiPivotWorld[0], 1.0e-2f) ||
                !Near(adjBbWorld._42, uiPivotWorld[1], 1.0e-2f) ||
                !Near(adjBbWorld._43, uiPivotWorld[2], 1.0e-2f)) {
                std::fprintf(stderr, "FAIL: Mode 0 billboard tz=-300 drifted off unit head: (%g,%g,%g) vs (%g,%g,%g)\n",
                             adjBbWorld._41, adjBbWorld._42, adjBbWorld._43,
                             uiPivotWorld[0], uiPivotWorld[1], uiPivotWorld[2]);
                return false;
            }
        }
    }
    return true;
}


bool TestCurvedHudMathAndDualMatting() {
    // 1. Verify dual-background difference matting recovery (matches HLSL pixel shader).
    constexpr float kGray = 128.0f / 255.0f;
    const auto srgbToLinear = [](float v) noexcept {
        return v <= 0.04045f ? v / 12.92f : std::pow((v + 0.055f) / 1.055f, 2.4f);
    };
    {
        // Untouched transparent background: black=(0,0,0), gray=(kGray,kGray,kGray) => cov=0, rgb=0.
        const auto res = RecoverDualBackgroundHudSample({0.0f, 0.0f, 0.0f}, {kGray, kGray, kGray}, true);
        if (!Near(res[0], 0.0f, 1.0e-5f) || !Near(res[1], 0.0f, 1.0e-5f) ||
            !Near(res[2], 0.0f, 1.0e-5f) || !Near(res[3], 0.0f, 1.0e-5f)) {
            std::fprintf(stderr, "FAIL: Untouched background matting expected (0,0,0,0), got (%g,%g,%g,%g)\n",
                         res[0], res[1], res[2], res[3]);
            return false;
        }
    }
    {
        // Opaque pure black shadow/outline: black=(0,0,0), gray=(0,0,0) => cov=1, rgb=0.
        const auto res = RecoverDualBackgroundHudSample({0.0f, 0.0f, 0.0f}, {0.0f, 0.0f, 0.0f}, true);
        if (!Near(res[0], 0.0f, 1.0e-5f) || !Near(res[1], 0.0f, 1.0e-5f) ||
            !Near(res[2], 0.0f, 1.0e-5f) || !Near(res[3], 1.0f, 1.0e-5f)) {
            std::fprintf(stderr, "FAIL: Opaque pure black matting expected (0,0,0,1), got (%g,%g,%g,%g)\n",
                         res[0], res[1], res[2], res[3]);
            return false;
        }
    }
    {
        // Opaque sRGB color: black == gray == (0.8, 0.4, 0.2) => cov=1, exact linear RGB.
        const std::array<float, 3> c{0.8f, 0.4f, 0.2f};
        const auto lin = RecoverDualBackgroundHudSample(c, c, true);
        const auto raw = RecoverDualBackgroundHudSample(c, c, false);
        if (!Near(lin[3], 1.0f, 1.0e-5f) ||
            !Near(lin[0], srgbToLinear(c[0]), 1.0e-4f) ||
            !Near(lin[1], srgbToLinear(c[1]), 1.0e-4f) ||
            !Near(lin[2], srgbToLinear(c[2]), 1.0e-4f) ||
            !Near(raw[0], c[0], 1.0e-5f) || !Near(raw[1], c[1], 1.0e-5f) ||
            !Near(raw[2], c[2], 1.0e-5f) || !Near(raw[3], 1.0f, 1.0e-5f)) {
            std::fprintf(stderr, "FAIL: Opaque color matting mismatch\n");
            return false;
        }
    }
    {
        // Semi-transparent 50% alpha overlay blended in sRGB UNORM space.
        const std::array<float, 3> src{0.6f, 0.3f, 0.9f};
        const float alpha = 0.5f;
        const std::array<float, 3> black{alpha * src[0], alpha * src[1], alpha * src[2]};
        const std::array<float, 3> gray{
            alpha * src[0] + (1.0f - alpha) * kGray,
            alpha * src[1] + (1.0f - alpha) * kGray,
            alpha * src[2] + (1.0f - alpha) * kGray,
        };
        const auto lin = RecoverDualBackgroundHudSample(black, gray, true);
        const auto raw = RecoverDualBackgroundHudSample(black, gray, false);
        if (!Near(lin[3], alpha, 1.0e-4f) ||
            !Near(lin[0], srgbToLinear(src[0]) * alpha, 1.0e-4f) ||
            !Near(lin[1], srgbToLinear(src[1]) * alpha, 1.0e-4f) ||
            !Near(lin[2], srgbToLinear(src[2]) * alpha, 1.0e-4f) ||
            !Near(raw[3], alpha, 1.0e-4f) ||
            !Near(raw[0], black[0], 1.0e-4f) ||
            !Near(raw[1], black[1], 1.0e-4f) ||
            !Near(raw[2], black[2], 1.0e-4f)) {
            std::fprintf(stderr, "FAIL: Semi-transparent 50%% matting mismatch cov=%g\n", lin[3]);
            return false;
        }
    }
    {
        // Additive colored glow: red saturates on gray, blue stays unsaturated (T=1 => cov=0).
        const std::array<float, 3> black{0.6f, 0.2f, 0.0f};
        const std::array<float, 3> gray{1.0f, 0.2f + kGray, kGray};
        const auto lin = RecoverDualBackgroundHudSample(black, gray, true);
        if (!Near(lin[3], 0.0f, 1.0e-5f) ||
            !Near(lin[0], srgbToLinear(black[0]), 1.0e-4f) ||
            !Near(lin[1], srgbToLinear(black[1]), 1.0e-4f) ||
            !Near(lin[2], 0.0f, 1.0e-5f)) {
            std::fprintf(stderr, "FAIL: Additive glow matting mismatch (%g,%g,%g,%g)\n",
                         lin[0], lin[1], lin[2], lin[3]);
            return false;
        }
    }

    // 2. Verify enlarged 4:3 curved cylindrical HUD geometry, upright lock, world-lock
    //    under head turn, and stereo binocular disparity.
    const CurvedHudParams params{};
    if (!Near(params.arcWidthMeters / params.heightMeters, 4.0f / 3.0f, 1.0e-4f)) {
        std::fprintf(stderr, "FAIL: Curved HUD aspect %g is not exact 4:3\n",
                     params.arcWidthMeters / params.heightMeters);
        return false;
    }
    if (params.arcWidthMeters < 2.48f * (4.0f / 3.0f)) {
        std::fprintf(stderr, "FAIL: Curved HUD width %g is smaller than +1/3 enlargement over 2.48m\n",
                     params.arcWidthMeters);
        return false;
    }
    const auto makeEye = [](float x, float yawRad) {
        XrView v{XR_TYPE_VIEW};
        v.pose.orientation = {0.0f, std::sin(0.5f * yawRad), 0.0f, std::cos(0.5f * yawRad)};
        v.pose.position = {x, 1.5f, 0.0f};
        v.fov = {-45.0f * kDeg, 45.0f * kDeg, 45.0f * kDeg, -45.0f * kDeg};
        return v;
    };
    // Anchor pitched +30 deg and rolled -20 deg, looking along -Z.
    const XMVECTOR pitchedAnchorQ = XMQuaternionRotationRollPitchYaw(30.0f * kDeg, 0.0f, -20.0f * kDeg);
    XMFLOAT4 aq{};
    XMStoreFloat4(&aq, pitchedAnchorQ);
    const XrPosef anchor{{aq.x, aq.y, aq.z, aq.w}, {0.0f, 1.5f, 0.0f}};

    const std::array<XrView, 2> forwardEyes{makeEye(-0.032f, 0.0f), makeEye(0.032f, 0.0f)};
    CurvedHudConstants leftC{};
    CurvedHudConstants rightC{};
    if (!BuildCurvedHudConstants(anchor, forwardEyes, 0u, params, true, true, leftC) ||
        !BuildCurvedHudConstants(anchor, forwardEyes, 1u, params, true, true, rightC)) {
        std::fprintf(stderr, "FAIL: BuildCurvedHudConstants failed\n");
        return false;
    }

    std::array<float, 3> wCenterL{}, ndcCenterL{};
    std::array<float, 3> wCenterR{}, ndcCenterR{};
    if (!EvaluateCurvedHudPoint(leftC, 0.5f, 0.5f, wCenterL, ndcCenterL) ||
        !EvaluateCurvedHudPoint(rightC, 0.5f, 0.5f, wCenterR, ndcCenterR)) {
        std::fprintf(stderr, "FAIL: EvaluateCurvedHudPoint center failed\n");
        return false;
    }
    // Center sits strictly at (0, 1.5, -2.0) even though anchor had pitch+roll!
    if (!Near(wCenterL[0], 0.0f, 1.0e-4f) || !Near(wCenterL[1], 1.5f, 1.0e-4f) ||
        !Near(wCenterL[2], -params.distanceMeters, 1.0e-4f)) {
        std::fprintf(stderr, "FAIL: Curved HUD center (%g,%g,%g) not upright at (0, 1.5, -2.0)\n",
                     wCenterL[0], wCenterL[1], wCenterL[2]);
        return false;
    }
    // Crossed binocular stereo disparity: center appears right-of-center in left eye, left-of-center in right eye.
    if (!(ndcCenterL[0] > 0.01f && ndcCenterR[0] < -0.01f && Near(ndcCenterL[0], -ndcCenterR[0], 1.0e-4f))) {
        std::fprintf(stderr, "FAIL: Curved HUD stereo parallax wrong L=%g R=%g\n", ndcCenterL[0], ndcCenterR[0]);
        return false;
    }

    // Edges wrap gently inward toward viewer by R*(1 - cos(halfArcAngle)) ~ 0.50m,
    // and top/bottom are strictly upright along +Y.
    std::array<float, 3> wTopLeft{}, ndcTopLeft{};
    std::array<float, 3> wBotRight{}, ndcBotRight{};
    if (!EvaluateCurvedHudPoint(leftC, 0.0f, 0.0f, wTopLeft, ndcTopLeft) ||
        !EvaluateCurvedHudPoint(leftC, 1.0f, 1.0f, wBotRight, ndcBotRight)) {
        std::fprintf(stderr, "FAIL: EvaluateCurvedHudPoint corners failed\n");
        return false;
    }
    const float halfAngle = 0.5f * params.arcWidthMeters / params.cylinderRadiusMeters;
    const float expectedWrap = params.cylinderRadiusMeters * (1.0f - std::cos(halfAngle));
    const float expectedEdgeZ = -(params.distanceMeters - expectedWrap);
    const float expectedEdgeX = params.cylinderRadiusMeters * std::sin(halfAngle);
    if (!Near(wTopLeft[0], -expectedEdgeX, 1.0e-4f) ||
        !Near(wTopLeft[1], 1.5f + 0.5f * params.heightMeters, 1.0e-4f) ||
        !Near(wTopLeft[2], expectedEdgeZ, 1.0e-4f) ||
        !Near(wBotRight[0], expectedEdgeX, 1.0e-4f) ||
        !Near(wBotRight[1], 1.5f - 0.5f * params.heightMeters, 1.0e-4f) ||
        !Near(wBotRight[2], expectedEdgeZ, 1.0e-4f)) {
        std::fprintf(stderr, "FAIL: Curved HUD edge wrap geometry mismatch\n");
        return false;
    }
    // Enlarged 4:3 curved HUD horizontal FOV (~92.2 deg at 2.0m distance, R=2.65m).
    const float horizFovDeg = 2.0f * std::atan2(expectedEdgeX, params.distanceMeters - expectedWrap) / kDeg;
    if (!(horizFovDeg >= 88.0f && horizFovDeg <= 96.0f)) {
        std::fprintf(stderr, "FAIL: Curved HUD horizontal FOV %g deg outside target 88..96 deg\n", horizFovDeg);
        return false;
    }

    // Turning HMD head +35 deg LEFT must shift the world-locked HUD to the RIGHT in screen space.
    const std::array<XrView, 2> turnedEyes{makeEye(-0.032f, 35.0f * kDeg), makeEye(0.032f, 35.0f * kDeg)};
    CurvedHudConstants turnedC{};
    std::array<float, 3> wTurned{}, ndcTurned{};
    if (!BuildCurvedHudConstants(anchor, turnedEyes, 0u, params, true, true, turnedC) ||
        !EvaluateCurvedHudPoint(turnedC, 0.5f, 0.5f, wTurned, ndcTurned) ||
        !Near(wTurned[0], wCenterL[0], 1.0e-4f) || !Near(wTurned[2], wCenterL[2], 1.0e-4f) ||
        !(ndcTurned[0] > 0.65f)) {
        std::fprintf(stderr, "FAIL: Curved HUD followed head turn instead of staying world-locked (ndcX=%g)\n",
                     ndcTurned[0]);
        return false;
    }
    return true;
}


bool TestScreenEdgeVfxCameraAndOverheadConstantAngularSize() {
    constexpr float kUnitsPerMeter = 100.0f;
    // 1. Verify KatanaEyeCameras::BuildPreservingProjection keeps views[1]/views[7]
    //    authored 45 deg 16:9 projection intact (zero optical shift) so screen-edge
    //    VFX stay at the VR FOV edges instead of shrinking to the center.
    KatanaCameraBasis vfxCam = MakeNativeReverseDepthCamera(1.0f, 10000.0f, 45.0f, 16.0f / 9.0f);
    XMFLOAT4X4 origProj{};
    std::memcpy(&origProj, vfxCam.data() + 0xc0, sizeof(origProj));
    float origFov{};
    float origAspect{};
    std::memcpy(&origFov, vfxCam.data() + 0x148, sizeof(origFov));
    std::memcpy(&origAspect, vfxCam.data() + 0x14c, sizeof(origAspect));

    const XrPosef anchor{{0.0f, 0.0f, 0.0f, 1.0f}, {0.0f, 1.5f, 0.0f}};
    const XMVECTOR turnedQ = XMQuaternionRotationRollPitchYaw(10.0f * kDeg, -25.0f * kDeg, 5.0f * kDeg);
    XMFLOAT4 tq{};
    XMStoreFloat4(&tq, turnedQ);
    std::array<XrView, 2> wideEyes{};
    for (std::size_t eye = 0; eye < 2; ++eye) {
        wideEyes[eye].type = XR_TYPE_VIEW;
        wideEyes[eye].pose.orientation = {tq.x, tq.y, tq.z, tq.w};
        wideEyes[eye].pose.position = {eye == 0 ? -0.032f : 0.032f, 1.5f, 0.0f};
        wideEyes[eye].fov = {
            (eye == 0 ? -52.0f : -40.0f) * kDeg,
            (eye == 0 ? 40.0f : 52.0f) * kDeg,
            48.0f * kDeg,
            -48.0f * kDeg,
        };
    }

    // Symmetric mode keeps authored 45 deg 16:9 projection intact (zero optical shift).
    const auto builtSym = KatanaEyeCameras::BuildPreservingProjection(vfxCam, anchor, wideEyes, kUnitsPerMeter, true);
    if (!builtSym) {
        std::fprintf(stderr, "FAIL: BuildPreservingProjection(symmetric) failed for views[1] VFX camera\n");
        return false;
    }
    for (std::size_t eye = 0; eye < 2; ++eye) {
        KatanaCameraBasis symOut = vfxCam;
        if (!builtSym->Write(eye, symOut)) {
            std::fprintf(stderr, "FAIL: BuildPreservingProjection(symmetric)::Write failed for eye %zu\n", eye);
            return false;
        }
        XMFLOAT4X4 p{};
        std::memcpy(&p, symOut.data() + 0xc0, sizeof(p));
        float fov{};
        float aspect{};
        std::memcpy(&fov, symOut.data() + 0x148, sizeof(fov));
        std::memcpy(&aspect, symOut.data() + 0x14c, sizeof(aspect));
        if (!Near(p._11, origProj._11, 1.0e-5f) || !Near(p._22, origProj._22, 1.0e-5f) ||
            !Near(p._31, 0.0f, 1.0e-5f) || !Near(p._32, 0.0f, 1.0e-5f) ||
            !Near(fov, origFov, 1.0e-5f) || !Near(aspect, origAspect, 1.0e-5f)) {
            std::fprintf(stderr, "FAIL: BuildPreservingProjection(symmetric) altered authored projection on eye %zu\n", eye);
            return false;
        }
    }

    // Asymmetric mode (default) applies the crop-equivalent scale and optical-axis shift
    // so screen-edge VFX align with each eye's asymmetric optical center.
    const auto built = KatanaEyeCameras::BuildPreservingProjection(vfxCam, anchor, wideEyes, kUnitsPerMeter);
    if (!built) {
        std::fprintf(stderr, "FAIL: BuildPreservingProjection failed for views[1] VFX camera\n");
        return false;
    }
    std::array<KatanaCameraBasis, 2> outVfx{vfxCam, vfxCam};
    for (std::size_t eye = 0; eye < 2; ++eye) {
        if (!built->Write(eye, outVfx[eye])) {
            std::fprintf(stderr, "FAIL: BuildPreservingProjection::Write failed for eye %zu\n", eye);
            return false;
        }
        XMFLOAT4X4 p{};
        std::memcpy(&p, outVfx[eye].data() + 0xc0, sizeof(p));
        const XMFLOAT4X4 asymFull = MakeAsymmetricReverseDepthProj(wideEyes[eye].fov);
        if (!Near(p._31, asymFull._31, 1.0e-5f) || !Near(p._32, asymFull._32, 1.0e-5f) ||
            !(p._11 > origProj._11)) {
            std::fprintf(stderr, "FAIL: BuildPreservingProjection(asymmetric) optical alignment mismatch on eye %zu\n", eye);
            return false;
        }
    }
    // Left and right eye positions must differ by IPD (~6.4 Katana units at 100 units/m).
    std::array<float, 3> eyePosL{}, eyePosR{};
    std::memcpy(eyePosL.data(), outVfx[0].data() + 0x10, sizeof(eyePosL));
    std::memcpy(eyePosR.data(), outVfx[1].data() + 0x10, sizeof(eyePosR));
    const float ipdUnits = std::hypot(
        eyePosR[0] - eyePosL[0],
        std::hypot(eyePosR[1] - eyePosL[1], eyePosR[2] - eyePosL[2]));
    if (!Near(ipdUnits, 6.4f, 1.0e-2f)) {
        std::fprintf(stderr, "FAIL: BuildPreservingProjection IPD shift=%g units expected 6.4\n", ipdUnits);
        return false;
    }

    // 2. Verify #328 overhead billboard constant angular scale across BOTH battle (3m..35m)
    //    and Overworld Map (150m..1500m) distances, matching the head-aligned fallback plane
    //    with 0.00% size jump!
    const KatanaCameraBasis native = MakeNativeReverseDepthCamera(10.0f, 250000.0f, 60.0f, 16.0f / 9.0f);
    std::array<std::byte, 64> anchorViewBytes{};
    std::memcpy(anchorViewBytes.data(), native.data() + 0x80, 64);
    std::array<std::byte, 64> headToWorldBytes{};
    if (!DeriveKatanaHeadToWorld(anchorViewBytes, anchor, wideEyes, kUnitsPerMeter, headToWorldBytes)) {
        std::fprintf(stderr, "FAIL: DeriveKatanaHeadToWorld failed\n");
        return false;
    }
    XMFLOAT4X4 headF{};
    std::memcpy(&headF, headToWorldBytes.data(), sizeof(headF));
    // Standard 1920x1080 Mode 1 Ortho SSL VP.
    XMFLOAT4X4 vpOrthoF{};
    vpOrthoF._11 = 2.0f / 1920.0f;
    vpOrthoF._22 = 2.0f / 1080.0f;
    vpOrthoF._33 = 1.0f;
    vpOrthoF._44 = 1.0f;
    std::array<std::byte, 64> vpOrthoBytes{};
    std::memcpy(vpOrthoBytes.data(), &vpOrthoF, sizeof(vpOrthoF));

    // Measure angular height of the head-aligned fallback plane.
    constexpr float kFallbackDistM = 2.5f;
    constexpr float kFallbackH = 2.0f * kFallbackDistM * kKatanaOverheadTanHalfY;
    constexpr float kFallbackW = kFallbackH * kKatanaOverheadCanvasAspect;
    std::array<std::byte, 64> fallbackAffineBytes{};
    if (!BuildKatanaHeadAlignedPlaneTransform(vpOrthoBytes, headToWorldBytes, kUnitsPerMeter,
                                              kFallbackDistM, kFallbackW, kFallbackH,
                                              fallbackAffineBytes)) {
        std::fprintf(stderr, "FAIL: BuildKatanaHeadAlignedPlaneTransform failed\n");
        return false;
    }
    XMFLOAT4X4 fallbackAffine{};
    std::memcpy(&fallbackAffine, fallbackAffineBytes.data(), sizeof(fallbackAffine));
    const XMMATRIX fbMat = XMLoadFloat4x4(&fallbackAffine);
    const auto fbTop = XMVector4Transform(XMVectorSet(0.0f, 540.0f, 0.0f, 1.0f), fbMat);
    const auto fbBot = XMVector4Transform(XMVectorSet(0.0f, -540.0f, 0.0f, 1.0f), fbMat);
    const float fbWorldHeight = XMVectorGetX(XMVector3Length(XMVectorSubtract(fbTop, fbBot)));
    const float fbAngularFullHeight = fbWorldHeight / (kFallbackDistM * kUnitsPerMeter);
    if (!Near(fbAngularFullHeight, 2.0f * kKatanaOverheadTanHalfY, 1.0e-4f)) {
        std::fprintf(stderr, "FAIL: Fallback plane angular height %g != %g\n",
                     fbAngularFullHeight, 2.0f * kKatanaOverheadTanHalfY);
        return false;
    }

    // Check battle and Overworld Map distances: 3m, 10m, 35m, 150m, 450m, 1500m!
    constexpr std::array<float, 6> kDistancesMeters{3.0f, 10.0f, 35.0f, 150.0f, 450.0f, 1500.0f};
    const float fwdX = -headF._31;
    const float fwdY = -headF._32;
    const float fwdZ = -headF._33;
    for (const float distM : kDistancesMeters) {
        const float distUnits = distM * kUnitsPerMeter;
        const std::array<float, 3> worldPos{
            headF._41 + fwdX * distUnits,
            headF._42 + fwdY * distUnits,
            headF._43 + fwdZ * distUnits,
        };
        const float nudgeM = std::clamp(distM * 0.02f, 0.18f, 3.0f);
        std::array<std::byte, 64> bbBytes{};
        if (!BuildKatanaWorldBillboardTransform(vpOrthoBytes, 0.0f, 0.0f, worldPos,
                                                headToWorldBytes, kUnitsPerMeter, nudgeM, bbBytes)) {
            std::fprintf(stderr, "FAIL: BuildKatanaWorldBillboardTransform rejected distance %gm\n", distM);
            return false;
        }
        XMFLOAT4X4 bbF{};
        std::memcpy(&bbF, bbBytes.data(), sizeof(bbF));
        const XMMATRIX bbMat = XMLoadFloat4x4(&bbF);
        const auto bbTop = XMVector4Transform(XMVectorSet(0.0f, 540.0f, 0.0f, 1.0f), bbMat);
        const auto bbBot = XMVector4Transform(XMVectorSet(0.0f, -540.0f, 0.0f, 1.0f), bbMat);
        const float bbWorldHeight = XMVectorGetX(XMVector3Length(XMVectorSubtract(bbTop, bbBot)));
        const float actualDistUnits = (distM - nudgeM) * kUnitsPerMeter;
        const float bbAngularFullHeight = bbWorldHeight / actualDistUnits;
        if (!Near(bbAngularFullHeight, fbAngularFullHeight, 1.0e-4f)) {
            std::fprintf(stderr, "FAIL: Overhead billboard angular size jumped at %gm: %g vs fallback %g\n",
                         distM, bbAngularFullHeight, fbAngularFullHeight);
            return false;
        }
    }

    // 3. Verify LevelXrAnchorPose strips launch-time pitch & roll (including straight-down
    //    gaze fallback) so 3D world and straight-ahead curved HUD share one strictly upright
    //    horizon with zero downward tilt.
    {
        // Combined yaw=+35 deg, pitch=-25 deg (looking down), roll=+18 deg.
        // DirectXMath XMQuaternionMultiply(A, B) applies A then B; for OpenXR column-vector
        // composition R_y(yaw) * R_x(pitch) * R_z(roll), apply roll, then pitch, then yaw.
        const XMVECTOR yawQ = XMQuaternionRotationAxis(XMVectorSet(0.0f, 1.0f, 0.0f, 0.0f), 35.0f * kDeg);
        const XMVECTOR pitchQ = XMQuaternionRotationAxis(XMVectorSet(1.0f, 0.0f, 0.0f, 0.0f), -25.0f * kDeg);
        const XMVECTOR rollQ = XMQuaternionRotationAxis(XMVectorSet(0.0f, 0.0f, 1.0f, 0.0f), 18.0f * kDeg);
        const XMVECTOR combinedQ = XMQuaternionNormalize(XMQuaternionMultiply(rollQ, XMQuaternionMultiply(pitchQ, yawQ)));
        XMFLOAT4 cq{};
        XMStoreFloat4(&cq, combinedQ);
        const XrPosef tiltedLaunch{{cq.x, cq.y, cq.z, cq.w}, {0.2f, 1.6f, -0.3f}};
        const XrPosef leveled = LevelXrAnchorPose(tiltedLaunch);
        const float expectedHalfYaw = 0.5f * 35.0f * kDeg;
        if (!Near(leveled.orientation.x, 0.0f, 1.0e-5f) ||
            !Near(leveled.orientation.z, 0.0f, 1.0e-5f) ||
            !Near(leveled.orientation.y, std::sin(expectedHalfYaw), 1.0e-4f) ||
            !Near(leveled.orientation.w, std::cos(expectedHalfYaw), 1.0e-4f) ||
            !Near(leveled.position.x, 0.2f, 1.0e-5f) ||
            !Near(leveled.position.y, 1.6f, 1.0e-5f) ||
            !Near(leveled.position.z, -0.3f, 1.0e-5f)) {
            std::fprintf(stderr, "FAIL: LevelXrAnchorPose did not strip pitch/roll cleanly: q=(%g,%g,%g,%g)\n",
                         leveled.orientation.x, leveled.orientation.y, leveled.orientation.z, leveled.orientation.w);
            return false;
        }
        // Extreme straight-down pitch (-90 deg) with +40 deg yaw must still recover exact +40 deg yaw!
        const XMVECTOR downYawQ = XMQuaternionRotationAxis(XMVectorSet(0.0f, 1.0f, 0.0f, 0.0f), 40.0f * kDeg);
        const XMVECTOR downPitchQ = XMQuaternionRotationAxis(XMVectorSet(1.0f, 0.0f, 0.0f, 0.0f), -90.0f * kDeg);
        const XMVECTOR straightDownQ = XMQuaternionNormalize(XMQuaternionMultiply(downPitchQ, downYawQ));
        XMFLOAT4 sdq{};
        XMStoreFloat4(&sdq, straightDownQ);
        const XrPosef downLeveled = LevelXrAnchorPose({{sdq.x, sdq.y, sdq.z, sdq.w}, {0.0f, 1.5f, 0.0f}});
        const float expectedDownHalfYaw = 0.5f * 40.0f * kDeg;
        if (!Near(downLeveled.orientation.x, 0.0f, 1.0e-5f) ||
            !Near(downLeveled.orientation.z, 0.0f, 1.0e-5f) ||
            !Near(std::fabs(downLeveled.orientation.y), std::fabs(std::sin(expectedDownHalfYaw)), 1.0e-4f) ||
            !Near(std::fabs(downLeveled.orientation.w), std::fabs(std::cos(expectedDownHalfYaw)), 1.0e-4f)) {
            std::fprintf(stderr, "FAIL: LevelXrAnchorPose straight-down fallback failed: q=(%g,%g,%g,%g)\n",
                         downLeveled.orientation.x, downLeveled.orientation.y,
                         downLeveled.orientation.z, downLeveled.orientation.w);
            return false;
        }
        // With leveled anchor and a level eye matching yaw, ApplyKatanaEye reproduces exact nativeView
        // AND the curved HUD center column is strictly vertical (zero downward tilt: top.xz == bot.xz).
        XrView levelEye{XR_TYPE_VIEW};
        levelEye.pose = leveled;
        levelEye.fov = {-45.0f * kDeg, 45.0f * kDeg, 45.0f * kDeg, -45.0f * kDeg};
        auto worldCam = native;
        if (!ApplyKatanaEye(worldCam, leveled, levelEye, kUnitsPerMeter)) {
            std::fprintf(stderr, "FAIL: ApplyKatanaEye failed with leveled anchor\n");
            return false;
        }
        XMFLOAT4X4 nativeV{}, leveledV{};
        std::memcpy(&nativeV, native.data() + 0x80, sizeof(nativeV));
        std::memcpy(&leveledV, worldCam.data() + 0x80, sizeof(leveledV));
        if (!Near(leveledV._22, nativeV._22, 1.0e-4f) || !Near(leveledV._23, nativeV._23, 1.0e-4f)) {
            std::fprintf(stderr, "FAIL: Leveled anchor introduced pitch into 3D world view\n");
            return false;
        }
        CurvedHudConstants hudC{};
        const std::array<XrView, 2> levelPair{levelEye, levelEye};
        std::array<float, 3> wTop{}, ndcTop{}, wBot{}, ndcBot{}, wMid{}, ndcMid{};
        if (!BuildCurvedHudConstants(leveled, levelPair, 0u, CurvedHudParams{}, true, true, hudC) ||
            !EvaluateCurvedHudPoint(hudC, 0.5f, 0.0f, wTop, ndcTop) ||
            !EvaluateCurvedHudPoint(hudC, 0.5f, 0.5f, wMid, ndcMid) ||
            !EvaluateCurvedHudPoint(hudC, 0.5f, 1.0f, wBot, ndcBot) ||
            !Near(wTop[0], wBot[0], 1.0e-4f) || !Near(wTop[2], wBot[2], 1.0e-4f) ||
            !Near(wMid[1], leveled.position.y, 1.0e-4f) || !Near(ndcMid[1], 0.0f, 1.0e-4f)) {
            std::fprintf(stderr, "FAIL: Curved HUD straight-ahead center column tilted or off eye-level\n");
            return false;
        }
    }
    return true;
}


bool TestLockOnAndLtWorldSpaceUi() {
    // 1. ClampKatanaUiSortZ matches Katana's exact SSL orthographic sort-Z bounds
    //    ([-999.9990234375f, +1000.0f]) and rejects non-finite inputs.
    if (ClampKatanaUiSortZ(NAN).has_value() ||
        ClampKatanaUiSortZ(std::numeric_limits<float>::infinity()).has_value() ||
        ClampKatanaUiSortZ(-std::numeric_limits<float>::infinity()).has_value()) {
        std::fprintf(stderr, "FAIL: ClampKatanaUiSortZ accepted non-finite input\n");
        return false;
    }
    const auto under = ClampKatanaUiSortZ(-1005.0f);
    const auto exactMin = ClampKatanaUiSortZ(kKatanaUiMinSortZ);
    const auto midNeg = ClampKatanaUiSortZ(-950.25f);
    const auto zeroZ = ClampKatanaUiSortZ(0.0f);
    const auto nearPos = ClampKatanaUiSortZ(333.5f);
    const auto over = ClampKatanaUiSortZ(1500.0f);
    if (!under || *under != kKatanaUiMinSortZ ||
        !exactMin || *exactMin != kKatanaUiMinSortZ ||
        !midNeg || *midNeg != -950.25f ||
        !zeroZ || *zeroZ != 0.0f ||
        !nearPos || *nearPos != 333.5f ||
        !over || *over != kKatanaUiMaxSortZ) {
        std::fprintf(stderr, "FAIL: ClampKatanaUiSortZ range/clamping mismatch\n");
        return false;
    }

    // 2. Verify painter's sortZ ordering and 3D stereo placement across the three
    //    rerouted #328 paths: close lock-on cursor (3m), LT officer nameplate (45m),
    //    and distant LT battle-zone in_all_senkyo (180m).
    constexpr KatanaUiDepthMap depthMap{2000.0f, -1000.0f, 10.0f / 249990.0f, -1.0f, 2500000.0f / 249990.0f};
    const auto encodeSortZ = [&](float depthUnits) {
        return *ClampKatanaUiSortZ(depthMap.bias + depthMap.scale * (depthMap.p43 / depthUnits - depthMap.p33));
    };
    const float zLockOn = encodeSortZ(300.0f);
    const float zOfficer = encodeSortZ(4500.0f);
    const float zZone = encodeSortZ(18000.0f);
    if (!(zZone < zOfficer && zOfficer < zLockOn && zZone > kKatanaUiMinSortZ)) {
        std::fprintf(stderr, "FAIL: #328 sortZ depth order broken: zone=%g officer=%g lockon=%g\n",
                     zZone, zOfficer, zLockOn);
        return false;
    }

    constexpr float kUnitsPerMeter = 100.0f;
    const auto bytes = [](const XMFLOAT4X4& m) { return std::as_bytes(std::span<const XMFLOAT4X4, 1>{&m, 1}); };
    std::array<XrView, 2> eyes{};
    const XrPosef anchor{{0.0f, 0.0f, 0.0f, 1.0f}, {0.0f, 1.5f, 0.0f}};
    const XMVECTOR headQ = XMQuaternionNormalize(XMQuaternionRotationRollPitchYaw(-0.12f, 0.35f, 0.25f));
    XMFLOAT4 qf{};
    XMStoreFloat4(&qf, headQ);
    for (std::size_t e = 0; e < 2; ++e) {
        eyes[e].type = XR_TYPE_VIEW;
        eyes[e].pose.orientation = {qf.x, qf.y, qf.z, qf.w};
        eyes[e].pose.position = {e ? 0.032f : -0.032f, 1.5f, 0.0f};
        eyes[e].fov = {e ? -0.78f : -0.92f, e ? 0.92f : 0.78f, 0.88f, -0.90f};
    }

    KatanaCameraBasis nativeCam = MakeNativeReverseDepthCamera(10.0f, 250000.0f, 60.0f, 16.0f / 9.0f);
    KatanaCameraBasis leftCam = nativeCam;
    KatanaCameraBasis rightCam = nativeCam;
    if (!ApplyKatanaEye(leftCam, anchor, eyes[0], kUnitsPerMeter) ||
        !ApplyKatanaEye(rightCam, anchor, eyes[1], kUnitsPerMeter)) {
        std::fprintf(stderr, "FAIL: ApplyKatanaEye failed in TestLockOnAndLtWorldSpaceUi\n");
        return false;
    }
    std::array<std::byte, 64> anchorView{};
    std::array<std::byte, 64> headToWorld{};
    const std::span<const std::byte, 64> leftViewSpan{leftCam.data() + 0x80, 64};
    float tanX{}, tanY{};
    if (!DeriveKatanaAnchorView(leftViewSpan, anchor, eyes[0].pose, kUnitsPerMeter, anchorView) ||
        !DeriveKatanaHeadToWorld(anchorView, anchor, eyes, kUnitsPerMeter, headToWorld) ||
        !KatanaOverheadHeadTangents(eyes, 1.0f, kKatanaOverheadCanvasAspect, tanX, tanY)) {
        std::fprintf(stderr, "FAIL: head/tangent derivation failed in TestLockOnAndLtWorldSpaceUi\n");
        return false;
    }
    XMFLOAT4X4 headMat{};
    std::memcpy(&headMat, headToWorld.data(), sizeof(headMat));
    const XMVECTOR headPos = XMVectorSet(headMat._41, headMat._42, headMat._43, 1.0f);
    const XMVECTOR headRight = XMVectorSet(headMat._11, headMat._12, headMat._13, 0.0f);
    const XMVECTOR headUp = XMVectorSet(headMat._21, headMat._22, headMat._23, 0.0f);
    const XMVECTOR headFwd = XMVectorSet(-headMat._31, -headMat._32, -headMat._33, 0.0f);

    std::array<std::byte, 64> vpLeft{};
    std::array<std::byte, 64> vpRight{};
    if (!BuildKatanaOverheadViewProjection(leftCam, eyes[0].fov, vpLeft) ||
        !BuildKatanaOverheadViewProjection(rightCam, eyes[1].fov, vpRight)) {
        std::fprintf(stderr, "FAIL: BuildKatanaOverheadViewProjection failed\n");
        return false;
    }

    XMFLOAT4X4 sslVp{};
    sslVp._44 = 1.0f;
    sslVp._11 = 1.0f / 960.0f;
    sslVp._22 = 1.0f / 540.0f;
    sslVp._33 = 1.0f;

    struct Case {
        const char* label;
        float forwardUnits;
        float rightUnits;
        float upUnits;
        float sortZ;
    };
    const std::array<Case, 3> cases{{
        {"lockon_cursor_3m", 300.0f, 35.0f, -15.0f, zLockOn},
        {"lt_officer_45m", 4500.0f, -800.0f, 220.0f, zOfficer},
        {"lt_zone_senkyo_180m", 18000.0f, 3200.0f, 600.0f, zZone},
    }};
    float refAngularSize = 0.0f;
    for (const auto& c : cases) {
        const XMVECTOR worldV = XMVectorAdd(
            headPos,
            XMVectorAdd(XMVectorScale(headFwd, c.forwardUnits),
                        XMVectorAdd(XMVectorScale(headRight, c.rightUnits), XMVectorScale(headUp, c.upUnits))));
        XMFLOAT3 wp{};
        XMStoreFloat3(&wp, worldV);
        const std::array<float, 3> worldPos{wp.x, wp.y, wp.z};
        const std::array<float, 3> rootCanvas{160.0f, -90.0f, c.sortZ};
        const KatanaOverheadAnchor group{
            rootCanvas[0] / 960.0f, rootCanvas[1] / 540.0f, c.forwardUnits,
            c.sortZ, worldPos, true, true, rootCanvas,
        };
        XMFLOAT4X4 elem{};
        XMStoreFloat4x4(&elem, XMMatrixIdentity());
        elem._11 = 48.0f;
        elem._22 = 48.0f;
        elem._41 = rootCanvas[0];
        elem._42 = rootCanvas[1];
        elem._43 = c.sortZ;
        XMFLOAT4X4 outMat{};
        if (!BuildKatanaOverheadRayElement(bytes(elem), bytes(sslVp), headToWorld, tanX, tanY,
                                           c.forwardUnits,
                                           std::as_writable_bytes(std::span<XMFLOAT4X4, 1>{&outMat, 1}),
                                           &group, &rootCanvas)) {
            std::fprintf(stderr, "FAIL: BuildKatanaOverheadRayElement failed for %s\n", c.label);
            return false;
        }
        const std::array<float, 3> placed{outMat._41, outMat._42, outMat._43};
        // Must project identically to the 3D world anchor in both left and right VR eyes.
        float wlX{}, wlY{}, wrX{}, wrY{}, ulX{}, ulY{}, urX{}, urY{};
        if (!ProjectKatanaWorldToNdc(worldPos, vpLeft, wlX, wlY) ||
            !ProjectKatanaWorldToNdc(worldPos, vpRight, wrX, wrY) ||
            !ProjectKatanaWorldToNdc(placed, vpLeft, ulX, ulY) ||
            !ProjectKatanaWorldToNdc(placed, vpRight, urX, urY) ||
            !Near(ulX, wlX, 1.0e-3f) || !Near(ulY, wlY, 1.0e-3f) ||
            !Near(urX, wrX, 1.0e-3f) || !Near(urY, wrY, 1.0e-3f)) {
            std::fprintf(stderr, "FAIL: %s did not converge on 3D target in both eyes\n", c.label);
            return false;
        }
        // Must remain upright (world right axis has zero Y component) and square (sx == sy)
        // with constant visual angular size (world size / radial distance) across 3m, 45m, and 180m.
        const float sx = std::hypot(outMat._11, std::hypot(outMat._12, outMat._13));
        const float sy = std::hypot(outMat._21, std::hypot(outMat._22, outMat._23));
        const float radialUnits = std::hypot(c.forwardUnits, std::hypot(c.rightUnits, c.upUnits));
        const float angular = sy / radialUnits;
        if (!Near(sx, sy, 1.0e-2f) || !Near(outMat._12, 0.0f, 1.0e-3f)) {
            std::fprintf(stderr, "FAIL: %s aspect/upright check failed (sx=%g sy=%g rightY=%g)\n",
                         c.label, sx, sy, outMat._12);
            return false;
        }
        if (refAngularSize == 0.0f) {
            refAngularSize = angular;
        } else if (!Near(angular, refAngularSize, 1.0e-4f)) {
            std::fprintf(stderr, "FAIL: %s angular size drifted (%g vs %g)\n",
                         c.label, angular, refAngularSize);
            return false;
        }
    }
    return true;
}

bool TestMoraleHudAlignedView1Camera() {
    // 1) Effect ID & grace-window classifiers.
    if (!IsKatanaMoraleHudEffectId(0x280u) || !IsKatanaMoraleHudEffectId(0x281u) ||
        IsKatanaMoraleHudEffectId(0u) || IsKatanaMoraleHudEffectId(0x27fu) || IsKatanaMoraleHudEffectId(0x282u)) {
        std::fprintf(stderr, "FAIL: IsKatanaMoraleHudEffectId classification mismatch\n");
        return false;
    }
    if (IsKatanaMoraleHudEffectActive(1000u, 0u) ||
        !IsKatanaMoraleHudEffectActive(1000u, 1000u) ||
        !IsKatanaMoraleHudEffectActive(1150u, 1000u) ||
        IsKatanaMoraleHudEffectActive(1151u, 1000u) ||
        IsKatanaMoraleHudEffectActive(999u, 1000u)) {
        std::fprintf(stderr, "FAIL: IsKatanaMoraleHudEffectActive boundary mismatch\n");
        return false;
    }

    constexpr float kUnitsPerMeter = 100.0f;
    // View 1 native camera: fovY = 56.1 deg (0x3F7AA83E = 0.9791297 rad), with runtime
    // aspect distorted by 3072/3264 (0.941176) just as 0x14042B150 writes in VR.
    constexpr float kView1FovYDeg = 0.9791297f / kDeg;
    constexpr float kDistortedVrAspect = 3072.0f / 3264.0f;
    const auto nativeView1 = MakeNativeReverseDepthCamera(8.0f, 100000.0f, kView1FovYDeg, kDistortedVrAspect);
    XMFLOAT4X4 nativeViewMatF{};
    std::memcpy(&nativeViewMatF, nativeView1.data() + 0x80, sizeof(nativeViewMatF));
    const XMMATRIX nativeCamToWorld = XMMatrixInverse(nullptr, XMLoadFloat4x4(&nativeViewMatF));

    const KatanaHudEffectsLayout layout{};
    const CurvedHudParams hudParams{
        layout.distanceMeters, layout.arcWidthMeters, layout.heightMeters, layout.cylinderRadiusMeters,
    };
    const float authoredTanHalfY = std::tan(0.5f * 0.9791297f);
    const float authoredTanHalfX = authoredTanHalfY * layout.authoredAspect;
    const float refNdcX = 2.0f * layout.refU - 1.0f;
    const float refNdcY = 1.0f - 2.0f * layout.refV;

    // Pitched & rolled gameplay anchor to verify yaw-only leveling matches LevelXrAnchorPose.
    const auto anchorQ = XMQuaternionNormalize(XMQuaternionRotationRollPitchYaw(-18.0f * kDeg, 25.0f * kDeg, 9.0f * kDeg));
    XMFLOAT4 aq{};
    XMStoreFloat4(&aq, anchorQ);
    const XrPosef anchor{{aq.x, aq.y, aq.z, aq.w}, {0.15f, 1.55f, -0.35f}};

    struct HeadPoseCase {
        const char* label;
        float pitchDeg;
        float yawDeg;
        float rollDeg;
    };
    const std::array<HeadPoseCase, 3> headCases{{
        {"straight_ahead", 0.0f, 25.0f, 0.0f},
        {"turned_right_to_hud", 0.0f, -8.0f, 0.0f},
        {"looking_down_right_with_roll", -25.0f, -8.0f, 11.0f},
    }};
    constexpr std::array<float, 3> kAssetDepths{15.0f, 250.0f, 12000.0f};

    for (const auto& hc : headCases) {
        const auto headQ = XMQuaternionNormalize(
            XMQuaternionRotationRollPitchYaw(hc.pitchDeg * kDeg, hc.yawDeg * kDeg, hc.rollDeg * kDeg));
        XMFLOAT4 hq{};
        XMStoreFloat4(&hq, headQ);
        const XrQuaternionf headOri{hq.x, hq.y, hq.z, hq.w};
        const auto eyeRightVec = XMVector3Rotate(XMVectorSet(0.032f, 0.0f, 0.0f, 0.0f), headQ);
        XMFLOAT3 er{};
        XMStoreFloat3(&er, eyeRightVec);
        const XrVector3f headPos{0.40f, 1.62f, -0.10f};
        const std::array<XrView, 2> eyes{{
            {XR_TYPE_VIEW, nullptr, {headOri, {headPos.x - er.x, headPos.y - er.y, headPos.z - er.z}},
             {-50.0f * kDeg, 42.0f * kDeg, 46.0f * kDeg, -48.0f * kDeg}},
            {XR_TYPE_VIEW, nullptr, {headOri, {headPos.x + er.x, headPos.y + er.y, headPos.z + er.z}},
             {-42.0f * kDeg, 50.0f * kDeg, 46.0f * kDeg, -48.0f * kDeg}},
        }};

        const auto hudCams = KatanaEyeCameras::BuildHudAligned(nativeView1, anchor, eyes, kUnitsPerMeter, layout);
        if (!hudCams) {
            std::fprintf(stderr, "FAIL: KatanaEyeCameras::BuildHudAligned failed for %s\n", hc.label);
            return false;
        }

        std::array<float, 2> eyeXrNdcX{};
        std::array<float, 2> eyeHudNdcX{};
        for (std::uint32_t eyeIdx = 0; eyeIdx < 2; ++eyeIdx) {
            auto eyeCam = nativeView1;
            const float nonZeroRoll = 0.25f;
            std::array<std::byte, 0x162> fullEyeCam{};
            std::memcpy(fullEyeCam.data(), nativeView1.data(), nativeView1.size());
            std::memcpy(fullEyeCam.data() + 0x150, &nonZeroRoll, sizeof(nonZeroRoll));
            if (!hudCams->Write(eyeIdx, fullEyeCam)) {
                std::fprintf(stderr, "FAIL: BuildHudAligned Write failed for %s eye %u\n", hc.label, eyeIdx);
                return false;
            }
            std::memcpy(eyeCam.data(), fullEyeCam.data(), eyeCam.size());

            // Check cleared roll and exact asymmetric OpenXR projection.
            float writtenRoll = 1.0f;
            std::memcpy(&writtenRoll, fullEyeCam.data() + 0x150, sizeof(writtenRoll));
            XMFLOAT4X4 eyeProj{};
            std::memcpy(&eyeProj, eyeCam.data() + 0xc0, sizeof(eyeProj));
            const XMFLOAT4X4 expectedProj = MakeAsymmetricReverseDepthProj(eyes[eyeIdx].fov);
            if (!Near(writtenRoll, 0.0f, 1.0e-6f) ||
                !Near(eyeProj._11, expectedProj._11, 1.0e-5f) ||
                !Near(eyeProj._22, expectedProj._22, 1.0e-5f) ||
                !Near(eyeProj._31, expectedProj._31, 1.0e-5f) ||
                !Near(eyeProj._32, expectedProj._32, 1.0e-5f)) {
                std::fprintf(stderr, "FAIL: BuildHudAligned roll/proj mismatch for %s eye %u\n", hc.label, eyeIdx);
                return false;
            }

            // Compute ground-truth curved HUD OpenXR NDC for (refU, refV).
            CurvedHudConstants hudConst{};
            std::array<float, 3> hudWorld{};
            std::array<float, 3> hudNdc{};
            if (!BuildCurvedHudConstants(anchor, eyes, eyeIdx, hudParams, true, true, hudConst) ||
                !EvaluateCurvedHudPoint(hudConst, layout.refU, layout.refV, hudWorld, hudNdc)) {
                std::fprintf(stderr, "FAIL: CurvedHud reference evaluation failed for %s eye %u\n", hc.label, eyeIdx);
                return false;
            }
            const std::span<const std::byte, 64> eyeVp{eyeCam.data() + 0x100, 64};

            // Verify exact 1:1 convergence (zero UV crop) across all authored .g1e particle depths.
            for (const float zAsset : kAssetDepths) {
                const XMVECTOR pCam = XMVectorSet(refNdcX * authoredTanHalfX * zAsset,
                                                  refNdcY * authoredTanHalfY * zAsset,
                                                  -zAsset, 1.0f);
                const XMVECTOR pWorld = XMVector4Transform(pCam, nativeCamToWorld);
                XMFLOAT3 pw{};
                XMStoreFloat3(&pw, pWorld);
                float xrNdcX{}, xrNdcY{};
                if (!ProjectKatanaWorldToNdc({pw.x, pw.y, pw.z}, eyeVp, xrNdcX, xrNdcY)) {
                    std::fprintf(stderr, "FAIL: particle projection failed for %s eye %u z=%g\n",
                                 hc.label, eyeIdx, zAsset);
                    return false;
                }
                if (!Near(xrNdcX, hudNdc[0], 1.0e-3f) || !Near(xrNdcY, hudNdc[1], 1.0e-3f)) {
                    std::fprintf(stderr,
                                 "FAIL: %s eye %u z=%g VFX NDC (%g,%g) != CurvedHUD NDC (%g,%g)\n",
                                 hc.label, eyeIdx, zAsset, xrNdcX, xrNdcY, hudNdc[0], hudNdc[1]);
                    return false;
                }
                eyeXrNdcX[eyeIdx] = xrNdcX;
                eyeHudNdcX[eyeIdx] = hudNdc[0];
            }
        }
        // Verify stereo convergence disparity matches the 2.0m curved HUD cylinder.
        const float vfxDisparity = eyeXrNdcX[0] - eyeXrNdcX[1];
        const float hudDisparity = eyeHudNdcX[0] - eyeHudNdcX[1];
        if (!Near(vfxDisparity, hudDisparity, 1.0e-3f)) {
            std::fprintf(stderr, "FAIL: %s binocular disparity mismatch (%g vs HUD %g)\n",
                         hc.label, vfxDisparity, hudDisparity);
            return false;
        }
    }

    // Reject invalid inputs cleanly.
    const XrPosef badAnchor{{0.0f, 0.0f, 0.0f, 0.0f}, {0.0f, 0.0f, 0.0f}};
    std::array<XrView, 2> validEyes{};
    for (auto& e : validEyes) {
        e.type = XR_TYPE_VIEW;
        e.pose.orientation = {0.0f, 0.0f, 0.0f, 1.0f};
        e.fov = {-0.8f, 0.8f, 0.8f, -0.8f};
    }
    if (KatanaEyeCameras::BuildHudAligned(nativeView1, badAnchor, validEyes, kUnitsPerMeter, layout).has_value()) {
        std::fprintf(stderr, "FAIL: BuildHudAligned accepted zero anchor quaternion\n");
        return false;
    }
    KatanaHudEffectsLayout badLayout = layout;
    badLayout.refU = 1.5f;
    if (KatanaEyeCameras::BuildHudAligned(nativeView1, anchor, validEyes, kUnitsPerMeter, badLayout).has_value()) {
        std::fprintf(stderr, "FAIL: BuildHudAligned accepted out-of-range refU\n");
        return false;
    }

    // 2) Verify SelectKatanaView1HudEffectsLayout and centered (0.5, 0.5) full-edge
    //    View 1 HUD alignment (frost 0x1B77, dizzy/status borders, speed lines).
    const auto soloMorale = SelectKatanaView1HudEffectsLayout(true, false);
    const auto edgeOnly = SelectKatanaView1HudEffectsLayout(false, true);
    const auto mixedMoraleEdge = SelectKatanaView1HudEffectsLayout(true, true);
    const auto idleLayout = SelectKatanaView1HudEffectsLayout(false, false);
    if (!Near(soloMorale.refU, 0.85f) || !Near(soloMorale.refV, 0.85f) ||
        !Near(edgeOnly.refU, 0.5f) || !Near(edgeOnly.refV, 0.5f) ||
        !Near(mixedMoraleEdge.refU, 0.5f) || !Near(mixedMoraleEdge.refV, 0.5f) ||
        !Near(idleLayout.refU, 0.5f) || !Near(idleLayout.refV, 0.5f)) {
        std::fprintf(stderr, "FAIL: SelectKatanaView1HudEffectsLayout returned unexpected anchor\n");
        return false;
    }

    for (const auto& hc : headCases) {
        const auto headQ = XMQuaternionNormalize(
            XMQuaternionRotationRollPitchYaw(hc.pitchDeg * kDeg, hc.yawDeg * kDeg, hc.rollDeg * kDeg));
        XMFLOAT4 hq{};
        XMStoreFloat4(&hq, headQ);
        const XrQuaternionf headOri{hq.x, hq.y, hq.z, hq.w};
        const auto eyeRightVec = XMVector3Rotate(XMVectorSet(0.032f, 0.0f, 0.0f, 0.0f), headQ);
        XMFLOAT3 er{};
        XMStoreFloat3(&er, eyeRightVec);
        const XrVector3f headPos{0.40f, 1.62f, -0.10f};
        const std::array<XrView, 2> eyes{{
            {XR_TYPE_VIEW, nullptr, {headOri, {headPos.x - er.x, headPos.y - er.y, headPos.z - er.z}},
             {-50.0f * kDeg, 42.0f * kDeg, 46.0f * kDeg, -48.0f * kDeg}},
            {XR_TYPE_VIEW, nullptr, {headOri, {headPos.x + er.x, headPos.y + er.y, headPos.z + er.z}},
             {-42.0f * kDeg, 50.0f * kDeg, 46.0f * kDeg, -48.0f * kDeg}},
        }};
        const auto centeredCams = KatanaEyeCameras::BuildHudAligned(
            nativeView1, anchor, eyes, kUnitsPerMeter, edgeOnly);
        if (!centeredCams) {
            std::fprintf(stderr, "FAIL: centered BuildHudAligned failed for %s\n", hc.label);
            return false;
        }
        std::array<float, 2> centerXrNdcX{};
        std::array<float, 2> centerHudNdcX{};
        for (std::uint32_t eyeIdx = 0; eyeIdx < 2; ++eyeIdx) {
            auto eyeCam = nativeView1;
            if (!centeredCams->Write(eyeIdx, eyeCam)) {
                return false;
            }
            CurvedHudConstants hudConst{};
            std::array<float, 3> hudWorld{};
            std::array<float, 3> hudNdc{};
            if (!BuildCurvedHudConstants(anchor, eyes, eyeIdx, hudParams, true, true, hudConst) ||
                !EvaluateCurvedHudPoint(hudConst, 0.5f, 0.5f, hudWorld, hudNdc)) {
                return false;
            }
            const std::span<const std::byte, 64> eyeVp{eyeCam.data() + 0x100, 64};
            for (const float zAsset : kAssetDepths) {
                const XMVECTOR pWorld = XMVector4Transform(XMVectorSet(0.0f, 0.0f, -zAsset, 1.0f),
                                                           nativeCamToWorld);
                XMFLOAT3 pw{};
                XMStoreFloat3(&pw, pWorld);
                float xrNdcX{}, xrNdcY{};
                if (!ProjectKatanaWorldToNdc({pw.x, pw.y, pw.z}, eyeVp, xrNdcX, xrNdcY) ||
                    !Near(xrNdcX, hudNdc[0], 1.0e-3f) || !Near(xrNdcY, hudNdc[1], 1.0e-3f)) {
                    std::fprintf(stderr,
                                 "FAIL: centered View1 %s eye %u z=%g NDC (%g,%g) != HUD center (%g,%g)\n",
                                 hc.label, eyeIdx, zAsset, xrNdcX, xrNdcY, hudNdc[0], hudNdc[1]);
                    return false;
                }
                centerXrNdcX[eyeIdx] = xrNdcX;
                centerHudNdcX[eyeIdx] = hudNdc[0];
            }
        }
        if (!Near(centerXrNdcX[0] - centerXrNdcX[1], centerHudNdcX[0] - centerHudNdcX[1], 1.0e-3f)) {
            std::fprintf(stderr, "FAIL: centered View1 %s stereo disparity mismatch vs HUD\n", hc.label);
            return false;
        }
    }
    return true;
}

bool TestFlat2dAspectNormalization() {
    // 1) Portrait XR render target (3072x3264 -> 0.9412) normalized to 16:9 for
    //    2D flat-screen presentation produces exact 1:1 square pixels when blitted
    //    fullscreen onto a 3840x2160 (16:9) desktop backbuffer / OpenXR 2D quad.
    constexpr float kXrAspect = 3072.0f / 3264.0f;
    constexpr float kTargetAspect = 16.0f / 9.0f;
    const auto basePortrait = MakeNativeReverseDepthCamera(10.0f, 250000.0f, 55.0f, kXrAspect);
    std::array<std::byte, 0x162> cam{};
    std::memcpy(cam.data(), basePortrait.data(), basePortrait.size());
    constexpr float kCutsceneRoll = 0.17f;
    std::memcpy(cam.data() + 0x150, &kCutsceneRoll, sizeof(kCutsceneRoll));
    cam[0x160] = std::byte{1};
    cam[0x161] = std::byte{1};

    if (!NormalizeKatanaFlat2dAspect(cam, kTargetAspect, kXrAspect)) {
        std::fprintf(stderr, "FAIL: NormalizeKatanaFlat2dAspect rejected portrait XR camera\n");
        return false;
    }
    XMFLOAT4X4 origProj{}, newProj{}, newVp{};
    std::memcpy(&origProj, basePortrait.data() + 0xc0, sizeof(origProj));
    std::memcpy(&newProj, cam.data() + 0xc0, sizeof(newProj));
    std::memcpy(&newVp, cam.data() + 0x100, sizeof(newVp));
    float newAspect{};
    float keptRoll{};
    std::memcpy(&newAspect, cam.data() + 0x14c, sizeof(newAspect));
    std::memcpy(&keptRoll, cam.data() + 0x150, sizeof(keptRoll));
    if (!Near(newProj._22, origProj._22, 1.0e-5f) ||
        !Near(newProj._11, origProj._22 / kTargetAspect, 1.0e-5f) ||
        !Near(newAspect, kTargetAspect, 1.0e-5f) ||
        !Near(keptRoll, kCutsceneRoll, 1.0e-6f) ||
        cam[0x160] != std::byte{0} || cam[0x161] != std::byte{0}) {
        std::fprintf(stderr, "FAIL: NormalizeKatanaFlat2dAspect matrix/aspect/flag mismatch\n");
        return false;
    }
    // Project a 1:1 world square (200x200 units at z=-1000) and verify 1:1 pixels on 3840x2160.
    const std::span<const std::byte, 64> vpSpan{cam.data() + 0x100, 64};
    float nx0{}, ny0{}, nx1{}, ny1{};
    if (!ProjectKatanaWorldToNdc({0.0f, 0.0f, -1000.0f}, vpSpan, nx0, ny0) ||
        !ProjectKatanaWorldToNdc({100.0f, 100.0f, -1000.0f}, vpSpan, nx1, ny1)) {
        std::fprintf(stderr, "FAIL: NormalizeKatanaFlat2dAspect projection failed\n");
        return false;
    }
    const float pxW = (nx1 - nx0) * (3840.0f * 0.5f);
    const float pxH = (ny1 - ny0) * (2160.0f * 0.5f);
    if (!Near(pxW, pxH, 1.0e-2f)) {
        std::fprintf(stderr, "FAIL: Normalized 2D flat-screen square stretched (%g vs %g px)\n", pxW, pxH);
        return false;
    }

    // 2) Second call is a clean no-op (already 16:9).
    if (NormalizeKatanaFlat2dAspect(cam, kTargetAspect, kXrAspect) ||
        NormalizeKatanaFlat2dAspect(cam, kTargetAspect, 0.0f)) {
        std::fprintf(stderr, "FAIL: NormalizeKatanaFlat2dAspect modified an already-16:9 camera\n");
        return false;
    }

    // 3) Rejects unrelated 1:1 square sub-RT camera when expectedSourceAspect is portrait XR,
    //    and rejects asymmetric VR eye projections.
    auto squareSubRt = MakeNativeReverseDepthCamera(10.0f, 10000.0f, 60.0f, 1.0f);
    if (NormalizeKatanaFlat2dAspect(squareSubRt, kTargetAspect, kXrAspect)) {
        std::fprintf(stderr, "FAIL: NormalizeKatanaFlat2dAspect modified unrelated 1:1 sub-RT camera\n");
        return false;
    }
    auto asymEye = basePortrait;
    XMFLOAT4X4 asymProj{};
    std::memcpy(&asymProj, asymEye.data() + 0xc0, sizeof(asymProj));
    asymProj._31 = 0.14f;
    std::memcpy(asymEye.data() + 0xc0, &asymProj, sizeof(asymProj));
    if (NormalizeKatanaFlat2dAspect(asymEye, kTargetAspect, kXrAspect)) {
        std::fprintf(stderr, "FAIL: NormalizeKatanaFlat2dAspect modified asymmetric VR camera\n");
        return false;
    }

    // 4) In-game curved HUD must remain untouched at exact 4:3 (3.36m x 2.52m).
    const CurvedHudParams hudDefaults{};
    if (!Near(hudDefaults.arcWidthMeters / hudDefaults.heightMeters, 4.0f / 3.0f, 1.0e-5f)) {
        std::fprintf(stderr, "FAIL: In-game curved HUD default aspect changed from 4:3\n");
        return false;
    }
    return true;
}


}  // namespace

int main() {
    if (!TestNoHeaderCullingAndStereo3dUi()) { std::fprintf(stderr, "FAIL: TestNoHeaderCullingAndStereo3dUi\n"); return 1; }
    if (!TestCurvedHudMathAndDualMatting()) { std::fprintf(stderr, "FAIL: TestCurvedHudMathAndDualMatting\n"); return 1; }
    if (!TestScreenEdgeVfxCameraAndOverheadConstantAngularSize()) { std::fprintf(stderr, "FAIL: TestScreenEdgeVfxCameraAndOverheadConstantAngularSize\n"); return 1; }
    if (!TestLockOnAndLtWorldSpaceUi()) { std::fprintf(stderr, "FAIL: TestLockOnAndLtWorldSpaceUi\n"); return 1; }
    if (!TestMoraleHudAlignedView1Camera()) { std::fprintf(stderr, "FAIL: TestMoraleHudAlignedView1Camera\n"); return 1; }
    if (!TestFlat2dAspectNormalization()) { std::fprintf(stderr, "FAIL: TestFlat2dAspectNormalization\n"); return 1; }
    std::printf("katana_stereo_hud_test: all assertions passed\n");
    return 0;
}
