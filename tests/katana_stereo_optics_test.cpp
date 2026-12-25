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
        std::memcpy(sky[i].data() + 0xe0, &jitter, sizeof(jitter));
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
                corners[i][k].w != float(k + 10 * i) ||
                std::memcmp(&corners[0][k], &corners[i][k], sizeof(XMFLOAT3))) return false;
        }
    }
    if (pair.eyes != 3 || views != original ||
        std::memcmp(sky[0].data() + 0x80, sky[1].data() + 0x80, 0xc0)) return false;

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
        if (!ApplyKatanaEye(buf, anchor, eye, 100.0f)) {
            buf.fill(std::byte{0});
            return buf;
        }
        if (asymmetricProj) {
            const XMFLOAT4X4 asymP = MakeAsymmetricReverseDepthProj(asymFov);
            std::memcpy(buf.data() + 0xc0, &asymP, sizeof(asymP));
            XMFLOAT4X4 view{};
            std::memcpy(&view, buf.data() + 0x80, sizeof(view));
            XMFLOAT4X4 vp{};
            XMStoreFloat4x4(&vp, XMLoadFloat4x4(&view) * XMLoadFloat4x4(&asymP));
            std::memcpy(buf.data() + 0x100, &vp, sizeof(vp));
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

    // Projection strictly symmetric (_31 == 0, _32 == 0).
    XMFLOAT4X4 baseProj{};
    std::memcpy(&baseProj, baseSym.data() + 0xc0, sizeof(baseProj));
    if (baseProj._31 != 0.0f || baseProj._32 != 0.0f) {
        std::fprintf(stderr, "FAIL: stabilized shadow projection is not symmetric\n");
        return false;
    }

    // 2. Wild HMD pitch (-40..+40 deg), roll (-30..+30 deg), micro-yaw (+/-14 deg),
    //    and seated head bobbing (0.35 m) MUST produce BIT-IDENTICAL shadow cameras!
    const std::array<std::array<float, 3>, 5> poses{{
        {-40.0f, 0.0f, 0.0f},
        {+38.0f, 0.0f, 0.0f},
        {-25.0f, +12.0f, +28.0f},
        {+20.0f, -14.0f, -25.0f},
        {-55.0f, +10.0f, +15.0f},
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
    auto asymCam = makeExtendedEyeCam(-30.0f, +10.0f, -20.0f, {-0.032f, 0.0f, 0.0f}, true);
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

    // 4. Full roomscale horizontal turn (90 deg yaw + 35 deg pitch) tracks yaw
    //    while keeping pitch strictly locked to gameplayPitch.
    auto turned = makeExtendedEyeCam(+35.0f, +90.0f, -20.0f, {0.0f, 0.0f, 0.0f}, false);
    if (!StabilizeKatanaShadowCamera(turned, gameplayEyeAtUp)) {
        std::fprintf(stderr, "FAIL: StabilizeKatanaShadowCamera failed on 90 deg turn\n");
        return false;
    }
    XMFLOAT4 gpEye{}, gpAt{}, turnEye{}, turnAt{};
    std::memcpy(&gpEye, gameplayEyeAtUp.data(), 16);
    std::memcpy(&gpAt, gameplayEyeAtUp.data() + 16, 16);
    std::memcpy(&turnEye, turned.data() + 0x10, 16);
    std::memcpy(&turnAt, turned.data() + 0x20, 16);
    const XMVECTOR gpFwd = XMVector3Normalize(XMVectorSubtract(XMLoadFloat4(&gpAt), XMLoadFloat4(&gpEye)));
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
    // Already-stabilized stack copy must NOT re-match by matrix (prevents double pad).
    if (cache.TryLookupViewOrMatrix(0x9999u, std::span<const std::byte, 64>{masterCam.data() + 0x80, 64}, lookedUp)) {
        std::fprintf(stderr, "FAIL: already-stabilized stack copy re-matched rendered view matrix\n");
        return false;
    }

    // 7. Shadow frustum tangents widened horizontally (1.65x) and vertically (1.45x)
    //    to avoid far-CSM eye-edge clipping under HMD yaw/pitch.
    const float rawMaxTanX = std::fmax(std::tan(52.0f * kDeg), std::tan(38.0f * kDeg));
    const float rawMaxTanY = std::fmax(std::tan(50.0f * kDeg), std::tan(40.0f * kDeg));
    const float stabTanX = 1.0f / baseProj._11;
    const float stabTanY = 1.0f / baseProj._22;
    if (stabTanX < rawMaxTanX * 1.55f || stabTanY < rawMaxTanY * 1.35f) {
        std::fprintf(stderr, "FAIL: shadow frustum padding too narrow: tanX=%g (raw=%g) tanY=%g (raw=%g)\n",
                     stabTanX, rawMaxTanX, stabTanY, rawMaxTanY);
        return false;
    }

    // 8. Binocular union CameraFields (used by OcclUpdateAll 0x1EB8B80) builds finite
    //    symmetric reverse-Z frustum covering both eyes.
    const XrView eyes[2]{
        {XR_TYPE_VIEW, nullptr, {{0.0f, 0.0f, 0.0f, 1.0f}, {-0.032f, 0.0f, 0.0f}},
         {-52.0f * kDeg, 38.0f * kDeg, 40.0f * kDeg, -50.0f * kDeg}},
        {XR_TYPE_VIEW, nullptr, {{0.0f, 0.0f, 0.0f, 1.0f}, {+0.032f, 0.0f, 0.0f}},
         {-38.0f * kDeg, 52.0f * kDeg, 40.0f * kDeg, -50.0f * kDeg}},
    };
    const auto pair = KatanaEyeCameras::Build(native, anchor, {eyes[0], eyes[1]}, 100.0f);
    std::array<std::byte, 0x140> occlFields{};
    std::array<std::byte, 0x80> frustum{};
    if (!pair || !pair->BuildBinocularCullingCameraFields(occlFields, 1.25f) ||
        !pair->WriteBinocularCullingFrustum(frustum, true, true, 1.20f)) {
        std::fprintf(stderr, "FAIL: binocular culling camera/frustum build failed\n");
        return false;
    }

    return true;
}


}  // namespace

int main() {
    if (!TestSymmetricBoundingFrustumAndCropEquivalence()) { std::fprintf(stderr, "FAIL: TestSymmetricBoundingFrustumAndCropEquivalence\n"); return 1; }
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
    if (!TestStabilizeKatanaShadowCamera()) { std::fprintf(stderr, "FAIL: TestStabilizeKatanaShadowCamera\n"); return 1; }
    std::printf("katana_stereo_optics_test: all assertions passed\n");
    return 0;
}
