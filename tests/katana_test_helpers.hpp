#pragma once

#include "katana_stereo.hpp"

#include <DirectXMath.h>

#include <cmath>
#include <cstring>
#include <numbers>

namespace dwvr_test {

using namespace DirectX;
using namespace dwvr;

inline constexpr float kPi = std::numbers::pi_v<float>;
inline constexpr float kDeg = kPi / 180.0f;

inline bool Near(float a, float b, float tol = 1.0e-5f) noexcept {
    return std::fabs(a - b) <= tol;
}

inline KatanaCameraBasis MakeNativeReverseDepthCamera(float nearPlane = 10.0f, float farPlane = 250000.0f,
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

inline XMFLOAT4X4 MakeAsymmetricReverseDepthProj(const XrFovf& fov, float nearPlane = 10.0f,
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

}  // namespace dwvr_test
