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
