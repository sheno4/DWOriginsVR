#include "katana_stereo.hpp"

#include <DirectXMath.h>

#include <cmath>
#include <cstring>
#include <numbers>

namespace dwvr {
namespace {

using namespace DirectX;

constexpr std::size_t cameraFieldsOffset = 0x10;
constexpr float matrixTolerance = 1.0e-3f;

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

bool IsFinite(const XMFLOAT4& v) noexcept {
    return std::isfinite(v.x) && std::isfinite(v.y) &&
           std::isfinite(v.z) && std::isfinite(v.w);
}

bool IsFinite(const XMFLOAT4X4& matrix) noexcept {
    for (const auto& row : matrix.m) {
        for (const float value : row) {
            if (!std::isfinite(value)) {
                return false;
            }
        }
    }
    return true;
}

bool MatchesBaseView(const XMFLOAT4X4& baseView, const XMFLOAT4X4& view) noexcept {
    for (std::size_t row = 0; row < 4; ++row) {
        for (std::size_t column = 0; column < 4; ++column) {
            if (baseView.m[row][column] != view.m[row][column]) {
                return false;
            }
        }
    }
    return true;
}

bool IsRigid(const XMFLOAT4X4& view, const XMMATRIX& matrix) noexcept {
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

bool IsReverseDepthPerspective(const CameraFields& camera) noexcept {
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

bool ReadPose(const XrPosef& pose, float unitsPerMeter,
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

bool SetProjection(CameraFields& camera, const XrFovf& fov) noexcept {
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
    if (horizontalSpan <= 0.0f || verticalSpan <= 0.0f) {
        return false;
    }

    auto& p = camera.projection;
    const float clipWScale = -p._34;
    p._11 = 2.0f * clipWScale / horizontalSpan;
    p._22 = 2.0f * clipWScale / verticalSpan;
    p._31 = clipWScale * ((right + left) / horizontalSpan);
    p._32 = clipWScale * ((top + bottom) / verticalSpan);

    // The engine stores a scalar FOV and an aspect. Match the new focal
    // scales while the projection matrix carries the off-center shift.
    camera.verticalFov = 2.0f * std::atan(verticalSpan / 2.0f);
    camera.aspect = horizontalSpan / verticalSpan;
    return IsFinite(p) && p._11 > 0.0f && p._22 > 0.0f &&
           std::isfinite(camera.verticalFov) && camera.verticalFov > 0.0f &&
           std::isfinite(camera.aspect) && camera.aspect > 0.0f;
}

void StoreXyz(XMFLOAT4& target, FXMVECTOR value) noexcept {
    XMStoreFloat4(&target, XMVectorSetW(value, target.w));
}

bool IsUsableView(const CameraFields& fields) noexcept {
    return IsFinite(fields.eye) && IsFinite(fields.at) && IsFinite(fields.up) &&
           IsFinite(fields.viewProjection) && MatchesBaseView(fields.baseView, fields.view) &&
           IsRigid(fields.view, XMLoadFloat4x4(&fields.view));
}

}  // namespace

bool ApplyKatanaEye(std::span<std::byte> camera, const XrPosef& anchor,
                    const XrView& eye, float unitsPerMeter,
                    const KatanaCameraBasis* sharedBasis) noexcept {
    if (camera.size() < cameraFieldsOffset + sizeof(CameraFields) ||
        !std::isfinite(unitsPerMeter) || unitsPerMeter <= 0.0f) {
        return false;
    }

    auto* bytes = camera.data() + cameraFieldsOffset;
    CameraFields fields{};
    std::memcpy(&fields, bytes, sizeof(fields));
    if (!IsUsableView(fields) || !IsReverseDepthPerspective(fields)) {
        return false;
    }
    if (sharedBasis != nullptr) {
        CameraFields basis{};
        std::memcpy(&basis, sharedBasis->data() + cameraFieldsOffset, sizeof(basis));
        if (fields.nearPlane != basis.nearPlane || fields.farPlane != basis.farPlane ||
            !IsUsableView(basis)) {
            return false;
        }
        // The stereo pair shares the originals of Eye, At, Up and View.
        // Projection retains the receiving frame's native depth terms.
        fields.eye = basis.eye;
        fields.at = basis.at;
        fields.up = basis.up;
        fields.baseView = basis.baseView;
        fields.view = basis.view;
    }
    const XMMATRIX nativeView = XMLoadFloat4x4(&fields.view);
    const auto eyeToTarget = XMVectorSubtract(XMLoadFloat4(&fields.at), XMLoadFloat4(&fields.eye));
    const float distance = XMVectorGetX(XMVector3Length(eyeToTarget));
    if (!std::isfinite(distance) || distance <= 0.0f) {
        return false;
    }

    XMVECTOR anchorRotation{};
    XMVECTOR anchorPosition{};
    XMVECTOR eyeRotation{};
    XMVECTOR eyePosition{};
    if (!ReadPose(anchor, unitsPerMeter, anchorRotation, anchorPosition) ||
        !ReadPose(eye.pose, unitsPerMeter, eyeRotation, eyePosition) ||
        !SetProjection(fields, eye.fov)) {
        return false;
    }

    const XMMATRIX anchorPose = XMMatrixRotationQuaternion(anchorRotation) *
                                XMMatrixTranslationFromVector(anchorPosition);
    const XMMATRIX inverseEyePose = XMMatrixTranslationFromVector(XMVectorNegate(eyePosition)) *
                                    XMMatrixRotationQuaternion(XMQuaternionConjugate(eyeRotation));
    const XMMATRIX newView = nativeView * anchorPose * inverseEyePose;
    XMStoreFloat4x4(&fields.view, newView);
    if (!IsRigid(fields.view, newView)) {
        return false;
    }
    fields.baseView = fields.view;
    XMStoreFloat4x4(&fields.viewProjection, newView * XMLoadFloat4x4(&fields.projection));
    const XMMATRIX eyeToWorld = XMMatrixInverse(nullptr, newView);
    const auto eyeWorld = eyeToWorld.r[3];
    const auto backward = XMVector3Normalize(eyeToWorld.r[2]);
    const auto targetWorld = XMVectorSubtract(eyeWorld, XMVectorScale(backward, distance));
    StoreXyz(fields.eye, eyeWorld);
    StoreXyz(fields.at, targetWorld);
    StoreXyz(fields.up, XMVector3Normalize(eyeToWorld.r[1]));
    if (!IsFinite(fields.eye) || !IsFinite(fields.at) || !IsFinite(fields.up) ||
        !IsFinite(fields.viewProjection)) {
        return false;
    }

    std::memcpy(bytes, &fields, offsetof(CameraFields, nearPlane));
    std::memcpy(bytes + offsetof(CameraFields, verticalFov), &fields.verticalFov,
                sizeof(fields.verticalFov) + sizeof(fields.aspect));
    return true;
}

bool PreserveKatanaSkyView(std::span<std::byte> camera, float originalEyeHeight) noexcept {
    if (camera.size() < KatanaCameraBasis{}.size()) {
        return false;
    }
    auto* bytes = camera.data() + cameraFieldsOffset;
    CameraFields fields{};
    std::memcpy(&fields, bytes, sizeof(fields));
    const float shift = fields.eye.y - originalEyeHeight;
    fields.at.y += shift;
    const auto undoWorldShift = XMMatrixTranslation(0.0f, -shift, 0.0f);
    const auto view = undoWorldShift * XMLoadFloat4x4(&fields.view);
    XMStoreFloat4x4(&fields.baseView, undoWorldShift * XMLoadFloat4x4(&fields.baseView));
    XMStoreFloat4x4(&fields.view, view);
    XMStoreFloat4x4(&fields.viewProjection, view * XMLoadFloat4x4(&fields.projection));
    if (!IsFinite(fields.at) || !IsFinite(fields.baseView) ||
        !IsFinite(fields.view) || !IsFinite(fields.viewProjection)) {
        return false;
    }
    std::memcpy(bytes, &fields, offsetof(CameraFields, nearPlane));
    return true;
}

bool PreserveKatanaSkyRayOptics(std::span<std::byte> rayCamera,
                                std::span<const std::byte> renderedCamera) noexcept {
    if (rayCamera.size() < KatanaCameraBasis{}.size() || renderedCamera.size() < KatanaCameraBasis{}.size()) {
        return false;
    }
    auto* bytes = rayCamera.data() + cameraFieldsOffset;
    CameraFields rays{};
    CameraFields rendered{};
    std::memcpy(&rays, bytes, sizeof(rays));
    std::memcpy(&rendered, renderedCamera.data() + cameraFieldsOffset, sizeof(rendered));
    if (!IsFinite(rays.view) || !IsFinite(rays.projection) || !IsFinite(rendered.projection) ||
        !IsRigid(rendered.view, XMLoadFloat4x4(&rendered.view)) ||
        rendered.projection._11 <= 0.0f || rendered.projection._22 <= 0.0f ||
        rays.projection._34 != -1.0f || rendered.projection._34 != -1.0f) {
        return false;
    }
    constexpr auto rotationBytes = 3 * sizeof(XMFLOAT4);
    std::memcpy(rays.view.m, rendered.view.m, rotationBytes);
    rays.projection._11 = rendered.projection._11;
    rays.projection._22 = rendered.projection._22;
    rays.projection._31 = rendered.projection._31;
    rays.projection._32 = rendered.projection._32;
    constexpr auto matrices = offsetof(CameraFields, view);
    constexpr auto end = offsetof(CameraFields, viewProjection);
    std::memcpy(bytes + matrices, reinterpret_cast<const std::byte*>(&rays) + matrices, end - matrices);
    return true;
}

std::optional<KatanaEyeCameras> KatanaEyeCameras::Build(std::span<const std::byte> nativeCamera,
                                                      const XrPosef& anchor,
                                                      const std::array<XrView, 2>& eyes,
                                                      float unitsPerMeter) noexcept {
    KatanaEyeCameras pair;
    if (nativeCamera.size() < pair.cameras_[0].size()) {
        return std::nullopt;
    }
    for (std::size_t eye = 0; eye < eyes.size(); ++eye) {
        auto& out = pair.cameras_[eye];
        std::memcpy(out.data(), nativeCamera.data(), out.size());
        if (!ApplyKatanaEye(out, anchor, eyes[eye], unitsPerMeter)) {
            return std::nullopt;
        }
    }
    return pair;
}

bool KatanaEyeCameras::Write(std::size_t eye, std::span<std::byte> nativeCamera) const noexcept {
    if (eye >= cameras_.size() || nativeCamera.size() < cameras_[eye].size()) {
        return false;
    }
    std::memcpy(nativeCamera.data() + cameraFieldsOffset, cameras_[eye].data() + cameraFieldsOffset,
                sizeof(CameraFields));
    return true;
}

bool KatanaEyeCameras::MatchesView(std::size_t eye, std::span<const std::byte> view) const noexcept {
    constexpr auto offset = cameraFieldsOffset + offsetof(CameraFields, view);
    constexpr auto length = 2 * sizeof(XMFLOAT4X4);
    return eye < cameras_.size() && view.size() >= offset + length &&
           std::memcmp(view.data() + offset, cameras_[eye].data() + offset, length) == 0;
}

}  // namespace dwvr
