#include "katana_stereo.hpp"
#include "xr_blit.hpp"

#include <DirectXMath.h>

#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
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

}  // namespace

int main() {
    if (!TestSymmetricBoundingFrustumAndCropEquivalence()) return 1;
    if (!TestExplicitAsymmetricHelpers()) return 1;
    if (!TestShiftedSkyView()) return 1;
    if (!TestZeroOriginSkyView()) return 1;
    std::printf("katana_stereo_optics_test: all assertions passed\n");
    return 0;
}
