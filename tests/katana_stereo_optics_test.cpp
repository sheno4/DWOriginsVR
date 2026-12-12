#include "katana_stereo.hpp"
#include "xr_blit.hpp"
#include "xr_curved_hud.hpp"

#include <DirectXMath.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <limits>
#include <numbers>

namespace dwvr {
void Log(const char*) noexcept {}
}  // namespace dwvr

namespace {

using namespace DirectX;
using namespace dwvr;

constexpr float kPi = std::numbers::pi_v<float>;
constexpr float kDeg = kPi / 180.0f;

bool Near(float a, float b, float tol = 1.0e-5f) noexcept {
    return std::fabs(a - b) <= tol;
}

KatanaCameraBasis MakeNativeReverseDepthCamera(float nearPlane = 10.0f, float farPlane = 250000.0f,
                                               float vfovDeg = 60.0f, float aspect = 16.0f / 9.0f) noexcept {
    KatanaCameraBasis cam{};
    const auto eye = XMVectorSet(100.0f, 250.0f, -500.0f, 1.0f);
    const auto at = XMVectorSet(100.0f, 250.0f, -600.0f, 1.0f);
    const auto up = XMVectorSet(0.0f, 1.0f, 0.0f, 0.0f);
    const XMMATRIX view = XMMatrixLookAtRH(eye, at, up);

    const float vfov = vfovDeg * kDeg;
    const float tanHalfY = std::tan(vfov * 0.5f);
    const float tanHalfX = tanHalfY * aspect;
    XMFLOAT4X4 proj{};
    proj._11 = 1.0f / tanHalfX;
    proj._22 = 1.0f / tanHalfY;
    // Reverse-depth RH: z=-near -> 1, z=-far -> 0, clip.w = -z_view (_34 = -1).
    proj._33 = nearPlane / (farPlane - nearPlane);
    proj._34 = -1.0f;
    proj._43 = (nearPlane * farPlane) / (farPlane - nearPlane);

    XMFLOAT4 eyeF{}, atF{}, upF{};
    XMStoreFloat4(&eyeF, eye);
    XMStoreFloat4(&atF, at);
    XMStoreFloat4(&upF, up);
    XMFLOAT4X4 viewF{}, vpF{};
    XMStoreFloat4x4(&viewF, view);
    XMStoreFloat4x4(&vpF, view * XMLoadFloat4x4(&proj));

    auto* base = cam.data();
    std::memcpy(base + 0x10, &eyeF, sizeof(eyeF));
    std::memcpy(base + 0x20, &atF, sizeof(atF));
    std::memcpy(base + 0x30, &upF, sizeof(upF));
    std::memcpy(base + 0x40, &viewF, sizeof(viewF));
    std::memcpy(base + 0x80, &viewF, sizeof(viewF));
    std::memcpy(base + 0xc0, &proj, sizeof(proj));
    std::memcpy(base + 0x100, &vpF, sizeof(vpF));
    std::memcpy(base + 0x140, &nearPlane, sizeof(nearPlane));
    std::memcpy(base + 0x144, &farPlane, sizeof(farPlane));
    std::memcpy(base + 0x148, &vfov, sizeof(vfov));
    std::memcpy(base + 0x14c, &aspect, sizeof(aspect));
    return cam;
}

XMFLOAT4X4 MakeAsymmetricReverseDepthProj(const XrFovf& fov, float nearPlane = 10.0f,
                                          float farPlane = 250000.0f) noexcept {
    const float l = std::tan(fov.angleLeft);
    const float r = std::tan(fov.angleRight);
    const float b = std::tan(fov.angleDown);
    const float t = std::tan(fov.angleUp);
    XMFLOAT4X4 p{};
    p._11 = 2.0f / (r - l);
    p._22 = 2.0f / (t - b);
    p._31 = (r + l) / (r - l);
    p._32 = (t + b) / (t - b);
    p._33 = nearPlane / (farPlane - nearPlane);
    p._34 = -1.0f;
    p._43 = (nearPlane * farPlane) / (farPlane - nearPlane);
    return p;
}

bool TestSymmetricBoundingFrustumAndCropEquivalence() {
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
        XMFLOAT4X4 symProj{};
        float vfov = 0.0f;
        float aspect = 0.0f;
        std::memcpy(&symProj, cam.data() + 0xc0, sizeof(symProj));
        std::memcpy(&vfov, cam.data() + 0x148, sizeof(vfov));
        std::memcpy(&aspect, cam.data() + 0x14c, sizeof(aspect));

        // Projection MUST be strictly symmetric (_31 == 0, _32 == 0) and match (vfov, aspect)
        // exactly so Katana's Camera::BuildProjection (0x23bfcf0) and tanf(vfov/2) shaders agree.
        if (symProj._31 != 0.0f || symProj._32 != 0.0f) {
            std::fprintf(stderr, "FAIL: eye %zu projection is not symmetric (_31=%g _32=%g)\n",
                         i, symProj._31, symProj._32);
            return false;
        }
        const float rebuiltTanY = std::tan(vfov * 0.5f);
        const float rebuiltTanX = rebuiltTanY * aspect;
        if (!Near(1.0f / rebuiltTanX, symProj._11, 1.0e-5f) ||
            !Near(1.0f / rebuiltTanY, symProj._22, 1.0e-5f)) {
            std::fprintf(stderr, "FAIL: eye %zu (vfov, aspect) does not match (_11, _22)\n", i);
            return false;
        }

        const auto uvRect = ComputeSymmetricFovUvRect(eyes[i].fov);
        if (IsIdentityUvRect(uvRect)) {
            std::fprintf(stderr, "FAIL: asymmetric eye %zu produced identity UV crop\n", i);
            return false;
        }
        const XMFLOAT4X4 asymProj = MakeAsymmetricReverseDepthProj(eyes[i].fov);

        // Project a 5x5 grid of view-space rays (including all 4 frustum corners)
        // through both the asymmetric OpenXR lens and (symmetric lens + XrBlit UV crop).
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

                const auto clipSym = XMVector4Transform(pt, XMLoadFloat4x4(&symProj));
                const float uSym = 0.5f + 0.5f * (XMVectorGetX(clipSym) / XMVectorGetW(clipSym));
                const float vSym = 0.5f - 0.5f * (XMVectorGetY(clipSym) / XMVectorGetW(clipSym));

                // XrBlit samples source at uSym = uvRect.uOffset + uOut * uvRect.uScale.
                const float uOut = (uSym - uvRect.uOffset) / uvRect.uScale;
                const float vOut = (vSym - uvRect.vOffset) / uvRect.vScale;
                if (!Near(uOut, uAsym, 1.0e-5f) || !Near(vOut, vAsym, 1.0e-5f) ||
                    !Near(uOut, fx, 1.0e-5f) || !Near(vOut, fy, 1.0e-5f)) {
                    std::fprintf(stderr,
                                 "FAIL: eye %zu ray (%d,%d) crop mismatch: got (%g,%g) asym (%g,%g)\n",
                                 i, ix, iy, uOut, vOut, uAsym, vAsym);
                    return false;
                }
            }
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
        std::memcpy(cam.data() + 0xe0, &jitter, sizeof(jitter));
        std::memcpy(cam.data() + 0xe4, &jitter, sizeof(jitter));
        if (!MultiplyKatanaMatrix4x4(std::span<const std::byte, 64>{cam.data() + 0x80, 64},
                                     std::span<const std::byte, 64>{cam.data() + 0xc0, 64},
                                     std::span<std::byte, 64>{cam.data() + 0x100, 64})) return false;
        std::array<std::byte, 64> overlay{};
        if (!BuildKatanaOverheadViewProjection(cam, eye.fov, overlay) ||
            std::memcmp(overlay.data(), clean.data() + 0x100, 64) ||
            !std::memcmp(overlay.data(), cam.data() + 0x100, 64)) return false;
        const auto prior = overlay;
        std::memcpy(cam.data() + 0xe0, &hugeOffset[8], sizeof(float));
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
    dwvr::KatanaCameraPayload older{};

    // First frame resolves as clean cut and commits p0 on claim.
    history.ResolvePrevious(0, sceneA, 1, p0, prev, older);
    if (prev != p0 || older != p0) {
        std::fprintf(stderr, "FAIL: initial frame resolve should return current pose\n");
        return false;
    }
    history.CommitClaimed(0, sceneA, 1, p0, prev, older);
    if (prev != p0 || older != p0) {
        std::fprintf(stderr, "FAIL: initial frame claim should return current pose\n");
        return false;
    }

    // Speculative unrendered build must NOT advance committed history.
    history.ResolvePrevious(0, sceneA, 1, pSpeculative, prev, older);
    if (prev != p0 || older != p0) {
        std::fprintf(stderr, "FAIL: speculative build saw wrong previous pose\n");
        return false;
    }

    // Actual claimed frame 1 must still see p0 (never pSpeculative).
    history.CommitClaimed(0, sceneA, 1, p1, prev, older);
    if (prev != p0 || older != p0) {
        std::fprintf(stderr, "FAIL: frame 1 claim corrupted by speculative build\n");
        return false;
    }

    // Pipelined frame 2 built before frame 1 was claimed gets patched to p1 on claim.
    history.CommitClaimed(0, sceneA, 1, p2, prev, older);
    if (prev != p1 || older != p0) {
        std::fprintf(stderr, "FAIL: frame 2 claim did not see (prev=p1, older=p0)\n");
        return false;
    }

    // Right eye stays completely independent from left eye.
    history.ResolvePrevious(1, sceneA, 1, p1, prev, older);
    if (prev != p1 || older != p1) {
        std::fprintf(stderr, "FAIL: right eye leaked left eye history\n");
        return false;
    }

    // Scene transition triggers clean cut.
    history.CommitClaimed(0, sceneB, 1, pSceneB, prev, older);
    if (prev != pSceneB || older != pSceneB) {
        std::fprintf(stderr, "FAIL: scene change did not reset camera history\n");
        return false;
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

bool TestProjectedOverheadScale() {
    // Reacquire and lose an off-axis marker at different sort depths. Check
    // projected dimensions after perspective division, including the HP fill.
    XMFLOAT4X4 identity{};
    XMStoreFloat4x4(&identity, XMMatrixIdentity());
    const auto bytes = [](const XMFLOAT4X4& m) { return std::as_bytes(std::span<const XMFLOAT4X4, 1>{&m, 1}); };
    for (const bool perspective : {false, true}) {
        XMFLOAT4X4 vp{};
        vp._44 = perspective ? 1000.0f : 1.0f;
        vp._34 = perspective ? -1.0f : 0.0f;
        vp._11 = vp._44 / 960.0f;
        vp._22 = vp._44 / 540.0f;
        vp._33 = 1.0f;
        for (const float z : {-300.0f, 0.0f, 400.0f}) {
            XMFLOAT4X4 elem = identity;
            elem._11 = 0.6f;
            elem._43 = z;
            const float w = vp._44 + vp._34 * z;
            elem._41 = .70f * w / vp._11;
            elem._42 = .31f * w / vp._22;
            float elementW{}, x{}, y{};
            if (!EvaluateKatanaUiElementWAndNdc(bytes(elem), bytes(vp), elementW, x, y) ||
                !Near(elementW, w) || !Near(x, .70f) || !Near(y, .31f)) return false;
            for (const float depth : {0.0f, 350.0f, 5000.0f, 150000.0f}) {
                std::array<std::byte, 64> affine{}, out{};
                std::array<float, 3> pivot{};
                constexpr float height = 5.0f * kKatanaOverheadTanHalfY;
                const bool ready = depth == 0.0f ?
                    BuildKatanaHeadAlignedPlaneTransform(bytes(vp), bytes(identity), 100, 2.5f,
                        height * kKatanaOverheadCanvasAspect, height, affine, &pivot) :
                    BuildKatanaWorldBillboardTransform(bytes(vp), x, y, {depth, depth * .4f, -depth},
                        bytes(identity), 100, .18f, affine, &pivot);
                if (!ready || !BuildKatanaOverheadElement(bytes(elem), affine, pivot, vp._44, elementW, out)) return false;
                XMFLOAT4X4 world{};
                std::memcpy(&world, out.data(), sizeof(world));
                const float d = -world._43;
                if (d <= 0.0f || !Near(world._11 / d, .6f * kKatanaOverheadTanHalfY / 540, 1.e-7f) ||
                    !Near(world._22 / d, kKatanaOverheadTanHalfY / 540, 1.e-7f) ||
                    (depth != 0 && (!Near(world._41 / d, 1.0f) || !Near(world._42 / d, .4f)))) return false;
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
        float fov{};
        float aspect{};
        std::memcpy(&fov, outVfx[eye].data() + 0x148, sizeof(fov));
        std::memcpy(&aspect, outVfx[eye].data() + 0x14c, sizeof(aspect));
        if (!Near(p._11, origProj._11, 1.0e-5f) || !Near(p._22, origProj._22, 1.0e-5f) ||
            !Near(p._31, 0.0f, 1.0e-5f) || !Near(p._32, 0.0f, 1.0e-5f) ||
            !Near(fov, origFov, 1.0e-5f) || !Near(aspect, origAspect, 1.0e-5f)) {
            std::fprintf(stderr, "FAIL: BuildPreservingProjection altered authored projection on eye %zu\n", eye);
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

}  // namespace

int main() {
    if (!TestSymmetricBoundingFrustumAndCropEquivalence()) return 1;
    if (!TestExplicitAsymmetricHelpers()) return 1;
    if (!TestShiftedSkyView()) return 1;
    if (!TestZeroOriginSkyView()) return 1;
    if (!TestStereoSkyInputs()) {
        std::fprintf(stderr, "FAIL: paired sky cameras\n");
        return 1;
    }
    if (!TestCloudSampleLifetime()) {
        std::fprintf(stderr, "FAIL: cloud sample lifetime\n");
        return 1;
    }
    if (!TestProjectionJitterMatching()) return 1;
    if (!TestCommittedCameraHistory()) return 1;
    if (!TestSunProjBankPerEyeIsolation()) return 1;
    if (!TestCloseupRolledCameraAndDepthRange()) return 1;
    if (!TestHeadTrackedCullingAndFixedUiAndResolution()) return 1;
    if (!TestNoHeaderCullingAndStereo3dUi()) return 1;
    if (!TestProjectedOverheadScale()) {
        std::fprintf(stderr, "FAIL: projected overhead scale\n");
        return 1;
    }
    if (!TestCurvedHudMathAndDualMatting()) return 1;
    if (!TestScreenEdgeVfxCameraAndOverheadConstantAngularSize()) return 1;
    std::printf("katana_stereo_optics_test: all assertions passed\n");
    return 0;
}
