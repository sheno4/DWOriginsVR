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
                        bool preserveAuthoredProjection,
                        bool symmetricProjection) noexcept {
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
        if (!SetPreservedProjection(fields, eye.fov, symmetricProjection)) {
            return false;
        }
    } else if (!SetProjection(fields, eye.fov, symmetricProjection)) {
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
                    const KatanaCameraBasis* sharedBasis,
                    bool symmetricProjection) noexcept {
    return ApplyKatanaEyeImpl(camera, anchor, eye, unitsPerMeter, sharedBasis, false, symmetricProjection);
}

bool IsKatanaGameplayDepthRange(float nearPlane, float farPlane) noexcept {
    return std::isfinite(nearPlane) && std::isfinite(farPlane) && nearPlane > 0.0f &&
           farPlane >= 1000.0f && farPlane > nearPlane;
}

bool NormalizeKatanaFlat2dAspect(std::span<std::byte> camera, float targetAspect,
                                 float expectedSourceAspect) noexcept {
    if (camera.size() < cameraFieldsOffset + sizeof(CameraFields) ||
        !std::isfinite(targetAspect) || targetAspect < 0.5f || targetAspect > 4.0f ||
        !std::isfinite(expectedSourceAspect) || expectedSourceAspect < 0.0f) {
        return false;
    }

    auto* bytes = camera.data() + cameraFieldsOffset;
    CameraFields fields{};
    std::memcpy(&fields, bytes, sizeof(fields));
    if (!IsUsableView(fields) || !IsReverseDepthPerspective(fields) ||
        !(fields.nearPlane > 0.0f && fields.farPlane >= 500.0f && fields.farPlane > fields.nearPlane)) {
        return false;
    }
    if (std::fabs(fields.projection._31) > 0.05f || std::fabs(fields.projection._32) > 0.05f) {
        return false;
    }

    const float currentAspect = fields.projection._22 / fields.projection._11;
    if (!std::isfinite(currentAspect) || currentAspect <= 0.1f || currentAspect > 10.0f) {
        return false;
    }
    if (expectedSourceAspect > 0.0f && std::fabs(currentAspect - expectedSourceAspect) > 0.025f) {
        return false;
    }
    if (std::fabs(currentAspect - targetAspect) <= 0.01f) {
        return false;
    }

    fields.projection._11 = fields.projection._22 / targetAspect;
    fields.aspect = targetAspect;
    XMStoreFloat4x4(&fields.viewProjection,
                    XMLoadFloat4x4(&fields.view) * XMLoadFloat4x4(&fields.projection));
    if (!IsFinite(fields.projection) || !IsFinite(fields.viewProjection) ||
        !std::isfinite(fields.aspect)) {
        return false;
    }

    std::memcpy(bytes + offsetof(CameraFields, projection), &fields.projection,
                sizeof(fields.projection) + sizeof(fields.viewProjection));
    std::memcpy(bytes + offsetof(CameraFields, aspect), &fields.aspect, sizeof(fields.aspect));
    // Clear view/proj dirty flags without wiping any intentional 2D cutscene roll at +0x150.
    constexpr std::size_t kCameraDirtyFlagOffset = 0x160;
    if (camera.size() >= kCameraDirtyFlagOffset + 2) {
        camera[kCameraDirtyFlagOffset] = std::byte{0};
        camera[kCameraDirtyFlagOffset + 1] = std::byte{0};
    }
    return true;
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
                                  float unitsPerMeter, const KatanaHudEffectsLayout& layout,
                                  bool symmetricProjection) noexcept {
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
    // with the exact asymmetric OpenXR projection, this yields exact HUD
    // convergence in both eyes at every head yaw/pitch/roll with zero particle
    // stretching, zero angular swimming, and zero sensitivity to .g1e depth.
    XMMATRIX authFrame{};
    XMMATRIX hudFrame{};
    if (!BuildZeroRollRayFrame(dAuth, authFrame) || !BuildZeroRollRayFrame(dHud, hudFrame)) {
        return false;
    }
    const XMMATRIX alignRot = XMMatrixTranspose(authFrame) * hudFrame;

    if (!SetProjection(fields, eye.fov, symmetricProjection)) {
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

    // Follow horizontal HMD yaw beyond a compact 5 deg deadzone via a gentle C1
    // cubic Hermite ramp (5..25 deg, max slope 1.68x, max angular lag 7.1 deg)
    // so micro head tremor keeps CSM cascades 100% stationary while keeping the
    // shadow frustum cuboid tight enough to preserve flatscreen-grade shadow
    // texel density and avoid SlopeScaledDepthBias silhouette erosion on soldiers.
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
        constexpr float kYawDeadzoneRad = 5.0f * kDegToRad;
        constexpr float kYawFullTrackRad = 25.0f * kDegToRad;
        constexpr float kYawSpanRad = kYawFullTrackRad - kYawDeadzoneRad;
        const float absYaw = std::fabs(deltaYaw);
        if (absYaw >= kYawFullTrackRad) {
            appliedYaw = deltaYaw;
        } else if (absYaw > kYawDeadzoneRad) {
            const float t = (absYaw - kYawDeadzoneRad) / kYawSpanRad;
            const float mag = t * t * ((3.0f * kYawFullTrackRad - kYawSpanRad) -
                                       (2.0f * kYawFullTrackRad - kYawSpanRad) * t);
            appliedYaw = (deltaYaw < 0.0f) ? -mag : mag;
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

    // Normalize shadow frustum to a tight, strictly idempotent symmetric lens.
    // Katana's Csm2a_1 (0x1f09fda) fits directional WorldShadow cascades around
    // a non-tapered cuboid [-far*tanX, +far*tanX] x [-far*tanY, +far*tanY] x
    // [-far, -near] (flatscreen uses tanX=0.736, tanY=0.414; only CharaShadow
    // for the protagonist overrides this with a tight ~2m world AABB at
    // 0x1f0a0ec). Multiplying VR eye tangents by 1.80x/1.45x blew the cuboid up
    // to 17x-28x flatscreen area, stretching shadow texels 4x-5x and causing
    // WorldShadowRenderer's SlopeScaledDepthBias to erode soldier shadows into
    // razor-thin sticks. Bounding tanX to [1.35, 1.45] (covering full outer VR
    // FOV + 7.1 deg max yaw lag) and capping tanY to 0.78 (76 deg full vertical
    // box, nearly 2x flatscreen without wasting texels on empty sky/bedrock)
    // cuts cuboid area 5x-8x while remaining bit-identical on repeated calls and
    // across symmetric vs asymmetric projections.
    const float clipWScale = -fields.projection._34;
    const float maxTanX = (1.0f + std::fabs(fields.projection._31)) * clipWScale / fields.projection._11;
    const float maxTanY = (1.0f + std::fabs(fields.projection._32)) * clipWScale / fields.projection._22;
    if (!std::isfinite(maxTanX) || maxTanX <= 0.0f || !std::isfinite(maxTanY) || maxTanY <= 0.0f) {
        return false;
    }
    constexpr float kMinShadowTanX = 1.35f;
    constexpr float kMaxShadowTanX = 1.45f;
    constexpr float kMaxShadowTanY = 0.78f;
    const float shadowTanX = std::clamp(maxTanX, kMinShadowTanX, kMaxShadowTanX);
    const float shadowTanY = std::fmin(maxTanY, kMaxShadowTanY);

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

bool BuildKatanaStabilizedBillboardViewPair(std::span<const std::byte, 48> gameplayEyeAtUp,
                                            std::span<const float, 3> cyclopeanHeadForward,
                                            bool fullLock,
                                            std::span<std::byte, 64> outView,
                                            std::span<std::byte, 64> outInvView,
                                            std::span<std::byte, 48> outStabilizedEyeAtUp) noexcept {
    XMFLOAT4 gpEye{};
    XMFLOAT4 gpAt{};
    XMFLOAT4 gpUp{};
    std::memcpy(&gpEye, gameplayEyeAtUp.data(), sizeof(gpEye));
    std::memcpy(&gpAt, gameplayEyeAtUp.data() + 16, sizeof(gpAt));
    std::memcpy(&gpUp, gameplayEyeAtUp.data() + 32, sizeof(gpUp));
    if (!IsFinite(gpEye) || !IsFinite(gpAt) || !IsFinite(gpUp)) {
        return false;
    }

    const XMVECTOR gpEyeVec = XMVectorSet(gpEye.x, gpEye.y, gpEye.z, 1.0f);
    const XMVECTOR gpAtVec = XMVectorSet(gpAt.x, gpAt.y, gpAt.z, 1.0f);
    const XMVECTOR gpFwdRaw = XMVectorSubtract(gpAtVec, gpEyeVec);
    const float gpDist = XMVectorGetX(XMVector3Length(gpFwdRaw));
    if (!std::isfinite(gpDist) || gpDist <= 1.0e-3f) {
        return false;
    }
    const XMVECTOR gpFwd = XMVectorScale(gpFwdRaw, 1.0f / gpDist);

    const XMVECTOR gpUpRaw = XMVectorSet(gpUp.x, gpUp.y, gpUp.z, 0.0f);
    const float gpUpLen = XMVectorGetX(XMVector3Length(gpUpRaw));
    XMVECTOR gpUpVec = (std::isfinite(gpUpLen) && gpUpLen > 1.0e-3f)
                           ? XMVectorScale(gpUpRaw, 1.0f / gpUpLen)
                           : XMVectorSet(0.0f, 1.0f, 0.0f, 0.0f);

    XMVECTOR stabFwd = gpFwd;
    XMVECTOR stabUp = gpUpVec;
    if (!fullLock) {
        // Upright cylindrical Plan-A billboarding (matching #328 overhead UI):
        // strictly zero roll, strictly zero pitch (up = +Y, horizontal forward),
        // and smooth 1:1 cyclopean horizontal yaw. This prevents both head-tilt
        // spin / downward deck-clipping pitch and sudden deadzone yaw whips that
        // sliced soft-particle fire-glow quads behind nearby geometry.
        stabUp = XMVectorSet(0.0f, 1.0f, 0.0f, 0.0f);
        float fwdX = 0.0f;
        float fwdZ = -1.0f;
        bool resolved = false;
        if (std::isfinite(cyclopeanHeadForward[0]) && std::isfinite(cyclopeanHeadForward[2])) {
            const float hmdHLen = std::hypot(cyclopeanHeadForward[0], cyclopeanHeadForward[2]);
            if (std::isfinite(hmdHLen) && hmdHLen > 1.0e-3f) {
                fwdX = cyclopeanHeadForward[0] / hmdHLen;
                fwdZ = cyclopeanHeadForward[2] / hmdHLen;
                resolved = true;
            }
        }
        if (!resolved) {
            const float gpHx = XMVectorGetX(gpFwd);
            const float gpHz = XMVectorGetZ(gpFwd);
            const float gpHLen = std::hypot(gpHx, gpHz);
            if (std::isfinite(gpHLen) && gpHLen > 1.0e-3f) {
                fwdX = gpHx / gpHLen;
                fwdZ = gpHz / gpHLen;
            }
        }
        stabFwd = XMVectorSet(fwdX, 0.0f, fwdZ, 0.0f);
    } else if (std::fabs(XMVectorGetX(XMVector3Dot(stabFwd, stabUp))) > 0.999f) {
        stabUp = std::fabs(XMVectorGetY(stabFwd)) < 0.99f
                     ? XMVectorSet(0.0f, 1.0f, 0.0f, 0.0f)
                     : XMVectorSet(0.0f, 0.0f, -1.0f, 0.0f);
    }

    const XMVECTOR stabAtVec = XMVectorAdd(gpEyeVec, XMVectorScale(stabFwd, gpDist));
    const XMMATRIX fixedViewMat = XMMatrixLookAtRH(gpEyeVec, stabAtVec, stabUp);
    XMFLOAT4X4 fixedView{};
    XMStoreFloat4x4(&fixedView, fixedViewMat);
    if (!IsRigid(fixedView, fixedViewMat)) {
        return false;
    }

    const XMMATRIX fixedInvViewMat = InvertRigid(fixedViewMat);
    XMFLOAT4X4 fixedInvView{};
    XMStoreFloat4x4(&fixedInvView, fixedInvViewMat);
    if (!IsRigid(fixedInvView, fixedInvViewMat)) {
        return false;
    }

    XMFLOAT4 outEye = gpEye;
    XMFLOAT4 outAt{};
    XMFLOAT4 outUp{};
    StoreXyz(outAt, stabAtVec);
    outAt.w = gpAt.w;
    StoreXyz(outUp, stabUp);
    outUp.w = gpUp.w;

    std::memcpy(outView.data(), &fixedView, sizeof(fixedView));
    std::memcpy(outInvView.data(), &fixedInvView, sizeof(fixedInvView));
    std::memcpy(outStabilizedEyeAtUp.data(), &outEye, sizeof(outEye));
    std::memcpy(outStabilizedEyeAtUp.data() + 16, &outAt, sizeof(outAt));
    std::memcpy(outStabilizedEyeAtUp.data() + 32, &outUp, sizeof(outUp));
    return true;
}

bool BuildKatanaFixedBillboardViewPair(std::span<const std::byte, 48> gameplayEyeAtUp,
                                       std::span<std::byte, 64> outView,
                                       std::span<std::byte, 64> outInvView) noexcept {
    constexpr std::array<float, 3> kUnusedHeadFwd{};
    std::array<std::byte, 48> ignoredEyeAtUp{};
    return BuildKatanaStabilizedBillboardViewPair(gameplayEyeAtUp, kUnusedHeadFwd, true,
                                                  outView, outInvView, ignoredEyeAtUp);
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
                                                      float unitsPerMeter,
                                                      bool symmetricProjection) noexcept {
    KatanaEyeCameras pair;
    if (nativeCamera.size() < pair.cameras_[0].size()) {
        return std::nullopt;
    }
    for (std::size_t eye = 0; eye < eyes.size(); ++eye) {
        auto& out = pair.cameras_[eye];
        std::memcpy(out.data(), nativeCamera.data(), out.size());
        if (!ApplyKatanaEyeImpl(out, anchor, eyes[eye], unitsPerMeter, nullptr, false, symmetricProjection)) {
            return std::nullopt;
        }
    }
    return pair;
}

std::optional<KatanaEyeCameras> KatanaEyeCameras::BuildPreservingProjection(
    std::span<const std::byte> nativeCamera, const XrPosef& anchor,
    const std::array<XrView, 2>& eyes, float unitsPerMeter,
    bool symmetricProjection) noexcept {
    KatanaEyeCameras pair;
    if (nativeCamera.size() < pair.cameras_[0].size()) {
        return std::nullopt;
    }
    for (std::size_t eye = 0; eye < eyes.size(); ++eye) {
        auto& out = pair.cameras_[eye];
        std::memcpy(out.data(), nativeCamera.data(), out.size());
        if (!ApplyKatanaEyeImpl(out, anchor, eyes[eye], unitsPerMeter, nullptr, true,
                                symmetricProjection)) {
            return std::nullopt;
        }
    }
    return pair;
}

std::optional<KatanaEyeCameras> KatanaEyeCameras::BuildHudAligned(
    std::span<const std::byte> nativeCamera, const XrPosef& anchor,
    const std::array<XrView, 2>& eyes, float unitsPerMeter,
    const KatanaHudEffectsLayout& layout, bool symmetricProjection) noexcept {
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
        if (!ApplyKatanaHudAlignedEyeImpl(out, leveledAnchorPose, eyes[eye], headMid, unitsPerMeter, layout,
                                         symmetricProjection)) {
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

namespace {

bool BuildKatanaBinocularUnionFieldsImpl(std::span<const std::byte> leftCamera,
                                         std::span<const std::byte> rightCamera,
                                         CameraFields& outFields,
                                         float fovPadding) noexcept {
    if (leftCamera.size() < cameraFieldsOffset + sizeof(CameraFields) ||
        rightCamera.size() < cameraFieldsOffset + sizeof(CameraFields) ||
        !std::isfinite(fovPadding) || fovPadding < 1.0f || fovPadding > 3.0f) {
        return false;
    }
    CameraFields eyes[2]{};
    std::memcpy(&eyes[0], leftCamera.data() + cameraFieldsOffset, sizeof(CameraFields));
    std::memcpy(&eyes[1], rightCamera.data() + cameraFieldsOffset, sizeof(CameraFields));
    if (!IsUsableView(eyes[0]) || !IsUsableView(eyes[1]) ||
        !IsReverseDepthPerspective(eyes[0]) || !IsReverseDepthPerspective(eyes[1])) {
        return false;
    }

    const XMMATRIX eyeToWorld[2]{
        InvertRigid(XMLoadFloat4x4(&eyes[0].view)),
        InvertRigid(XMLoadFloat4x4(&eyes[1].view)),
    };
    const XMVECTOR midPos = XMVectorScale(XMVectorAdd(eyeToWorld[0].r[3], eyeToWorld[1].r[3]), 0.5f);
    const XMVECTOR backSum = XMVectorAdd(eyeToWorld[0].r[2], eyeToWorld[1].r[2]);
    const XMVECTOR upSum = XMVectorAdd(eyeToWorld[0].r[1], eyeToWorld[1].r[1]);
    if (XMVectorGetX(XMVector3LengthSq(backSum)) <= 1.0e-6f ||
        XMVectorGetX(XMVector3LengthSq(upSum)) <= 1.0e-6f) {
        return false;
    }
    const XMVECTOR midBack = XMVector3Normalize(backSum);
    const XMVECTOR midRightRaw = XMVector3Cross(XMVector3Normalize(upSum), midBack);
    if (XMVectorGetX(XMVector3LengthSq(midRightRaw)) <= 1.0e-6f) {
        return false;
    }
    const XMVECTOR midRight = XMVector3Normalize(midRightRaw);
    const XMVECTOR midUp = XMVector3Normalize(XMVector3Cross(midBack, midRight));

    float tanX = 0.0f;
    float tanY = 0.0f;
    std::array<float, 2> minCornerRz{1.0f, 1.0f};
    std::array<float, 2> maxCornerRz{1.0f, 1.0f};
    for (std::size_t e = 0; e < 2; ++e) {
        const auto& p = eyes[e].projection;
        const float clipWScale = -p._34;
        const float txEdges[2]{(-clipWScale + p._31) / p._11, (clipWScale + p._31) / p._11};
        const float tyEdges[2]{(-clipWScale + p._32) / p._22, (clipWScale + p._32) / p._22};
        const XMVECTOR eRight = eyeToWorld[e].r[0];
        const XMVECTOR eUp = eyeToWorld[e].r[1];
        const XMVECTOR eBack = eyeToWorld[e].r[2];
        bool firstCorner = true;
        for (float tx : txEdges) {
            for (float ty : tyEdges) {
                const XMVECTOR dirWorld = XMVectorSubtract(
                    XMVectorAdd(XMVectorScale(eRight, tx), XMVectorScale(eUp, ty)), eBack);
                const float rx = XMVectorGetX(XMVector3Dot(dirWorld, midRight));
                const float ry = XMVectorGetX(XMVector3Dot(dirWorld, midUp));
                const float rz = -XMVectorGetX(XMVector3Dot(dirWorld, midBack));
                if (!std::isfinite(rx) || !std::isfinite(ry) || !std::isfinite(rz) || rz <= 1.0e-3f) {
                    return false;
                }
                tanX = std::fmax(tanX, std::fabs(rx) / rz);
                tanY = std::fmax(tanY, std::fabs(ry) / rz);
                if (firstCorner) {
                    minCornerRz[e] = rz;
                    maxCornerRz[e] = rz;
                    firstCorner = false;
                } else {
                    minCornerRz[e] = std::fmin(minCornerRz[e], rz);
                    maxCornerRz[e] = std::fmax(maxCornerRz[e], rz);
                }
            }
        }
    }

    constexpr float kMaxCullingTan = 7.1153697f;  // tan(82 degrees)
    tanX = std::fmin(tanX * fovPadding, kMaxCullingTan);
    tanY = std::fmin(tanY * fovPadding, kMaxCullingTan);
    if (!std::isfinite(tanX) || !std::isfinite(tanY) || tanX <= 0.0f || tanY <= 0.0f) {
        return false;
    }

    // Pull apex backward along +midBack so both eye origins lie strictly inside the cone.
    float pullback = 0.0f;
    std::array<float, 2> eyeDz{};
    for (std::size_t e = 0; e < 2; ++e) {
        const XMVECTOR rel = XMVectorSubtract(eyeToWorld[e].r[3], midPos);
        const float dx = XMVectorGetX(XMVector3Dot(rel, midRight));
        const float dy = XMVectorGetX(XMVector3Dot(rel, midUp));
        const float dz = XMVectorGetX(XMVector3Dot(rel, midBack));
        if (!std::isfinite(dx) || !std::isfinite(dy) || !std::isfinite(dz)) {
            return false;
        }
        eyeDz[e] = dz;
        const float needed = dz + std::fmax(std::fabs(dx) / tanX, std::fabs(dy) / tanY);
        pullback = std::fmax(pullback, needed);
    }
    pullback += 0.01f;

    const float near0 = (pullback - eyeDz[0]) + eyes[0].nearPlane * minCornerRz[0];
    const float near1 = (pullback - eyeDz[1]) + eyes[1].nearPlane * minCornerRz[1];
    const float far0 = (pullback - eyeDz[0]) + eyes[0].farPlane * maxCornerRz[0];
    const float far1 = (pullback - eyeDz[1]) + eyes[1].farPlane * maxCornerRz[1];
    const float nearApex = std::fmax(1.0e-3f, std::fmin(near0, near1));
    const float farApex = std::fmax(far0, far1);
    if (!std::isfinite(nearApex) || !std::isfinite(farApex) || farApex <= nearApex) {
        return false;
    }

    const XMVECTOR apex = XMVectorAdd(midPos, XMVectorScale(midBack, pullback));
    const XMVECTOR lookAt = XMVectorSubtract(apex, XMVectorScale(midBack, 100.0f));
    XMFLOAT4X4 view{};
    XMFLOAT3 rVec{}, uVec{}, bVec{};
    XMStoreFloat3(&rVec, midRight);
    XMStoreFloat3(&uVec, midUp);
    XMStoreFloat3(&bVec, midBack);
    view._11 = rVec.x; view._12 = uVec.x; view._13 = bVec.x; view._14 = 0.0f;
    view._21 = rVec.y; view._22 = uVec.y; view._23 = bVec.y; view._24 = 0.0f;
    view._31 = rVec.z; view._32 = uVec.z; view._33 = bVec.z; view._34 = 0.0f;
    view._41 = -XMVectorGetX(XMVector3Dot(apex, midRight));
    view._42 = -XMVectorGetX(XMVector3Dot(apex, midUp));
    view._43 = -XMVectorGetX(XMVector3Dot(apex, midBack));
    view._44 = 1.0f;

    XMFLOAT4X4 proj{};
    proj._11 = 1.0f / tanX;
    proj._22 = 1.0f / tanY;
    proj._33 = nearApex / (farApex - nearApex);
    proj._34 = -1.0f;
    proj._43 = (nearApex * farApex) / (farApex - nearApex);

    XMFLOAT4X4 vp{};
    XMStoreFloat4x4(&vp, XMLoadFloat4x4(&view) * XMLoadFloat4x4(&proj));
    if (!IsFinite(vp)) {
        return false;
    }

    outFields = {};
    StoreXyz(outFields.eye, apex);
    outFields.eye.w = 1.0f;
    StoreXyz(outFields.at, lookAt);
    outFields.at.w = 1.0f;
    StoreXyz(outFields.up, midUp);
    outFields.up.w = 0.0f;
    outFields.baseView = view;
    outFields.view = view;
    outFields.projection = proj;
    outFields.viewProjection = vp;
    outFields.nearPlane = nearApex;
    outFields.farPlane = farApex;
    outFields.verticalFov = 2.0f * std::atan(tanY);
    outFields.aspect = tanX / tanY;
    return IsFinite(outFields.eye) && IsFinite(outFields.at) && IsFinite(outFields.up) &&
           std::isfinite(outFields.verticalFov) && std::isfinite(outFields.aspect);
}

}  // namespace

bool KatanaEyeCameras::WriteBinocularCullingFrustum(std::span<std::byte, 0x80> frustum,
                                                    bool reverseDepth,
                                                    bool dxZeroToOneDepth,
                                                    float fovPadding) const noexcept {
    std::array<std::byte, 64> unionVp{};
    if (!BuildKatanaBinocularUnionViewProj(cameras_[0], cameras_[1], unionVp, fovPadding)) {
        return false;
    }
    return WriteKatanaCullingFrustumFromViewProj(frustum, unionVp, reverseDepth, dxZeroToOneDepth);
}

bool KatanaEyeCameras::BuildBinocularCullingCameraFields(std::span<std::byte, 0x140> outCameraFields,
                                                         float fovPadding) const noexcept {
    CameraFields fields{};
    if (!BuildKatanaBinocularUnionFieldsImpl(cameras_[0], cameras_[1], fields, fovPadding)) {
        return false;
    }
    std::memcpy(outCameraFields.data(), &fields, sizeof(fields));
    return true;
}

bool KatanaEyeCameras::CopyEyeViewMatrix(std::size_t eye, std::span<std::byte, 64> outView) const noexcept {
    if (eye >= cameras_.size()) {
        return false;
    }
    constexpr std::size_t kViewOffset = cameraFieldsOffset + offsetof(CameraFields, view);
    std::memcpy(outView.data(), cameras_[eye].data() + kViewOffset, outView.size());
    return true;
}

bool KatanaEyeCameras::BuildBinocularCullingViewProj(std::span<std::byte, 64> outViewProj,
                                                     float fovPadding) const noexcept {
    return BuildKatanaBinocularUnionViewProj(cameras_[0], cameras_[1], outViewProj, fovPadding);
}

void KatanaBinocularCullVpCache::RecordPair(std::span<const std::byte, 64> leftView,
                                            std::span<const std::byte, 64> rightView,
                                            std::span<const std::byte, 64> unionViewProj) noexcept {
    auto& slot = entries_[nextSlot_];
    std::memcpy(slot.leftView.data(), leftView.data(), slot.leftView.size());
    std::memcpy(slot.rightView.data(), rightView.data(), slot.rightView.size());
    std::memcpy(slot.unionViewProj.data(), unionViewProj.data(), slot.unionViewProj.size());
    slot.valid = true;
    nextSlot_ = (nextSlot_ + 1u) % kCapacity;
}

bool KatanaBinocularCullVpCache::TryLookupUnionViewProj(
    std::span<const std::byte, 64> eyeView,
    std::array<std::byte, 64>& outUnionViewProj) const noexcept {
    for (std::size_t step = 0; step < kCapacity; ++step) {
        const std::size_t idx = (nextSlot_ + kCapacity - 1u - step) % kCapacity;
        const auto& entry = entries_[idx];
        if (!entry.valid) {
            continue;
        }
        if (std::memcmp(entry.leftView.data(), eyeView.data(), eyeView.size()) == 0 ||
            std::memcmp(entry.rightView.data(), eyeView.data(), eyeView.size()) == 0) {
            outUnionViewProj = entry.unionViewProj;
            return true;
        }
    }
    return false;
}

void KatanaBinocularCullVpCache::Reset() noexcept {
    entries_ = {};
    nextSlot_ = 0u;
}

bool BuildKatanaBinocularUnionViewProj(std::span<const std::byte> leftCamera,
                                       std::span<const std::byte> rightCamera,
                                       std::span<std::byte, 64> outViewProj,
                                       float fovPadding) noexcept {
    CameraFields fields{};
    if (!BuildKatanaBinocularUnionFieldsImpl(leftCamera, rightCamera, fields, fovPadding)) {
        return false;
    }
    std::memcpy(outViewProj.data(), &fields.viewProjection, sizeof(fields.viewProjection));
    return true;
}

bool WriteKatanaCullingFrustumFromViewProj(std::span<std::byte, 0x80> frustum,
                                           std::span<const std::byte, 64> viewProj,
                                           bool reverseDepth,
                                           bool dxZeroToOneDepth) noexcept {
    XMFLOAT4X4 m{};
    std::memcpy(&m, viewProj.data(), sizeof(m));
    if (!IsFinite(m)) {
        return false;
    }
    const auto col = [&](std::size_t c) noexcept -> std::array<float, 4> {
        return {m.m[0][c], m.m[1][c], m.m[2][c], m.m[3][c]};
    };
    const auto c0 = col(0);
    const auto c1 = col(1);
    const auto c2 = col(2);
    const auto c3 = col(3);

    const auto sub = [](const std::array<float, 4>& a, const std::array<float, 4>& b) noexcept {
        return std::array<float, 4>{a[0] - b[0], a[1] - b[1], a[2] - b[2], a[3] - b[3]};
    };
    const auto negAdd = [](const std::array<float, 4>& a, const std::array<float, 4>& b) noexcept {
        return std::array<float, 4>{-(a[0] + b[0]), -(a[1] + b[1]), -(a[2] + b[2]), -(a[3] + b[3])};
    };
    const auto neg = [](const std::array<float, 4>& a) noexcept {
        return std::array<float, 4>{-a[0], -a[1], -a[2], -a[3]};
    };

    const std::array<float, 4> zMinPlane = dxZeroToOneDepth ? neg(c2) : negAdd(c3, c2);
    const std::array<float, 4> zMaxPlane = sub(c2, c3);

    std::array<std::array<float, 4>, 6> planes{{
        negAdd(c3, c0),                      // 0: Left   (-(Col3 + Col0))
        sub(c0, c3),                         // 1: Right  (Col0 - Col3)
        negAdd(c3, c1),                      // 2: Bottom (-(Col3 + Col1))
        sub(c1, c3),                         // 3: Top    (Col1 - Col3)
        reverseDepth ? zMaxPlane : zMinPlane,  // 4: Near (reverse-Z: z <= w)
        reverseDepth ? zMinPlane : zMaxPlane,  // 5: Far  (reverse-Z: z >= 0)
    }};

    std::array<std::uint8_t, 24> signBytes{};
    for (std::size_t i = 0; i < planes.size(); ++i) {
        auto& p = planes[i];
        const float lenSq = p[0] * p[0] + p[1] * p[1] + p[2] * p[2];
        if (!std::isfinite(lenSq) || lenSq <= 1.0e-12f) {
            return false;
        }
        const float invLen = 1.0f / std::sqrt(lenSq);
        for (float& v : p) {
            v *= invLen;
            if (!std::isfinite(v)) {
                return false;
            }
        }
        signBytes[i * 4 + 0] = p[0] < 0.0f ? 1u : 0u;
        signBytes[i * 4 + 1] = p[1] < 0.0f ? 1u : 0u;
        signBytes[i * 4 + 2] = p[2] < 0.0f ? 1u : 0u;
        signBytes[i * 4 + 3] = 0u;
    }

    std::memcpy(frustum.data(), planes.data(), sizeof(planes));
    std::memcpy(frustum.data() + 0x60, signBytes.data(), signBytes.size());
    return true;
}

KatanaVolumetricFogTemporalDecision KatanaVolumetricFogTemporalController::Evaluate(
    std::size_t eye,
    std::uintptr_t volFogState,
    std::uint64_t frameSerial,
    std::span<const std::byte, 64> viewMatrix,
    std::span<const std::byte, 16> eyePosition,
    float nativeTemporalFactor) noexcept {
    KatanaVolumetricFogTemporalDecision fresh{};
    if (eye >= eyes_.size() || volFogState == 0u) {
        return fresh;
    }

    XMFLOAT4X4 view{};
    XMFLOAT4 pos{};
    std::memcpy(&view, viewMatrix.data(), sizeof(view));
    std::memcpy(&pos, eyePosition.data(), sizeof(pos));
    if (!IsFinite(view) || !IsFinite(pos)) {
        return fresh;
    }

    // Column 2 of row-vector right-handed View is the world-space camera back axis (-forward).
    const float bx = view._13;
    const float by = view._23;
    const float bz = view._33;
    const float bLen = std::sqrt(bx * bx + by * by + bz * bz);
    if (!std::isfinite(bLen) || bLen <= 1.0e-4f) {
        return fresh;
    }
    const std::array<float, 3> curBack{bx / bLen, by / bLen, bz / bLen};
    const std::array<float, 3> curEye{pos.x, pos.y, pos.z};

    const auto& other = eyes_[eye ^ 1u];
    const bool sharedWithOtherEye =
        other.valid && other.volFogState == volFogState &&
        frameSerial != 0u && other.frameSerial == frameSerial;

    auto& self = eyes_[eye];
    const bool hasPrevious = self.valid && self.volFogState == volFogState;
    const std::array<float, 3> prevBack = self.backDir;
    const std::array<float, 3> prevEye = self.eyePos;

    self.volFogState = volFogState;
    self.frameSerial = frameSerial;
    self.backDir = curBack;
    self.eyePos = curEye;
    self.valid = true;

    if (sharedWithOtherEye) {
        fresh.sharedStateFallback = true;
        return fresh;
    }

    if (!std::isfinite(nativeTemporalFactor) || nativeTemporalFactor <= 0.0f) {
        return KatanaVolumetricFogTemporalDecision{
            std::isfinite(nativeTemporalFactor) ? nativeTemporalFactor : -1.0f,
            true,
            false};
    }

    if (!hasPrevious) {
        return fresh;
    }

    const float dx = curEye[0] - prevEye[0];
    const float dy = curEye[1] - prevEye[1];
    const float dz = curEye[2] - prevEye[2];
    const float moveDist = std::sqrt(dx * dx + dy * dy + dz * dz);
    constexpr float kTeleportDistUnits = 450.0f;  // 4.5 m per frame -> camera cut/teleport
    if (!std::isfinite(moveDist) || moveDist >= kTeleportDistUnits) {
        return fresh;
    }

    const float dotBack = std::clamp(
        curBack[0] * prevBack[0] + curBack[1] * prevBack[1] + curBack[2] * prevBack[2],
        -1.0f, 1.0f);
    constexpr float kRadToDeg = 180.0f / std::numbers::pi_v<float>;
    const float angleDeg = std::acos(dotBack) * kRadToDeg;

    // Preserve 100% of Katana's native 16-frame 4x4 temporal super-sampling for
    // steady viewing and smooth/brisk HMD or stick rotation (<= 4.5 deg/frame,
    // ~320-400 deg/s at 72-90 Hz — keeping >95% of the screen inside prevUV [0,1]
    // so distant fire halos stay smooth while turning), taper over 4.5..9.5 deg/frame,
    // and cleanly reset to -1.0f on rapid head whips (>= 9.5 deg/frame) so
    // out-of-frustum clamp-to-edge sunbeams never smear.
    constexpr float kFullTemporalMaxDeg = 4.5f;
    constexpr float kZeroTemporalMinDeg = 9.5f;
    constexpr float kMinTemporalForJitter = 0.35f;
    if (angleDeg >= kZeroTemporalMinDeg) {
        return fresh;
    }
    const float keep = (angleDeg <= kFullTemporalMaxDeg)
                           ? 1.0f
                           : (kZeroTemporalMinDeg - angleDeg) / (kZeroTemporalMinDeg - kFullTemporalMaxDeg);
    const float effective = nativeTemporalFactor * keep;
    if (effective <= 0.0f) {
        return fresh;
    }
    return KatanaVolumetricFogTemporalDecision{
        effective,
        effective < kMinTemporalForJitter,
        false};
}

void KatanaVolumetricFogTemporalController::Reset() noexcept {
    eyes_ = {};
}

}  // namespace dwvr
