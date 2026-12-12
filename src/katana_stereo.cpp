#include "katana_stereo.hpp"

#include <DirectXMath.h>

#include <algorithm>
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

    const float tanHalfX = std::fmax(std::fabs(left), std::fabs(right));
    const float tanHalfY = std::fmax(std::fabs(bottom), std::fabs(top));
    if (!std::isfinite(tanHalfX) || !std::isfinite(tanHalfY) ||
        tanHalfX <= 0.0f || tanHalfY <= 0.0f) {
        return false;
    }

    auto& p = camera.projection;
    const float clipWScale = -p._34;
    // Render Katana with a strictly symmetric bounding projection so every
    // engine shader and frustum builder that assumes _31 == 0 and _32 == 0
    // (deferred lighting, shadows, sky, volumetric fog, SSAO, post-effects)
    // matches the geometry pass pixel-for-pixel. XrBlit crops the exact
    // asymmetric OpenXR sub-rectangle when transferring to the headset.
    p._11 = clipWScale / tanHalfX;
    p._22 = clipWScale / tanHalfY;
    p._31 = 0.0f;
    p._32 = 0.0f;

    camera.verticalFov = 2.0f * std::atan(tanHalfY);
    camera.aspect = tanHalfX / tanHalfY;
    return IsFinite(p) && p._11 > 0.0f && p._22 > 0.0f &&
           std::isfinite(camera.verticalFov) && camera.verticalFov > 0.0f &&
           std::isfinite(camera.aspect) && camera.aspect > 0.0f;
}

void StoreXyz(XMFLOAT4& target, FXMVECTOR value) noexcept {
    XMStoreFloat4(&target, XMVectorSetW(value, target.w));
}

bool IsUsableView(const CameraFields& fields) noexcept {
    return IsFinite(fields.eye) && IsFinite(fields.at) && IsFinite(fields.up) &&
           IsFinite(fields.viewProjection) && IsRigid(fields.view, XMLoadFloat4x4(&fields.view));
}

void ClearCameraRollAndDirtyFlags(std::span<std::byte> camera) noexcept {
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

bool ApplyKatanaEyeImpl(std::span<std::byte> camera, const XrPosef& anchor,
                        const XrView& eye, float unitsPerMeter,
                        const KatanaCameraBasis* sharedBasis,
                        bool preserveAuthoredProjection) noexcept {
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
        !ReadPose(eye.pose, unitsPerMeter, eyeRotation, eyePosition)) {
        return false;
    }
    if (preserveAuthoredProjection) {
        fields.projection._31 = 0.0f;
        fields.projection._32 = 0.0f;
    } else if (!SetProjection(fields, eye.fov)) {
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
    // Zero camera->roll (+0x150) and view/proj dirty flags (+0x160/+0x161) when
    // present so Camera::BuildView reproduces fields.view without double-applying roll.
    ClearCameraRollAndDirtyFlags(camera);
    return true;
}

}  // namespace

bool ApplyKatanaEye(std::span<std::byte> camera, const XrPosef& anchor,
                    const XrView& eye, float unitsPerMeter,
                    const KatanaCameraBasis* sharedBasis) noexcept {
    return ApplyKatanaEyeImpl(camera, anchor, eye, unitsPerMeter, sharedBasis, false);
}

bool IsKatanaGameplayDepthRange(float nearPlane, float farPlane) noexcept {
    return std::isfinite(nearPlane) && std::isfinite(farPlane) && nearPlane > 0.0f &&
           farPlane >= 1000.0f && farPlane > nearPlane;
}

bool ApplyKatanaHeadCullingCamera(std::span<std::byte> camera, const XrPosef& anchor,
                                  const std::array<XrView, 2>& eyes, float unitsPerMeter,
                                  float fovPadding) noexcept {
    if (camera.size() < cameraFieldsOffset + sizeof(CameraFields) ||
        !std::isfinite(unitsPerMeter) || unitsPerMeter <= 0.0f ||
        !std::isfinite(fovPadding) || fovPadding < 1.0f || fovPadding > 3.0f) {
        return false;
    }

    auto* bytes = camera.data() + cameraFieldsOffset;
    CameraFields fields{};
    std::memcpy(&fields, bytes, sizeof(fields));
    if (!IsUsableView(fields) || !IsReverseDepthPerspective(fields)) {
        return false;
    }
    const XMMATRIX nativeView = XMLoadFloat4x4(&fields.view);
    const auto eyeToTarget = XMVectorSubtract(XMLoadFloat4(&fields.at), XMLoadFloat4(&fields.eye));
    const float distance = XMVectorGetX(XMVector3Length(eyeToTarget));
    if (!std::isfinite(distance) || distance <= 0.0f) {
        return false;
    }

    XMVECTOR anchorRotation{};
    XMVECTOR anchorPosition{};
    XMVECTOR leftRotation{};
    XMVECTOR leftPosition{};
    XMVECTOR rightRotation{};
    XMVECTOR rightPosition{};
    if (!ReadPose(anchor, unitsPerMeter, anchorRotation, anchorPosition) ||
        !ReadPose(eyes[0].pose, unitsPerMeter, leftRotation, leftPosition) ||
        !ReadPose(eyes[1].pose, unitsPerMeter, rightRotation, rightPosition)) {
        return false;
    }

    constexpr float rightAngle = std::numbers::pi_v<float> / 2.0f;
    const auto validAngle = [](float value) {
        return std::isfinite(value) && std::fabs(value) < rightAngle;
    };
    float tanHalfX = 0.0f;
    float tanHalfY = 0.0f;
    for (const auto& eye : eyes) {
        if (!validAngle(eye.fov.angleLeft) || !validAngle(eye.fov.angleRight) ||
            !validAngle(eye.fov.angleDown) || !validAngle(eye.fov.angleUp)) {
            return false;
        }
        const float left = std::tan(eye.fov.angleLeft);
        const float right = std::tan(eye.fov.angleRight);
        const float bottom = std::tan(eye.fov.angleDown);
        const float top = std::tan(eye.fov.angleUp);
        if (right <= left || top <= bottom) {
            return false;
        }
        tanHalfX = std::fmax(tanHalfX, std::fmax(std::fabs(left), std::fabs(right)));
        tanHalfY = std::fmax(tanHalfY, std::fmax(std::fabs(bottom), std::fabs(top)));
    }
    constexpr float kMaxCullingTan = 7.1153697f;  // tan(82 degrees)
    tanHalfX = std::fmin(tanHalfX * fovPadding, kMaxCullingTan);
    tanHalfY = std::fmin(tanHalfY * fovPadding, kMaxCullingTan);
    if (!std::isfinite(tanHalfX) || !std::isfinite(tanHalfY) || tanHalfX <= 0.0f || tanHalfY <= 0.0f) {
        return false;
    }

    const XMVECTOR headPosition = XMVectorScale(XMVectorAdd(leftPosition, rightPosition), 0.5f);
    const XMVECTOR headRotation = XMQuaternionNormalize(XMQuaternionSlerp(leftRotation, rightRotation, 0.5f));
    const XMMATRIX anchorPose = XMMatrixRotationQuaternion(anchorRotation) *
                                XMMatrixTranslationFromVector(anchorPosition);
    const XMMATRIX inverseHeadPose = XMMatrixTranslationFromVector(XMVectorNegate(headPosition)) *
                                     XMMatrixRotationQuaternion(XMQuaternionConjugate(headRotation));
    const XMMATRIX newView = nativeView * anchorPose * inverseHeadPose;
    XMStoreFloat4x4(&fields.view, newView);
    if (!IsRigid(fields.view, newView)) {
        return false;
    }
    fields.baseView = fields.view;

    const float clipWScale = -fields.projection._34;
    fields.projection._11 = clipWScale / tanHalfX;
    fields.projection._22 = clipWScale / tanHalfY;
    fields.projection._31 = 0.0f;
    fields.projection._32 = 0.0f;
    fields.verticalFov = 2.0f * std::atan(tanHalfY);
    fields.aspect = tanHalfX / tanHalfY;

    XMStoreFloat4x4(&fields.viewProjection, newView * XMLoadFloat4x4(&fields.projection));
    const XMMATRIX headToWorld = XMMatrixInverse(nullptr, newView);
    const auto headWorld = headToWorld.r[3];
    const auto backward = XMVector3Normalize(headToWorld.r[2]);
    const auto targetWorld = XMVectorSubtract(headWorld, XMVectorScale(backward, distance));
    StoreXyz(fields.eye, headWorld);
    StoreXyz(fields.at, targetWorld);
    StoreXyz(fields.up, XMVector3Normalize(headToWorld.r[1]));
    if (!IsFinite(fields.eye) || !IsFinite(fields.at) || !IsFinite(fields.up) ||
        !IsFinite(fields.projection) || !IsFinite(fields.viewProjection) ||
        !std::isfinite(fields.verticalFov) || !std::isfinite(fields.aspect)) {
        return false;
    }

    std::memcpy(bytes, &fields, offsetof(CameraFields, nearPlane));
    std::memcpy(bytes + offsetof(CameraFields, verticalFov), &fields.verticalFov,
                sizeof(fields.verticalFov) + sizeof(fields.aspect));
    ClearCameraRollAndDirtyFlags(camera);
    return true;
}

bool ApplyKatanaHeadCullingCameraNoHeader(std::span<std::byte> cameraNoHeader,
                                          const XrPosef& anchor,
                                          const std::array<XrView, 2>& eyes,
                                          float unitsPerMeter,
                                          float fovPadding) noexcept {
    if (cameraNoHeader.size() < sizeof(CameraFields)) {
        return false;
    }
    KatanaCameraBasis scratch{};
    std::memcpy(scratch.data() + cameraFieldsOffset, cameraNoHeader.data(), sizeof(CameraFields));
    if (!ApplyKatanaHeadCullingCamera(scratch, anchor, eyes, unitsPerMeter, fovPadding)) {
        return false;
    }
    std::memcpy(cameraNoHeader.data(), scratch.data() + cameraFieldsOffset, sizeof(CameraFields));
    return true;
}

bool DeriveKatanaAnchorView(std::span<const std::byte, 64> eyeViewBytes,
                            const XrPosef& anchor, const XrPosef& eyePose,
                            float unitsPerMeter,
                            std::span<std::byte, 64> outAnchorViewBytes) noexcept {
    if (!std::isfinite(unitsPerMeter) || unitsPerMeter <= 0.0f) {
        return false;
    }
    XMFLOAT4X4 eyeView{};
    std::memcpy(&eyeView, eyeViewBytes.data(), sizeof(eyeView));
    const XMMATRIX eyeViewMat = XMLoadFloat4x4(&eyeView);
    if (!IsRigid(eyeView, eyeViewMat)) {
        return false;
    }
    XMVECTOR anchorRotation{};
    XMVECTOR anchorPosition{};
    XMVECTOR eyeRotation{};
    XMVECTOR eyePosition{};
    if (!ReadPose(anchor, unitsPerMeter, anchorRotation, anchorPosition) ||
        !ReadPose(eyePose, unitsPerMeter, eyeRotation, eyePosition)) {
        return false;
    }
    const XMMATRIX eyePoseMat = XMMatrixRotationQuaternion(eyeRotation) *
                                XMMatrixTranslationFromVector(eyePosition);
    const XMMATRIX invAnchorPose = XMMatrixTranslationFromVector(XMVectorNegate(anchorPosition)) *
                                   XMMatrixRotationQuaternion(XMQuaternionConjugate(anchorRotation));
    const XMMATRIX anchorViewMat = eyeViewMat * eyePoseMat * invAnchorPose;
    XMFLOAT4X4 anchorView{};
    XMStoreFloat4x4(&anchorView, anchorViewMat);
    if (!IsRigid(anchorView, anchorViewMat)) {
        return false;
    }
    std::memcpy(outAnchorViewBytes.data(), &anchorView, sizeof(anchorView));
    return true;
}

bool DeriveKatanaHeadToWorld(std::span<const std::byte, 64> anchorViewBytes,
                             const XrPosef& anchor, const std::array<XrView, 2>& eyes,
                             float unitsPerMeter,
                             std::span<std::byte, 64> outHeadToWorldBytes) noexcept {
    if (!std::isfinite(unitsPerMeter) || unitsPerMeter <= 0.0f) {
        return false;
    }
    XMFLOAT4X4 anchorView{};
    std::memcpy(&anchorView, anchorViewBytes.data(), sizeof(anchorView));
    const XMMATRIX anchorViewMat = XMLoadFloat4x4(&anchorView);
    if (!IsRigid(anchorView, anchorViewMat)) {
        return false;
    }
    XMVECTOR anchorRotation{};
    XMVECTOR anchorPosition{};
    XMVECTOR leftRotation{};
    XMVECTOR leftPosition{};
    XMVECTOR rightRotation{};
    XMVECTOR rightPosition{};
    if (!ReadPose(anchor, unitsPerMeter, anchorRotation, anchorPosition) ||
        !ReadPose(eyes[0].pose, unitsPerMeter, leftRotation, leftPosition) ||
        !ReadPose(eyes[1].pose, unitsPerMeter, rightRotation, rightPosition)) {
        return false;
    }
    const XMVECTOR headPosition = XMVectorScale(XMVectorAdd(leftPosition, rightPosition), 0.5f);
    const XMVECTOR headRotation = XMQuaternionNormalize(XMQuaternionSlerp(leftRotation, rightRotation, 0.5f));
    const XMMATRIX anchorPose = XMMatrixRotationQuaternion(anchorRotation) *
                                XMMatrixTranslationFromVector(anchorPosition);
    const XMMATRIX inverseHeadPose = XMMatrixTranslationFromVector(XMVectorNegate(headPosition)) *
                                     XMMatrixRotationQuaternion(XMQuaternionConjugate(headRotation));
    const XMMATRIX headViewMat = anchorViewMat * anchorPose * inverseHeadPose;
    XMFLOAT4X4 headView{};
    XMStoreFloat4x4(&headView, headViewMat);
    if (!IsRigid(headView, headViewMat)) {
        return false;
    }
    const XMMATRIX headToWorldMat = XMMatrixInverse(nullptr, headViewMat);
    XMFLOAT4X4 headToWorld{};
    XMStoreFloat4x4(&headToWorld, headToWorldMat);
    if (!IsFinite(headToWorld)) {
        return false;
    }
    std::memcpy(outHeadToWorldBytes.data(), &headToWorld, sizeof(headToWorld));
    return true;
}

namespace {

bool IsValidKatanaUiViewProj(const XMFLOAT4X4& vp) noexcept {
    // Accepts both Katana SSL Mode 1 (Ortho: _14=_24=_34=0, _44=1) and Mode 0
    // (Perspective: _14=_24=0, _34=-1, _44=+eyeZ), while rejecting arbitrary
    // rotated/world 3D perspective cameras whose _14/_24 are non-zero.
    return IsFinite(vp) &&
           std::fabs(vp._11) >= 1.0e-6f &&
           std::fabs(vp._22) >= 1.0e-6f &&
           std::fabs(vp._14) <= 1.0e-4f &&
           std::fabs(vp._24) <= 1.0e-4f &&
           vp._44 > 0.5f;
}

void UprightOverheadAxes(const XMMATRIX& head, XMVECTOR& right, XMVECTOR& up) noexcept {
    const auto back = XMVector3Normalize(head.r[2]);
    const auto horizontal = XMVector3Cross(XMVectorSet(0.0f, 1.0f, 0.0f, 0.0f), back);
    right = XMVectorGetX(XMVector3LengthSq(horizontal)) >= 1.0e-6f
                ? XMVector3Normalize(horizontal) : XMVector3Normalize(head.r[0]);
    up = XMVector3Normalize(XMVector3Cross(back, right));
}

}  // namespace

bool BuildKatanaInSceneHudTransform(std::span<const std::byte, 64> vpOrigBytes,
                                    std::span<const std::byte, 64> anchorViewBytes,
                                    std::span<const std::byte, 64> headToWorldBytes,
                                    float unitsPerMeter, float distanceMeters,
                                    float widthMeters, float heightMeters,
                                    std::span<std::byte, 64> outAffineBytes,
                                    std::array<float, 3>* outPlaneCenter) noexcept {
    if (!std::isfinite(unitsPerMeter) || unitsPerMeter <= 0.0f ||
        !std::isfinite(distanceMeters) || distanceMeters <= 0.1f ||
        !std::isfinite(widthMeters) || widthMeters <= 0.05f ||
        !std::isfinite(heightMeters) || heightMeters <= 0.05f) {
        return false;
    }
    XMFLOAT4X4 vp{};
    XMFLOAT4X4 anchorView{};
    XMFLOAT4X4 headToWorld{};
    std::memcpy(&vp, vpOrigBytes.data(), sizeof(vp));
    std::memcpy(&anchorView, anchorViewBytes.data(), sizeof(anchorView));
    std::memcpy(&headToWorld, headToWorldBytes.data(), sizeof(headToWorld));
    const XMMATRIX anchorViewMat = XMLoadFloat4x4(&anchorView);
    const XMMATRIX headMat = XMLoadFloat4x4(&headToWorld);
    if (!IsValidKatanaUiViewProj(vp) ||
        !IsRigid(anchorView, anchorViewMat) ||
        !IsRigid(headToWorld, headMat)) {
        return false;
    }

    const XMMATRIX anchorToWorld = XMMatrixInverse(nullptr, anchorViewMat);
    const XMVECTOR worldUp = XMVectorSet(0.0f, 1.0f, 0.0f, 0.0f);
    const XMVECTOR rawForward = XMVectorNegate(anchorToWorld.r[2]);
    XMVECTOR horizForward = XMVectorSet(XMVectorGetX(rawForward), 0.0f, XMVectorGetZ(rawForward), 0.0f);
    if (XMVectorGetX(XMVector3LengthSq(horizForward)) < 1.0e-6f) {
        const XMVECTOR rawRight = anchorToWorld.r[0];
        const XMVECTOR horizRight = XMVectorSet(XMVectorGetX(rawRight), 0.0f, XMVectorGetZ(rawRight), 0.0f);
        if (XMVectorGetX(XMVector3LengthSq(horizRight)) >= 1.0e-6f) {
            // Right-handed: cross(+Y, +X) = -Z (forward).
            horizForward = XMVector3Cross(worldUp, horizRight);
        } else {
            const XMVECTOR rawUp = anchorToWorld.r[1];
            horizForward = XMVectorSet(XMVectorGetX(rawUp), 0.0f, XMVectorGetZ(rawUp), 0.0f);
        }
        if (XMVectorGetX(XMVector3LengthSq(horizForward)) < 1.0e-6f) {
            horizForward = XMVectorSet(0.0f, 0.0f, -1.0f, 0.0f);
        }
    }
    // Strictly upright horizontal gameplay forward yaw: zero camera pitch,
    // zero camera roll, and completely independent of HMD head rotation.
    const XMVECTOR forward = XMVector3Normalize(horizForward);
    const XMVECTOR up = worldUp;
    // Right-handed: cross(-Z, +Y) = +X (right).
    const XMVECTOR right = XMVector3Normalize(XMVector3Cross(forward, up));
    const XMVECTOR headPos = headMat.r[3];

    const float halfW = 0.5f * widthMeters * unitsPerMeter;
    const float halfH = 0.5f * heightMeters * unitsPerMeter;
    const XMVECTOR planeCenter = XMVectorAdd(headPos, XMVectorScale(forward, distanceMeters * unitsPerMeter));
    if (outPlaneCenter != nullptr) {
        XMFLOAT3 centerF{};
        XMStoreFloat3(&centerF, planeCenter);
        *outPlaneCenter = {centerF.x, centerF.y, centerF.z};
    }

    const XMVECTOR axisX = XMVectorScale(right, halfW);
    const XMVECTOR axisY = XMVectorScale(up, halfH);
    const float invW = 1.0f / vp._44;

    // Row-vector mapping at reference plane w = vp._44:
    // (x, y, z, 1) * A -> planeCenter + ndcX * axisX + ndcY * axisY.
    const XMVECTOR row0 = XMVectorScale(XMVectorAdd(XMVectorScale(axisX, vp._11), XMVectorScale(axisY, vp._12)), invW);
    const XMVECTOR row1 = XMVectorScale(XMVectorAdd(XMVectorScale(axisX, vp._21), XMVectorScale(axisY, vp._22)), invW);
    const XMVECTOR row2 = XMVectorScale(XMVectorAdd(XMVectorScale(axisX, vp._31), XMVectorScale(axisY, vp._32)), invW);
    const XMVECTOR row3 = XMVectorSetW(
        XMVectorAdd(planeCenter,
                    XMVectorScale(XMVectorAdd(XMVectorScale(axisX, vp._41), XMVectorScale(axisY, vp._42)), invW)),
        1.0f);

    XMMATRIX affine{};
    affine.r[0] = XMVectorSetW(row0, 0.0f);
    affine.r[1] = XMVectorSetW(row1, 0.0f);
    affine.r[2] = XMVectorSetW(row2, 0.0f);
    affine.r[3] = row3;

    XMFLOAT4X4 out{};
    XMStoreFloat4x4(&out, affine);
    if (!IsFinite(out)) {
        return false;
    }
    std::memcpy(outAffineBytes.data(), &out, sizeof(out));
    return true;
}

bool BuildKatanaHeadAlignedPlaneTransform(std::span<const std::byte, 64> vpOrigBytes,
                                          std::span<const std::byte, 64> headToWorldBytes,
                                          float unitsPerMeter, float distanceMeters,
                                          float widthMeters, float heightMeters,
                                          std::span<std::byte, 64> outAffineBytes,
                                          std::array<float, 3>* outPlaneCenter) noexcept {
    if (!std::isfinite(unitsPerMeter) || unitsPerMeter <= 0.0f ||
        !std::isfinite(distanceMeters) || distanceMeters <= 0.1f ||
        !std::isfinite(widthMeters) || widthMeters <= 0.05f ||
        !std::isfinite(heightMeters) || heightMeters <= 0.05f) {
        return false;
    }
    XMFLOAT4X4 vp{};
    XMFLOAT4X4 headToWorld{};
    std::memcpy(&vp, vpOrigBytes.data(), sizeof(vp));
    std::memcpy(&headToWorld, headToWorldBytes.data(), sizeof(headToWorld));
    const XMMATRIX headMat = XMLoadFloat4x4(&headToWorld);
    if (!IsValidKatanaUiViewProj(vp) || !IsRigid(headToWorld, headMat)) {
        return false;
    }
    const XMVECTOR headPos = headMat.r[3];
    const XMVECTOR forward = XMVector3Normalize(XMVectorNegate(headMat.r[2]));
    XMVECTOR right{}, up{};
    UprightOverheadAxes(headMat, right, up);

    const float halfW = 0.5f * widthMeters * unitsPerMeter;
    const float halfH = 0.5f * heightMeters * unitsPerMeter;
    const XMVECTOR planeCenter = XMVectorAdd(headPos, XMVectorScale(forward, distanceMeters * unitsPerMeter));
    if (outPlaneCenter != nullptr) {
        XMFLOAT3 centerF{};
        XMStoreFloat3(&centerF, planeCenter);
        *outPlaneCenter = {centerF.x, centerF.y, centerF.z};
    }

    const XMVECTOR axisX = XMVectorScale(right, halfW);
    const XMVECTOR axisY = XMVectorScale(up, halfH);
    const float invW = 1.0f / vp._44;
    const XMVECTOR row0 = XMVectorScale(XMVectorAdd(XMVectorScale(axisX, vp._11), XMVectorScale(axisY, vp._12)), invW);
    const XMVECTOR row1 = XMVectorScale(XMVectorAdd(XMVectorScale(axisX, vp._21), XMVectorScale(axisY, vp._22)), invW);
    const XMVECTOR row2 = XMVectorScale(XMVectorAdd(XMVectorScale(axisX, vp._31), XMVectorScale(axisY, vp._32)), invW);
    const XMVECTOR row3 = XMVectorSetW(
        XMVectorAdd(planeCenter,
                    XMVectorScale(XMVectorAdd(XMVectorScale(axisX, vp._41), XMVectorScale(axisY, vp._42)), invW)),
        1.0f);

    XMMATRIX affine{};
    affine.r[0] = XMVectorSetW(row0, 0.0f);
    affine.r[1] = XMVectorSetW(row1, 0.0f);
    affine.r[2] = XMVectorSetW(row2, 0.0f);
    affine.r[3] = row3;

    XMFLOAT4X4 out{};
    XMStoreFloat4x4(&out, affine);
    if (!IsFinite(out)) {
        return false;
    }
    std::memcpy(outAffineBytes.data(), &out, sizeof(out));
    return true;
}

bool BuildKatanaWorldBillboardTransform(std::span<const std::byte, 64> vpOrigBytes,
                                        float pivotNdcX, float pivotNdcY,
                                        const std::array<float, 3>& worldPos,
                                        std::span<const std::byte, 64> headToWorldBytes,
                                        float unitsPerMeter,
                                        float nudgeTowardHeadMeters,
                                        std::span<std::byte, 64> outAffineBytes,
                                        std::array<float, 3>* outPivotOrigin) noexcept {
    if (!std::isfinite(pivotNdcX) || !std::isfinite(pivotNdcY) ||
        !std::isfinite(worldPos[0]) || !std::isfinite(worldPos[1]) || !std::isfinite(worldPos[2]) ||
        !std::isfinite(unitsPerMeter) || unitsPerMeter <= 0.0f ||
        !std::isfinite(nudgeTowardHeadMeters) || nudgeTowardHeadMeters < 0.0f) {
        return false;
    }
    XMFLOAT4X4 vp{};
    XMFLOAT4X4 headToWorld{};
    std::memcpy(&vp, vpOrigBytes.data(), sizeof(vp));
    std::memcpy(&headToWorld, headToWorldBytes.data(), sizeof(headToWorld));
    const XMMATRIX headMat = XMLoadFloat4x4(&headToWorld);
    if (!IsValidKatanaUiViewProj(vp) || !IsRigid(headToWorld, headMat)) {
        return false;
    }
    const XMVECTOR headPos = headMat.r[3];
    const XMVECTOR targetPos = XMVectorSet(worldPos[0], worldPos[1], worldPos[2], 0.0f);

    const XMVECTOR toHead = XMVectorSubtract(headPos, targetPos);
    const float distUnits = XMVectorGetX(XMVector3Length(toHead));
    const float distMeters = distUnits / unitsPerMeter;
    if (!std::isfinite(distMeters) || distMeters < 0.25f || distMeters > 5000.0f) {
        return false;
    }
    const XMVECTOR dirToHead = XMVectorScale(toHead, 1.0f / distUnits);
    const float nudgeUnits = std::min(nudgeTowardHeadMeters * unitsPerMeter, distUnits * 0.25f);
    const XMVECTOR billboardOrigin = XMVectorAdd(targetPos, XMVectorScale(dirToHead, nudgeUnits));

    // Perspective divides by forward depth. Radial distance inflates a
    // peripheral bar by 1/cos(angle) whenever its marker is reacquired.
    const float depth = XMVectorGetX(XMVector3Dot(XMVectorSubtract(headPos, billboardOrigin), headMat.r[2]));
    if (!std::isfinite(depth) || depth <= 0.0f) {
        return false;
    }
    XMVECTOR billboardRight{}, billboardUp{};
    UprightOverheadAxes(headMat, billboardRight, billboardUp);
    const float halfH = depth * kKatanaOverheadTanHalfY;
    const float halfW = halfH * kKatanaOverheadCanvasAspect;

    const XMVECTOR axisX = XMVectorScale(billboardRight, halfW);
    const XMVECTOR axisY = XMVectorScale(billboardUp, halfH);
    const XMVECTOR pivotOrigin = XMVectorSubtract(
        billboardOrigin,
        XMVectorAdd(XMVectorScale(axisX, pivotNdcX), XMVectorScale(axisY, pivotNdcY)));
    if (outPivotOrigin != nullptr) {
        XMFLOAT3 poF{};
        XMStoreFloat3(&poF, pivotOrigin);
        *outPivotOrigin = {poF.x, poF.y, poF.z};
    }

    const float invW = 1.0f / vp._44;
    const XMVECTOR row0 = XMVectorScale(XMVectorAdd(XMVectorScale(axisX, vp._11), XMVectorScale(axisY, vp._12)), invW);
    const XMVECTOR row1 = XMVectorScale(XMVectorAdd(XMVectorScale(axisX, vp._21), XMVectorScale(axisY, vp._22)), invW);
    const XMVECTOR row2 = XMVectorScale(XMVectorAdd(XMVectorScale(axisX, vp._31), XMVectorScale(axisY, vp._32)), invW);
    const XMVECTOR row3 = XMVectorSetW(
        XMVectorAdd(pivotOrigin,
                    XMVectorScale(XMVectorAdd(XMVectorScale(axisX, vp._41), XMVectorScale(axisY, vp._42)), invW)),
        1.0f);

    XMMATRIX affine{};
    affine.r[0] = XMVectorSetW(row0, 0.0f);
    affine.r[1] = XMVectorSetW(row1, 0.0f);
    affine.r[2] = XMVectorSetW(row2, 0.0f);
    affine.r[3] = row3;

    XMFLOAT4X4 out{};
    XMStoreFloat4x4(&out, affine);
    if (!IsFinite(out)) {
        return false;
    }
    std::memcpy(outAffineBytes.data(), &out, sizeof(out));
    return true;
}

bool EvaluateKatanaUiElementWAndNdc(std::span<const std::byte, 64> elemMatBytes,
                                   std::span<const std::byte, 64> vpOrigBytes,
                                   float& outW, float& outNdcX, float& outNdcY) noexcept {
    XMFLOAT4X4 m{};
    XMFLOAT4X4 vp{};
    std::memcpy(&m, elemMatBytes.data(), sizeof(m));
    std::memcpy(&vp, vpOrigBytes.data(), sizeof(vp));
    if (!IsFinite(m) || !IsValidKatanaUiViewProj(vp)) {
        return false;
    }
    const float tx = m._41;
    const float ty = m._42;
    const float tz = m._43;
    const float w0 = tx * vp._14 + ty * vp._24 + tz * vp._34 + vp._44;
    if (!std::isfinite(w0) || w0 <= 1.0e-3f) {
        return false;
    }
    const float invW = 1.0f / w0;
    const float ndcX = (tx * vp._11 + ty * vp._21 + tz * vp._31 + vp._41) * invW;
    const float ndcY = (tx * vp._12 + ty * vp._22 + tz * vp._32 + vp._42) * invW;
    if (!std::isfinite(ndcX) || !std::isfinite(ndcY)) {
        return false;
    }
    outW = w0;
    outNdcX = ndcX;
    outNdcY = ndcY;
    return true;
}

bool AdjustKatanaUiAffineForW(std::span<const std::byte, 64> baseAffineBytes,
                              const std::array<float, 3>& pivotOrigin,
                              float refW, float elementW,
                              std::span<std::byte, 64> outAffineBytes) noexcept {
    if (!std::isfinite(refW) || refW <= 0.5f ||
        !std::isfinite(elementW) || elementW <= 1.0e-3f ||
        !std::isfinite(pivotOrigin[0]) || !std::isfinite(pivotOrigin[1]) || !std::isfinite(pivotOrigin[2])) {
        return false;
    }
    XMFLOAT4X4 base{};
    std::memcpy(&base, baseAffineBytes.data(), sizeof(base));
    if (!IsFinite(base)) {
        return false;
    }
    const float scale = refW / elementW;
    if (!std::isfinite(scale) || scale <= 0.0f) {
        return false;
    }
    if (std::fabs(scale - 1.0f) <= 1.0e-4f) {
        if (outAffineBytes.data() != baseAffineBytes.data()) {
            std::memcpy(outAffineBytes.data(), &base, sizeof(base));
        }
        return true;
    }
    XMFLOAT4X4 out = base;
    for (int r = 0; r < 3; ++r) {
        out.m[r][0] *= scale;
        out.m[r][1] *= scale;
        out.m[r][2] *= scale;
        out.m[r][3] = 0.0f;
    }
    out._41 = pivotOrigin[0] + (base._41 - pivotOrigin[0]) * scale;
    out._42 = pivotOrigin[1] + (base._42 - pivotOrigin[1]) * scale;
    out._43 = pivotOrigin[2] + (base._43 - pivotOrigin[2]) * scale;
    out._44 = 1.0f;
    if (!IsFinite(out)) {
        return false;
    }
    std::memcpy(outAffineBytes.data(), &out, sizeof(out));
    return true;
}

bool BuildKatanaOverheadViewProjection(std::span<const std::byte> camera, const XrFovf& fov,
                                       std::span<std::byte, 64> out) noexcept {
    if (camera.size() < KatanaCameraBasis{}.size()) {
        return false;
    }
    CameraFields fields{};
    std::memcpy(&fields, camera.data() + cameraFieldsOffset, sizeof(fields));
    if (!IsUsableView(fields) || !IsReverseDepthPerspective(fields) || !SetProjection(fields, fov) ||
        !MatchesKatanaProjectionIgnoringJitter(camera.subspan(0xc0, 64),
            std::as_bytes(std::span{&fields.projection, 1u}))) {
        return false;
    }
    XMStoreFloat4x4(&fields.viewProjection, XMLoadFloat4x4(&fields.view) * XMLoadFloat4x4(&fields.projection));
    if (!IsFinite(fields.viewProjection)) {
        return false;
    }
    std::memcpy(out.data(), &fields.viewProjection, sizeof(fields.viewProjection));
    return true;
}

bool BuildKatanaOverheadElement(std::span<const std::byte, 64> elem,
                                std::span<const std::byte, 64> affine,
                                const std::array<float, 3>& pivot, float refW, float elementW,
                                std::span<std::byte, 64> out) noexcept {
    if (!std::isfinite(refW) || refW <= 0.5f || !std::isfinite(elementW) || elementW <= 1.0e-3f) {
        return false;
    }
    XMFLOAT4X4 world{};
    if (!MultiplyKatanaMatrix4x4(elem, affine, std::as_writable_bytes(std::span<XMFLOAT4X4, 1>{&world, 1}))) {
        return false;
    }
    // Apply the perspective divide to the element origin only. Its first
    // three rows already encode the authored glyph/health-bar dimensions.
    const float placement = refW / elementW;
    for (std::size_t i = 0; i < pivot.size(); ++i) {
        world.m[3][i] = pivot[i] + (world.m[3][i] - pivot[i]) * placement;
    }
    if (!IsFinite(world)) {
        return false;
    }
    std::memcpy(out.data(), &world, sizeof(world));
    return true;
}

bool ProjectKatanaWorldToNdc(const std::array<float, 3>& worldPos,
                             std::span<const std::byte, 64> viewProjBytes,
                             float& outNdcX, float& outNdcY) noexcept {
    if (!std::isfinite(worldPos[0]) || !std::isfinite(worldPos[1]) || !std::isfinite(worldPos[2])) {
        return false;
    }
    XMFLOAT4X4 vp{};
    std::memcpy(&vp, viewProjBytes.data(), sizeof(vp));
    if (!IsFinite(vp)) {
        return false;
    }
    const XMVECTOR p = XMVectorSet(worldPos[0], worldPos[1], worldPos[2], 1.0f);
    const XMVECTOR clip = XMVector4Transform(p, XMLoadFloat4x4(&vp));
    const float cw = XMVectorGetW(clip);
    if (!std::isfinite(cw) || cw <= 1.0e-4f) {
        return false;
    }
    const float nx = XMVectorGetX(clip) / cw;
    const float ny = XMVectorGetY(clip) / cw;
    if (!std::isfinite(nx) || !std::isfinite(ny)) {
        return false;
    }
    outNdcX = nx;
    outNdcY = ny;
    return true;
}

bool MultiplyKatanaMatrix4x4(std::span<const std::byte, 64> lhsBytes,
                             std::span<const std::byte, 64> rhsBytes,
                             std::span<std::byte, 64> outBytes) noexcept {
    XMFLOAT4X4 lhs{};
    XMFLOAT4X4 rhs{};
    std::memcpy(&lhs, lhsBytes.data(), sizeof(lhs));
    std::memcpy(&rhs, rhsBytes.data(), sizeof(rhs));
    if (!IsFinite(lhs) || !IsFinite(rhs)) {
        return false;
    }
    XMFLOAT4X4 out{};
    XMStoreFloat4x4(&out, XMLoadFloat4x4(&lhs) * XMLoadFloat4x4(&rhs));
    if (!IsFinite(out)) {
        return false;
    }
    std::memcpy(outBytes.data(), &out, sizeof(out));
    return true;
}

void KatanaCloudSamplePair::Match(std::size_t eye, std::span<std::byte> sample) noexcept {
    if (eye >= inputs.size() || sample.size() < sizeof(KatanaCloudSample) || inputs[eye]) {
        return;
    }
    KatanaCloudSample incoming{};
    std::memcpy(&incoming, sample.data(), sizeof(incoming));
    if (incoming.phase >= 16) {
        return;
    }
    inputs[eye] = incoming;
    if (eye == 1 && inputs[0] && incoming != *inputs[0]) {
        std::memcpy(sample.data(), &*inputs[0], sizeof(incoming));
        aligned = true;
    }
}

bool CenterKatanaSkyCamera(std::span<std::byte> camera, std::span<const std::byte> eye,
                           std::span<const std::byte> otherEye) noexcept {
    if (camera.data() == eye.data() || camera.data() == otherEye.data() ||
        camera.size() < KatanaCameraBasis{}.size() || eye.size() < KatanaCameraBasis{}.size() ||
        otherEye.size() < KatanaCameraBasis{}.size()) {
        return false;
    }
    CameraFields local{};
    XMFLOAT4 origin{}, other{};
    std::memcpy(&local, camera.data() + cameraFieldsOffset, sizeof(local));
    std::memcpy(&origin, eye.data() + cameraFieldsOffset, sizeof(origin));
    std::memcpy(&other, otherEye.data() + cameraFieldsOffset, sizeof(other));
    if (!IsFinite(origin) || !IsFinite(other) || !IsUsableView(local) ||
        !IsRigid(local.baseView, XMLoadFloat4x4(&local.baseView)) || !IsReverseDepthPerspective(local)) {
        return false;
    }
    const auto center = XMVectorScale(XMVectorAdd(XMLoadFloat4(&origin), XMLoadFloat4(&other)), 0.5f);
    const auto offset = XMVectorSetW(XMVectorSubtract(center, XMLoadFloat4(&origin)), 0.0f);
    StoreXyz(local.eye, XMVectorAdd(XMLoadFloat4(&local.eye), offset));
    StoreXyz(local.at, XMVectorAdd(XMLoadFloat4(&local.at), offset));
    const auto translate = XMMatrixTranslationFromVector(XMVectorNegate(offset));
    const auto view = translate * XMLoadFloat4x4(&local.view);
    XMStoreFloat4x4(&local.baseView, translate * XMLoadFloat4x4(&local.baseView));
    XMStoreFloat4x4(&local.view, view);
    XMStoreFloat4x4(&local.viewProjection, view * XMLoadFloat4x4(&local.projection));
    if (!IsFinite(local.baseView) || !IsUsableView(local)) {
        return false;
    }
    std::memcpy(camera.data() + cameraFieldsOffset, &local, offsetof(CameraFields, nearPlane));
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
    // 0x2617042 consumes At - Eye again after the inverse VP calculation.
    // A matrix-only change leaves this second direction in the old basis.
    // Read the forward axis from the view to avoid subtracting two large
    // world coordinates after the atmosphere height shift.
    const auto rotation = XMLoadFloat4x4(&rendered.view);
    const auto forward = XMVectorNegate(XMMatrixTranspose(rotation).r[2]);
    const auto length = XMVector3Length(XMVectorSubtract(XMLoadFloat4(&rays.at), XMLoadFloat4(&rays.eye)));
    if (!IsFinite(rays.eye) || !IsFinite(rays.at) || !IsFinite(rendered.up) ||
        !std::isfinite(XMVectorGetX(length)) || XMVectorGetX(length) <= 0.0f) {
        return false;
    }
    StoreXyz(rays.at, XMVectorMultiplyAdd(XMVector3Normalize(forward), length, XMLoadFloat4(&rays.eye)));
    StoreXyz(rays.up, XMLoadFloat4(&rendered.up));
    XMMATRIX rayView = rotation;
    rayView.r[3] = XMVectorSetW(XMVectorNegate(XMVector3TransformNormal(XMLoadFloat4(&rays.eye), rotation)), 1.0f);
    XMStoreFloat4x4(&rays.view, rayView);
    rays.baseView = rays.view;
    rays.projection._11 = rendered.projection._11;
    rays.projection._22 = rendered.projection._22;
    rays.projection._31 = rendered.projection._31;
    rays.projection._32 = rendered.projection._32;
    XMStoreFloat4x4(&rays.viewProjection, rayView * XMLoadFloat4x4(&rays.projection));
    if (!IsUsableView(rays)) {
        return false;
    }
    std::memcpy(bytes, &rays, offsetof(CameraFields, nearPlane));
    return true;
}

bool PreserveKatanaShiftedSkyView(std::span<std::byte> localCamera,
                                  std::span<const std::byte> sourceCamera) noexcept {
    if (localCamera.size() < KatanaCameraBasis{}.size() || sourceCamera.size() < KatanaCameraBasis{}.size()) {
        return false;
    }
    auto* bytes = localCamera.data() + cameraFieldsOffset;
    CameraFields local{};
    CameraFields source{};
    std::memcpy(&local, bytes, sizeof(local));
    std::memcpy(&source, sourceCamera.data() + cameraFieldsOffset, sizeof(source));
    if (!IsFinite(local.eye) || !IsFinite(local.projection) || !IsFinite(source.eye) ||
        !IsFinite(source.baseView) || !IsFinite(source.view) || !IsFinite(source.projection) ||
        !IsRigid(source.view, XMLoadFloat4x4(&source.view)) ||
        local.projection._34 != -1.0f || source.projection._34 != -1.0f ||
        source.projection._11 <= 0.0f || source.projection._22 <= 0.0f) {
        return false;
    }
    const float shift = local.eye.y - source.eye.y;
    if (!std::isfinite(shift)) {
        return false;
    }
    const auto undoWorldShift = XMMatrixTranslation(0.0f, -shift, 0.0f);
    const auto view = undoWorldShift * XMLoadFloat4x4(&source.view);
    XMStoreFloat4x4(&local.baseView, undoWorldShift * XMLoadFloat4x4(&source.baseView));
    XMStoreFloat4x4(&local.view, view);
    local.projection._11 = source.projection._11;
    local.projection._22 = source.projection._22;
    local.projection._31 = source.projection._31;
    local.projection._32 = source.projection._32;
    XMStoreFloat4x4(&local.viewProjection, view * XMLoadFloat4x4(&local.projection));
    if (!IsFinite(local.baseView) || !IsFinite(local.view) || !IsFinite(local.projection) ||
        !IsFinite(local.viewProjection)) {
        return false;
    }
    constexpr auto start = offsetof(CameraFields, baseView);
    constexpr auto end = offsetof(CameraFields, nearPlane);
    std::memcpy(bytes + start, reinterpret_cast<const std::byte*>(&local) + start, end - start);
    return true;
}

bool PreserveKatanaZeroOriginSkyView(std::span<std::byte> localCamera,
                                     std::span<const std::byte> sourceCamera) noexcept {
    if (localCamera.size() < KatanaCameraBasis{}.size() || sourceCamera.size() < KatanaCameraBasis{}.size()) {
        return false;
    }
    auto* bytes = localCamera.data() + cameraFieldsOffset;
    CameraFields local{};
    CameraFields source{};
    std::memcpy(&local, bytes, sizeof(local));
    std::memcpy(&source, sourceCamera.data() + cameraFieldsOffset, sizeof(source));
    if (!IsFinite(local.projection) || !IsFinite(source.view) || !IsFinite(source.projection) ||
        !IsRigid(source.view, XMLoadFloat4x4(&source.view)) ||
        local.projection._34 != -1.0f || source.projection._34 != -1.0f ||
        source.projection._11 <= 0.0f || source.projection._22 <= 0.0f) {
        return false;
    }
    XMFLOAT4X4 zeroView = source.view;
    zeroView._41 = 0.0f;
    zeroView._42 = 0.0f;
    zeroView._43 = 0.0f;
    zeroView._44 = 1.0f;
    local.baseView = zeroView;
    local.view = zeroView;
    local.projection._11 = source.projection._11;
    local.projection._22 = source.projection._22;
    local.projection._31 = source.projection._31;
    local.projection._32 = source.projection._32;
    XMStoreFloat4x4(&local.viewProjection, XMLoadFloat4x4(&local.view) * XMLoadFloat4x4(&local.projection));
    if (!IsFinite(local.baseView) || !IsFinite(local.view) || !IsFinite(local.projection) ||
        !IsFinite(local.viewProjection)) {
        return false;
    }
    constexpr auto start = offsetof(CameraFields, baseView);
    constexpr auto end = offsetof(CameraFields, nearPlane);
    std::memcpy(bytes + start, reinterpret_cast<const std::byte*>(&local) + start, end - start);
    return true;
}

bool ComputeKatanaAsymmetricUvToViewRay(std::span<const std::byte> projection,
                                        std::array<float, 4>& outRay) noexcept {
    if (projection.size() < sizeof(XMFLOAT4X4)) {
        return false;
    }
    XMFLOAT4X4 p{};
    std::memcpy(&p, projection.data(), sizeof(p));
    if (!IsFinite(p) || p._11 <= 0.0f || p._22 <= 0.0f || p._34 != -1.0f ||
        (p._31 == 0.0f && p._32 == 0.0f)) {
        return false;
    }
    const std::array<float, 4> ray{
        2.0f / p._11,
        -2.0f / p._22,
        (-1.0f + p._31) / p._11,
        (1.0f + p._32) / p._22,
    };
    if (!std::isfinite(ray[0]) || !std::isfinite(ray[1]) ||
        !std::isfinite(ray[2]) || !std::isfinite(ray[3])) {
        return false;
    }
    outRay = ray;
    return true;
}

bool ApplyKatanaAsymmetricFrustumLens(std::span<std::byte> targetProjection,
                                      std::span<const std::byte> sourceProjection) noexcept {
    if (targetProjection.size() < sizeof(XMFLOAT4X4) || sourceProjection.size() < sizeof(XMFLOAT4X4)) {
        return false;
    }
    XMFLOAT4X4 dst{};
    XMFLOAT4X4 src{};
    std::memcpy(&dst, targetProjection.data(), sizeof(dst));
    std::memcpy(&src, sourceProjection.data(), sizeof(src));
    if (!IsFinite(dst) || !IsFinite(src) || dst._34 != -1.0f || src._34 != -1.0f ||
        src._11 <= 0.0f || src._22 <= 0.0f || (src._31 == 0.0f && src._32 == 0.0f)) {
        return false;
    }
    dst._11 = src._11;
    dst._22 = src._22;
    dst._31 = src._31;
    dst._32 = src._32;
    std::memcpy(targetProjection.data(), &dst, sizeof(dst));
    return true;
}

bool ComputeKatanaAsymmetricMaxTan(std::span<const std::byte> projection,
                                   float& outTanX, float& outTanY) noexcept {
    if (projection.size() < sizeof(XMFLOAT4X4)) {
        return false;
    }
    XMFLOAT4X4 p{};
    std::memcpy(&p, projection.data(), sizeof(p));
    if (!IsFinite(p) || p._11 <= 0.0f || p._22 <= 0.0f || p._34 != -1.0f ||
        (p._31 == 0.0f && p._32 == 0.0f)) {
        return false;
    }
    const float tx = (1.0f + std::fabs(p._31)) / p._11;
    const float ty = (1.0f + std::fabs(p._32)) / p._22;
    if (!std::isfinite(tx) || !std::isfinite(ty) || tx <= 0.0f || ty <= 0.0f) {
        return false;
    }
    outTanX = tx;
    outTanY = ty;
    return true;
}

bool MatchesKatanaProjectionIgnoringJitter(std::span<const std::byte> a,
                                           std::span<const std::byte> b,
                                           float jitterTolerance) noexcept {
    if (a.size() < sizeof(XMFLOAT4X4) || b.size() < sizeof(XMFLOAT4X4) ||
        !std::isfinite(jitterTolerance) || jitterTolerance < 0.0f) {
        return false;
    }
    std::array<float, 16> lhs{};
    std::array<float, 16> rhs{};
    std::memcpy(lhs.data(), a.data(), sizeof(lhs));
    std::memcpy(rhs.data(), b.data(), sizeof(rhs));
    for (std::size_t i = 0; i < lhs.size(); ++i) {
        if (!std::isfinite(lhs[i]) || !std::isfinite(rhs[i])) {
            return false;
        }
        const float tol = (i == 8 || i == 9) ? jitterTolerance : 1.0e-5f;
        if (std::fabs(lhs[i] - rhs[i]) > tol) {
            return false;
        }
    }
    return true;
}

void KatanaCommittedCameraHistory::ResolvePrevious(std::size_t eye, std::uintptr_t scene,
                                                   std::uint64_t trackingOrigin,
                                                   const KatanaCameraPayload& current,
                                                   KatanaCameraPayload& outPrevious,
                                                   KatanaCameraPayload& outOlder) const noexcept {
    if (eye < eyes_.size() && eyes_[eye].valid && eyes_[eye].scene == scene &&
        eyes_[eye].trackingOrigin == trackingOrigin) {
        outPrevious = eyes_[eye].current;
        outOlder = eyes_[eye].older;
        return;
    }
    outPrevious = current;
    outOlder = current;
}

void KatanaCommittedCameraHistory::CommitClaimed(std::size_t eye, std::uintptr_t scene,
                                                 std::uint64_t trackingOrigin,
                                                 const KatanaCameraPayload& claimed,
                                                 KatanaCameraPayload& outPrevious,
                                                 KatanaCameraPayload& outOlder) noexcept {
    ResolvePrevious(eye, scene, trackingOrigin, claimed, outPrevious, outOlder);
    if (eye < eyes_.size()) {
        auto& entry = eyes_[eye];
        entry.older = outPrevious;
        entry.current = claimed;
        entry.scene = scene;
        entry.trackingOrigin = trackingOrigin;
        entry.valid = true;
    }
}

void KatanaCommittedCameraHistory::Reset() noexcept {
    eyes_ = {};
}

bool KatanaSunProjBank::SwitchEye(std::uintptr_t objectKey, std::size_t eye, std::uint32_t currentFrame,
                                  std::span<const std::byte, 64> incomingViewProj,
                                  std::uint32_t& liveLastFrame,
                                  std::span<std::byte, 64> livePrevViewProj,
                                  std::span<std::byte, 64> liveCurViewProj) noexcept {
    if (!objectKey || eye >= 2) {
        return false;
    }
    Slot* slot = nullptr;
    for (auto& candidate : slots_) {
        if (candidate.key == objectKey) {
            slot = &candidate;
            break;
        }
    }
    if (!slot) {
        for (auto& candidate : slots_) {
            if (candidate.key == 0) {
                slot = &candidate;
                break;
            }
        }
        if (!slot) {
            slot = &slots_[nextEvict_];
            nextEvict_ = (nextEvict_ + 1) % slots_.size();
        }
        *slot = {};
        slot->key = objectKey;
    }
    if (slot->hasActiveEye && slot->activeEye != eye) {
        auto& prevEye = slot->eyes[slot->activeEye];
        prevEye.lastFrame = liveLastFrame;
        std::memcpy(prevEye.prevViewProj.data(), livePrevViewProj.data(), prevEye.prevViewProj.size());
        std::memcpy(prevEye.curViewProj.data(), liveCurViewProj.data(), prevEye.curViewProj.size());
        prevEye.initialized = true;
    }
    auto& targetEye = slot->eyes[eye];
    if (targetEye.initialized) {
        liveLastFrame = targetEye.lastFrame;
        std::memcpy(livePrevViewProj.data(), targetEye.prevViewProj.data(), targetEye.prevViewProj.size());
        std::memcpy(liveCurViewProj.data(), targetEye.curViewProj.data(), targetEye.curViewProj.size());
    } else if (slot->hasActiveEye && slot->activeEye != eye) {
        // First time this eye touches the shared object: seed cur/prev with this
        // eye's own ViewProj so the first frame has zero cross-eye disparity jump.
        liveLastFrame = currentFrame - 1u;
        std::memcpy(livePrevViewProj.data(), incomingViewProj.data(), incomingViewProj.size());
        std::memcpy(liveCurViewProj.data(), incomingViewProj.data(), incomingViewProj.size());
        targetEye.initialized = true;
    }
    slot->activeEye = eye;
    slot->hasActiveEye = true;
    return true;
}

void KatanaSunProjBank::Reset() noexcept {
    slots_ = {};
    nextEvict_ = 0;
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
        if (!ApplyKatanaEyeImpl(out, anchor, eyes[eye], unitsPerMeter, nullptr, false)) {
            return std::nullopt;
        }
    }
    return pair;
}

std::optional<KatanaEyeCameras> KatanaEyeCameras::BuildPreservingProjection(
    std::span<const std::byte> nativeCamera, const XrPosef& anchor,
    const std::array<XrView, 2>& eyes, float unitsPerMeter) noexcept {
    KatanaEyeCameras pair;
    if (nativeCamera.size() < pair.cameras_[0].size()) {
        return std::nullopt;
    }
    for (std::size_t eye = 0; eye < eyes.size(); ++eye) {
        auto& out = pair.cameras_[eye];
        std::memcpy(out.data(), nativeCamera.data(), out.size());
        if (!ApplyKatanaEyeImpl(out, anchor, eyes[eye], unitsPerMeter, nullptr, true)) {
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
    ClearCameraRollAndDirtyFlags(nativeCamera);
    return true;
}

bool KatanaEyeCameras::MatchesView(std::size_t eye, std::span<const std::byte> view) const noexcept {
    constexpr auto offset = cameraFieldsOffset + offsetof(CameraFields, view);
    constexpr auto length = 2 * sizeof(XMFLOAT4X4);
    return eye < cameras_.size() && view.size() >= offset + length &&
           std::memcmp(view.data() + offset, cameras_[eye].data() + offset, length) == 0;
}

}  // namespace dwvr
