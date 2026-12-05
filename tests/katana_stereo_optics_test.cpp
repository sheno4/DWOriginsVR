#include "katana_stereo.hpp"

#include <DirectXMath.h>

#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <numbers>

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

bool TestAsymmetricUvToViewRay() {
    auto native = MakeNativeReverseDepthCamera();
    const XrPosef anchor{{0.0f, 0.0f, 0.0f, 1.0f}, {0.0f, 0.0f, 0.0f}};
    const std::array<XrView, 2> eyes{{
        {XR_TYPE_VIEW, nullptr, {{0.0f, 0.0f, 0.0f, 1.0f}, {-0.032f, 0.0f, 0.0f}},
         {-52.0f * kDeg, 38.0f * kDeg, 42.0f * kDeg, -48.0f * kDeg}},
        {XR_TYPE_VIEW, nullptr, {{0.0f, 0.0f, 0.0f, 1.0f}, {+0.032f, 0.0f, 0.0f}},
         {-38.0f * kDeg, 52.0f * kDeg, 42.0f * kDeg, -48.0f * kDeg}},
    }};

    // Symmetric native projection must return false (no-op).
    std::array<float, 4> ray{};
    if (ComputeKatanaAsymmetricUvToViewRay(std::span{native}.subspan(0xc0, sizeof(XMFLOAT4X4)), ray)) {
        std::fprintf(stderr, "FAIL: symmetric projection should return false\n");
        return false;
    }

    const auto built = KatanaEyeCameras::Build(native, anchor, eyes, 100.0f);
    if (!built) {
        std::fprintf(stderr, "FAIL: KatanaEyeCameras::Build failed\n");
        return false;
    }

    for (std::size_t i = 0; i < 2; ++i) {
        auto cam = native;
        if (!built->Write(i, cam)) {
            std::fprintf(stderr, "FAIL: Write(%zu) failed\n", i);
            return false;
        }
        const auto projSpan = std::span<const std::byte>{cam}.subspan(0xc0, sizeof(XMFLOAT4X4));
        if (!ComputeKatanaAsymmetricUvToViewRay(projSpan, ray)) {
            std::fprintf(stderr, "FAIL: ComputeKatanaAsymmetricUvToViewRay(%zu) failed\n", i);
            return false;
        }
        const float tLeft = std::tan(eyes[i].fov.angleLeft);
        const float tRight = std::tan(eyes[i].fov.angleRight);
        const float tTop = std::tan(eyes[i].fov.angleUp);
        const float tBottom = std::tan(eyes[i].fov.angleDown);

        // D3D UV: (0,0)=top-left, (1,0)=top-right, (0,1)=bottom-left, (1,1)=bottom-right
        const auto evalX = [&](float u) { return u * ray[0] + ray[2]; };
        const auto evalY = [&](float v) { return v * ray[1] + ray[3]; };
        if (!Near(evalX(0.0f), tLeft) || !Near(evalX(1.0f), tRight) ||
            !Near(evalY(0.0f), tTop) || !Near(evalY(1.0f), tBottom)) {
            std::fprintf(stderr,
                         "FAIL: eye %zu corners mismatch: got x=[%g,%g] y=[%g,%g], expected x=[%g,%g] y=[%g,%g]\n",
                         i, evalX(0.0f), evalX(1.0f), evalY(0.0f), evalY(1.0f), tLeft, tRight, tTop, tBottom);
            return false;
        }

        float maxTanX = 0.0f;
        float maxTanY = 0.0f;
        if (!ComputeKatanaAsymmetricMaxTan(projSpan, maxTanX, maxTanY)) {
            std::fprintf(stderr, "FAIL: ComputeKatanaAsymmetricMaxTan(%zu) failed\n", i);
            return false;
        }
        const float expectedMaxX = std::fmax(std::fabs(tLeft), std::fabs(tRight));
        const float expectedMaxY = std::fmax(std::fabs(tTop), std::fabs(tBottom));
        if (!Near(maxTanX, expectedMaxX) || !Near(maxTanY, expectedMaxY)) {
            std::fprintf(stderr, "FAIL: eye %zu maxTan mismatch: got (%g,%g), expected (%g,%g)\n",
                         i, maxTanX, maxTanY, expectedMaxX, expectedMaxY);
            return false;
        }
    }
    return true;
}

bool TestAsymmetricFrustumLens() {
    auto native = MakeNativeReverseDepthCamera(10.0f, 250000.0f);
    const XrPosef anchor{{0.0f, 0.0f, 0.0f, 1.0f}, {0.0f, 0.0f, 0.0f}};
    const XrView rightEye{XR_TYPE_VIEW, nullptr, {{0.0f, 0.0f, 0.0f, 1.0f}, {0.032f, 0.0f, 0.0f}},
                          {-38.0f * kDeg, 52.0f * kDeg, 42.0f * kDeg, -48.0f * kDeg}};
    auto eyeCam = native;
    if (!ApplyKatanaEye(eyeCam, anchor, rightEye, 100.0f)) {
        std::fprintf(stderr, "FAIL: ApplyKatanaEye failed\n");
        return false;
    }

    // Build a clamped-far symmetric temporary projection (like ClusterLightCulling).
    auto clamped = MakeNativeReverseDepthCamera(10.0f, 5000.0f);
    XMFLOAT4X4 before{};
    std::memcpy(&before, clamped.data() + 0xc0, sizeof(before));
    XMFLOAT4X4 src{};
    std::memcpy(&src, eyeCam.data() + 0xc0, sizeof(src));

    if (!ApplyKatanaAsymmetricFrustumLens(std::span{clamped}.subspan(0xc0, sizeof(XMFLOAT4X4)),
                                          std::span<const std::byte>{eyeCam}.subspan(0xc0, sizeof(XMFLOAT4X4)))) {
        std::fprintf(stderr, "FAIL: ApplyKatanaAsymmetricFrustumLens failed\n");
        return false;
    }
    XMFLOAT4X4 after{};
    std::memcpy(&after, clamped.data() + 0xc0, sizeof(after));
    if (after._11 != src._11 || after._22 != src._22 || after._31 != src._31 || after._32 != src._32 ||
        after._33 != before._33 || after._34 != before._34 || after._43 != before._43) {
        std::fprintf(stderr, "FAIL: frustum lens copy did not preserve depth terms or copy _31/_32\n");
        return false;
    }
    return true;
}

bool TestShiftedSkyView() {
    auto native = MakeNativeReverseDepthCamera();
    const XrPosef anchor{{0.0f, 0.0f, 0.0f, 1.0f}, {0.0f, 0.0f, 0.0f}};
    // Apply 20-degree head roll + asymmetric FOV.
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

    // Simulate NatureSky::Update creating a vertically shifted localCamera with symmetric projection.
    auto local = source;
    float eyeY = 0.0f;
    std::memcpy(&eyeY, local.data() + 0x14, sizeof(eyeY));
    constexpr float kSkyShift = 100000.0f;
    eyeY += kSkyShift;
    std::memcpy(local.data() + 0x14, &eyeY, sizeof(eyeY));
    // Wipe _31, _32 to simulate 0x23bfcf0 overwriting local.projection.
    const float zero = 0.0f;
    std::memcpy(local.data() + 0xc0 + 0x20, &zero, sizeof(zero));
    std::memcpy(local.data() + 0xc0 + 0x24, &zero, sizeof(zero));

    if (!PreserveKatanaShiftedSkyView(local, source)) {
        std::fprintf(stderr, "FAIL: PreserveKatanaShiftedSkyView failed\n");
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
    // Asymmetric projection must be restored.
    if (dstProj._31 != srcProj._31 || dstProj._32 != srcProj._32 ||
        dstProj._11 != srcProj._11 || dstProj._22 != srcProj._22) {
        std::fprintf(stderr, "FAIL: shifted sky projection lens not restored\n");
        return false;
    }
    // ViewProjection must equal View * Projection.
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

}  // namespace

int main() {
    if (!TestAsymmetricUvToViewRay()) return 1;
    if (!TestAsymmetricFrustumLens()) return 1;
    if (!TestShiftedSkyView()) return 1;
    std::printf("katana_stereo_optics_test: all assertions passed\n");
    return 0;
}
