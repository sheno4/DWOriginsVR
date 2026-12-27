#include "katana_stereo_hotpath.hpp"
#include "katana_test_helpers.hpp"
#include "xr_blit.hpp"
#include "xr_depth_blit.hpp"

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

bool TestNativeAsymmetricFrustumAndProjectionEquivalence() {
    auto native = MakeNativeReverseDepthCamera();
    const XrPosef anchor{{0.0f, 0.0f, 0.0f, 1.0f}, {0.0f, 0.0f, 0.0f}};
    // Heavily asymmetric headset FOVs matching real Quest/VirtualDesktop lenses.
    const std::array<XrView, 2> eyes{{
        {XR_TYPE_VIEW, nullptr, {{0.0f, 0.0f, 0.0f, 1.0f}, {-0.032f, 0.0f, 0.0f}},
         {-52.0f * kDeg, 38.0f * kDeg, 40.0f * kDeg, -50.0f * kDeg}},
        {XR_TYPE_VIEW, nullptr, {{0.0f, 0.0f, 0.0f, 1.0f}, {+0.032f, 0.0f, 0.0f}},
         {-38.0f * kDeg, 52.0f * kDeg, 40.0f * kDeg, -50.0f * kDeg}},
    }};

    const auto built = KatanaEyeCameras::Build(native, anchor, eyes, 100.0f);
    if (!built) {
        std::fprintf(stderr, "FAIL: KatanaEyeCameras::Build failed\n");
        return false;
    }

    // Verify ApplyKatanaEye also zeroes camera->roll (+0x150) when buffer includes it.
    std::array<std::byte, 0x160> extendedCam{};
    std::memcpy(extendedCam.data(), native.data(), native.size());
    const float nonzeroRoll = 0.35f;
    std::memcpy(extendedCam.data() + 0x150, &nonzeroRoll, sizeof(nonzeroRoll));
    if (!ApplyKatanaEye(extendedCam, anchor, eyes[0], 100.0f)) {
        std::fprintf(stderr, "FAIL: ApplyKatanaEye(extended) failed\n");
        return false;
    }
    float clearedRoll = 1.0f;
    std::memcpy(&clearedRoll, extendedCam.data() + 0x150, sizeof(clearedRoll));
    if (clearedRoll != 0.0f) {
        std::fprintf(stderr, "FAIL: camera->roll (+0x150) was not cleared: %g\n", clearedRoll);
        return false;
    }

    for (std::size_t i = 0; i < 2; ++i) {
        auto cam = native;
        if (!built->Write(i, cam)) {
            std::fprintf(stderr, "FAIL: Write(%zu) failed\n", i);
            return false;
        }
        XMFLOAT4X4 builtProj{};
        float vfov = 0.0f;
        float aspect = 0.0f;
        std::memcpy(&builtProj, cam.data() + 0xc0, sizeof(builtProj));
        std::memcpy(&vfov, cam.data() + 0x148, sizeof(vfov));
        std::memcpy(&aspect, cam.data() + 0x14c, sizeof(aspect));

        const XMFLOAT4X4 asymProj = MakeAsymmetricReverseDepthProj(eyes[i].fov);
        // Projection MUST match the exact asymmetric OpenXR lens (_11, _22, _31, _32)
        // so 100% of rendered eye pixels map 1:1 to OpenXR with zero UV crop.
        if (!Near(builtProj._11, asymProj._11, 1.0e-5f) ||
            !Near(builtProj._22, asymProj._22, 1.0e-5f) ||
            !Near(builtProj._31, asymProj._31, 1.0e-5f) ||
            !Near(builtProj._32, asymProj._32, 1.0e-5f) ||
            std::fabs(builtProj._31) < 1.0e-3f || std::fabs(builtProj._32) < 1.0e-3f) {
            std::fprintf(stderr, "FAIL: eye %zu projection does not match asymmetric OpenXR lens\n", i);
            return false;
        }
        const float rebuiltTanY = std::tan(vfov * 0.5f);
        const float rebuiltTanX = rebuiltTanY * aspect;
        if (!Near(1.0f / rebuiltTanX, builtProj._11, 1.0e-5f) ||
            !Near(1.0f / rebuiltTanY, builtProj._22, 1.0e-5f)) {
            std::fprintf(stderr, "FAIL: eye %zu (vfov, aspect) does not match (_11, _22)\n", i);
            return false;
        }

        // Project a 5x5 grid of view-space rays (including all 4 frustum corners)
        // directly through Katana's built asymmetric projection with zero UV crop.
        const float l = std::tan(eyes[i].fov.angleLeft);
        const float r = std::tan(eyes[i].fov.angleRight);
        const float b = std::tan(eyes[i].fov.angleDown);
        const float t = std::tan(eyes[i].fov.angleUp);
        for (int ix = 0; ix <= 4; ++ix) {
            for (int iy = 0; iy <= 4; ++iy) {
                const float fx = static_cast<float>(ix) * 0.25f;
                const float fy = static_cast<float>(iy) * 0.25f;
                const float z = -250.0f;
                const float x = (-z) * (l + fx * (r - l));
                const float y = (-z) * (t - fy * (t - b));
                const auto pt = XMVectorSet(x, y, z, 1.0f);

                const auto clipAsym = XMVector4Transform(pt, XMLoadFloat4x4(&asymProj));
                const float uAsym = 0.5f + 0.5f * (XMVectorGetX(clipAsym) / XMVectorGetW(clipAsym));
                const float vAsym = 0.5f - 0.5f * (XMVectorGetY(clipAsym) / XMVectorGetW(clipAsym));

                const auto clipBuilt = XMVector4Transform(pt, XMLoadFloat4x4(&builtProj));
                const float uOut = 0.5f + 0.5f * (XMVectorGetX(clipBuilt) / XMVectorGetW(clipBuilt));
                const float vOut = 0.5f - 0.5f * (XMVectorGetY(clipBuilt) / XMVectorGetW(clipBuilt));

                if (!Near(uOut, uAsym, 1.0e-5f) || !Near(vOut, vAsym, 1.0e-5f) ||
                    !Near(uOut, fx, 1.0e-5f) || !Near(vOut, fy, 1.0e-5f)) {
                    std::fprintf(stderr,
                                 "FAIL: eye %zu ray (%d,%d) projection mismatch: got (%g,%g) asym (%g,%g)\n",
                                 i, ix, iy, uOut, vOut, uAsym, vAsym);
                    return false;
                }
            }
        }

        // ComputeSymmetricFovUvRect helper remains non-identity on asymmetric FOVs.
        if (IsIdentityUvRect(ComputeSymmetricFovUvRect(eyes[i].fov))) {
            std::fprintf(stderr, "FAIL: asymmetric eye %zu produced identity UV crop helper\n", i);
            return false;
        }
    }

    // Symmetric FOV must yield an exact identity UV rect.
    const XrFovf symFov{-45.0f * kDeg, 45.0f * kDeg, 45.0f * kDeg, -45.0f * kDeg};
    if (!IsIdentityUvRect(ComputeSymmetricFovUvRect(symFov))) {
        std::fprintf(stderr, "FAIL: symmetric FOV did not produce identity UV rect\n");
        return false;
    }
    return true;
}


bool TestExplicitAsymmetricHelpers() {
    auto native = MakeNativeReverseDepthCamera();
    std::array<float, 4> ray{};
    if (ComputeKatanaAsymmetricUvToViewRay(std::span{native}.subspan(0xc0, sizeof(XMFLOAT4X4)), ray)) {
        std::fprintf(stderr, "FAIL: symmetric projection should return false\n");
        return false;
    }

    const XrFovf fov{-52.0f * kDeg, 38.0f * kDeg, 42.0f * kDeg, -48.0f * kDeg};
    const XMFLOAT4X4 asym = MakeAsymmetricReverseDepthProj(fov);
    std::array<std::byte, sizeof(XMFLOAT4X4)> projBytes{};
    std::memcpy(projBytes.data(), &asym, sizeof(asym));
    if (!ComputeKatanaAsymmetricUvToViewRay(projBytes, ray)) {
        std::fprintf(stderr, "FAIL: ComputeKatanaAsymmetricUvToViewRay failed on explicit asymmetric matrix\n");
        return false;
    }
    const float tLeft = std::tan(fov.angleLeft);
    const float tRight = std::tan(fov.angleRight);
    const float tTop = std::tan(fov.angleUp);
    const float tBottom = std::tan(fov.angleDown);
    if (!Near(ray[2], tLeft) || !Near(ray[0] + ray[2], tRight) ||
        !Near(ray[3], tTop) || !Near(ray[1] + ray[3], tBottom)) {
        std::fprintf(stderr, "FAIL: explicit asymmetric UV ray corners mismatch\n");
        return false;
    }

    float maxTanX = 0.0f;
    float maxTanY = 0.0f;
    if (!ComputeKatanaAsymmetricMaxTan(projBytes, maxTanX, maxTanY) ||
        !Near(maxTanX, std::fmax(std::fabs(tLeft), std::fabs(tRight))) ||
        !Near(maxTanY, std::fmax(std::fabs(tTop), std::fabs(tBottom)))) {
        std::fprintf(stderr, "FAIL: ComputeKatanaAsymmetricMaxTan mismatch\n");
        return false;
    }

    auto clamped = MakeNativeReverseDepthCamera(10.0f, 5000.0f);
    XMFLOAT4X4 before{};
    std::memcpy(&before, clamped.data() + 0xc0, sizeof(before));
    if (!ApplyKatanaAsymmetricFrustumLens(std::span{clamped}.subspan(0xc0, sizeof(XMFLOAT4X4)), projBytes)) {
        std::fprintf(stderr, "FAIL: ApplyKatanaAsymmetricFrustumLens failed\n");
        return false;
    }
    XMFLOAT4X4 after{};
    std::memcpy(&after, clamped.data() + 0xc0, sizeof(after));
    if (after._11 != asym._11 || after._22 != asym._22 || after._31 != asym._31 || after._32 != asym._32 ||
        after._33 != before._33 || after._34 != before._34 || after._43 != before._43) {
        std::fprintf(stderr, "FAIL: frustum lens copy did not preserve depth terms or copy _31/_32\n");
        return false;
    }

    // Verify SSAO radius scale helper (ignores symmetric, recovers -1/P._11 on asymmetric).
    float ssaoScale = 0.0f;
    if (ComputeKatanaAsymmetricSsaoRadiusScale(2.0f, -2.0f, -1.0f, ssaoScale)) {
        std::fprintf(stderr, "FAIL: symmetric SSAO ray should not trigger radius fix\n");
        return false;
    }
    if (!ComputeKatanaAsymmetricSsaoRadiusScale(ray[0], ray[1], ray[2], ssaoScale) ||
        !Near(ssaoScale, -1.0f / asym._11, 1.0e-5f)) {
        std::fprintf(stderr, "FAIL: ComputeKatanaAsymmetricSsaoRadiusScale mismatch: got %g expected %g\n",
                     ssaoScale, -1.0f / asym._11);
        return false;
    }

    // Verify OldEffect far-normalized projection helper (P / far, where _34 == -1 / far).
    constexpr float kOldEffectFar = 250000.0f;
    XMFLOAT4X4 farProj{};
    farProj._11 = asym._11 / kOldEffectFar;
    farProj._22 = asym._22 / kOldEffectFar;
    farProj._33 = -(16.0f + kOldEffectFar) / ((kOldEffectFar - 16.0f) * kOldEffectFar);
    farProj._34 = -1.0f / kOldEffectFar;
    farProj._43 = (2.0f * 16.0f) / (kOldEffectFar - 16.0f);
    std::array<std::byte, sizeof(XMFLOAT4X4)> farBytes{};
    std::memcpy(farBytes.data(), &farProj, sizeof(farProj));
    if (!ApplyKatanaAsymmetricFarNormalizedLens(farBytes, projBytes)) {
        std::fprintf(stderr, "FAIL: ApplyKatanaAsymmetricFarNormalizedLens failed\n");
        return false;
    }
    XMFLOAT4X4 farAfter{};
    std::memcpy(&farAfter, farBytes.data(), sizeof(farAfter));
    for (float vx : {-120.0f, 0.0f, 85.0f}) {
        for (float vy : {-90.0f, 0.0f, 70.0f}) {
            const auto pt = XMVectorSet(vx, vy, -300.0f, 1.0f);
            const auto cFull = XMVector4Transform(pt, XMLoadFloat4x4(&asym));
            const auto cFar = XMVector4Transform(pt, XMLoadFloat4x4(&farAfter));
            if (!Near(XMVectorGetX(cFar) / XMVectorGetW(cFar), XMVectorGetX(cFull) / XMVectorGetW(cFull), 1.0e-5f) ||
                !Near(XMVectorGetY(cFar) / XMVectorGetW(cFar), XMVectorGetY(cFull) / XMVectorGetW(cFull), 1.0e-5f)) {
                std::fprintf(stderr, "FAIL: far-normalized projection NDC mismatch\n");
                return false;
            }
        }
    }

    // Verify View^-1 row-2 shear exact round-trip for symmetric tanX/tanY ray rebuilders:
    //   v_sym = (ndcX * (1/P._11) * d, ndcY * (1/P._22) * d, -d, 1)
    //   worldPos = v_sym * invView_sheared  ==>  worldPos * View * Proj recovers exact (ndcX, ndcY)!
    const XMMATRIX worldView =
        XMMatrixTranslation(-123.4f, 45.6f, 789.0f) * XMMatrixRotationRollPitchYaw(0.31f, -0.74f, 0.19f);
    XMFLOAT4X4 viewMat{};
    XMFLOAT4X4 invViewMat{};
    XMStoreFloat4x4(&viewMat, worldView);
    XMStoreFloat4x4(&invViewMat, XMMatrixInverse(nullptr, worldView));
    std::array<std::byte, sizeof(XMFLOAT4X4)> invViewBytes{};
    std::memcpy(invViewBytes.data(), &invViewMat, sizeof(invViewMat));
    if (ApplyKatanaAsymmetricInvViewShearMatrix(invViewBytes, std::span{native}.subspan(0xc0, sizeof(XMFLOAT4X4)))) {
        std::fprintf(stderr, "FAIL: symmetric projection should not shear invView\n");
        return false;
    }
    if (!ApplyKatanaAsymmetricInvViewShearMatrix(invViewBytes, projBytes)) {
        std::fprintf(stderr, "FAIL: ApplyKatanaAsymmetricInvViewShearMatrix failed\n");
        return false;
    }
    XMFLOAT4X4 shearedInvView{};
    std::memcpy(&shearedInvView, invViewBytes.data(), sizeof(shearedInvView));
    // Rows 0, 1, and 3 (camera position) MUST remain bit-identical.
    if (std::memcmp(&shearedInvView._11, &invViewMat._11, 32) != 0 ||
        std::memcmp(&shearedInvView._41, &invViewMat._41, 16) != 0 ||
        shearedInvView._34 != invViewMat._34) {
        std::fprintf(stderr, "FAIL: invView shear modified R0, R1, R3, or R2.w\n");
        return false;
    }
    const XMMATRIX shearedM = XMLoadFloat4x4(&shearedInvView);
    const XMMATRIX vp = worldView * XMLoadFloat4x4(&asym);
    const float tanX = 1.0f / asym._11;
    const float tanY = 1.0f / asym._22;
    for (float ndcX : {-1.0f, -0.4f, 0.0f, 0.6f, 1.0f}) {
        for (float ndcY : {-1.0f, -0.3f, 0.0f, 0.7f, 1.0f}) {
            const float d = 250.0f;
            const auto vSym = XMVectorSet(ndcX * tanX * d, ndcY * tanY * d, -d, 1.0f);
            const auto worldPos = XMVector4Transform(vSym, shearedM);
            const auto reProj = XMVector4Transform(worldPos, vp);
            const float rx = XMVectorGetX(reProj) / XMVectorGetW(reProj);
            const float ry = XMVectorGetY(reProj) / XMVectorGetW(reProj);
            if (!Near(rx, ndcX, 1.0e-4f) || !Near(ry, ndcY, 1.0e-4f)) {
                std::fprintf(stderr, "FAIL: invView shear round-trip (%g,%g) -> (%g,%g)\n",
                             ndcX, ndcY, rx, ry);
                return false;
            }
        }
    }

    // Verify shadow-caster single-tanY widener covers both horizontal and vertical max tangents.
    const float aspect = asym._22 / asym._11;
    float widenedTanY = 0.0f;
    if (!ComputeKatanaAsymmetricWidenTanY(projBytes, aspect, tanY, widenedTanY) ||
        widenedTanY + 1.0e-5f < maxTanY || widenedTanY * aspect + 1.0e-5f < maxTanX) {
        std::fprintf(stderr, "FAIL: ComputeKatanaAsymmetricWidenTanY did not cover both axes\n");
        return false;
    }
    return true;
}


bool TestShiftedSkyView() {
    auto native = MakeNativeReverseDepthCamera();
    const XrPosef anchor{{0.0f, 0.0f, 0.0f, 1.0f}, {0.0f, 0.0f, 0.0f}};
    // Apply 20-degree head roll + asymmetric FOV (rendered via symmetric bounding frustum).
    const auto rollQ = XMQuaternionRotationAxis(XMVectorSet(0.0f, 0.0f, 1.0f, 0.0f), 20.0f * kDeg);
    XMFLOAT4 q{};
    XMStoreFloat4(&q, rollQ);
    const XrView rolledEye{XR_TYPE_VIEW, nullptr, {{q.x, q.y, q.z, q.w}, {-0.032f, 0.05f, 0.0f}},
                           {-50.0f * kDeg, 40.0f * kDeg, 43.0f * kDeg, -47.0f * kDeg}};
    auto source = native;
    if (!ApplyKatanaEye(source, anchor, rolledEye, 100.0f)) {
        std::fprintf(stderr, "FAIL: ApplyKatanaEye (rolled) failed\n");
        return false;
    }

    // Simulate NatureSky::Update creating a vertically shifted localCamera.
    auto local = source;
    float eyeY = 0.0f;
    std::memcpy(&eyeY, local.data() + 0x14, sizeof(eyeY));
    constexpr float kSkyShift = 100000.0f;
    eyeY += kSkyShift;
    std::memcpy(local.data() + 0x14, &eyeY, sizeof(eyeY));

    if (!PreserveKatanaShiftedSkyView(local, source)) {
        std::fprintf(stderr, "FAIL: PreserveKatanaShiftedSkyView failed on symmetric rolled camera\n");
        return false;
    }

    XMFLOAT4X4 srcView{}, dstView{}, srcProj{}, dstProj{}, dstVp{};
    std::memcpy(&srcView, source.data() + 0x80, sizeof(srcView));
    std::memcpy(&dstView, local.data() + 0x80, sizeof(dstView));
    std::memcpy(&srcProj, source.data() + 0xc0, sizeof(srcProj));
    std::memcpy(&dstProj, local.data() + 0xc0, sizeof(dstProj));
    std::memcpy(&dstVp, local.data() + 0x100, sizeof(dstVp));

    // Rotation rows 0..2 must match source (preserving head roll).
    for (int r = 0; r < 3; ++r) {
        for (int c = 0; c < 3; ++c) {
            if (!Near(srcView.m[r][c], dstView.m[r][c], 1.0e-4f)) {
                std::fprintf(stderr, "FAIL: shifted sky rotation mismatch at (%d,%d)\n", r, c);
                return false;
            }
        }
    }
    // Shifted eye position must map to origin under dstView.
    XMFLOAT4 localEye{};
    std::memcpy(&localEye, local.data() + 0x10, sizeof(localEye));
    localEye.w = 1.0f;
    const auto origin = XMVector4Transform(XMLoadFloat4(&localEye), XMLoadFloat4x4(&dstView));
    if (!Near(XMVectorGetX(origin), 0.0f, 1.0e-1f) ||
        !Near(XMVectorGetY(origin), 0.0f, 1.0e-1f) ||
        !Near(XMVectorGetZ(origin), 0.0f, 1.0e-1f)) {
        std::fprintf(stderr, "FAIL: shifted eye did not map to view origin: (%g, %g, %g)\n",
                     XMVectorGetX(origin), XMVectorGetY(origin), XMVectorGetZ(origin));
        return false;
    }
    if (dstProj._31 != srcProj._31 || dstProj._32 != srcProj._32 ||
        dstProj._11 != srcProj._11 || dstProj._22 != srcProj._22) {
        std::fprintf(stderr, "FAIL: shifted sky projection lens not preserved\n");
        return false;
    }
    XMFLOAT4X4 expectedVp{};
    XMStoreFloat4x4(&expectedVp, XMLoadFloat4x4(&dstView) * XMLoadFloat4x4(&dstProj));
    for (int r = 0; r < 4; ++r) {
        for (int c = 0; c < 4; ++c) {
            if (!Near(dstVp.m[r][c], expectedVp.m[r][c], 1.0e-2f)) {
                std::fprintf(stderr, "FAIL: shifted sky ViewProjection mismatch at (%d,%d)\n", r, c);
                return false;
            }
        }
    }
    return true;
}


bool TestZeroOriginSkyView() {
    auto native = MakeNativeReverseDepthCamera();
    const XrPosef anchor{{0.0f, 0.0f, 0.0f, 1.0f}, {0.0f, 0.0f, 0.0f}};
    const auto rollQ = XMQuaternionRotationAxis(XMVectorSet(0.0f, 0.0f, 1.0f, 0.0f), -18.0f * kDeg);
    XMFLOAT4 q{};
    XMStoreFloat4(&q, rollQ);
    const XrView rolledEye{XR_TYPE_VIEW, nullptr, {{q.x, q.y, q.z, q.w}, {+0.032f, -0.04f, 0.0f}},
                           {-40.0f * kDeg, 50.0f * kDeg, 42.0f * kDeg, -48.0f * kDeg}};
    auto source = native;
    if (!ApplyKatanaEye(source, anchor, rolledEye, 100.0f)) {
        std::fprintf(stderr, "FAIL: ApplyKatanaEye (zero-origin sky) failed\n");
        return false;
    }
    auto local = source;
    const XMFLOAT4 zeroEye{0.0f, 0.0f, 0.0f, 1.0f};
    std::memcpy(local.data() + 0x10, &zeroEye, sizeof(zeroEye));
    if (!PreserveKatanaZeroOriginSkyView(local, source)) {
        std::fprintf(stderr, "FAIL: PreserveKatanaZeroOriginSkyView failed\n");
        return false;
    }
    XMFLOAT4X4 srcView{}, dstView{}, dstBase{}, srcProj{}, dstProj{}, dstVp{};
    std::memcpy(&srcView, source.data() + 0x80, sizeof(srcView));
    std::memcpy(&dstBase, local.data() + 0x40, sizeof(dstBase));
    std::memcpy(&dstView, local.data() + 0x80, sizeof(dstView));
    std::memcpy(&srcProj, source.data() + 0xc0, sizeof(srcProj));
    std::memcpy(&dstProj, local.data() + 0xc0, sizeof(dstProj));
    std::memcpy(&dstVp, local.data() + 0x100, sizeof(dstVp));
    for (int r = 0; r < 3; ++r) {
        for (int c = 0; c < 3; ++c) {
            if (!Near(srcView.m[r][c], dstView.m[r][c], 1.0e-5f) ||
                !Near(dstBase.m[r][c], dstView.m[r][c], 1.0e-5f)) {
                std::fprintf(stderr, "FAIL: zero-origin sky rotation mismatch at (%d,%d)\n", r, c);
                return false;
            }
        }
    }
    if (dstView._41 != 0.0f || dstView._42 != 0.0f || dstView._43 != 0.0f || dstView._44 != 1.0f ||
        dstProj._11 != srcProj._11 || dstProj._22 != srcProj._22 ||
        dstProj._31 != srcProj._31 || dstProj._32 != srcProj._32) {
        std::fprintf(stderr, "FAIL: zero-origin sky translation or lens mismatch\n");
        return false;
    }
    XMFLOAT4X4 expectedVp{};
    XMStoreFloat4x4(&expectedVp, XMLoadFloat4x4(&dstView) * XMLoadFloat4x4(&dstProj));
    for (int r = 0; r < 4; ++r) {
        for (int c = 0; c < 4; ++c) {
            if (!Near(dstVp.m[r][c], expectedVp.m[r][c], 1.0e-4f)) {
                std::fprintf(stderr, "FAIL: zero-origin sky ViewProjection mismatch at (%d,%d)\n", r, c);
                return false;
            }
        }
    }
    return true;
}


bool TestStereoSkyInputs() {
    // Use two different lenses and a tilted IPD vector. Both views must
    // retain their own lens even when looking from the same sky origin.
    const XrPosef anchor{{0, 0, 0, 1}, {}};
    XMFLOAT4 q{};
    XMStoreFloat4(&q, XMQuaternionRotationRollPitchYaw(0.35f, -0.78f, 0.23f));
    const auto position = [](const KatanaCameraBasis& camera, std::size_t offset) {
        XMFLOAT4 vector{};
        std::memcpy(&vector, camera.data() + offset, sizeof(vector));
        return XMLoadFloat4(&vector);
    };
    const auto matrix = [](const KatanaCameraBasis& camera, std::size_t offset) {
        XMFLOAT4X4 result{};
        std::memcpy(&result, camera.data() + offset, sizeof(result));
        return XMLoadFloat4x4(&result);
    };
    for (float farPlane : {250000.0f, 1000000.0f}) {
        std::array<KatanaCameraBasis, 2> views{};
        for (unsigned i = 0; i < 2; ++i) {
            const float sign = i == 0 ? -1.0f : 1.0f;
            XrView eye{XR_TYPE_VIEW, nullptr, {{q.x, q.y, q.z, q.w}, {sign * .029f, sign * .006f, sign * .012f}},
                       {-.88f, .78f + .04f * sign, .8f + .05f * sign, -.70f}};
            views[i] = MakeNativeReverseDepthCamera(10.0f, farPlane);
            if (!ApplyKatanaEye(views[i], anchor, eye, 100.0f)) return false;
            if (CenterKatanaSkyCamera(views[i], views[i], views[i])) return false;
        }
        const auto originals = views;
        const auto midpoint = XMVectorScale(XMVectorAdd(position(views[0], 0x10), position(views[1], 0x10)), .5f);
        for (unsigned i = 0; i < 2; ++i) {
            auto sky = views[i];
            constexpr float shift = 100000.0f;
            const float oldY = XMVectorGetY(position(sky, 0x10));
            const float newY = oldY + shift;
            std::memcpy(sky.data() + 0x14, &newY, sizeof(newY));
            if (!PreserveKatanaSkyView(sky, oldY) || !CenterKatanaSkyCamera(sky, views[i], views[1 - i])) return false;
            const auto origin = position(sky, 0x10);
            const auto expected = XMVectorAdd(midpoint, XMVectorSet(0, shift, 0, 0));
            if (!XMVector3NearEqual(origin, expected, XMVectorReplicate(.01f)) ||
                !XMVector3NearEqual(XMVector3TransformCoord(origin, matrix(sky, 0x80)), XMVectorZero(),
                                    XMVectorReplicate(.03f)) ||
                std::memcmp(sky.data() + 0xc0, views[i].data() + 0xc0, 64) ||
                std::memcmp(sky.data() + 0x80, views[i].data() + 0x80, 48)) return false;

            auto rays = MakeNativeReverseDepthCamera(1.0f, 45000.0f, 35.0f);
            const auto before = rays;
            // A heavily shifted float camera can lose the low bits of At.
            // Its view basis is the full precision source of the direction.
            std::memcpy(sky.data() + 0x20, sky.data() + 0x10, 16);
            if (!PreserveKatanaSkyRayOptics(rays, sky)) return false;
            const auto forward = XMVectorSubtract(position(rays, 0x20), position(rays, 0x10));
            const auto rendered = XMVectorSubtract(position(views[i], 0x20), position(views[i], 0x10));
            const auto rayView = matrix(rays, 0x80);
            const auto vp = rayView * matrix(rays, 0xc0);
            if (!XMVector3NearEqual(XMVector3Normalize(forward), XMVector3Normalize(rendered),
                                    XMVectorReplicate(.0002f)) ||
                !Near(XMVectorGetX(XMVector3Length(forward)), 100.0f, .0002f) ||
                !XMVector3NearEqual(XMVector3TransformCoord(position(rays, 0x10), rayView), XMVectorZero(),
                                    XMVectorReplicate(.0002f)) ||
                std::memcmp(rays.data() + 0x10, before.data() + 0x10, 16) ||
                std::memcmp(rays.data() + 0x30, views[i].data() + 0x30, 12) ||
                std::memcmp(rays.data() + 0xe8, before.data() + 0xe8, 24) ||
                std::memcmp(rays.data() + 0xc0, views[i].data() + 0xc0, 40) ||
                std::memcmp(rays.data() + 0x140, before.data() + 0x140, 16)) return false;
            for (unsigned row = 0; row < 4; ++row) {
                if (!XMVector4NearEqual(vp.r[row], matrix(rays, 0x100).r[row], XMVectorReplicate(.0001f))) return false;
            }
        }
        if (views != originals) return false;
    }
    return true;
}


bool TestCloudSampleLifetime() {
    KatanaCloudSample left{15}, right{0};
    left.offsets[31] = std::byte{0x75};
    right.offsets[3] = std::byte{0x99};
    const auto saved = right;
    KatanaCloudSamplePair pair{};
    auto row = [](KatanaCloudSample& s) { return std::as_writable_bytes(std::span{&s, 1u}); };
    pair.Match(0, row(left));
    const auto captured = left;
    left = {};  // the left pass clears both consumed vectors
    pair.Match(1, row(right));
    if (!pair.aligned || right != captured || pair.inputs[1] != saved || left != KatanaCloudSample{}) return false;
    // No prior-frame state when the first drawable eye is the right one.
    pair = {};
    pair.Match(1, row(right));
    if (pair.aligned || right != captured || pair.inputs[0]) return false;
    pair = {};
    left.phase = 16;
    pair.Match(0, row(left));
    pair.Match(0, row(right).first(32));
    if (pair.inputs[0]) return false;
    pair.Match(0, row(right));
    pair.Match(1, row(right));
    return !pair.aligned && right == captured;
}


bool TestProjectionJitterMatching() {
    std::array<float, 16> base{};
    base[0] = 0.72654253f;
    base[5] = 0.70020759f;
    base[10] = 6.4004096e-5f;
    base[11] = -1.0f;
    base[14] = 16.001024f;

    auto jittered = base;
    jittered[8] = 0.00024414062f;
    jittered[9] = -0.00029149518f;

    auto wrongFocal = jittered;
    wrongFocal[0] = 1.0037792f;

    auto hugeOffset = jittered;
    hugeOffset[8] = 0.15f;

    if (!dwvr::MatchesKatanaProjectionIgnoringJitter(std::as_bytes(std::span{base}),
                                                     std::as_bytes(std::span{jittered}))) {
        std::fprintf(stderr, "FAIL: jittered projection should match within tolerance\n");
        return false;
    }
    if (dwvr::MatchesKatanaProjectionIgnoringJitter(std::as_bytes(std::span{base}),
                                                    std::as_bytes(std::span{wrongFocal}))) {
        std::fprintf(stderr, "FAIL: mismatched focal length must not match\n");
        return false;
    }
    if (dwvr::MatchesKatanaProjectionIgnoringJitter(std::as_bytes(std::span{base}),
                                                    std::as_bytes(std::span{hugeOffset}))) {
        std::fprintf(stderr, "FAIL: out-of-range _31 offset must not match\n");
        return false;
    }
    const XrPosef anchor{{0, 0, 0, 1}, {}};
    for (float side : {-1.f, 1.f}) {
        const XrView eye{XR_TYPE_VIEW, nullptr, {{0, 0, 0, 1}, {side * .032f, 0, 0}},
                         {-.9f, .8f, .75f, -.79f}};
        auto cam = MakeNativeReverseDepthCamera();
        if (!ApplyKatanaEye(cam, anchor, eye, 100.0f)) return false;
        const auto clean = cam;
        const float jitter = side * .00034f;
        float p31{}, p32{};
        std::memcpy(&p31, cam.data() + 0xe0, sizeof(p31));
        std::memcpy(&p32, cam.data() + 0xe4, sizeof(p32));
        const float jitteredP31 = p31 + jitter;
        const float jitteredP32 = p32 + jitter;
        std::memcpy(cam.data() + 0xe0, &jitteredP31, sizeof(jitteredP31));
        std::memcpy(cam.data() + 0xe4, &jitteredP32, sizeof(jitteredP32));
        if (!MultiplyKatanaMatrix4x4(std::span<const std::byte, 64>{cam.data() + 0x80, 64},
                                     std::span<const std::byte, 64>{cam.data() + 0xc0, 64},
                                     std::span<std::byte, 64>{cam.data() + 0x100, 64})) return false;
        std::array<std::byte, 64> overlay{};
        if (!BuildKatanaOverheadViewProjection(cam, eye.fov, overlay) ||
            std::memcmp(overlay.data(), clean.data() + 0x100, 64) ||
            !std::memcmp(overlay.data(), cam.data() + 0x100, 64)) return false;
        const auto prior = overlay;
        const float badP31 = p31 + hugeOffset[8];
        std::memcpy(cam.data() + 0xe0, &badP31, sizeof(badP31));
        if (BuildKatanaOverheadViewProjection(cam, eye.fov, overlay) || overlay != prior) return false;
    }
    return true;
}


bool TestCommittedCameraHistory() {
    const auto makePayload = [](std::uint8_t tag) {
        dwvr::KatanaCameraPayload payload{};
        payload.fill(std::byte{tag});
        return payload;
    };
    dwvr::KatanaCommittedCameraHistory history{};
    const std::uintptr_t sceneA = 0x1000;
    const std::uintptr_t sceneB = 0x2000;
    const auto p0 = makePayload(0x10);
    const auto pSpeculative = makePayload(0x22);
    const auto p1 = makePayload(0x30);
    const auto p2 = makePayload(0x40);
    const auto pSceneB = makePayload(0x55);

    dwvr::KatanaCameraPayload prev{};
    if (!history.ResolvePrevious(0, sceneA, 1, p0, prev) || prev != p0 ||
        !history.CommitClaimed(0, sceneA, 1, p0, prev) || prev != p0) {
        std::fprintf(stderr, "FAIL: initial claim must reset to current pose\n");
        return false;
    }
    if (history.ResolvePrevious(0, sceneA, 1, pSpeculative, prev) || prev != p0 ||
        history.CommitClaimed(0, sceneA, 1, p1, prev) || prev != p0 ||
        history.CommitClaimed(0, sceneA, 1, p2, prev) || prev != p1) {
        std::fprintf(stderr, "FAIL: speculative jobs advanced rendered history\n");
        return false;
    }
    std::array<std::byte, 0x4000> package{};
    package[0x25e] = std::byte{2};
    const auto offset = 6 * 0x150;
    dwvr::SeedKatanaCameraBanks(package.data() + 0x950 + offset, package.data() + 0x3350 + offset, prev);
    if (std::memcmp(package.data() + 0x950 + offset, p1.data(), p1.size()) ||
        std::memcmp(package.data() + 0x3350 + offset, p1.data(), p1.size()) ||
        package[0x25e] != std::byte{2} || package[0x950] != std::byte{}) {
        std::fprintf(stderr, "FAIL: native bank selection or drop count\n");
        return false;
    }
    if (!history.ResolvePrevious(1, sceneA, 1, p1, prev) || prev != p1 ||
        !history.CommitClaimed(0, sceneB, 1, pSceneB, prev) || prev != pSceneB ||
        !history.CommitClaimed(0, sceneB, 2, p2, prev) || prev != p2 ||
        history.CommitClaimed(0, sceneB, 2, p1, prev) || prev != p2) {
        std::fprintf(stderr, "FAIL: eye isolation, scene or tracking origin reset\n");
        return false;
    }
    // A loading screen cancels tracking without necessarily changing the
    // scene pointer or tracking origin. Both eyes had valid older poses.
    if (!history.CommitClaimed(1, sceneB, 2, p2, prev)) return false;
    history.Reset();
    const std::array resumed{p0, pSceneB};
    for (std::size_t eye = 0; eye < resumed.size(); ++eye) {
        const auto& current = resumed[eye];
        if (!history.ResolvePrevious(eye, sceneB, 2, pSpeculative, prev) || prev != pSpeculative ||
            !history.CommitClaimed(eye, sceneB, 2, current, prev) || prev != current) {
            std::fprintf(stderr, "FAIL: same-scene stereo resume reused pre-menu pose for eye %zu\n", eye);
            return false;
        }
    }
    for (std::size_t eye = 0; eye < resumed.size(); ++eye) {
        if (history.CommitClaimed(eye, sceneB, 2, p1, prev) || prev != resumed[eye]) {
            std::fprintf(stderr, "FAIL: resumed history did not advance independently for eye %zu\n", eye);
            return false;
        }
    }
    return true;
}


bool TestSunProjBankPerEyeIsolation() {
    const auto makeMat = [](std::uint8_t tag) {
        std::array<std::byte, 64> mat{};
        mat.fill(std::byte{tag});
        return mat;
    };
    dwvr::KatanaSunProjBank bank{};
    const std::uintptr_t obj = 0xBEEF00;
    std::uint32_t liveFrame = 99;
    auto livePrev = makeMat(0x01);
    auto liveCur = makeMat(0x02);

    const auto simulateEngine = [&](std::uint32_t frame, const std::array<std::byte, 64>& incoming) {
        if (liveFrame != frame) {
            livePrev = liveCur;
        }
        liveCur = incoming;
        liveFrame = frame;
    };

    const auto l100 = makeMat(0x10);
    const auto r100 = makeMat(0x20);
    const auto l101 = makeMat(0x11);
    const auto r101 = makeMat(0x21);

    // Frame 100 Left eye.
    if (!bank.SwitchEye(obj, 0, 100, l100, liveFrame, livePrev, liveCur)) return false;
    simulateEngine(100, l100);
    if (livePrev != makeMat(0x02) || liveCur != l100) {
        std::fprintf(stderr, "FAIL: frame 100 left sun-proj state unexpected\n");
        return false;
    }

    // Frame 100 Right eye: first sight must seed from r100, never l100.
    if (!bank.SwitchEye(obj, 1, 100, r100, liveFrame, livePrev, liveCur)) return false;
    simulateEngine(100, r100);
    if (livePrev != r100 || liveCur != r100) {
        std::fprintf(stderr, "FAIL: frame 100 right sun-proj leaked left eye VP\n");
        return false;
    }

    // Frame 101 Left eye: must restore l100 -> prevVP, l101 -> curVP.
    if (!bank.SwitchEye(obj, 0, 101, l101, liveFrame, livePrev, liveCur)) return false;
    simulateEngine(101, l101);
    if (livePrev != l100 || liveCur != l101) {
        std::fprintf(stderr, "FAIL: frame 101 left sun-proj lost left eye prevVP\n");
        return false;
    }

    // Frame 101 Right eye: must restore r100 -> prevVP, r101 -> curVP.
    if (!bank.SwitchEye(obj, 1, 101, r101, liveFrame, livePrev, liveCur)) return false;
    simulateEngine(101, r101);
    if (livePrev != r100 || liveCur != r101) {
        std::fprintf(stderr, "FAIL: frame 101 right sun-proj lost right eye prevVP\n");
        return false;
    }
    return true;
}


bool TestCloseupRolledCameraAndDepthRange() {
    // Verify depth-range predicate accepts battle, world map, and close-up/cutscene ranges,
    // while rejecting 2D UI/HUD and invalid ranges.
    if (!IsKatanaGameplayDepthRange(10.0f, 250000.0f) ||
        !IsKatanaGameplayDepthRange(5.0f, 30000.0f) ||
        !IsKatanaGameplayDepthRange(1.0f, 1500.0f)) {
        std::fprintf(stderr, "FAIL: valid gameplay/close-up depth range rejected\n");
        return false;
    }
    if (IsKatanaGameplayDepthRange(0.0f, 250000.0f) ||
        IsKatanaGameplayDepthRange(10.0f, 500.0f) ||
        IsKatanaGameplayDepthRange(2000.0f, 1000.0f) ||
        IsKatanaGameplayDepthRange(std::numeric_limits<float>::quiet_NaN(), 250000.0f)) {
        std::fprintf(stderr, "FAIL: invalid or UI depth range accepted\n");
        return false;
    }

    // Build a rolled close-up camera where baseView != view and farPlane = 15000.
    auto native = MakeNativeReverseDepthCamera(5.0f, 15000.0f);
    XMFLOAT4X4 viewMat{};
    std::memcpy(&viewMat, native.data() + 0x80, sizeof(viewMat));
    const XMMATRIX rolledView = XMLoadFloat4x4(&viewMat) * XMMatrixRotationZ(18.0f * kDeg);
    XMFLOAT4X4 rolledF{};
    XMStoreFloat4x4(&rolledF, rolledView);
    std::memcpy(native.data() + 0x80, &rolledF, sizeof(rolledF));  // baseView != view!

    const XrPosef anchor{{0.0f, 0.0f, 0.0f, 1.0f}, {0.0f, 0.0f, 0.0f}};
    const std::array<XrView, 2> eyes{{
        {XR_TYPE_VIEW, nullptr, {{0.0f, 0.0f, 0.0f, 1.0f}, {-0.032f, 0.0f, 0.0f}},
         {-45.0f * kDeg, 45.0f * kDeg, 45.0f * kDeg, -45.0f * kDeg}},
        {XR_TYPE_VIEW, nullptr, {{0.0f, 0.0f, 0.0f, 1.0f}, {+0.032f, 0.0f, 0.0f}},
         {-45.0f * kDeg, 45.0f * kDeg, 45.0f * kDeg, -45.0f * kDeg}},
    }};

    const auto built = KatanaEyeCameras::Build(native, anchor, eyes, 100.0f);
    if (!built) {
        std::fprintf(stderr, "FAIL: rolled close-up camera (baseView != view) was rejected\n");
        return false;
    }

    std::array<std::byte, 0x170> fullCam{};
    std::memcpy(fullCam.data(), native.data(), native.size());
    const float initRoll = 0.42f;
    std::memcpy(fullCam.data() + 0x150, &initRoll, sizeof(initRoll));
    fullCam[0x160] = std::byte{1};
    fullCam[0x161] = std::byte{1};
    if (!built->Write(0, fullCam)) {
        std::fprintf(stderr, "FAIL: KatanaEyeCameras::Write failed on rolled close-up\n");
        return false;
    }
    float outRoll = 1.0f;
    std::memcpy(&outRoll, fullCam.data() + 0x150, sizeof(outRoll));
    if (outRoll != 0.0f || fullCam[0x160] != std::byte{0} || fullCam[0x161] != std::byte{0}) {
        std::fprintf(stderr, "FAIL: Write did not clear roll (+0x150) and dirty flags (+0x160/+0x161)\n");
        return false;
    }
    return true;
}


bool TestCloudCoordinates() {
    for (unsigned layers : {0u, 1u, 2u}) {
        KatanaCloudCoordinates a{}, b{};
        a.layers = b.layers = layers;
        for (unsigned i = 0; i < a.offset.size(); ++i) {
            a.offset[i] = float(i);
            b.offset[i] = float(i) + .125f;
            a.scale[i] = b.scale[i] = float(i + 1);
        }
        const auto original = b;
        KatanaCloudCoordinatePair pair{};
        if (pair.Match(0, 0, a) || pair.Match(1, 1, b) || b.offset != original.offset) return false;
        if (!pair.Match(1, 0, b) || pair.aligned != 1 || !Near(pair.maxDelta, .125f)) return false;
        for (unsigned i = 0; i < a.offset.size(); ++i) {
            const auto expected = i < KatanaCloudCoordinates::kPerLayer * layers ||
                                  i >= KatanaCloudCoordinates::kGlobalStart ? a.offset[i] : original.offset[i];
            if (b.offset[i] != expected || b.scale[i] != original.scale[i]) return false;
        }
        // Disabled optional 2D weather/cirrus maps (inf/NaN on BOTH eyes) must not block active channels.
        auto aOpt = a;
        auto bOpt = original;
        aOpt.scale[24] = bOpt.scale[24] = std::numeric_limits<float>::infinity();
        aOpt.offset[24] = bOpt.offset[24] = std::numeric_limits<float>::quiet_NaN();
        if (layers > 0) {
            aOpt.scale[8] = bOpt.scale[8] = std::numeric_limits<float>::infinity();
            aOpt.offset[8] = bOpt.offset[8] = std::numeric_limits<float>::quiet_NaN();
        }
        KatanaCloudCoordinatePair optPair{};
        if (optPair.Match(0, 0, aOpt) || !optPair.Match(1, 0, bOpt) || optPair.rejected != 0 ||
            bOpt.offset[27] != aOpt.offset[27]) return false;

        b = original;
        b.scale[27] += 1.f;
        if (pair.Match(1, 0, b) || b.offset != original.offset) return false;
        b = original;
        b.layers = (layers + 1) % 3;
        if (pair.Match(1, 0, b) || b.offset != original.offset) return false;
        b = original;
        b.scale[20] = NAN;
        if (pair.Match(1, 0, b) || b.offset != original.offset) return false;
    }
    return true;
}


bool TestCloudWindStateSync() {
    KatanaCloudWindState left{}, right{};
    for (std::size_t i = 0; i < KatanaCloudWindState::kCount; ++i) {
        left.offset[i] = static_cast<float>(i) * 1.5f;
        right.offset[i] = left.offset[i] + 0.375f;
        left.period[i] = right.period[i] = 1000.0f + static_cast<float>(i) * 10.0f;
    }
    // Unused cirrus / layer-weather channels with period == 0 and NaN offset on both eyes must be skipped.
    left.period[25] = right.period[25] = 0.0f;
    left.offset[25] = right.offset[25] = std::numeric_limits<float>::quiet_NaN();

    KatanaCloudWindPair pair{};
    if (pair.Match(0, 0x1000, left)) return false;
    auto synced = right;
    if (!pair.Match(1, 0x2000, synced) || !pair.aligned || pair.rejected || !Near(pair.maxDelta, 0.375f)) return false;
    for (std::size_t i = 0; i < KatanaCloudWindState::kCount; ++i) {
        if (i == 25) {
            if (!std::isnan(synced.offset[i])) return false;
        } else if (synced.offset[i] != left.offset[i]) {
            return false;
        }
    }

    // Shared CloudState that double-ticked between eyes is also restored; zero-delta is a no-op.
    KatanaCloudWindPair sharedPair{};
    if (sharedPair.Match(0, 0x1000, left)) return false;
    auto identical = left;
    if (sharedPair.Match(1, 0x1000, identical) || sharedPair.aligned) return false;
    auto doubleTicked = right;
    if (!sharedPair.Match(1, 0x1000, doubleTicked) || !sharedPair.aligned ||
        doubleTicked.offset[0] != left.offset[0]) return false;

    // Mismatched positive period across eyes must reject and leave right untouched.
    KatanaCloudWindPair badPair{};
    if (badPair.Match(0, 0x1000, left)) return false;
    auto mismatch = right;
    mismatch.period[20] += 5.0f;
    const auto savedMismatch = mismatch;
    if (badPair.Match(1, 0x2000, mismatch) || !badPair.rejected ||
        mismatch.offset[0] != savedMismatch.offset[0]) return false;
    return true;
}


bool TestCloudVpLifetime() {
    using Matrix = KatanaCloudHistoryPair::Matrix;
    const auto camera = [](float yaw) {
        XMFLOAT4X4 vp{};
        XMStoreFloat4x4(&vp, XMMatrixTranslation(-73100.f, -100000.f, -1550.f) *
            XMMatrixRotationY(yaw) * XMMatrixPerspectiveFovRH(1.9f, 1.f, 100000.f, 10.f));
        Matrix data{};
        std::memcpy(data.data(), &vp, sizeof(vp));
        return data;
    };
    const auto current = camera(.61f), prior = camera(.53f), other = camera(.66f);
    KatanaCloudHistoryPair pair{};
    for (unsigned path = 0; path < 2; ++path) {
        auto history = prior;
        pair.Match(0, path, 17 + path, current, history);
        if (history != prior) return false;
        history = current;
        pair.Match(1, path, 17 + path, current, history);
        if (history != prior) return false;
        history = current;
        pair.Match(1, path, 17 + path, current, history);
        if (history != current) return false;
    }
    if (pair.seen != 15 || pair.shared != 3 || pair.changed != 3 || pair.restored != 3) return false;
    // No left pass, separate renderer, canted lens, unrelated previous
    // data, first-frame sentinel, mismatched path.
    for (int mode = 0; mode < 6; ++mode) {
        KatanaCloudHistoryPair isolated{};
        auto a = mode == 4 ? Matrix{} : prior;
        if (mode) isolated.Match(0, 0, 17, current, a);
        auto b = mode == 3 ? other : current;
        const auto before = b;
        isolated.Match(1, mode == 5 ? 1 : 0, mode == 1 ? 18 : 17, mode == 2 ? other : current, b);
        if (b != before || isolated.restored) return false;
    }
    return true;
}


bool TestSkyCornerAlignment() {
    const XrPosef anchor{{0, 0, 0, 1}, {}};
    XMFLOAT4 q{};
    XMStoreFloat4(&q, XMQuaternionRotationRollPitchYaw(.48f, -.85f, .32f));
    std::array<KatanaCameraBasis, 2> views{}, sky{};
    std::array<XrFovf, 2> fovs{{{-.943f, .698f, .768f, -.96f}, {-.698f, .943f, .768f, -.96f}}};
    for (unsigned i = 0; i < 2; ++i) {
        const float side = i ? 1.0f : -1.0f;
        const XrView eye{XR_TYPE_VIEW, nullptr, {{q.x,q.y,q.z,q.w},
            {770.0f + side * .029f, side * .006f, 32 + side * .012f}}, fovs[i]};
        views[i] = MakeNativeReverseDepthCamera(10.0f, 1000000.0f);
        if (!ApplyKatanaEye(views[i], anchor, eye, 100)) return false;
    }
    const auto original = views;
    KatanaSkyRays pair{};
    std::array<std::array<XMFLOAT4, 4>, 2> corners{};
    for (unsigned i = 0; i < 2; ++i) {
        sky[i] = views[i];
        float oldY{};
        std::memcpy(&oldY, sky[i].data() + 0x14, sizeof(oldY));
        const float high = oldY + (i ? 99500.0f : 100000.0f);
        std::memcpy(sky[i].data() + 0x14, &high, sizeof(high));
        if (i) {
            // A pass-local camera rebuilt without headset roll must still
            // agree with the scene's rendered orientation.
            XMFLOAT4X4 wrong{};
            XMStoreFloat4x4(&wrong, XMMatrixRotationY(.4f));
            std::memcpy(sky[i].data() + 0x80, &wrong, sizeof(wrong));
        }
        const float jitter = i ? .0003f : -.0003f;
        float skyP31{};
        std::memcpy(&skyP31, sky[i].data() + 0xe0, sizeof(skyP31));
        skyP31 += jitter;
        std::memcpy(sky[i].data() + 0xe0, &skyP31, sizeof(skyP31));
        if (!PreserveKatanaSkyView(sky[i], oldY) ||
            !CenterKatanaSkyCamera(sky[i], views[i], views[1-i], i ? &sky[0] : nullptr)) return false;
        XMFLOAT4X4 v{}, p{};
        std::memcpy(&v, sky[i].data() + 0x80, sizeof(v));
        std::memcpy(&p, sky[i].data() + 0xc0, sizeof(p));
        const auto view = XMLoadFloat4x4(&v);
        const auto lens = XMLoadFloat4x4(&p);
        const auto inv = XMMatrixInverse(nullptr, lens);
        for (unsigned k = 0; k < 4; ++k) {
            const auto corner = XMVectorSet((k & 2 ? 1.f : -1.f) + (i ? .004f : -.002f),
                                            k & 1 ? -1.f : 1.f, 1, 1);
            const auto ray = XMVector3TransformNormal(XMVector3TransformCoord(corner, inv), XMMatrixTranspose(view));
            XMStoreFloat4(&corners[i][k], XMVectorScale(ray, i ? 4500.5f : 4500.f));
            corners[i][k].w = float(k + 10 * i);
        }
        auto bad = corners[i];
        std::swap(bad[0], bad[1]);
        const auto copy = bad;
        if (pair.Align(i, sky[i], std::as_writable_bytes(std::span{bad})) ||
            std::memcmp(&bad, &copy, sizeof(copy))) return false;
        if (!pair.Align(i, sky[i], std::as_writable_bytes(std::span{corners[i]})) ||
            pair.inputError[i] < .0019f) return false;
        for (unsigned k = 0; k < 4; ++k) {
            const auto local = XMVector3TransformNormal(XMLoadFloat4(&corners[i][k]), view);
            const auto projected = XMVector3TransformCoord(local, lens);
            if (!Near(XMVectorGetX(projected), k & 2 ? 1.f : -1.f) ||
                !Near(XMVectorGetY(projected), k & 1 ? -1.f : 1.f) ||
                corners[i][k].w != float(k + 10 * i)) return false;
        }
    }
    // Both eyes share the exact centered sky view matrix (+0x80..+0xC0) while keeping
    // their distinct asymmetric projection matrices (+0xC0..+0x100).
    if (pair.eyes != 3 || views != original ||
        std::memcmp(sky[0].data() + 0x80, sky[1].data() + 0x80, 0x40) ||
        !std::memcmp(sky[0].data() + 0xc0, sky[1].data() + 0xc0, 0x40)) return false;

    // A canted display shares the origin, but not a view basis or lens.
    auto canted = views[1];
    XMFLOAT4X4 rotation{};
    XMStoreFloat4x4(&rotation, XMMatrixRotationY(.05f));
    std::memcpy(canted.data() + 0x80, &rotation, 48);
    const float focal = .93f;
    std::memcpy(canted.data() + 0xc0, &focal, sizeof(focal));
    auto local = canted;
    if (!CenterKatanaSkyCamera(local, canted, views[0], &sky[0])) return false;
    return !std::memcmp(local.data() + 0x10, sky[0].data() + 0x10, 12) &&
           !std::memcmp(local.data() + 0x80, canted.data() + 0x80, 48) &&
           !std::memcmp(local.data() + 0xc0, canted.data() + 0xc0, 64);
}

bool TestDepthLayerMath() {
    // Verify exact algebraic identity: 1 - z_rev(d) == z_std(d) across [near, far].
    constexpr float n = 0.16f;
    constexpr float f = 2500.0f;
    for (float d : {0.16f, 0.25f, 1.0f, 2.0f, 10.0f, 100.0f, 1000.0f, 2500.0f}) {
        const float zRev = (n * (f - d)) / (d * (f - n));
        const float zStdExpected = (f * (d - n)) / (d * (f - n));
        const float zConverted = ConvertKatanaReverseDepthToStandard(zRev);
        if (!Near(zConverted, zStdExpected, 1.0e-5f)) {
            std::fprintf(stderr, "FAIL: reverse-Z conversion mismatch at d=%g: got %g expected %g\n",
                         d, zConverted, zStdExpected);
            return false;
        }
    }
    if (ConvertKatanaReverseDepthToStandard(1.5f) != 0.0f ||
        ConvertKatanaReverseDepthToStandard(-0.2f) != 1.0f ||
        ConvertKatanaReverseDepthToStandard(std::numeric_limits<float>::quiet_NaN()) != 1.0f) {
        return false;
    }

    // Verify OpenXR depth swapchain format priority (D32_FLOAT > D32S8 > D24S8 > D16).
    const std::array<std::int64_t, 5> vdxrFormats{29, 55, 45, 20, 40};
    if (ChooseOpenXrDepthFormat(vdxrFormats) != DXGI_FORMAT_D32_FLOAT) return false;
    const std::array<std::int64_t, 3> noD32{29, 55, 45};
    if (ChooseOpenXrDepthFormat(noD32) != DXGI_FORMAT_D24_UNORM_S8_UINT) return false;
    const std::array<std::int64_t, 2> colorOnly{29, 91};
    if (ChooseOpenXrDepthFormat(colorOnly) != DXGI_FORMAT_UNKNOWN) return false;

    if (TypelessDepthFormat(DXGI_FORMAT_D32_FLOAT_S8X24_UINT) != DXGI_FORMAT_R32G8X24_TYPELESS ||
        ResolveDepthSrvFormat(DXGI_FORMAT_R32G8X24_TYPELESS) != DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS ||
        !SupportsDirectDepthSrv(DXGI_FORMAT_R32G8X24_TYPELESS) ||
        SupportsDirectDepthSrv(DXGI_FORMAT_D32_FLOAT)) {
        return false;
    }

    // Verify active subrect composition (e.g. DRS 0.75x + oversized DS 3072/3840).
    const XrBlitUvRect fov{0.1f, 0.2f, 0.8f, 0.6f};
    const auto composed = ComposeDepthUvRect({0.0f, 0.0f, 0.8f, 0.75f}, fov);
    return Near(composed.uOffset, 0.08f, 1.0e-5f) &&
           Near(composed.vOffset, 0.15f, 1.0e-5f) &&
           Near(composed.uScale, 0.64f, 1.0e-5f) &&
           Near(composed.vScale, 0.45f, 1.0e-5f);
}

bool ValidateKatanaCullingFrustumLayout(std::span<const std::byte, 0x80> frustum,
                                        std::array<std::array<float, 4>, 6>& planes) noexcept {
    std::memcpy(planes.data(), frustum.data(), sizeof(planes));
    std::array<std::uint8_t, 24> signBytes{};
    std::memcpy(signBytes.data(), frustum.data() + 0x60, signBytes.size());
    for (std::size_t i = 0; i < 6; ++i) {
        const float len = std::sqrt(planes[i][0] * planes[i][0] + planes[i][1] * planes[i][1] +
                                    planes[i][2] * planes[i][2]);
        if (!Near(len, 1.0f, 1.0e-4f)) return false;
        const std::uint8_t sx = planes[i][0] < 0.0f ? 1u : 0u;
        const std::uint8_t sy = planes[i][1] < 0.0f ? 1u : 0u;
        const std::uint8_t sz = planes[i][2] < 0.0f ? 1u : 0u;
        if (signBytes[i * 4 + 0] != sx || signBytes[i * 4 + 1] != sy ||
            signBytes[i * 4 + 2] != sz || signBytes[i * 4 + 3] != 0u) {
            return false;
        }
    }
    return true;
}

float MaxKatanaFrustumPlaneDistance(const std::array<std::array<float, 4>, 6>& planes,
                                    const XMFLOAT3& worldPt) noexcept {
    float maxDist = -std::numeric_limits<float>::infinity();
    for (const auto& p : planes) {
        const float d = p[0] * worldPt.x + p[1] * worldPt.y + p[2] * worldPt.z + p[3];
        maxDist = std::fmax(maxDist, d);
    }
    return maxDist;
}

bool TestBinocularUnionCullingFrustum() {
    auto native = MakeNativeReverseDepthCamera(16.0f, 250000.0f);
    const XrPosef anchor{{0.0f, 0.0f, 0.0f, 1.0f}, {0.0f, 0.0f, 0.0f}};
    XMFLOAT4 q{};
    XMStoreFloat4(&q, XMQuaternionRotationRollPitchYaw(0.25f, -0.7f, 0.15f));
    const XrQuaternionf headRot{q.x, q.y, q.z, q.w};
    const XrVector3f headPos{12.3f, 1.7f, -4.5f};

    // Real Quest/VD asymmetric FOVs: Left=[-54,+40], Right=[-40,+54], Vert=[-55,+44].
    const auto makeStereoPair = [&](bool canted) {
        std::array<XrView, 2> eyes{};
        const XrFovf fovs[2]{
            {-54.0f * kDeg, 40.0f * kDeg, 44.0f * kDeg, -55.0f * kDeg},
            {-40.0f * kDeg, 54.0f * kDeg, 44.0f * kDeg, -55.0f * kDeg},
        };
        const XMVECTOR baseQ = XMVectorSet(headRot.x, headRot.y, headRot.z, headRot.w);
        const XMVECTOR rightAxis = XMVector3Rotate(XMVectorSet(1.0f, 0.0f, 0.0f, 0.0f), baseQ);
        for (std::size_t e = 0; e < 2; ++e) {
            const float side = e ? 1.0f : -1.0f;
            XMVECTOR eyeQ = baseQ;
            if (canted) {
                // Toe-out +/- 10 degrees around local Y.
                const XMVECTOR toeQ = XMQuaternionRotationAxis(XMVectorSet(0.0f, 1.0f, 0.0f, 0.0f),
                                                               -side * 10.0f * kDeg);
                eyeQ = XMQuaternionNormalize(XMQuaternionMultiply(toeQ, baseQ));
            }
            XMFLOAT4 eq{};
            XMStoreFloat4(&eq, eyeQ);
            XMFLOAT3 offset{};
            XMStoreFloat3(&offset, XMVectorScale(rightAxis, side * 0.032f));
            eyes[e] = {XR_TYPE_VIEW, nullptr,
                       {{eq.x, eq.y, eq.z, eq.w},
                        {headPos.x + offset.x, headPos.y + offset.y, headPos.z + offset.z}},
                       fovs[e]};
        }
        return eyes;
    };

    for (bool canted : {false, true}) {
        const auto eyes = makeStereoPair(canted);
        const auto built = KatanaEyeCameras::Build(native, anchor, eyes, 100.0f, false);
        if (!built) {
            std::fprintf(stderr, "FAIL: KatanaEyeCameras::Build(canted=%d) failed\n", int(canted));
            return false;
        }
        std::array<std::byte, 0x80> unionFrustum{};
        if (!built->WriteBinocularCullingFrustum(unionFrustum)) {
            std::fprintf(stderr, "FAIL: WriteBinocularCullingFrustum(canted=%d) failed\n", int(canted));
            return false;
        }
        std::array<std::array<float, 4>, 6> unionPlanes{};
        if (!ValidateKatanaCullingFrustumLayout(unionFrustum, unionPlanes)) {
            std::fprintf(stderr, "FAIL: binocular frustum layout/signs invalid (canted=%d)\n", int(canted));
            return false;
        }

        std::array<KatanaCameraBasis, 2> cams{native, native};
        std::array<XMMATRIX, 2> invViews{};
        std::array<XMFLOAT4X4, 2> projs{};
        for (std::size_t e = 0; e < 2; ++e) {
            if (!built->Write(e, cams[e])) return false;
            XMFLOAT4X4 v{};
            std::memcpy(&v, cams[e].data() + 0x80, sizeof(v));
            std::memcpy(&projs[e], cams[e].data() + 0xc0, sizeof(projs[e]));
            invViews[e] = XMMatrixInverse(nullptr, XMLoadFloat4x4(&v));
        }

        const auto unprojectToWorld = [&](std::size_t e, float ndcX, float ndcY, float depth) {
            const float tx = (ndcX + projs[e]._31) / projs[e]._11;
            const float ty = (ndcY + projs[e]._32) / projs[e]._22;
            const XMVECTOR viewPt = XMVectorSet(tx * depth, ty * depth, -depth, 1.0f);
            XMFLOAT3 worldPt{};
            XMStoreFloat3(&worldPt, XMVector4Transform(viewPt, invViews[e]));
            return worldPt;
        };

        // Reproduce the exact right-eye rightmost-edge culling bug on parallel eyes:
        // Left eye's own asymmetric frustum (views[0]+0x3980 before fix) REJECTS a point at +48 deg
        // in Right Eye, while our binocular union frustum ACCEPTS it.
        if (!canted) {
            std::array<std::byte, 64> leftVp{};
            std::memcpy(leftVp.data(), cams[0].data() + 0x100, leftVp.size());
            std::array<std::byte, 0x80> leftOnlyFrustum{};
            std::array<std::array<float, 4>, 6> leftPlanes{};
            if (!WriteKatanaCullingFrustumFromViewProj(leftOnlyFrustum, leftVp) ||
                !ValidateKatanaCullingFrustumLayout(leftOnlyFrustum, leftPlanes)) {
                return false;
            }
            const float tan48 = std::tan(48.0f * kDeg);
            const XMVECTOR rightOuterView = XMVectorSet(tan48 * 500.0f, 0.0f, -500.0f, 1.0f);
            XMFLOAT3 rightOuterWorld{};
            XMStoreFloat3(&rightOuterWorld, XMVector4Transform(rightOuterView, invViews[1]));
            if (MaxKatanaFrustumPlaneDistance(leftPlanes, rightOuterWorld) <= 0.0f) {
                std::fprintf(stderr, "FAIL: expected left-only frustum to reject +48 deg right-eye point\n");
                return false;
            }
            if (MaxKatanaFrustumPlaneDistance(unionPlanes, rightOuterWorld) > 0.0f) {
                std::fprintf(stderr, "FAIL: binocular union frustum rejected +48 deg right-eye point\n");
                return false;
            }
        }

        // Every point across BOTH eyes' asymmetric frustums from near to far MUST test inside.
        for (std::size_t e = 0; e < 2; ++e) {
            for (float d : {16.2f, 25.0f, 100.0f, 500.0f, 5000.0f, 249800.0f}) {
                const float tol = d > 10000.0f ? 0.1f : 0.0f;
                for (float nx : {-0.995f, -0.5f, 0.0f, 0.5f, 0.995f}) {
                    for (float ny : {-0.995f, 0.0f, 0.995f}) {
                        const XMFLOAT3 wp = unprojectToWorld(e, nx, ny, d);
                        const float dist = MaxKatanaFrustumPlaneDistance(unionPlanes, wp);
                        if (dist > tol) {
                            std::fprintf(stderr,
                                         "FAIL: canted=%d eye=%zu d=%g ndc=(%g,%g) clipped by %g\n",
                                         int(canted), e, d, nx, ny, dist);
                            return false;
                        }
                    }
                }
            }
        }

        // Exterior points (behind camera, far outside +78 deg, beyond far plane) MUST still be culled.
        XMFLOAT3 behindWorld{};
        XMStoreFloat3(&behindWorld, XMVector4Transform(XMVectorSet(0.0f, 0.0f, +500.0f, 1.0f), invViews[0]));
        XMFLOAT3 farRightWorld{};
        XMStoreFloat3(&farRightWorld,
                      XMVector4Transform(XMVectorSet(std::tan(78.0f * kDeg) * 500.0f, 0.0f, -500.0f, 1.0f),
                                         invViews[1]));
        XMFLOAT3 beyondFarWorld{};
        XMStoreFloat3(&beyondFarWorld, XMVector4Transform(XMVectorSet(0.0f, 0.0f, -320000.0f, 1.0f), invViews[0]));
        if (MaxKatanaFrustumPlaneDistance(unionPlanes, behindWorld) <= 100.0f ||
            MaxKatanaFrustumPlaneDistance(unionPlanes, farRightWorld) <= 10.0f ||
            MaxKatanaFrustumPlaneDistance(unionPlanes, beyondFarWorld) <= 1000.0f) {
            std::fprintf(stderr, "FAIL: binocular union frustum failed to cull exterior test points (canted=%d)\n",
                         int(canted));
            return false;
        }
        std::array<std::byte, 0x140> unionFields{};
        if (!built->BuildBinocularCullingCameraFields(unionFields, 1.25f)) {
            std::fprintf(stderr, "FAIL: BuildBinocularCullingCameraFields(canted=%d) failed\n", int(canted));
            return false;
        }
        std::array<std::byte, 0x80> occlFrustum{};
        std::array<std::array<float, 4>, 6> occlPlanes{};
        if (!WriteKatanaCullingFrustumFromViewProj(
                occlFrustum, std::span<const std::byte, 64>{unionFields.data() + 0xf0, 64}) ||
            !ValidateKatanaCullingFrustumLayout(occlFrustum, occlPlanes)) {
            std::fprintf(stderr, "FAIL: binocular OcclUpdateAll frustum invalid (canted=%d)\n", int(canted));
            return false;
        }
        if (MaxKatanaFrustumPlaneDistance(occlPlanes, behindWorld) <= 100.0f) {
            std::fprintf(stderr, "FAIL: binocular OcclUpdateAll frustum did not cull behind camera\n");
            return false;
        }
    }
    return true;
}

bool TestAsymmetricRadialBlurCenterNdc() {
    const std::array<XrFovf, 2> fovs{{
        {-54.0f * kDeg, 40.0f * kDeg, 44.0f * kDeg, -55.0f * kDeg},
        {-40.0f * kDeg, 54.0f * kDeg, 44.0f * kDeg, -55.0f * kDeg},
    }};
    std::array<float, 2> centerX{};
    std::array<float, 2> centerY{};
    for (std::size_t e = 0; e < 2; ++e) {
        const XMFLOAT4X4 proj = MakeAsymmetricReverseDepthProj(fovs[e]);
        std::array<std::byte, 64> projBytes{};
        std::memcpy(projBytes.data(), &proj, sizeof(proj));

        // Optical axis (0, 0, -100, 1) projected through P gives exact expected NDC center.
        const XMVECTOR clip = XMVector4Transform(XMVectorSet(0.0f, 0.0f, -100.0f, 1.0f), XMLoadFloat4x4(&proj));
        const float expectedX = XMVectorGetX(clip) / XMVectorGetW(clip);
        const float expectedY = XMVectorGetY(clip) / XMVectorGetW(clip);

        float outX = 0.0f;
        float outY = 0.0f;
        if (!ComputeKatanaAsymmetricRadialBlurCenterNdc(projBytes, 0.0f, 0.0f, outX, outY) ||
            !Near(outX, expectedX, 1.0e-5f) || !Near(outY, expectedY, 1.0e-5f)) {
            std::fprintf(stderr, "FAIL: radial blur center eye %zu got (%g,%g) expected (%g,%g)\n",
                         e, outX, outY, expectedX, expectedY);
            return false;
        }
        centerX[e] = outX;
        centerY[e] = outY;

        // Non-zero authored NDC offset preserves relative offset from optical axis.
        float shiftedX = 0.0f;
        float shiftedY = 0.0f;
        if (!ComputeKatanaAsymmetricRadialBlurCenterNdc(projBytes, 0.2f, -0.1f, shiftedX, shiftedY) ||
            !Near(shiftedX, 0.2f + expectedX, 1.0e-5f) || !Near(shiftedY, -0.1f + expectedY, 1.0e-5f)) {
            return false;
        }
    }
    // Left eye optical center shifts right (+0.2425), Right eye shifts left (-0.2425), both shift up (+0.1932).
    if (centerX[0] < 0.20f || centerX[1] > -0.20f || !Near(centerX[0], -centerX[1], 1.0e-5f) ||
        centerY[0] < 0.15f || !Near(centerY[0], centerY[1], 1.0e-5f)) {
        return false;
    }

    // Symmetric projection must return false (no-op).
    const XMFLOAT4X4 symProj = MakeAsymmetricReverseDepthProj({-45.0f * kDeg, 45.0f * kDeg, 45.0f * kDeg, -45.0f * kDeg});
    std::array<std::byte, 64> symBytes{};
    std::memcpy(symBytes.data(), &symProj, sizeof(symProj));
    float dummyX = 0.0f, dummyY = 0.0f;
    if (ComputeKatanaAsymmetricRadialBlurCenterNdc(symBytes, 0.0f, 0.0f, dummyX, dummyY)) {
        return false;
    }
    return true;
}

bool TestPreservedProjectionAsymmetricEquivalence() {
    auto native = MakeNativeReverseDepthCamera(16.0f, 250000.0f, 56.1f);
    XMFLOAT4X4 authProj{};
    std::memcpy(&authProj, native.data() + 0xc0, sizeof(authProj));

    const XrPosef anchor{{0.0f, 0.0f, 0.0f, 1.0f}, {0.0f, 0.0f, 0.0f}};
    const std::array<XrView, 2> eyes{{
        {XR_TYPE_VIEW, nullptr, {{0.0f, 0.0f, 0.0f, 1.0f}, {-0.032f, 0.0f, 0.0f}},
         {-54.0f * kDeg, 40.0f * kDeg, 44.0f * kDeg, -55.0f * kDeg}},
        {XR_TYPE_VIEW, nullptr, {{0.0f, 0.0f, 0.0f, 1.0f}, {+0.032f, 0.0f, 0.0f}},
         {-40.0f * kDeg, 54.0f * kDeg, 44.0f * kDeg, -55.0f * kDeg}},
    }};

    const auto asymPair = KatanaEyeCameras::BuildPreservingProjection(native, anchor, eyes, 100.0f, false);
    const auto symPair = KatanaEyeCameras::BuildPreservingProjection(native, anchor, eyes, 100.0f, true);
    if (!asymPair || !symPair) {
        std::fprintf(stderr, "FAIL: BuildPreservingProjection failed\n");
        return false;
    }

    for (std::size_t e = 0; e < 2; ++e) {
        auto asymCam = native;
        auto symCam = native;
        if (!asymPair->Write(e, asymCam) || !symPair->Write(e, symCam)) {
            return false;
        }
        XMFLOAT4X4 pAsym{}, pSym{};
        std::memcpy(&pAsym, asymCam.data() + 0xc0, sizeof(pAsym));
        std::memcpy(&pSym, symCam.data() + 0xc0, sizeof(pSym));

        // Symmetric mode preserves authored _11/_22 and keeps _31 == _32 == 0.
        if (pSym._11 != authProj._11 || pSym._22 != authProj._22 ||
            pSym._31 != 0.0f || pSym._32 != 0.0f) {
            std::fprintf(stderr, "FAIL: symmetric BuildPreservingProjection modified authored lens\n");
            return false;
        }

        // Asymmetric mode must match symmetric render + OpenXR UV crop pixel-for-pixel.
        const auto crop = ComputeSymmetricFovUvRect(eyes[e].fov);
        const XMFLOAT4X4 fullAsym = MakeAsymmetricReverseDepthProj(eyes[e].fov);
        if (!Near(pAsym._31, fullAsym._31, 1.0e-5f) || !Near(pAsym._32, fullAsym._32, 1.0e-5f)) {
            std::fprintf(stderr, "FAIL: preserved projection optical axis shift mismatch\n");
            return false;
        }

        for (float vx : {-120.0f, -45.0f, 0.0f, 45.0f, 120.0f}) {
            for (float vy : {-80.0f, -25.0f, 0.0f, 25.0f, 80.0f}) {
                const auto pt = XMVectorSet(vx, vy, -200.0f, 1.0f);
                const auto cSym = XMVector4Transform(pt, XMLoadFloat4x4(&pSym));
                const float uSym = 0.5f + 0.5f * (XMVectorGetX(cSym) / XMVectorGetW(cSym));
                const float vSym = 0.5f - 0.5f * (XMVectorGetY(cSym) / XMVectorGetW(cSym));
                const float uMainSwap = (uSym - crop.uOffset) / crop.uScale;
                const float vMainSwap = (vSym - crop.vOffset) / crop.vScale;

                const auto cAsym = XMVector4Transform(pt, XMLoadFloat4x4(&pAsym));
                const float uAsymSwap = 0.5f + 0.5f * (XMVectorGetX(cAsym) / XMVectorGetW(cAsym));
                const float vAsymSwap = 0.5f - 0.5f * (XMVectorGetY(cAsym) / XMVectorGetW(cAsym));

                if (!Near(uAsymSwap, uMainSwap, 1.0e-5f) || !Near(vAsymSwap, vMainSwap, 1.0e-5f)) {
                    std::fprintf(stderr,
                                 "FAIL: View 1 crop equivalence eye %zu (%g,%g): asym=(%g,%g) main=(%g,%g)\n",
                                 e, vx, vy, uAsymSwap, vAsymSwap, uMainSwap, vMainSwap);
                    return false;
                }
            }
        }
    }

    // Symmetric FOV produces identical projection in asymmetric and symmetric modes.
    const std::array<XrView, 2> symFovEyes{{
        {XR_TYPE_VIEW, nullptr, {{0.0f, 0.0f, 0.0f, 1.0f}, {-0.032f, 0.0f, 0.0f}},
         {-45.0f * kDeg, 45.0f * kDeg, 45.0f * kDeg, -45.0f * kDeg}},
        {XR_TYPE_VIEW, nullptr, {{0.0f, 0.0f, 0.0f, 1.0f}, {+0.032f, 0.0f, 0.0f}},
         {-45.0f * kDeg, 45.0f * kDeg, 45.0f * kDeg, -45.0f * kDeg}},
    }};
    const auto symFovAsym = KatanaEyeCameras::BuildPreservingProjection(native, anchor, symFovEyes, 100.0f, false);
    if (!symFovAsym) return false;
    auto symFovCam = native;
    if (!symFovAsym->Write(0, symFovCam)) return false;
    XMFLOAT4X4 pSymFov{};
    std::memcpy(&pSymFov, symFovCam.data() + 0xc0, sizeof(pSymFov));
    return Near(pSymFov._11, authProj._11, 1.0e-5f) && Near(pSymFov._22, authProj._22, 1.0e-5f) &&
           Near(pSymFov._31, 0.0f, 1.0e-5f) && Near(pSymFov._32, 0.0f, 1.0e-5f);
}

bool TestComposite2RadialBlurViewportShift() {
    const std::array<XrFovf, 2> fovs{{
        {-54.0f * kDeg, 40.0f * kDeg, 44.0f * kDeg, -55.0f * kDeg},
        {-40.0f * kDeg, 54.0f * kDeg, 44.0f * kDeg, -55.0f * kDeg},
    }};
    struct ViewportCase {
        float uOff;
        float vOff;
        float uScale;
        float vScale;
    };
    // Cover version < 4 (identity 0,0,1,1) and version >= 4 with DRS / subrect viewport.
    const std::array<ViewportCase, 3> cases{{
        {0.0f, 0.0f, 1.0f, 1.0f},
        {0.0f, 0.0f, 0.75f, 0.80f},
        {0.05f, 0.10f, 0.70f, 0.65f},
    }};

    for (std::size_t e = 0; e < 2; ++e) {
        const XMFLOAT4X4 proj = MakeAsymmetricReverseDepthProj(fovs[e]);
        std::array<std::byte, 64> projBytes{};
        std::memcpy(projBytes.data(), &proj, sizeof(proj));

        // Optical axis ray (0,0,-100) -> asymmetric NDC (-P._31, -P._32) -> UV ((1-P._31)/2, (1+P._32)/2).
        const float optU = 0.5f * (1.0f - proj._31);
        const float optV = 0.5f * (1.0f + proj._32);

        for (const auto& vp : cases) {
            // Replicate Katana's exact version>=4 overwrite at 0x1428A6704..0x1428A6752 for authored (0,0).
            const float rawX = 0.0f;
            const float rawY = 0.0f;
            float cbCenterX = ((rawX + 1.0f) * vp.uScale + 2.0f * vp.uOff) - 1.0f;
            float cbCenterY = ((1.0f - rawY) * vp.vScale + 2.0f * vp.vOff) - 1.0f;
            if (!ShiftKatanaAsymmetricComposite2RadialBlurCenter(
                    projBytes, vp.uScale, vp.vScale, cbCenterX, cbCenterY)) {
                std::fprintf(stderr, "FAIL: ShiftKatanaAsymmetricComposite2RadialBlurCenter failed\n");
                return false;
            }
            // In Composite2 PS (b7_n319_Apply_PS_97888393731f8425):
            //   dir = (2*v1.xy - 1) - cb2[8].xy; must vanish at the DRS-mapped optical axis UV!
            const float shaderOptU = vp.uOff + optU * vp.uScale;
            const float shaderOptV = vp.vOff + optV * vp.vScale;
            const float dirX = (2.0f * shaderOptU - 1.0f) - cbCenterX;
            const float dirY = (2.0f * shaderOptV - 1.0f) - cbCenterY;
            if (std::fabs(dirX) > 1.0e-5f || std::fabs(dirY) > 1.0e-5f) {
                std::fprintf(stderr,
                             "FAIL: Composite2 radial blur optical axis residual eye %zu scale=(%g,%g): (%g,%g)\n",
                             e, vp.uScale, vp.vScale, dirX, dirY);
                return false;
            }
        }
    }

    // Symmetric projection must be a no-op.
    const XMFLOAT4X4 symProj = MakeAsymmetricReverseDepthProj(
        {-45.0f * kDeg, 45.0f * kDeg, 45.0f * kDeg, -45.0f * kDeg});
    std::array<std::byte, 64> symBytes{};
    std::memcpy(symBytes.data(), &symProj, sizeof(symProj));
    float cx = 0.1f, cy = -0.2f;
    if (ShiftKatanaAsymmetricComposite2RadialBlurCenter(symBytes, 0.75f, 0.75f, cx, cy) ||
        cx != 0.1f || cy != -0.2f) {
        return false;
    }
    return true;
}

bool TestStabilizeKatanaShadowCamera() {
    auto native = MakeNativeReverseDepthCamera();
    std::array<std::byte, 48> gameplayEyeAtUp{};
    std::memcpy(gameplayEyeAtUp.data(), native.data() + 0x10, 48);

    const XrPosef anchor{{0.0f, 0.0f, 0.0f, 1.0f}, {0.0f, 0.0f, 0.0f}};
    const XrFovf asymFov{-52.0f * kDeg, 38.0f * kDeg, 40.0f * kDeg, -50.0f * kDeg};

    auto makeExtendedEyeCam = [&](float pitchDeg, float yawDeg, float rollDeg,
                                  XrVector3f posMeters, bool asymmetricProj) {
        std::array<std::byte, 0x162> buf{};
        std::memcpy(buf.data(), native.data(), native.size());
        const XMVECTOR q = XMQuaternionRotationRollPitchYaw(
            pitchDeg * kDeg, yawDeg * kDeg, rollDeg * kDeg);
        XrQuaternionf orient{};
        XMStoreFloat4(reinterpret_cast<XMFLOAT4*>(&orient), q);
        const XrView eye{XR_TYPE_VIEW, nullptr, {orient, posMeters}, asymFov};
        if (!ApplyKatanaEye(buf, anchor, eye, 100.0f, nullptr, !asymmetricProj)) {
            buf.fill(std::byte{0});
            return buf;
        }
        const float bogusRoll = 0.25f;
        std::memcpy(buf.data() + 0x150, &bogusRoll, sizeof(bogusRoll));
        buf[0x160] = std::byte{0};
        buf[0x161] = std::byte{0};
        return buf;
    };

    // 1. Baseline symmetric HMD camera (zero pitch/yaw/roll).
    auto baseSym = makeExtendedEyeCam(0.0f, 0.0f, 0.0f, {-0.032f, 0.0f, 0.0f}, false);
    if (!StabilizeKatanaShadowCamera(baseSym, gameplayEyeAtUp)) {
        std::fprintf(stderr, "FAIL: StabilizeKatanaShadowCamera failed on baseline\n");
        return false;
    }

    // Roll cleared and viewDirty/projDirty armed for Katana's shadow builder.
    float outRoll = 1.0f;
    std::memcpy(&outRoll, baseSym.data() + 0x150, sizeof(outRoll));
    if (outRoll != 0.0f || baseSym[0x160] != std::byte{1} || baseSym[0x161] != std::byte{1}) {
        std::fprintf(stderr, "FAIL: shadow roll/dirty flags not set\n");
        return false;
    }

    // Projection strictly symmetric (_31 == 0, _32 == 0) with tight, flatscreen-density-
    // preserving cuboid bounds (tanX in [1.35, 1.45], tanY <= 0.78) instead of the old
    // 1.80x / 1.45x bloat that caused 4x-5x SlopeScaledDepthBias soldier-shadow erosion.
    XMFLOAT4X4 baseProj{};
    std::memcpy(&baseProj, baseSym.data() + 0xc0, sizeof(baseProj));
    if (baseProj._31 != 0.0f || baseProj._32 != 0.0f) {
        std::fprintf(stderr, "FAIL: stabilized shadow projection is not symmetric\n");
        return false;
    }
    const float stabTanX = 1.0f / baseProj._11;
    const float stabTanY = 1.0f / baseProj._22;
    const float rawMaxTanX = std::tan(52.0f * kDeg);
    if (stabTanX < rawMaxTanX || stabTanX > 1.46f || !Near(stabTanX, 1.35f, 1.0e-4f) ||
        !Near(stabTanY, 0.78f, 1.0e-4f)) {
        std::fprintf(stderr, "FAIL: stabilized shadow cuboid out of tight bounds: tan=(%g,%g) rawX=%g\n",
                     stabTanX, stabTanY, rawMaxTanX);
        return false;
    }

    // Strict idempotency: re-applying StabilizeKatanaShadowCamera to an already-stabilized
    // camera MUST NOT double-inflate shadowTanX/shadowTanY or drift the projection!
    auto secondPass = baseSym;
    if (!StabilizeKatanaShadowCamera(secondPass, gameplayEyeAtUp) ||
        std::memcmp(secondPass.data() + 0x10, baseSym.data() + 0x10, 0x140) != 0) {
        std::fprintf(stderr, "FAIL: StabilizeKatanaShadowCamera is not idempotent on repeated call\n");
        return false;
    }

    // 2. Wild HMD pitch (-40..+40 deg), roll (-30..+30 deg), micro-yaw (+/-4.5 deg),
    //    and seated head bobbing (0.35 m) MUST produce BIT-IDENTICAL shadow cameras!
    const std::array<std::array<float, 3>, 5> poses{{
        {-40.0f, 0.0f, 0.0f},
        {+38.0f, 0.0f, 0.0f},
        {-25.0f, +4.0f, +28.0f},
        {+20.0f, -4.5f, -25.0f},
        {-55.0f, +3.0f, +15.0f},
    }};
    for (const auto& p : poses) {
        auto cam = makeExtendedEyeCam(p[0], p[1], p[2], {0.25f, -0.20f, 0.15f}, false);
        if (!StabilizeKatanaShadowCamera(cam, gameplayEyeAtUp)) {
            std::fprintf(stderr, "FAIL: StabilizeKatanaShadowCamera failed for pitch=%g\n", p[0]);
            return false;
        }
        if (std::memcmp(cam.data() + 0x10, baseSym.data() + 0x10, 0x140) != 0) {
            std::fprintf(stderr, "FAIL: shadow camera drifted under pitch=%g yaw=%g roll=%g\n",
                         p[0], p[1], p[2]);
            return false;
        }
    }

    // 3. Asymmetric (agy) vs Symmetric (main) VR projections MUST produce identical shadow cameras!
    auto asymCam = makeExtendedEyeCam(-30.0f, +3.0f, -20.0f, {-0.032f, 0.0f, 0.0f}, true);
    if (!StabilizeKatanaShadowCamera(asymCam, gameplayEyeAtUp)) {
        std::fprintf(stderr, "FAIL: StabilizeKatanaShadowCamera failed on asymmetric input\n");
        return false;
    }
    XMFLOAT4X4 asymStabProj{};
    std::memcpy(&asymStabProj, asymCam.data() + 0xc0, sizeof(asymStabProj));
    if (!Near(asymStabProj._11, baseProj._11, 1.0e-5f) ||
        !Near(asymStabProj._22, baseProj._22, 1.0e-5f) ||
        asymStabProj._31 != 0.0f || asymStabProj._32 != 0.0f) {
        std::fprintf(stderr, "FAIL: SYM vs ASYM shadow projection mismatch: (%g,%g) vs (%g,%g)\n",
                     asymStabProj._11, asymStabProj._22, baseProj._11, baseProj._22);
        return false;
    }

    // 4. Mid-ramp (15 deg yaw, t=0.5 of 5..25 deg C1 Hermite ramp, max slope 1.68x,
    //    max lag 7.1 deg) smoothly tracks, and full 90 deg turn tracks 100% horizontally
    //    while keeping pitch locked to gameplayPitch.
    auto midTurn = makeExtendedEyeCam(+20.0f, +15.0f, -15.0f, {0.0f, 0.0f, 0.0f}, false);
    if (!StabilizeKatanaShadowCamera(midTurn, gameplayEyeAtUp)) {
        std::fprintf(stderr, "FAIL: StabilizeKatanaShadowCamera failed on 15 deg mid-ramp\n");
        return false;
    }
    XMFLOAT4 gpEye{}, gpAt{}, midEye{}, midAt{}, turnEye{}, turnAt{};
    std::memcpy(&gpEye, gameplayEyeAtUp.data(), 16);
    std::memcpy(&gpAt, gameplayEyeAtUp.data() + 16, 16);
    std::memcpy(&midEye, midTurn.data() + 0x10, 16);
    std::memcpy(&midAt, midTurn.data() + 0x20, 16);
    const XMVECTOR gpFwd = XMVector3Normalize(XMVectorSubtract(XMLoadFloat4(&gpAt), XMLoadFloat4(&gpEye)));
    const XMVECTOR midFwd = XMVector3Normalize(XMVectorSubtract(XMLoadFloat4(&midAt), XMLoadFloat4(&midEye)));
    const float midDotH = XMVectorGetX(gpFwd) * XMVectorGetX(midFwd) +
                          XMVectorGetZ(gpFwd) * XMVectorGetZ(midFwd);
    const float midCrossH = XMVectorGetZ(gpFwd) * XMVectorGetX(midFwd) -
                            XMVectorGetX(gpFwd) * XMVectorGetZ(midFwd);
    const float midAppliedDeg = std::fabs(std::atan2(midCrossH, midDotH)) / kDeg;
    // t=0.5 of C1 Hermite on [5, 25] => 0.25 * (55 - 15) = 10.0 deg.
    if (!Near(midAppliedDeg, 10.0f, 0.15f)) {
        std::fprintf(stderr, "FAIL: shadow mid-ramp yaw=%g deg expected 10.0 deg\n", midAppliedDeg);
        return false;
    }

    auto turned = makeExtendedEyeCam(+35.0f, +90.0f, -20.0f, {0.0f, 0.0f, 0.0f}, false);
    if (!StabilizeKatanaShadowCamera(turned, gameplayEyeAtUp)) {
        std::fprintf(stderr, "FAIL: StabilizeKatanaShadowCamera failed on 90 deg turn\n");
        return false;
    }
    std::memcpy(&turnEye, turned.data() + 0x10, 16);
    std::memcpy(&turnAt, turned.data() + 0x20, 16);
    const XMVECTOR turnFwd = XMVector3Normalize(XMVectorSubtract(XMLoadFloat4(&turnAt), XMLoadFloat4(&turnEye)));
    const float gpY = XMVectorGetY(gpFwd);
    const float turnY = XMVectorGetY(turnFwd);
    if (!Near(turnY, gpY, 1.0e-4f)) {
        std::fprintf(stderr, "FAIL: 90-deg turn leaked pitch (got Y=%g expected %g)\n", turnY, gpY);
        return false;
    }
    // Horizontal forward rotated ~90 deg from gameplay forward (dotH ~ 0).
    const float dotH = XMVectorGetX(gpFwd) * XMVectorGetX(turnFwd) +
                       XMVectorGetZ(gpFwd) * XMVectorGetZ(turnFwd);
    if (std::fabs(dotH) > 1.0e-3f) {
        std::fprintf(stderr, "FAIL: 90-deg roomscale yaw did not track horizontally (dotH=%g)\n", dotH);
        return false;
    }

    // 5. Large roomscale walk (> 1.0 m = 100 units) smoothly follows excess position.
    auto walked = makeExtendedEyeCam(0.0f, 0.0f, 0.0f, {2.5f, 0.0f, 0.0f}, false);
    if (!StabilizeKatanaShadowCamera(walked, gameplayEyeAtUp)) {
        return false;
    }
    XMFLOAT4 walkEye{};
    std::memcpy(&walkEye, walked.data() + 0x10, 16);
    const float movedDist = XMVectorGetX(XMVector3Length(
        XMVectorSubtract(XMLoadFloat4(&walkEye), XMLoadFloat4(&gpEye))));
    if (!Near(movedDist, 150.0f, 1.0e-2f)) {
        std::fprintf(stderr, "FAIL: roomscale translation excess mismatch (got %g expected 150)\n", movedDist);
        return false;
    }

    // 6. ShadowMaster mode (markDirty=false) stabilizes view/proj and clears roll
    //    without arming dirty flags, and its modified view matrix no longer matches
    //    the original rendered eye view matrix in KatanaPostBuildLightCameraCache.
    auto masterCam = makeExtendedEyeCam(-30.0f, +10.0f, +20.0f, {-0.032f, 0.0f, 0.0f}, true);
    KatanaPostBuildLightCameraCache cache{};
    cache.RecordView(0x1000u, 0x2000u, true, gameplayEyeAtUp,
                     std::span<const std::byte>{masterCam.data() + 0x80, 64});
    std::array<std::byte, 48> lookedUp{};
    // Heap pointer hit.
    if (!cache.TryLookupViewOrMatrix(0x1000u, std::span<const std::byte, 64>{masterCam.data() + 0x80, 64}, lookedUp) ||
        lookedUp != gameplayEyeAtUp) {
        std::fprintf(stderr, "FAIL: TryLookupViewOrMatrix heap hit failed\n");
        return false;
    }
    // Unstabilized stack copy hit by 64-byte view matrix.
    lookedUp.fill(std::byte{0});
    if (!cache.TryLookupViewOrMatrix(0x9999u, std::span<const std::byte, 64>{masterCam.data() + 0x80, 64}, lookedUp) ||
        lookedUp != gameplayEyeAtUp) {
        std::fprintf(stderr, "FAIL: TryLookupViewOrMatrix stack-copy matrix hit failed\n");
        return false;
    }
    if (!StabilizeKatanaShadowCamera(masterCam, gameplayEyeAtUp, false)) {
        std::fprintf(stderr, "FAIL: StabilizeKatanaShadowCamera(markDirty=false) failed\n");
        return false;
    }
    float masterRoll = 1.0f;
    std::memcpy(&masterRoll, masterCam.data() + 0x150, sizeof(masterRoll));
    if (masterRoll != 0.0f || masterCam[0x160] != std::byte{0} || masterCam[0x161] != std::byte{0}) {
        std::fprintf(stderr, "FAIL: markDirty=false left roll/dirty flags wrong\n");
        return false;
    }
    // Already-stabilized stack copy must NOT re-match by matrix (prevents double 1.15x pad).
    if (cache.TryLookupViewOrMatrix(0x9999u, std::span<const std::byte, 64>{masterCam.data() + 0x80, 64}, lookedUp)) {
        std::fprintf(stderr, "FAIL: already-stabilized stack copy re-matched rendered view matrix\n");
        return false;
    }

    return true;
}

bool TestPreservedProjectionOldEffectMaxTan() {
    auto view1 = MakeNativeReverseDepthCamera(16.0f, 250000.0f, 56.1f);
    float origVfov = 0.0f;
    float origAspect = 0.0f;
    std::memcpy(&origVfov, view1.data() + 0x148, sizeof(origVfov));
    std::memcpy(&origAspect, view1.data() + 0x14c, sizeof(origAspect));
    const float origTanY = std::tan(origVfov * 0.5f);
    const float origTanX = origTanY * origAspect;

    const XrPosef anchor{{0.0f, 0.0f, 0.0f, 1.0f}, {0.0f, 0.0f, 0.0f}};
    const std::array<XrView, 2> eyes{{
        {XR_TYPE_VIEW, nullptr, {{0.0f, 0.0f, 0.0f, 1.0f}, {-0.032f, 0.0f, 0.0f}},
         {-54.0f * kDeg, 40.0f * kDeg, 44.0f * kDeg, -55.0f * kDeg}},
        {XR_TYPE_VIEW, nullptr, {{0.0f, 0.0f, 0.0f, 1.0f}, {+0.032f, 0.0f, 0.0f}},
         {-40.0f * kDeg, 54.0f * kDeg, 44.0f * kDeg, -55.0f * kDeg}},
    }};
    const auto built = KatanaEyeCameras::BuildPreservingProjection(view1, anchor, eyes, 100.0f, false);
    if (!built) {
        std::fprintf(stderr, "FAIL: BuildPreservingProjection failed\n");
        return false;
    }
    for (std::size_t e = 0; e < 2; ++e) {
        auto cam = view1;
        if (!built->Write(e, cam)) {
            return false;
        }
        float asymVfov = 0.0f;
        float asymAspect = 0.0f;
        std::memcpy(&asymVfov, cam.data() + 0x148, sizeof(asymVfov));
        std::memcpy(&asymAspect, cam.data() + 0x14c, sizeof(asymAspect));
        const float symTanY = std::tan(asymVfov * 0.5f);
        const float symTanX = symTanY * asymAspect;
        float maxTanX = 0.0f;
        float maxTanY = 0.0f;
        if (!ComputeKatanaAsymmetricMaxTan({cam.data() + 0xc0, 64}, maxTanX, maxTanY)) {
            std::fprintf(stderr, "FAIL: ComputeKatanaAsymmetricMaxTan failed on View 1 eye %zu\n", e);
            return false;
        }
        // Symmetric (vfov, aspect) shrinks below authored outer edges, while
        // ComputeKatanaAsymmetricMaxTan recovers the exact authored outer tangents.
        if (!(symTanX < origTanX * 0.9f && symTanY < origTanY * 0.9f) ||
            !Near(maxTanX, origTanX, 1.0e-4f) || !Near(maxTanY, origTanY, 1.0e-4f)) {
            std::fprintf(stderr,
                         "FAIL: View 1 eye %zu maxTan mismatch: got (%g,%g) orig (%g,%g) sym (%g,%g)\n",
                         e, maxTanX, maxTanY, origTanX, origTanY, symTanX, symTanY);
            return false;
        }
    }
    return true;
}

bool TestComposite2LimbDarkenningParity() {
    auto makeProj = [](float degLeft, float degRight, float degUp, float degDown) {
        const float l = std::tan(degLeft * kDeg);
        const float r = std::tan(degRight * kDeg);
        const float t = std::tan(degUp * kDeg);
        const float b = std::tan(degDown * kDeg);
        XMFLOAT4X4 p{};
        p._11 = 2.0f / (r - l);
        p._22 = 2.0f / (t - b);
        p._31 = (r + l) / (r - l);
        p._32 = (t + b) / (t - b);
        p._33 = 16.0f / (250000.0f - 16.0f);
        p._34 = -1.0f;
        p._43 = (16.0f * 250000.0f) / (250000.0f - 16.0f);
        std::array<std::byte, 64> bytes{};
        std::memcpy(bytes.data(), &p, sizeof(p));
        return bytes;
    };

    const auto asymNegY = makeProj(-54.0f, 40.0f, 44.0f, -55.0f);
    const auto asymPosY = makeProj(-40.0f, 54.0f, 55.0f, -44.0f);
    const auto symProj = makeProj(-54.0f, 54.0f, 55.0f, -55.0f);

    // 1. Radial vignette weight neutralization (cb2[5].w)
    {
        float w = 0.65f;
        if (!NeutralizeKatanaStereoLimbDarkenningWeight(asymNegY, w) || w != 0.0f) {
            std::fprintf(stderr, "FAIL: radial LimbDarkenning weight not zeroed on asymmetric proj\n");
            return false;
        }
        w = 0.40f;
        if (!NeutralizeKatanaStereoLimbDarkenningWeight(symProj, w) || w != 0.0f) {
            std::fprintf(stderr, "FAIL: radial LimbDarkenning weight not zeroed on symmetric VR proj\n");
            return false;
        }
        w = 0.0f;
        if (NeutralizeKatanaStereoLimbDarkenningWeight(asymNegY, w)) {
            std::fprintf(stderr, "FAIL: already-zero weight should return false\n");
            return false;
        }
        w = -1.0f;
        if (NeutralizeKatanaStereoLimbDarkenningWeight(asymNegY, w) || w != -1.0f) {
            std::fprintf(stderr, "FAIL: negative engine sentinel weight should remain untouched\n");
            return false;
        }
        std::array<std::byte, 64> badProj{};
        w = 0.5f;
        if (NeutralizeKatanaStereoLimbDarkenningWeight(badProj, w) || w != 0.5f) {
            std::fprintf(stderr, "FAIL: invalid projection should not modify weight\n");
            return false;
        }
    }

    // 2. Vertical vignette exact angle-space parity against Composite2 DXBC PS formula
    //    (b1_n319_Apply_PS_aa75fdeffc279112.dxbc lines 212-252).
    const auto evalVertFactor = [](float coord, float weight, float start, float invSpan, float expVal) {
        if (weight <= 0.0f) return 1.0f;
        const float t = (coord - start) * invSpan;
        if (t >= 1.0f) return 1.0f - weight;
        if (t <= 0.0f) return 1.0f;
        const float fade = 1.0f - std::pow(t, expVal);
        return (fade * fade) * weight + (1.0f - weight);
    };

    const std::array<std::pair<float, float>, 2> viewports{{{0.0f, 1.0f}, {0.10f, 0.80f}}};
    for (const auto& [degUp, degDown] : std::array<std::pair<float, float>, 2>{{{44.0f, -55.0f}, {55.0f, -44.0f}}}) {
        const auto& proj = (degUp < -degDown) ? asymNegY : asymPosY;
        const float tUp = std::tan(degUp * kDeg);
        const float tDown = std::tan(degDown * kDeg);
        const float maxTanY = std::fmax(std::fabs(tUp), std::fabs(tDown));
        for (const auto& [vOff, vScale] : viewports) {
            const float topW = 0.72f;
            const float botW = 0.58f;
            const float origTopStart = (1.0f - (vOff + vScale)) + 0.70f * vScale;
            const float origTopInvSpan = 1.0f / (0.25f * vScale);
            const float origBotStart = vOff + 0.65f * vScale;
            const float origBotInvSpan = 1.0f / (0.30f * vScale);
            float remTopStart = origTopStart;
            float remTopInvSpan = origTopInvSpan;
            float remBotStart = origBotStart;
            float remBotInvSpan = origBotInvSpan;
            if (!RemapKatanaAsymmetricComposite2VerticalLimbDarkenning(
                    proj, vOff, vScale,
                    topW, remTopStart, remTopInvSpan,
                    botW, remBotStart, remBotInvSpan)) {
                std::fprintf(stderr, "FAIL: vertical LimbDarkenning remap failed\n");
                return false;
            }
            for (int i = 0; i <= 24; ++i) {
                const float vAsym = static_cast<float>(i) / 24.0f;
                const float tanY = tUp - vAsym * (tUp - tDown);
                const float vSym = 0.5f * (1.0f - tanY / maxTanY);
                const float r2zAsym = vOff + vScale * vAsym;
                const float r2zSym = vOff + vScale * vSym;

                const float fTopSym = evalVertFactor(1.0f - r2zSym, topW, origTopStart, origTopInvSpan, 1.8f);
                const float fTopAsym = evalVertFactor(1.0f - r2zAsym, topW, remTopStart, remTopInvSpan, 1.8f);
                const float fBotSym = evalVertFactor(r2zSym, botW, origBotStart, origBotInvSpan, 2.2f);
                const float fBotAsym = evalVertFactor(r2zAsym, botW, remBotStart, remBotInvSpan, 2.2f);
                if (!Near(fTopAsym, fTopSym, 1.0e-5f) || !Near(fBotAsym, fBotSym, 1.0e-5f)) {
                    std::fprintf(stderr,
                                 "FAIL: vertical LimbDarkenning mismatch at vAsym=%g (up=%g down=%g vp=%g,%g): "
                                 "top=%g vs %g, bot=%g vs %g\n",
                                 vAsym, degUp, degDown, vOff, vScale, fTopAsym, fTopSym, fBotAsym, fBotSym);
                    return false;
                }
            }
        }
    }

    // Symmetric vertical projection (P._32 == 0) and inactive weights must be no-ops.
    float ts = 0.7f, ti = 4.0f, bs = 0.7f, bi = 4.0f;
    if (RemapKatanaAsymmetricComposite2VerticalLimbDarkenning(symProj, 0.0f, 1.0f, 0.5f, ts, ti, 0.5f, bs, bi) ||
        ts != 0.7f || ti != 4.0f || bs != 0.7f || bi != 4.0f) {
        std::fprintf(stderr, "FAIL: symmetric vertical projection should not remap vertical LimbDarkenning\n");
        return false;
    }
    if (RemapKatanaAsymmetricComposite2VerticalLimbDarkenning(asymNegY, 0.0f, 1.0f, 0.0f, ts, ti, 0.0f, bs, bi)) {
        std::fprintf(stderr, "FAIL: zero vertical weights should return false\n");
        return false;
    }
    return true;
}

bool TestStereoLensFlareAspectAndHalo() {
    auto makeProj = [](float degLeft, float degRight, float degUp, float degDown) {
        const float l = std::tan(degLeft * kDeg);
        const float r = std::tan(degRight * kDeg);
        const float t = std::tan(degUp * kDeg);
        const float b = std::tan(degDown * kDeg);
        XMFLOAT4X4 p{};
        p._11 = 2.0f / (r - l);
        p._22 = 2.0f / (t - b);
        p._31 = (r + l) / (r - l);
        p._32 = (t + b) / (t - b);
        p._33 = 16.0f / (250000.0f - 16.0f);
        p._34 = -1.0f;
        p._43 = (16.0f * 250000.0f) / (250000.0f - 16.0f);
        std::array<std::byte, 64> bytes{};
        std::memcpy(bytes.data(), &p, sizeof(p));
        return bytes;
    };

    // Portrait asymmetric VR eye (e.g. Left eye: L=-52, R=40, U=48, D=-52).
    const auto vrLeft = makeProj(-52.0f, 40.0f, 48.0f, -52.0f);
    const float expectedVrAspect =
        (std::tan(40.0f * kDeg) - std::tan(-52.0f * kDeg)) /
        (std::tan(48.0f * kDeg) - std::tan(-52.0f * kDeg));
    float aspect = 0.0f;
    if (!ComputeKatanaStereoLensFlareAspect(vrLeft, aspect) || !Near(aspect, expectedVrAspect, 1.0e-5f)) {
        std::fprintf(stderr, "FAIL: ComputeKatanaStereoLensFlareAspect mismatch (%g vs %g)\n",
                     aspect, expectedVrAspect);
        return false;
    }

    // Invalid/zero projection must fail cleanly without modifying outAspect.
    std::array<std::byte, 64> badProj{};
    float preserved = 1.7777f;
    if (ComputeKatanaStereoLensFlareAspect(badProj, preserved) || preserved != 1.7777f) {
        std::fprintf(stderr, "FAIL: ComputeKatanaStereoLensFlareAspect accepted invalid projection\n");
        return false;
    }

    // NeutralizeKatanaStereoLensHalo zeroes active LensHaloInfo0 and ignores already-zero / invalid inputs.
    std::array<float, 4> halo{0.35f, 1.2f, 0.8f, 0.05f};
    if (!NeutralizeKatanaStereoLensHalo(vrLeft, halo) ||
        halo[0] != 0.0f || halo[1] != 0.0f || halo[2] != 0.0f || halo[3] != 0.0f) {
        std::fprintf(stderr, "FAIL: NeutralizeKatanaStereoLensHalo did not zero active halo\n");
        return false;
    }
    if (NeutralizeKatanaStereoLensHalo(vrLeft, halo)) {
        std::fprintf(stderr, "FAIL: NeutralizeKatanaStereoLensHalo returned true on already-zero halo\n");
        return false;
    }
    halo = {0.2f, 0.4f, 0.6f, 0.8f};
    if (NeutralizeKatanaStereoLensHalo(badProj, halo) || halo[0] != 0.2f) {
        std::fprintf(stderr, "FAIL: NeutralizeKatanaStereoLensHalo mutated halo on invalid projection\n");
        return false;
    }
    return true;
}

bool TestBuildKatanaFixedBillboardViewPair() {
    auto packEyeAtUp = [](XMFLOAT4 eye, XMFLOAT4 at, XMFLOAT4 up) {
        std::array<std::byte, 48> bytes{};
        std::memcpy(bytes.data(), &eye, sizeof(eye));
        std::memcpy(bytes.data() + 16, &at, sizeof(at));
        std::memcpy(bytes.data() + 32, &up, sizeof(up));
        return bytes;
    };

    // Realistic angled World Map gameplay camera (elevated, pitched ~45 deg downward, zero roll).
    const XMFLOAT4 gpEye{1200.0f, 3500.0f, 4200.0f, 1.0f};
    const XMFLOAT4 gpAt{1200.0f, 500.0f, 1200.0f, 1.0f};
    const XMFLOAT4 gpUp{0.0f, 1.0f, 0.0f, 0.0f};
    const auto gpBytes = packEyeAtUp(gpEye, gpAt, gpUp);

    std::array<std::byte, 64> viewA{};
    std::array<std::byte, 64> invViewA{};
    if (!BuildKatanaFixedBillboardViewPair(gpBytes, viewA, invViewA)) {
        std::fprintf(stderr, "FAIL: BuildKatanaFixedBillboardViewPair failed on valid World Map camera\n");
        return false;
    }

    // Verify exact View * InvView == Identity and InvView row 3 == gpEye.
    XMFLOAT4X4 v{}, iv{};
    std::memcpy(&v, viewA.data(), sizeof(v));
    std::memcpy(&iv, invViewA.data(), sizeof(iv));
    XMFLOAT4X4 prod{};
    XMStoreFloat4x4(&prod, XMLoadFloat4x4(&v) * XMLoadFloat4x4(&iv));
    for (int r = 0; r < 4; ++r) {
        for (int c = 0; c < 4; ++c) {
            const float expected = (r == c) ? 1.0f : 0.0f;
            if (!Near(prod.m[r][c], expected, 1.0e-4f)) {
                std::fprintf(stderr, "FAIL: fixed billboard View*InvView[%d][%d]=%g expected %g\n",
                             r, c, prod.m[r][c], expected);
                return false;
            }
        }
    }
    if (!Near(iv._41, gpEye.x, 1.0e-3f) || !Near(iv._42, gpEye.y, 1.0e-3f) ||
        !Near(iv._43, gpEye.z, 1.0e-3f) || !Near(iv._44, 1.0f, 1.0e-5f)) {
        std::fprintf(stderr, "FAIL: fixed billboard InvView translation mismatch\n");
        return false;
    }
    // Zero roll: right axis (row 0 of InvView) must be horizontal (y == 0).
    if (!Near(iv._12, 0.0f, 1.0e-5f)) {
        std::fprintf(stderr, "FAIL: fixed billboard right axis has roll y=%g\n", iv._12);
        return false;
    }
    // Back axis (row 2 of InvView) must align with normalize(eye - at).
    const float invLen = 1.0f / std::sqrt(3000.0f * 3000.0f + 3000.0f * 3000.0f);
    if (!Near(iv._31, 0.0f, 1.0e-5f) || !Near(iv._32, 3000.0f * invLen, 1.0e-4f) ||
        !Near(iv._33, 3000.0f * invLen, 1.0e-4f)) {
        std::fprintf(stderr, "FAIL: fixed billboard back axis mismatch (%g,%g,%g)\n",
                     iv._31, iv._32, iv._33);
        return false;
    }

    // Strict L/R eye parity and HMD invariance: calling for both eyes yields bit-identical output.
    std::array<std::byte, 64> viewB{};
    std::array<std::byte, 64> invViewB{};
    if (!BuildKatanaFixedBillboardViewPair(gpBytes, viewB, invViewB) ||
        viewA != viewB || invViewA != invViewB) {
        std::fprintf(stderr, "FAIL: fixed billboard view pair not bit-identical across calls\n");
        return false;
    }

    // Straight-down camera (fwd parallel to up) must fall back cleanly to valid orthonormal basis.
    const auto straightDown = packEyeAtUp({0.0f, 5000.0f, 0.0f, 1.0f}, {0.0f, 0.0f, 0.0f, 1.0f},
                                          {0.0f, 1.0f, 0.0f, 0.0f});
    std::array<std::byte, 64> downView{};
    std::array<std::byte, 64> downInvView{};
    if (!BuildKatanaFixedBillboardViewPair(straightDown, downView, downInvView)) {
        std::fprintf(stderr, "FAIL: straight-down camera should fall back to valid orthonormal basis\n");
        return false;
    }

    // Degenerate (eye == at) and NaN inputs must be rejected cleanly.
    const auto degenerate = packEyeAtUp(gpEye, gpEye, gpUp);
    const auto nanInput = packEyeAtUp({std::numeric_limits<float>::quiet_NaN(), 0.0f, 0.0f, 1.0f}, gpAt, gpUp);
    if (BuildKatanaFixedBillboardViewPair(degenerate, downView, downInvView) ||
        BuildKatanaFixedBillboardViewPair(nanInput, downView, downInvView)) {
        std::fprintf(stderr, "FAIL: BuildKatanaFixedBillboardViewPair accepted degenerate/NaN input\n");
        return false;
    }

    // Battle-mode stabilization (fullLock=false): upright cylindrical Plan-A
    // (matching #328 overhead UI) — strictly zero roll (right.y == 0), strictly
    // upright zero pitch (up == (0,1,0), back.y == 0 even when gameplay camera
    // or HMD is pitched steeply), and smooth 1:1 horizontal cyclopean yaw.
    const auto battleGp = packEyeAtUp({0.0f, 200.0f, 500.0f, 1.0f}, {0.0f, 150.0f, 0.0f, 1.0f},
                                      {0.0f, 1.0f, 0.0f, 0.0f});
    std::array<std::byte, 64> bView0{}, bInv0{}, bView25{}, bInv25{}, bView55{}, bInv55{}, bView90{}, bInv90{};
    std::array<std::byte, 48> bEye0{}, bEye25{}, bEye55{}, bEye90{};
    const std::array<float, 3> head0{0.0f, 0.0f, -1.0f};
    // Head turned 25 deg left + pitched steeply 45 deg up -> 1:1 horizontal yaw (25 deg), strictly upright!
    const std::array<float, 3> head25Up{-std::sin(25.0f * kDeg) * std::cos(45.0f * kDeg),
                                        std::sin(45.0f * kDeg),
                                        -std::cos(25.0f * kDeg) * std::cos(45.0f * kDeg)};
    // Head turned 55 deg left -> 1:1 horizontal yaw (55 deg), zero deadzone whip!
    const std::array<float, 3> head55{-std::sin(55.0f * kDeg), 0.3f, -std::cos(55.0f * kDeg)};
    // Head turned 90 deg left + pitched down -> 1:1 horizontal yaw (90 deg), strictly upright!
    const std::array<float, 3> head90{-1.0f, -0.5f, 0.0f};
    if (!BuildKatanaStabilizedBillboardViewPair(battleGp, head0, false, bView0, bInv0, bEye0) ||
        !BuildKatanaStabilizedBillboardViewPair(battleGp, head25Up, false, bView25, bInv25, bEye25) ||
        !BuildKatanaStabilizedBillboardViewPair(battleGp, head55, false, bView55, bInv55, bEye55) ||
        !BuildKatanaStabilizedBillboardViewPair(battleGp, head90, false, bView90, bInv90, bEye90)) {
        std::fprintf(stderr, "FAIL: BuildKatanaStabilizedBillboardViewPair failed in battle mode\n");
        return false;
    }
    XMFLOAT4X4 iv0{}, iv25{}, iv55{}, iv90{};
    std::memcpy(&iv0, bInv0.data(), sizeof(iv0));
    std::memcpy(&iv25, bInv25.data(), sizeof(iv25));
    std::memcpy(&iv55, bInv55.data(), sizeof(iv55));
    std::memcpy(&iv90, bInv90.data(), sizeof(iv90));
    // Strictly upright (up == (0,1,0), right.y == 0, back.y == 0) across ALL head poses!
    for (const auto* ivPtr : {&iv0, &iv25, &iv55, &iv90}) {
        if (!Near(ivPtr->_12, 0.0f, 1.0e-5f) || !Near(ivPtr->_21, 0.0f, 1.0e-5f) ||
            !Near(ivPtr->_22, 1.0f, 1.0e-5f) || !Near(ivPtr->_23, 0.0f, 1.0e-5f) ||
            !Near(ivPtr->_32, 0.0f, 1.0e-5f)) {
            std::fprintf(stderr, "FAIL: battle billboard lost upright cylindrical basis (roll/pitch leak)\n");
            return false;
        }
    }
    // Smooth 1:1 horizontal yaw at 25 deg, 55 deg, and 90 deg.
    const float yaw25 = std::atan2(iv25._31, iv25._33);
    const float yaw55 = std::atan2(iv55._31, iv55._33);
    if (!Near(yaw25, 25.0f * kDeg, 1.0e-3f) || !Near(yaw55, 55.0f * kDeg, 1.0e-3f)) {
        std::fprintf(stderr, "FAIL: battle billboard 1:1 yaw mismatch: got (%g, %g) deg expected (25, 55)\n",
                     yaw25 / kDeg, yaw55 / kDeg);
        return false;
    }
    if (iv90._31 <= 0.99f || !Near(iv90._33, 0.0f, 1.0e-4f)) {
        std::fprintf(stderr, "FAIL: battle billboard did not follow 90 deg side turn: back=(%g,%g,%g)\n",
                     iv90._31, iv90._32, iv90._33);
        return false;
    }
    // Looking straight up (zero horizontal HMD vector) falls back cleanly to horizontal gameplay forward.
    const std::array<float, 3> headStraightUp{0.0f, 1.0f, 0.0f};
    std::array<std::byte, 64> bViewUp{}, bInvUp{};
    std::array<std::byte, 48> bEyeUp{};
    if (!BuildKatanaStabilizedBillboardViewPair(battleGp, headStraightUp, false, bViewUp, bInvUp, bEyeUp) ||
        bViewUp != bView0 || bInvUp != bInv0) {
        std::fprintf(stderr, "FAIL: battle billboard straight-up fallback did not match horizontal gpFwd\n");
        return false;
    }
    // World Map fullLock=true stays 100% locked to gameplay camera (including gameplay pitch) even at 90 deg head turn!
    std::array<std::byte, 64> wmView0{}, wmInv0{}, wmView90{}, wmInv90{};
    std::array<std::byte, 48> wmEye0{}, wmEye90{};
    if (!BuildKatanaStabilizedBillboardViewPair(battleGp, head0, true, wmView0, wmInv0, wmEye0) ||
        !BuildKatanaStabilizedBillboardViewPair(battleGp, head90, true, wmView90, wmInv90, wmEye90) ||
        wmView90 != wmView0 || wmInv90 != wmInv0) {
        std::fprintf(stderr, "FAIL: World Map fullLock billboard moved under 90 deg head turn\n");
        return false;
    }
    return true;
}

bool TestVolumetricFogTemporalController() {
    auto makePose = [](float yawDeg, XMFLOAT3 pos) {
        const float rad = yawDeg * kDeg;
        const XMVECTOR eye = XMVectorSet(pos.x, pos.y, pos.z, 1.0f);
        const XMVECTOR fwd = XMVectorSet(std::sin(rad), 0.0f, -std::cos(rad), 0.0f);
        const XMVECTOR at = XMVectorAdd(eye, fwd);
        const XMVECTOR up = XMVectorSet(0.0f, 1.0f, 0.0f, 0.0f);
        XMFLOAT4X4 view{};
        XMStoreFloat4x4(&view, XMMatrixLookAtRH(eye, at, up));
        std::array<std::byte, 64> viewBytes{};
        std::memcpy(viewBytes.data(), &view, sizeof(view));
        XMFLOAT4 eye4{pos.x, pos.y, pos.z, 1.0f};
        std::array<std::byte, 16> eyeBytes{};
        std::memcpy(eyeBytes.data(), &eye4, sizeof(eye4));
        return std::pair{viewBytes, eyeBytes};
    };

    KatanaVolumetricFogTemporalController ctrl{};
    constexpr std::uintptr_t kLeftState = 0x100000u;
    constexpr std::uintptr_t kRightState = 0x200000u;
    constexpr float kNativeTemporal = 0.92f;

    // 1. First frame for each independent eye returns fresh sentinel (-1.0f, no jitter).
    const auto [v0, e0] = makePose(0.0f, {0.0f, 160.0f, 0.0f});
    const auto f1L = ctrl.Evaluate(0, kLeftState, 1, v0, e0, kNativeTemporal);
    const auto f1R = ctrl.Evaluate(1, kRightState, 1, v0, e0, kNativeTemporal);
    if (f1L.temporalFactor != -1.0f || !f1L.disableJitter || f1L.sharedStateFallback ||
        f1R.temporalFactor != -1.0f || !f1R.disableJitter || f1R.sharedStateFallback) {
        std::fprintf(stderr, "FAIL: VolFog first frame did not return clean fresh sentinel\n");
        return false;
    }

    // 2. Steady gaze & brisk smooth turn (4.0 deg/frame <= 4.5 deg/frame) preserve 100%
    //    native temporal smoothing + 4x4 Halton jitter independently per eye.
    const auto [v4, e4] = makePose(4.0f, {10.0f, 160.0f, 0.0f});
    const auto f2L = ctrl.Evaluate(0, kLeftState, 2, v4, e4, kNativeTemporal);
    const auto f2R = ctrl.Evaluate(1, kRightState, 2, v4, e4, kNativeTemporal);
    if (!Near(f2L.temporalFactor, kNativeTemporal, 1.0e-5f) || f2L.disableJitter ||
        !Near(f2R.temporalFactor, kNativeTemporal, 1.0e-5f) || f2R.disableJitter) {
        std::fprintf(stderr, "FAIL: VolFog smooth 4 deg turn did not preserve native temporal/jitter\n");
        return false;
    }

    // 3. Fast turn (7.0 deg/frame -> midpoint of 4.5..9.5 deg ramp -> keep=0.5)
    //    tapers temporal smoothly while keeping jitter enabled (>= 0.35).
    const auto [vMid, eMid] = makePose(11.0f, {15.0f, 160.0f, 0.0f});
    const auto f3L = ctrl.Evaluate(0, kLeftState, 3, vMid, eMid, kNativeTemporal);
    if (!Near(f3L.temporalFactor, kNativeTemporal * 0.5f, 1.0e-3f) || f3L.disableJitter) {
        std::fprintf(stderr, "FAIL: VolFog 7.0 deg taper mismatch (%g, jitterOff=%d)\n",
                     f3L.temporalFactor, f3L.disableJitter ? 1 : 0);
        return false;
    }

    // 4. Near-whip turn (8.4 deg/frame -> keep=0.22 -> effective ~0.20 < 0.35) suppresses
    //    4x4 jitter so low temporal weight never exposes raw dither grid.
    const auto [vNearWhip, eNearWhip] = makePose(19.4f, {15.0f, 160.0f, 0.0f});
    const auto f4L = ctrl.Evaluate(0, kLeftState, 4, vNearWhip, eNearWhip, kNativeTemporal);
    if (f4L.temporalFactor <= 0.0f || f4L.temporalFactor >= 0.35f || !f4L.disableJitter) {
        std::fprintf(stderr, "FAIL: VolFog low-temporal jitter gate failed (%g, jitterOff=%d)\n",
                     f4L.temporalFactor, f4L.disableJitter ? 1 : 0);
        return false;
    }

    // 5. Extreme head whip (10.5 deg/frame >= 9.5 deg/frame) resets cleanly to -1.0f + no jitter.
    const auto [vWhip, eWhip] = makePose(29.9f, {15.0f, 160.0f, 0.0f});
    const auto f5L = ctrl.Evaluate(0, kLeftState, 5, vWhip, eWhip, kNativeTemporal);
    if (f5L.temporalFactor != -1.0f || !f5L.disableJitter) {
        std::fprintf(stderr, "FAIL: VolFog fast whip did not reset temporal history\n");
        return false;
    }

    // 6. Camera teleport (>= 450 cm = 4.5 m in 1 frame) resets cleanly even with 0 deg rotation.
    const auto [vTele, eTele] = makePose(29.9f, {600.0f, 160.0f, 0.0f});
    const auto f6L = ctrl.Evaluate(0, kLeftState, 6, vTele, eTele, kNativeTemporal);
    if (f6L.temporalFactor != -1.0f || !f6L.disableJitter) {
        std::fprintf(stderr, "FAIL: VolFog camera teleport did not reset temporal history\n");
        return false;
    }

    // 7. Native fresh-frame sentinel (-1.0f from Katana's Identity gPrevW2P check) is preserved
    //    with jitter disabled.
    const auto f7L = ctrl.Evaluate(0, kLeftState, 7, vTele, eTele, -1.0f);
    if (f7L.temporalFactor != -1.0f || !f7L.disableJitter) {
        std::fprintf(stderr, "FAIL: VolFog native fresh sentinel was not preserved\n");
        return false;
    }

    // 8. Same-frame shared VolFogState across Left and Right eyes triggers safe fallback.
    ctrl.Reset();
    (void)ctrl.Evaluate(0, kLeftState, 10, v0, e0, kNativeTemporal);
    const auto sharedR = ctrl.Evaluate(1, kLeftState, 10, v0, e0, kNativeTemporal);
    if (sharedR.temporalFactor != -1.0f || !sharedR.disableJitter || !sharedR.sharedStateFallback) {
        std::fprintf(stderr, "FAIL: VolFog shared-state safety fallback did not trigger\n");
        return false;
    }
    return true;
}

bool TestBinocularCullVpCache() {
    auto native = MakeNativeReverseDepthCamera();
    const XrPosef anchor{{0.0f, 0.0f, 0.0f, 1.0f}, {0.0f, 0.0f, 0.0f}};
    const std::array<XrView, 2> eyes{{
        {XR_TYPE_VIEW, nullptr, {{0.0f, 0.0f, 0.0f, 1.0f}, {-0.032f, 0.0f, 0.0f}},
         {-54.0f * kDeg, 40.0f * kDeg, 44.0f * kDeg, -55.0f * kDeg}},
        {XR_TYPE_VIEW, nullptr, {{0.0f, 0.0f, 0.0f, 1.0f}, {+0.032f, 0.0f, 0.0f}},
         {-40.0f * kDeg, 54.0f * kDeg, 44.0f * kDeg, -55.0f * kDeg}},
    }};
    const auto built = KatanaEyeCameras::Build(native, anchor, eyes, 100.0f, false);
    if (!built) {
        std::fprintf(stderr, "FAIL: KatanaEyeCameras::Build failed in TestBinocularCullVpCache\n");
        return false;
    }
    std::array<std::byte, 64> leftView{}, rightView{}, unionVp{};
    if (!built->CopyEyeViewMatrix(0, leftView) || !built->CopyEyeViewMatrix(1, rightView) ||
        !built->BuildBinocularCullingViewProj(unionVp, 1.60f)) {
        std::fprintf(stderr, "FAIL: CopyEyeViewMatrix or BuildBinocularCullingViewProj failed\n");
        return false;
    }
    if (leftView == rightView) {
        std::fprintf(stderr, "FAIL: left and right eye view matrices should differ by IPD\n");
        return false;
    }
    KatanaBinocularCullVpCache cache{};
    cache.RecordPair(leftView, rightView, unionVp);
    std::array<std::byte, 64> foundLeft{}, foundRight{}, foundMiss{};
    if (!cache.TryLookupUnionViewProj(leftView, foundLeft) || foundLeft != unionVp) {
        std::fprintf(stderr, "FAIL: BinocularCullVpCache missed left eye view\n");
        return false;
    }
    if (!cache.TryLookupUnionViewProj(rightView, foundRight) || foundRight != unionVp) {
        std::fprintf(stderr, "FAIL: BinocularCullVpCache missed right eye view\n");
        return false;
    }
    // Unrelated camera matrix (e.g. native 2D gameplay camera) must NOT match.
    std::array<std::byte, 64> nativeView{};
    std::memcpy(nativeView.data(), native.data() + 0x80, 64);
    if (cache.TryLookupUnionViewProj(nativeView, foundMiss)) {
        std::fprintf(stderr, "FAIL: BinocularCullVpCache matched unrelated camera view\n");
        return false;
    }
    return true;
}

}  // namespace

int main() {
    if (!TestNativeAsymmetricFrustumAndProjectionEquivalence()) { std::fprintf(stderr, "FAIL: TestNativeAsymmetricFrustumAndProjectionEquivalence\n"); return 1; }
    if (!TestExplicitAsymmetricHelpers()) { std::fprintf(stderr, "FAIL: TestExplicitAsymmetricHelpers\n"); return 1; }
    if (!TestShiftedSkyView()) { std::fprintf(stderr, "FAIL: TestShiftedSkyView\n"); return 1; }
    if (!TestZeroOriginSkyView()) { std::fprintf(stderr, "FAIL: TestZeroOriginSkyView\n"); return 1; }
    if (!TestStereoSkyInputs()) { std::fprintf(stderr, "FAIL: TestStereoSkyInputs\n"); return 1; }
    if (!TestCloudSampleLifetime()) { std::fprintf(stderr, "FAIL: TestCloudSampleLifetime\n"); return 1; }
    if (!TestProjectionJitterMatching()) { std::fprintf(stderr, "FAIL: TestProjectionJitterMatching\n"); return 1; }
    if (!TestCommittedCameraHistory()) { std::fprintf(stderr, "FAIL: TestCommittedCameraHistory\n"); return 1; }
    if (!TestSunProjBankPerEyeIsolation()) { std::fprintf(stderr, "FAIL: TestSunProjBankPerEyeIsolation\n"); return 1; }
    if (!TestCloseupRolledCameraAndDepthRange()) { std::fprintf(stderr, "FAIL: TestCloseupRolledCameraAndDepthRange\n"); return 1; }
    if (!TestCloudCoordinates()) { std::fprintf(stderr, "FAIL: TestCloudCoordinates\n"); return 1; }
    if (!TestCloudWindStateSync()) { std::fprintf(stderr, "FAIL: TestCloudWindStateSync\n"); return 1; }
    if (!TestCloudVpLifetime()) { std::fprintf(stderr, "FAIL: TestCloudVpLifetime\n"); return 1; }
    if (!TestSkyCornerAlignment()) { std::fprintf(stderr, "FAIL: TestSkyCornerAlignment\n"); return 1; }
    if (!TestDepthLayerMath()) { std::fprintf(stderr, "FAIL: TestDepthLayerMath\n"); return 1; }
    if (!TestBinocularUnionCullingFrustum()) { std::fprintf(stderr, "FAIL: TestBinocularUnionCullingFrustum\n"); return 1; }
    if (!TestAsymmetricRadialBlurCenterNdc()) { std::fprintf(stderr, "FAIL: TestAsymmetricRadialBlurCenterNdc\n"); return 1; }
    if (!TestPreservedProjectionAsymmetricEquivalence()) { std::fprintf(stderr, "FAIL: TestPreservedProjectionAsymmetricEquivalence\n"); return 1; }
    if (!TestComposite2RadialBlurViewportShift()) { std::fprintf(stderr, "FAIL: TestComposite2RadialBlurViewportShift\n"); return 1; }
    if (!TestStabilizeKatanaShadowCamera()) { std::fprintf(stderr, "FAIL: TestStabilizeKatanaShadowCamera\n"); return 1; }
    if (!TestPreservedProjectionOldEffectMaxTan()) { std::fprintf(stderr, "FAIL: TestPreservedProjectionOldEffectMaxTan\n"); return 1; }
    if (!TestComposite2LimbDarkenningParity()) { std::fprintf(stderr, "FAIL: TestComposite2LimbDarkenningParity\n"); return 1; }
    if (!TestStereoLensFlareAspectAndHalo()) { std::fprintf(stderr, "FAIL: TestStereoLensFlareAspectAndHalo\n"); return 1; }
    if (!TestBuildKatanaFixedBillboardViewPair()) { std::fprintf(stderr, "FAIL: TestBuildKatanaFixedBillboardViewPair\n"); return 1; }
    if (!TestVolumetricFogTemporalController()) { std::fprintf(stderr, "FAIL: TestVolumetricFogTemporalController\n"); return 1; }
    if (!TestBinocularCullVpCache()) { std::fprintf(stderr, "FAIL: TestBinocularCullVpCache\n"); return 1; }
    std::printf("katana_stereo_optics_test: all assertions passed\n");
    return 0;
}
