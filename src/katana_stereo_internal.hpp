#pragma once

#include "katana_stereo_camera.hpp"

#include <DirectXMath.h>

#include <cmath>
#include <cstddef>
#include <cstring>
#include <numbers>
#include <span>

namespace dwvr::stereo_math_detail {

using namespace DirectX;

inline constexpr std::size_t cameraFieldsOffset = 0x10;
inline constexpr float matrixTolerance = 1.0e-3f;

struct CameraFields {
    XMFLOAT4 eye;
    XMFLOAT4 at;
    XMFLOAT4 up;
    XMFLOAT4X4 baseView;
    XMFLOAT4X4 view;
    XMFLOAT4X4 projection;
    XMFLOAT4X4 viewProjection;
    float nearPlane;
    float farPlane;
    float verticalFov;
    float aspect;
};

static_assert(cameraFieldsOffset + offsetof(CameraFields, at) == 0x20);
static_assert(cameraFieldsOffset + offsetof(CameraFields, up) == 0x30);
static_assert(cameraFieldsOffset + offsetof(CameraFields, baseView) == 0x40);
static_assert(cameraFieldsOffset + offsetof(CameraFields, view) == 0x80);
static_assert(cameraFieldsOffset + offsetof(CameraFields, projection) == 0xC0);
static_assert(cameraFieldsOffset + offsetof(CameraFields, viewProjection) == 0x100);
static_assert(cameraFieldsOffset + offsetof(CameraFields, nearPlane) == 0x140);
static_assert(cameraFieldsOffset + offsetof(CameraFields, verticalFov) == 0x148);
static_assert(cameraFieldsOffset + offsetof(CameraFields, aspect) == 0x14C);
static_assert(cameraFieldsOffset + sizeof(CameraFields) == KatanaCameraBasis{}.size());

inline bool IsFinite(const XMFLOAT4& v) noexcept {
    return std::isfinite(v.x) && std::isfinite(v.y) &&
           std::isfinite(v.z) && std::isfinite(v.w);
}

inline bool IsFinite(const XMFLOAT4X4& matrix) noexcept {
    for (const auto& row : matrix.m) {
        for (const float value : row) {
            if (!std::isfinite(value)) {
                return false;
            }
        }
    }
    return true;
}

inline bool IsRigid(const XMFLOAT4X4& view, const XMMATRIX& matrix) noexcept {
    if (!IsFinite(view) || view._14 != 0.0f || view._24 != 0.0f ||
        view._34 != 0.0f || view._44 != 1.0f) {
        return false;
    }
    for (std::size_t row = 0; row < 3; ++row) {
        for (std::size_t column = row; column < 3; ++column) {
            const float dot = XMVectorGetX(XMVector3Dot(matrix.r[row], matrix.r[column]));
            const float expected = row == column ? 1.0f : 0.0f;
            if (std::fabs(dot - expected) > matrixTolerance) {
                return false;
            }
        }
    }
    const XMVECTOR normal = XMVector3Cross(matrix.r[0], matrix.r[1]);
    return XMVectorGetX(XMVector3Dot(normal, matrix.r[2])) > 0.0f;
}

inline XMMATRIX InvertRigid(const XMMATRIX& rigid) noexcept {
    // Row-vector rigid transform M = [R, 0; t, 1] with orthonormal R (R^-1 = R^T).
    // Analytical M^-1 = [R^T, 0; -t * R^T, 1] preserves exact (0, 0, 0, 1) in
    // column 3 and avoids 4x4 cofactor cancellation at large world coordinates.
    XMMATRIX rotOnly{};
    rotOnly.r[0] = XMVectorSetW(rigid.r[0], 0.0f);
    rotOnly.r[1] = XMVectorSetW(rigid.r[1], 0.0f);
    rotOnly.r[2] = XMVectorSetW(rigid.r[2], 0.0f);
    rotOnly.r[3] = XMVectorSet(0.0f, 0.0f, 0.0f, 1.0f);
    const XMMATRIX rotInv = XMMatrixTranspose(rotOnly);
    const XMVECTOR invPos = XMVectorNegate(XMVector3TransformNormal(rigid.r[3], rotInv));
    XMMATRIX inv = rotInv;
    inv.r[3] = XMVectorSetW(invPos, 1.0f);
    return inv;
}

inline bool IsReverseDepthPerspective(const CameraFields& camera) noexcept {
    const auto& p = camera.projection;
    if (!IsFinite(p) || p._11 <= 0.0f || p._22 <= 0.0f || p._34 >= 0.0f ||
        p._12 != 0.0f || p._13 != 0.0f || p._14 != 0.0f ||
        p._21 != 0.0f || p._23 != 0.0f || p._24 != 0.0f ||
        p._41 != 0.0f || p._42 != 0.0f || p._44 != 0.0f ||
        !std::isfinite(camera.nearPlane) || !std::isfinite(camera.farPlane) ||
        camera.nearPlane <= 0.0f || camera.farPlane <= camera.nearPlane) {
        return false;
    }
    const double clipWScale = -static_cast<double>(p._34);
    const double nearZ = -static_cast<double>(camera.nearPlane);
    const double farZ = -static_cast<double>(camera.farPlane);
    const auto depthAt = [&](double z) {
        return (p._33 * z + p._43) / (-z * clipWScale);
    };
    return std::fabs(depthAt(nearZ) - 1.0) <= matrixTolerance &&
           std::fabs(depthAt(farZ)) <= matrixTolerance;
}

inline bool ReadPose(const XrPosef& pose, float unitsPerMeter,
              XMVECTOR& rotation, XMVECTOR& position) noexcept {
    const XMFLOAT4 orientation{pose.orientation.x, pose.orientation.y,
                               pose.orientation.z, pose.orientation.w};
    const XMFLOAT4 scaledPosition{pose.position.x * unitsPerMeter,
                                  pose.position.y * unitsPerMeter,
                                  pose.position.z * unitsPerMeter, 0.0f};
    if (!IsFinite(orientation) || !IsFinite(scaledPosition)) {
        return false;
    }
    const auto quaternion = XMLoadFloat4(&orientation);
    const float normSquared = XMVectorGetX(XMVector4LengthSq(quaternion));
    if (!std::isfinite(normSquared) || std::fabs(normSquared - 1.0f) > 0.02f) {
        return false;
    }
    rotation = XMQuaternionNormalize(quaternion);
    position = XMLoadFloat4(&scaledPosition);
    return true;
}

inline bool SetProjection(CameraFields& camera, const XrFovf& fov, bool symmetric = false) noexcept {
    constexpr float rightAngle = std::numbers::pi_v<float> / 2.0f;
    const auto validAngle = [](float value) {
        return std::isfinite(value) && std::fabs(value) < rightAngle;
    };
    if (!validAngle(fov.angleLeft) || !validAngle(fov.angleRight) ||
        !validAngle(fov.angleDown) || !validAngle(fov.angleUp)) {
        return false;
    }
    const float left = std::tan(fov.angleLeft);
    const float right = std::tan(fov.angleRight);
    const float bottom = std::tan(fov.angleDown);
    const float top = std::tan(fov.angleUp);
    const float horizontalSpan = right - left;
    const float verticalSpan = top - bottom;
    if (!std::isfinite(horizontalSpan) || !std::isfinite(verticalSpan) ||
        horizontalSpan <= 0.0f || verticalSpan <= 0.0f) {
        return false;
    }

    auto& p = camera.projection;
    const float clipWScale = -p._34;
    if (symmetric) {
        const float maxTanX = std::fmax(std::fabs(left), std::fabs(right));
        const float maxTanY = std::fmax(std::fabs(bottom), std::fabs(top));
        if (!std::isfinite(maxTanX) || !std::isfinite(maxTanY) || maxTanX <= 0.0f || maxTanY <= 0.0f) {
            return false;
        }
        p._11 = clipWScale / maxTanX;
        p._22 = clipWScale / maxTanY;
        p._31 = 0.0f;
        p._32 = 0.0f;
        camera.verticalFov = 2.0f * std::atan(maxTanY);
        camera.aspect = maxTanX / maxTanY;
    } else {
        // Render Katana directly with the exact asymmetric OpenXR eye frustum so
        // 100% of rendered pixels map 1:1 to the headset swapchain with zero UV crop.
        // Engine passes that reconstruct rays or frusta from (verticalFov, aspect)
        // are synchronized via dedicated hooks (SSAO, cluster culling, CSM, sky,
        // horizon clip, and OceanSim).
        p._11 = 2.0f * clipWScale / horizontalSpan;
        p._22 = 2.0f * clipWScale / verticalSpan;
        p._31 = clipWScale * (right + left) / horizontalSpan;
        p._32 = clipWScale * (top + bottom) / verticalSpan;

        camera.verticalFov = 2.0f * std::atan(verticalSpan * 0.5f);
        camera.aspect = horizontalSpan / verticalSpan;
    }
    return IsFinite(p) && p._11 > 0.0f && p._22 > 0.0f &&
           std::isfinite(camera.verticalFov) && camera.verticalFov > 0.0f &&
           std::isfinite(camera.aspect) && camera.aspect > 0.0f;
}

inline bool SetPreservedProjection(CameraFields& camera, const XrFovf& fov, bool symmetric) noexcept {
    auto& p = camera.projection;
    if (symmetric) {
        p._31 = 0.0f;
        p._32 = 0.0f;
        return IsFinite(p) && p._11 > 0.0f && p._22 > 0.0f;
    }
    constexpr float rightAngle = std::numbers::pi_v<float> / 2.0f;
    const auto validAngle = [](float value) {
        return std::isfinite(value) && std::fabs(value) < rightAngle;
    };
    if (!validAngle(fov.angleLeft) || !validAngle(fov.angleRight) ||
        !validAngle(fov.angleDown) || !validAngle(fov.angleUp)) {
        return false;
    }
    const float left = std::tan(fov.angleLeft);
    const float right = std::tan(fov.angleRight);
    const float bottom = std::tan(fov.angleDown);
    const float top = std::tan(fov.angleUp);
    const float horizontalSpan = right - left;
    const float verticalSpan = top - bottom;
    const float maxTanX = std::fmax(std::fabs(left), std::fabs(right));
    const float maxTanY = std::fmax(std::fabs(bottom), std::fabs(top));
    if (!std::isfinite(horizontalSpan) || !std::isfinite(verticalSpan) ||
        horizontalSpan <= 0.0f || verticalSpan <= 0.0f ||
        !std::isfinite(maxTanX) || !std::isfinite(maxTanY) ||
        maxTanX <= 0.0f || maxTanY <= 0.0f) {
        return false;
    }
    // Crop-equivalent asymmetric adjustment for preserved-projection VFX cameras
    // (View 1): matches main's symmetric render + OpenXR UV crop pixel-for-pixel
    // so screen-edge speed lines / dash VFX stay centered on each eye's optical axis.
    const float clipWScale = -p._34;
    p._11 *= (2.0f * maxTanX) / horizontalSpan;
    p._22 *= (2.0f * maxTanY) / verticalSpan;
    p._31 = clipWScale * (right + left) / horizontalSpan;
    p._32 = clipWScale * (top + bottom) / verticalSpan;
    camera.verticalFov = 2.0f * std::atan(clipWScale / p._22);
    camera.aspect = p._22 / p._11;
    return IsFinite(p) && p._11 > 0.0f && p._22 > 0.0f &&
           std::isfinite(camera.verticalFov) && camera.verticalFov > 0.0f &&
           std::isfinite(camera.aspect) && camera.aspect > 0.0f;
}

inline void StoreXyz(XMFLOAT4& target, FXMVECTOR value) noexcept {
    XMStoreFloat4(&target, XMVectorSetW(value, target.w));
}

inline bool IsUsableView(const CameraFields& fields) noexcept {
    return IsFinite(fields.eye) && IsFinite(fields.at) && IsFinite(fields.up) &&
           IsFinite(fields.viewProjection) && IsRigid(fields.view, XMLoadFloat4x4(&fields.view));
}

inline void ClearCameraRollAndDirtyFlags(std::span<std::byte> camera) noexcept {
    constexpr std::size_t kCameraRollOffset = 0x150;
    constexpr std::size_t kCameraDirtyFlagOffset = 0x160;
    if (camera.size() >= kCameraRollOffset + sizeof(float)) {
        constexpr float zeroRoll = 0.0f;
        std::memcpy(camera.data() + kCameraRollOffset, &zeroRoll, sizeof(zeroRoll));
    }
    if (camera.size() >= kCameraDirtyFlagOffset + 2) {
        camera[kCameraDirtyFlagOffset] = std::byte{0};
        camera[kCameraDirtyFlagOffset + 1] = std::byte{0};
    }
}


}  // namespace dwvr::stereo_math_detail
