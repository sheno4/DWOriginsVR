#include "katana_stereo_camera.hpp"
#include "katana_stereo_internal.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace dwvr {

using namespace stereo_math_detail;

namespace {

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
    const XMMATRIX eyeToWorld = InvertRigid(newView);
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

bool KatanaHeadTangents(const std::array<XrView, 2>& eyes, float fovPadding,
                        float& tanHalfX, float& tanHalfY) noexcept {
    if (!std::isfinite(fovPadding) || fovPadding < 1.0f || fovPadding > 3.0f) {
        return false;
    }
    constexpr float rightAngle = std::numbers::pi_v<float> / 2.0f;
    const auto validAngle = [](float value) {
        return std::isfinite(value) && std::fabs(value) < rightAngle;
    };
    tanHalfX = 0.0f;
    tanHalfY = 0.0f;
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
    return true;
}

bool KatanaOverheadHeadTangents(const std::array<XrView, 2>& eyes, float fovPadding,
                                float canvasAspect, float& tanHalfX, float& tanHalfY) noexcept {
    if (!std::isfinite(canvasAspect) || canvasAspect < 0.5f || canvasAspect > 4.0f) {
        return false;
    }
    if (!KatanaHeadTangents(eyes, fovPadding, tanHalfX, tanHalfY)) {
        return false;
    }
    constexpr float kMaxCullingTan = 7.1153697f;  // tan(82 degrees)
    if (tanHalfX < tanHalfY * canvasAspect) {
        tanHalfX = tanHalfY * canvasAspect;
    } else {
        tanHalfY = tanHalfX / canvasAspect;
    }
    if (tanHalfX > kMaxCullingTan) {
        tanHalfX = kMaxCullingTan;
        tanHalfY = tanHalfX / canvasAspect;
    }
    if (tanHalfY > kMaxCullingTan) {
        tanHalfY = kMaxCullingTan;
        tanHalfX = tanHalfY * canvasAspect;
    }
    return std::isfinite(tanHalfX) && std::isfinite(tanHalfY) && tanHalfX > 0.0f && tanHalfY > 0.0f;
}

namespace {

bool ApplyKatanaHeadCameraWithTangents(std::span<std::byte> camera, const XrPosef& anchor,
                                       const std::array<XrView, 2>& eyes, float unitsPerMeter,
                                       float tanHalfX, float tanHalfY) noexcept {
    if (camera.size() < cameraFieldsOffset + sizeof(CameraFields) ||
        !std::isfinite(unitsPerMeter) || unitsPerMeter <= 0.0f ||
        !std::isfinite(tanHalfX) || tanHalfX <= 0.0f ||
        !std::isfinite(tanHalfY) || tanHalfY <= 0.0f) {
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
    const XMMATRIX headToWorld = InvertRigid(newView);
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

XrQuaternionf LevelAnchorOrientation(const XrQuaternionf& orientation) noexcept {
    const float qx = orientation.x;
    const float qy = orientation.y;
    const float qz = orientation.z;
    const float qw = orientation.w;
    float fx = 0.0f;
    float fz = -1.0f;
    const float normSq = qx * qx + qy * qy + qz * qz + qw * qw;
    if (std::isfinite(normSq) && normSq > 1.0e-6f) {
        const float invNorm = 1.0f / std::sqrt(normSq);
        const float nx = qx * invNorm;
        const float ny = qy * invNorm;
        const float nz = qz * invNorm;
        const float nw = qw * invNorm;
        float rx = -2.0f * (nx * nz + nw * ny);
        float rz = -(1.0f - 2.0f * (nx * nx + ny * ny));
        float horizLen = std::hypot(rx, rz);
        if (!std::isfinite(horizLen) || horizLen <= 1.0e-4f) {
            const float rightX = 1.0f - 2.0f * (ny * ny + nz * nz);
            const float rightZ = 2.0f * (nx * nz - nw * ny);
            rx = rightZ;
            rz = -rightX;
            horizLen = std::hypot(rx, rz);
        }
        if (std::isfinite(horizLen) && horizLen > 1.0e-4f) {
            fx = rx / horizLen;
            fz = rz / horizLen;
        }
    }
    const float halfYaw = 0.5f * std::atan2(-fx, -fz);
    return {0.0f, std::sin(halfYaw), 0.0f, std::cos(halfYaw)};
}

bool BuildZeroRollRayFrame(XMVECTOR unitRay, XMMATRIX& outFrame) noexcept {
    // Right-handed frame looking along unitRay (-Z):
    //   back  = -unitRay
    //   right = normalize(worldUp x back)  (strictly horizontal, zero roll)
    //   up    = back x right
    // Row-vector mapping satisfies (0, 0, -1) * outFrame == unitRay.
    const XMVECTOR back = XMVectorNegate(unitRay);
    const XMVECTOR worldUp = XMVectorSet(0.0f, 1.0f, 0.0f, 0.0f);
    const XMVECTOR rawRight = XMVector3Cross(worldUp, back);
    const float rightLenSq = XMVectorGetX(XMVector3LengthSq(rawRight));
    if (!std::isfinite(rightLenSq) || rightLenSq <= 1.0e-6f) {
        return false;
    }
    const XMVECTOR right = XMVectorScale(rawRight, 1.0f / std::sqrt(rightLenSq));
    const XMVECTOR up = XMVector3Cross(back, right);
    outFrame.r[0] = XMVectorSetW(right, 0.0f);
    outFrame.r[1] = XMVectorSetW(up, 0.0f);
    outFrame.r[2] = XMVectorSetW(back, 0.0f);
    outFrame.r[3] = XMVectorSet(0.0f, 0.0f, 0.0f, 1.0f);
    return true;
}

bool ApplyKatanaHudAlignedEyeImpl(std::span<std::byte> camera, const XrPosef& leveledAnchorPose,
                                  const XrView& eye, const XrVector3f& headMidPosition,
                                  float unitsPerMeter, const KatanaHudEffectsLayout& layout) noexcept {
    if (camera.size() < cameraFieldsOffset + sizeof(CameraFields) ||
        !std::isfinite(unitsPerMeter) || unitsPerMeter <= 0.0f ||
        !std::isfinite(layout.distanceMeters) || layout.distanceMeters <= 0.1f ||
        !std::isfinite(layout.arcWidthMeters) || layout.arcWidthMeters <= 0.1f ||
        !std::isfinite(layout.heightMeters) || layout.heightMeters <= 0.1f ||
        !std::isfinite(layout.cylinderRadiusMeters) || layout.cylinderRadiusMeters <= 0.2f ||
        !std::isfinite(layout.authoredAspect) || layout.authoredAspect <= 0.1f ||
        !std::isfinite(layout.refU) || layout.refU < 0.0f || layout.refU > 1.0f ||
        !std::isfinite(layout.refV) || layout.refV < 0.0f || layout.refV > 1.0f) {
        return false;
    }
    const float halfArcAngle = 0.5f * layout.arcWidthMeters / layout.cylinderRadiusMeters;
    constexpr float kRightAngle = std::numbers::pi_v<float> * 0.5f;
    if (!std::isfinite(halfArcAngle) || halfArcAngle <= 0.0f || halfArcAngle >= kRightAngle) {
        return false;
    }

    auto* bytes = camera.data() + cameraFieldsOffset;
    CameraFields fields{};
    std::memcpy(&fields, bytes, sizeof(fields));
    if (!IsUsableView(fields) || !IsReverseDepthPerspective(fields)) {
        return false;
    }
    const float clipWScale = -fields.projection._34;
    const float authoredTanHalfY = clipWScale / fields.projection._22;
    const float authoredTanHalfX = authoredTanHalfY * layout.authoredAspect;
    if (!std::isfinite(authoredTanHalfX) || authoredTanHalfX <= 1.0e-4f ||
        !std::isfinite(authoredTanHalfY) || authoredTanHalfY <= 1.0e-4f) {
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
    XMVECTOR eyeRotation{};
    XMVECTOR eyePosition{};
    if (!ReadPose(leveledAnchorPose, 1.0f, anchorRotation, anchorPosition) ||
        !ReadPose(eye.pose, 1.0f, eyeRotation, eyePosition)) {
        return false;
    }

    // Point (refU, refV) on the world-locked yaw-only 4:3 curved HUD cylinder
    // in leveled anchor coordinates (meters relative to headMid).
    const float phi = (2.0f * layout.refU - 1.0f) * halfArcAngle;
    const float xHud = layout.cylinderRadiusMeters * std::sin(phi);
    const float yHud = (0.5f - layout.refV) * layout.heightMeters;
    const float zHud = layout.distanceMeters - layout.cylinderRadiusMeters * (1.0f - std::cos(phi));
    if (!std::isfinite(xHud) || !std::isfinite(yHud) || !std::isfinite(zHud) || zHud <= 0.1f) {
        return false;
    }
    const XMMATRIX anchorRotMat = XMMatrixRotationQuaternion(anchorRotation);
    const XMMATRIX eyeRotMat = XMMatrixRotationQuaternion(eyeRotation);
    const XMVECTOR eyeDeltaLocal = XMVectorSet(eye.pose.position.x - headMidPosition.x,
                                               eye.pose.position.y - headMidPosition.y,
                                               eye.pose.position.z - headMidPosition.z, 0.0f);
    const XMVECTOR eyeDeltaAnchor = XMVector3TransformNormal(eyeDeltaLocal, XMMatrixTranspose(anchorRotMat));
    const XMVECTOR pHudAnchor = XMVectorSet(xHud, yHud, -zHud, 0.0f);
    const XMVECTOR vFromEyeAnchor = XMVectorSubtract(pHudAnchor, eyeDeltaAnchor);
    if (!std::isfinite(XMVectorGetZ(vFromEyeAnchor)) || XMVectorGetZ(vFromEyeAnchor) >= -0.05f) {
        return false;
    }
    const XMVECTOR dHud = XMVector3Normalize(vFromEyeAnchor);

    // Authored ray for (refU, refV) in View 1's 16:9 camera space.
    const float refNdcX = 2.0f * layout.refU - 1.0f;
    const float refNdcY = 1.0f - 2.0f * layout.refV;
    const XMVECTOR dAuth = XMVector3Normalize(
        XMVectorSet(refNdcX * authoredTanHalfX, refNdcY * authoredTanHalfY, -1.0f, 0.0f));

    // Rigid zero-roll rotation mapping View 1's authored corner ray directly
    // onto this eye's ray to the 3D curved HUD point (refU, refV). Combined
    // with the unscaled symmetric OpenXR projection, this yields exact HUD
    // convergence in both eyes at every head yaw/pitch/roll with zero particle
    // stretching, zero angular swimming, and zero sensitivity to .g1e depth.
    XMMATRIX authFrame{};
    XMMATRIX hudFrame{};
    if (!BuildZeroRollRayFrame(dAuth, authFrame) || !BuildZeroRollRayFrame(dHud, hudFrame)) {
        return false;
    }
    const XMMATRIX alignRot = XMMatrixTranspose(authFrame) * hudFrame;

    if (!SetProjection(fields, eye.fov)) {
        return false;
    }

    const XMMATRIX newView = nativeView * alignRot * anchorRotMat * XMMatrixTranspose(eyeRotMat);
    XMStoreFloat4x4(&fields.view, newView);
    if (!IsRigid(fields.view, newView)) {
        return false;
    }
    fields.baseView = fields.view;
    XMStoreFloat4x4(&fields.viewProjection, newView * XMLoadFloat4x4(&fields.projection));
    const XMMATRIX eyeToWorld = InvertRigid(newView);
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
    ClearCameraRollAndDirtyFlags(camera);
    return true;
}

}  // namespace

bool ApplyKatanaHeadCullingCamera(std::span<std::byte> camera, const XrPosef& anchor,
                                  const std::array<XrView, 2>& eyes, float unitsPerMeter,
                                  float fovPadding) noexcept {
    float tanHalfX{}, tanHalfY{};
    if (!KatanaHeadTangents(eyes, fovPadding, tanHalfX, tanHalfY)) {
        return false;
    }
    return ApplyKatanaHeadCameraWithTangents(camera, anchor, eyes, unitsPerMeter, tanHalfX, tanHalfY);
}

bool ApplyKatanaHeadOverheadW2sCamera(std::span<std::byte> camera, const XrPosef& anchor,
                                      const std::array<XrView, 2>& eyes, float unitsPerMeter,
                                      float canvasAspect) noexcept {
    float tanHalfX{}, tanHalfY{};
    if (!KatanaOverheadHeadTangents(eyes, 1.0f, canvasAspect, tanHalfX, tanHalfY)) {
        return false;
    }
    return ApplyKatanaHeadCameraWithTangents(camera, anchor, eyes, unitsPerMeter, tanHalfX, tanHalfY);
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

bool StabilizeKatanaShadowCamera(std::span<std::byte> camera,
                                 std::span<const std::byte, 48> gameplayEyeAtUp,
                                 bool markDirty) noexcept {
    if (camera.size() < cameraFieldsOffset + sizeof(CameraFields)) {
        return false;
    }

    auto* bytes = camera.data() + cameraFieldsOffset;
    CameraFields fields{};
    std::memcpy(&fields, bytes, sizeof(fields));
    if (!IsUsableView(fields) || !IsReverseDepthPerspective(fields)) {
        return false;
    }

    XMFLOAT4 gpEye{};
    XMFLOAT4 gpAt{};
    XMFLOAT4 gpUp{};
    std::memcpy(&gpEye, gameplayEyeAtUp.data(), sizeof(gpEye));
    std::memcpy(&gpAt, gameplayEyeAtUp.data() + 16, sizeof(gpAt));
    std::memcpy(&gpUp, gameplayEyeAtUp.data() + 32, sizeof(gpUp));
    if (!IsFinite(gpEye) || !IsFinite(gpAt) || !IsFinite(gpUp)) {
        return false;
    }

    const XMVECTOR gpEyeVec = XMLoadFloat4(&gpEye);
    const XMVECTOR gpAtVec = XMLoadFloat4(&gpAt);
    const XMVECTOR gpUpRaw = XMLoadFloat4(&gpUp);
    const XMVECTOR gpFwdRaw = XMVectorSubtract(gpAtVec, gpEyeVec);
    const float gpDist = XMVectorGetX(XMVector3Length(gpFwdRaw));
    if (!std::isfinite(gpDist) || gpDist <= 1.0e-3f) {
        return false;
    }
    const XMVECTOR gpFwd = XMVectorScale(gpFwdRaw, 1.0f / gpDist);
    const float gpUpLen = XMVectorGetX(XMVector3Length(gpUpRaw));
    const XMVECTOR gpUpVec = (std::isfinite(gpUpLen) && gpUpLen > 1.0e-3f)
                                 ? XMVectorScale(gpUpRaw, 1.0f / gpUpLen)
                                 : XMVectorSet(0.0f, 1.0f, 0.0f, 0.0f);

    const XMVECTOR hmdEyeVec = XMLoadFloat4(&fields.eye);
    const XMVECTOR hmdAtVec = XMLoadFloat4(&fields.at);
    const XMVECTOR hmdFwdRaw = XMVectorSubtract(hmdAtVec, hmdEyeVec);
    const float hmdDist = XMVectorGetX(XMVector3Length(hmdFwdRaw));
    if (!std::isfinite(hmdDist) || hmdDist <= 1.0e-3f) {
        return false;
    }
    const XMVECTOR hmdFwd = XMVectorScale(hmdFwdRaw, 1.0f / hmdDist);

    // Follow horizontal HMD yaw only beyond a 15 deg deadzone, smoothly
    // catching up by 45 deg so normal looking/nodding keeps CSM cascades 100%
    // stationary while 90..180 deg roomscale turns retain full shadow coverage.
    float appliedYaw = 0.0f;
    const float gpHx = XMVectorGetX(gpFwd);
    const float gpHz = XMVectorGetZ(gpFwd);
    const float hmdHx = XMVectorGetX(hmdFwd);
    const float hmdHz = XMVectorGetZ(hmdFwd);
    const float gpHLen = std::hypot(gpHx, gpHz);
    const float hmdHLen = std::hypot(hmdHx, hmdHz);
    if (std::isfinite(gpHLen) && gpHLen > 1.0e-3f && std::isfinite(hmdHLen) && hmdHLen > 1.0e-3f) {
        const float dotH = gpHx * hmdHx + gpHz * hmdHz;
        const float crossH = gpHz * hmdHx - gpHx * hmdHz;
        const float deltaYaw = std::atan2(crossH, dotH);
        constexpr float kDegToRad = std::numbers::pi_v<float> / 180.0f;
        constexpr float kYawDeadzoneRad = 15.0f * kDegToRad;
        constexpr float kYawFullTrackRad = 45.0f * kDegToRad;
        const float absYaw = std::fabs(deltaYaw);
        if (absYaw >= kYawFullTrackRad) {
            appliedYaw = deltaYaw;
        } else if (absYaw > kYawDeadzoneRad) {
            const float t = (absYaw - kYawDeadzoneRad) / (kYawFullTrackRad - kYawDeadzoneRad);
            const float smooth = t * t * (3.0f - 2.0f * t);
            appliedYaw = deltaYaw * smooth;
        }
    }

    // Lock pitch & roll to gameplayEyeAtUp; rotate only by horizontal appliedYaw.
    XMVECTOR stabFwd = gpFwd;
    XMVECTOR stabUp = gpUpVec;
    if (appliedYaw != 0.0f) {
        const XMMATRIX rotY = XMMatrixRotationY(appliedYaw);
        stabFwd = XMVector3Normalize(XMVector3TransformNormal(gpFwd, rotY));
        stabUp = XMVector3Normalize(XMVector3TransformNormal(gpUpVec, rotY));
    }

    // Anchor shadow origin to gameplayEye for seated/standing head bobbing
    // (<= 1.0 m = 100 Katana units); follow excess roomscale translation smoothly.
    constexpr float kPosDeadzoneUnits = 100.0f;
    const XMVECTOR deltaPos = XMVectorSubtract(hmdEyeVec, gpEyeVec);
    const float posDist = XMVectorGetX(XMVector3Length(deltaPos));
    XMVECTOR stabEye = gpEyeVec;
    if (std::isfinite(posDist) && posDist > kPosDeadzoneUnits) {
        const float excess = (posDist - kPosDeadzoneUnits) / posDist;
        stabEye = XMVectorAdd(gpEyeVec, XMVectorScale(deltaPos, excess));
    }
    const XMVECTOR stabAt = XMVectorAdd(stabEye, XMVectorScale(stabFwd, gpDist));

    // Normalize shadow frustum to a symmetric bounding lens covering the input
    // projection's worst-case half-tangents (so symmetric and asymmetric VR
    // projections yield identical shadow cascades and culling boxes).
    const float clipWScale = -fields.projection._34;
    const float maxTanX = (1.0f + std::fabs(fields.projection._31)) * clipWScale / fields.projection._11;
    const float maxTanY = (1.0f + std::fabs(fields.projection._32)) * clipWScale / fields.projection._22;
    if (!std::isfinite(maxTanX) || maxTanX <= 0.0f || !std::isfinite(maxTanY) || maxTanY <= 0.0f) {
        return false;
    }
    constexpr float kShadowHorizPad = 1.15f;
    constexpr float kMaxShadowTan = 2.2f;
    const float shadowTanX = std::fmin(maxTanX * kShadowHorizPad, kMaxShadowTan);
    const float shadowTanY = std::fmin(maxTanY, kMaxShadowTan);

    fields.projection._11 = clipWScale / shadowTanX;
    fields.projection._22 = clipWScale / shadowTanY;
    fields.projection._31 = 0.0f;
    fields.projection._32 = 0.0f;
    fields.verticalFov = 2.0f * std::atan(shadowTanY);
    fields.aspect = shadowTanX / shadowTanY;

    const XMMATRIX newView = XMMatrixLookAtRH(stabEye, stabAt, stabUp);
    XMStoreFloat4x4(&fields.view, newView);
    if (!IsRigid(fields.view, newView)) {
        return false;
    }
    fields.baseView = fields.view;
    XMStoreFloat4x4(&fields.viewProjection, newView * XMLoadFloat4x4(&fields.projection));
    StoreXyz(fields.eye, stabEye);
    StoreXyz(fields.at, stabAt);
    StoreXyz(fields.up, stabUp);
    if (!IsFinite(fields.eye) || !IsFinite(fields.at) || !IsFinite(fields.up) ||
        !IsFinite(fields.projection) || !IsFinite(fields.viewProjection) ||
        !std::isfinite(fields.verticalFov) || !std::isfinite(fields.aspect)) {
        return false;
    }

    std::memcpy(bytes, &fields, offsetof(CameraFields, nearPlane));
    std::memcpy(bytes + offsetof(CameraFields, verticalFov), &fields.verticalFov,
                sizeof(fields.verticalFov) + sizeof(fields.aspect));

    // Zero roll (+0x150) and set viewDirty (+0x160) & projDirty (+0x161) to
    // markDirty (true inside Csm1..Csm3 so cascade near/far rebuilds; false in
    // ShadowMaster so callers read the stabilized matrices directly).
    constexpr std::size_t kCameraRollOffset = 0x150;
    constexpr std::size_t kCameraDirtyFlagOffset = 0x160;
    if (camera.size() >= kCameraRollOffset + sizeof(float)) {
        constexpr float zeroRoll = 0.0f;
        std::memcpy(camera.data() + kCameraRollOffset, &zeroRoll, sizeof(zeroRoll));
    }
    if (camera.size() >= kCameraDirtyFlagOffset + 2) {
        const std::byte flag = std::byte{markDirty ? 1u : 0u};
        camera[kCameraDirtyFlagOffset] = flag;
        camera[kCameraDirtyFlagOffset + 1] = flag;
    }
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
    const XMMATRIX headToWorldMat = InvertRigid(headViewMat);
    XMFLOAT4X4 headToWorld{};
    XMStoreFloat4x4(&headToWorld, headToWorldMat);
    if (!IsRigid(headToWorld, headToWorldMat)) {
        return false;
    }
    std::memcpy(outHeadToWorldBytes.data(), &headToWorld, sizeof(headToWorld));
    return true;
}

bool KatanaCommittedCameraHistory::ResolvePrevious(std::size_t eye, std::uintptr_t scene,
                                                    std::uint64_t trackingOrigin,
                                                    const KatanaCameraPayload& current,
                                                    KatanaCameraPayload& previous) const noexcept {
    const bool reset = eye >= eyes_.size() || !eyes_[eye].valid || eyes_[eye].scene != scene ||
                       eyes_[eye].trackingOrigin != trackingOrigin;
    previous = reset ? current : eyes_[eye].current;
    return reset;
}

bool KatanaCommittedCameraHistory::CommitClaimed(std::size_t eye, std::uintptr_t scene,
                                                 std::uint64_t trackingOrigin,
                                                 const KatanaCameraPayload& claimed,
                                                 KatanaCameraPayload& previous) noexcept {
    const bool reset = ResolvePrevious(eye, scene, trackingOrigin, claimed, previous);
    if (eye < eyes_.size()) {
        eyes_[eye] = {scene, trackingOrigin, claimed, true};
    }
    return reset;
}

void KatanaCommittedCameraHistory::Reset() noexcept {
    eyes_ = {};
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

std::optional<KatanaEyeCameras> KatanaEyeCameras::BuildHudAligned(
    std::span<const std::byte> nativeCamera, const XrPosef& anchor,
    const std::array<XrView, 2>& eyes, float unitsPerMeter,
    const KatanaHudEffectsLayout& layout) noexcept {
    KatanaEyeCameras pair;
    if (nativeCamera.size() < pair.cameras_[0].size()) {
        return std::nullopt;
    }
    const auto finiteVec3 = [](const XrVector3f& v) noexcept {
        return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z);
    };
    if (!finiteVec3(eyes[0].pose.position) || !finiteVec3(eyes[1].pose.position)) {
        return std::nullopt;
    }
    const auto& ao = anchor.orientation;
    const float anchorNormSq = ao.x * ao.x + ao.y * ao.y + ao.z * ao.z + ao.w * ao.w;
    if (!std::isfinite(anchorNormSq) || std::fabs(anchorNormSq - 1.0f) > 0.02f) {
        return std::nullopt;
    }
    const XrVector3f headMid{
        0.5f * (eyes[0].pose.position.x + eyes[1].pose.position.x),
        0.5f * (eyes[0].pose.position.y + eyes[1].pose.position.y),
        0.5f * (eyes[0].pose.position.z + eyes[1].pose.position.z),
    };
    const XrPosef leveledAnchorPose{LevelAnchorOrientation(anchor.orientation), headMid};
    for (std::size_t eye = 0; eye < eyes.size(); ++eye) {
        auto& out = pair.cameras_[eye];
        std::memcpy(out.data(), nativeCamera.data(), out.size());
        if (!ApplyKatanaHudAlignedEyeImpl(out, leveledAnchorPose, eyes[eye], headMid, unitsPerMeter, layout)) {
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
