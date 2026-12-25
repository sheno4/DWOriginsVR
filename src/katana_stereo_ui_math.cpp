#include "katana_stereo_ui_math.hpp"
#include "katana_stereo_internal.hpp"
#include "katana_stereo_sky_math.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace dwvr {

using namespace stereo_math_detail;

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

bool IsKatanaUiCanvas(std::span<const std::byte, 64> vpBytes) noexcept {
    XMFLOAT4X4 vp{};
    std::memcpy(&vp, vpBytes.data(), sizeof(vp));
    return IsValidKatanaUiViewProj(vp);
}

float ComputeKatanaPlanAOverheadTiltRad(float elevationRad) noexcept {
    if (!std::isfinite(elevationRad)) {
        return 0.0f;
    }
    constexpr float kDegToRad = std::numbers::pi_v<float> / 180.0f;
    constexpr float kStartRad = kKatanaOverheadTiltStartDeg * kDegToRad;
    constexpr float kFullRad = kKatanaOverheadTiltFullDeg * kDegToRad;
    constexpr float kMaxTiltRad = kKatanaOverheadMaxTiltDeg * kDegToRad;
    if (elevationRad <= kStartRad) {
        return 0.0f;
    }
    if (elevationRad >= kFullRad) {
        return kMaxTiltRad;
    }
    const float t = (elevationRad - kStartRad) / (kFullRad - kStartRad);
    const float smooth = t * t * (3.0f - 2.0f * t);
    return kMaxTiltRad * smooth;
}

const KatanaOverheadAnchor* KatanaUnownedSortZAnchorCache::ResolveOrCreate(
    float sortZ, float ndcX, float ndcY, float depth,
    std::span<const std::byte, 64> headToWorldBytes, float tanX, float tanY) noexcept {
    if (!std::isfinite(sortZ) || !std::isfinite(ndcX) || !std::isfinite(ndcY) ||
        !std::isfinite(depth) || depth <= 0.0f ||
        !std::isfinite(tanX) || tanX <= 0.0f || !std::isfinite(tanY) || tanY <= 0.0f) {
        return nullptr;
    }
    std::size_t bestIndex = kCapacity;
    float bestDistSq = 1.0e30f;
    for (std::size_t i = 0; i < count_; ++i) {
        const auto& entry = entries_[i];
        if (!entry.sortZ || std::fabs(*entry.sortZ - sortZ) > kSortZTolerance) {
            continue;
        }
        const float dx = ndcX - entry.x;
        const float dy = ndcY - entry.y;
        if (std::fabs(dx) > kMaxNdcDeltaX || std::fabs(dy) > kMaxNdcDeltaY) {
            continue;
        }
        const float distSq = dx * dx + dy * dy;
        if (distSq < bestDistSq) {
            bestDistSq = distSq;
            bestIndex = i;
        }
    }
    if (bestIndex < count_) {
        return &entries_[bestIndex];
    }
    if (count_ >= kCapacity) {
        return nullptr;
    }
    XMFLOAT4X4 h{};
    std::memcpy(&h, headToWorldBytes.data(), sizeof(h));
    const XMMATRIX head = XMLoadFloat4x4(&h);
    if (!IsRigid(h, head)) {
        return nullptr;
    }
    // Reconstruct the exact 3D world point that projected to (ndcX, ndcY) at
    // forward depth under the head-tracked W2S camera:
    //   P_world = headPos + depth * (ndcX*tanX*headRight + ndcY*tanY*headUp - headBack).
    const XMVECTOR rayOffset = XMVectorAdd(
        XMVectorAdd(XMVectorScale(head.r[0], ndcX * tanX * depth),
                    XMVectorScale(head.r[1], ndcY * tanY * depth)),
        XMVectorScale(head.r[2], -depth));
    const XMVECTOR worldVec = XMVectorAdd(head.r[3], rayOffset);
    XMFLOAT3 worldF{};
    XMStoreFloat3(&worldF, worldVec);
    if (!std::isfinite(worldF.x) || !std::isfinite(worldF.y) || !std::isfinite(worldF.z)) {
        return nullptr;
    }
    auto& slot = entries_[count_++];
    slot = KatanaOverheadAnchor{
        ndcX, ndcY, depth, sortZ, {worldF.x, worldF.y, worldF.z}, false, false, {},
    };
    return &slot;
}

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

    const XMMATRIX anchorToWorld = InvertRigid(anchorViewMat);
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
    // 9040a0 packs the XYZ columns only. The origin has implicit W=1.
    const auto clip = XMVector4Transform(XMVectorSet(m._41, m._42, m._43, 1), XMLoadFloat4x4(&vp));
    const float w0 = XMVectorGetW(clip);
    if (!std::isfinite(w0) || w0 <= 1.0e-3f) return false;
    const float ndcX = XMVectorGetX(clip) / w0;
    const float ndcY = XMVectorGetY(clip) / w0;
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
    if (!IsUsableView(fields) || !IsReverseDepthPerspective(fields)) {
        return false;
    }
    CameraFields asym = fields;
    const bool matchAsym = SetProjection(asym, fov, false) &&
                           MatchesKatanaProjectionIgnoringJitter(
                               camera.subspan(0xc0, 64), std::as_bytes(std::span{&asym.projection, 1u}));
    CameraFields sym = fields;
    const bool matchSym = !matchAsym && SetProjection(sym, fov, true) &&
                          MatchesKatanaProjectionIgnoringJitter(
                              camera.subspan(0xc0, 64), std::as_bytes(std::span{&sym.projection, 1u}));
    if (!matchAsym && !matchSym) {
        return false;
    }
    fields = matchAsym ? asym : sym;
    XMStoreFloat4x4(&fields.viewProjection, XMLoadFloat4x4(&fields.view) * XMLoadFloat4x4(&fields.projection));
    if (!IsFinite(fields.viewProjection)) {
        return false;
    }
    std::memcpy(out.data(), &fields.viewProjection, sizeof(fields.viewProjection));
    return true;
}

std::optional<float> ClampKatanaUiSortZ(float sortZ) noexcept {
    if (!std::isfinite(sortZ)) {
        return std::nullopt;
    }
    return std::clamp(sortZ, kKatanaUiMinSortZ, kKatanaUiMaxSortZ);
}

std::optional<float> KatanaUiDepthMap::Decode(float sortZ) const noexcept {
    // 17b252a..17b253c: SSL Z = bias + scale * clip.z / clip.w.
    // The far clamp and ordinary 2D sort layers carry no usable depth.
    if (!(sortZ > -999.999f && std::fabs(sortZ) > 1.e-4f && std::isfinite(scale) &&
          std::fabs(scale) > 1.e-5f && p34 < 0 && p43 > 0)) return std::nullopt;
    const double z = (static_cast<double>(sortZ) - bias) / scale;
    if (!(z > 0.0 && z <= 1.0)) return std::nullopt;
    const float depth = static_cast<float>(p43 / (p33 - z * p34));
    if (!std::isfinite(depth) || depth <= 0.0f) return std::nullopt;
    return depth;
}

void KatanaUiPacketMap::Clear() noexcept {
    for (auto& set : sets) {
        set.fill({});
    }
    clock = 0;
}

std::size_t KatanaUiPacketMap::SetIndex(std::uintptr_t packet) noexcept {
    std::uint64_t h = static_cast<std::uint64_t>(packet) >> 4;
    h ^= h >> 30;
    h *= 0xbf58476d1ce4e5b9ull;
    h ^= h >> 27;
    h *= 0x94d049bb133111ebull;
    h ^= h >> 31;
    return static_cast<std::size_t>(h & (kSetCount - 1));
}

void KatanaUiPacketMap::Bind(std::uintptr_t packet, std::uintptr_t layout) noexcept {
    if (!layout) {
        BindChain(packet, {});
        return;
    }
    const std::array<std::uintptr_t, 1> single{layout};
    BindChain(packet, single);
}

void KatanaUiPacketMap::BindChain(std::uintptr_t packet,
                                  std::span<const std::uintptr_t> layoutChain,
                                  bool hasPivot, const std::array<float, 3>& pivot) noexcept {
    if (!packet) return;
    std::array<std::uintptr_t, kMaxLayouts> normalized{};
    std::size_t count = 0;
    for (const auto layout : layoutChain) {
        if (!layout) continue;
        bool duplicate = false;
        for (std::size_t k = 0; k < count; ++k) {
            if (normalized[k] == layout) {
                duplicate = true;
                break;
            }
        }
        if (!duplicate) {
            normalized[count++] = layout;
            if (count == kMaxLayouts) break;
        }
    }
    const bool validPivot = hasPivot &&
                            std::isfinite(pivot[0]) && std::isfinite(pivot[1]) && std::isfinite(pivot[2]);
    const std::array<float, 3> storedPivot = validPivot ? pivot : std::array<float, 3>{};
    auto& set = sets[SetIndex(packet)];
    std::size_t victim = 0;
    std::uint64_t oldest = UINT64_MAX;
    for (std::size_t i = 0; i < kWays; ++i) {
        if (set[i].packet == packet) {
            if (count == 0) {
                set[i] = {};
            } else {
                set[i].layouts = normalized;
                set[i].pivot = storedPivot;
                set[i].hasPivot = validPivot;
                set[i].stamp = ++clock;
            }
            return;
        }
        if (!set[i].packet) {
            victim = i;
            oldest = 0;
        } else if (set[i].stamp < oldest) {
            oldest = set[i].stamp;
            victim = i;
        }
    }
    if (count == 0) return;
    set[victim] = {packet, normalized, storedPivot, validPivot, ++clock};
}

void KatanaUiPacketMap::Clone(std::uintptr_t srcPacket, std::uintptr_t dstPacket) noexcept {
    if (!dstPacket) return;
    const auto rec = FindRecord(srcPacket);
    BindChain(dstPacket, rec.layouts, rec.hasPivot, rec.pivot);
}

std::uintptr_t KatanaUiPacketMap::Find(std::uintptr_t packet) const noexcept {
    if (!packet) return 0;
    const auto& set = sets[SetIndex(packet)];
    for (const auto& entry : set) {
        if (entry.packet == packet) return entry.layouts[0];
    }
    return 0;
}

std::array<std::uintptr_t, KatanaUiPacketMap::kMaxLayouts> KatanaUiPacketMap::FindChain(
    std::uintptr_t packet) const noexcept {
    return FindRecord(packet).layouts;
}

KatanaUiPacketMap::Record KatanaUiPacketMap::FindRecord(std::uintptr_t packet) const noexcept {
    if (!packet) return {};
    const auto& set = sets[SetIndex(packet)];
    for (const auto& entry : set) {
        if (entry.packet == packet) {
            return {entry.layouts, entry.hasPivot, entry.pivot};
        }
    }
    return {};
}

void KatanaPendingTextOwner::Arm(std::uintptr_t realPacket, std::uintptr_t stackDrawItem,
                                 std::uintptr_t matrix, std::uintptr_t stack,
                                 std::uint64_t generation, bool isIndirect) noexcept {
    if (!realPacket || !stackDrawItem || (!isIndirect && !matrix) || !stack || !generation) {
        Clear();
        return;
    }
    packet = realPacket;
    drawItem = stackDrawItem;
    expectedMatrix = matrix;
    callerStack = stack;
    dispatchGeneration = generation;
    indirect = isIndirect;
}

std::uintptr_t KatanaPendingTextOwner::PropagateIndirect(std::uintptr_t item, std::uintptr_t currentStack,
                                                         std::uint64_t generation) noexcept {
    constexpr std::uintptr_t kMaxCalleeFrameBytes = 0x400;
    if (!packet) return 0u;
    if (dispatchGeneration != generation || currentStack >= callerStack) {
        Clear();
        return 0u;
    }
    if (indirect && item == drawItem && (callerStack - currentStack) <= kMaxCalleeFrameBytes) {
        const auto resolved = packet;
        Clear();
        return resolved;
    }
    return 0u;
}

std::uintptr_t KatanaPendingTextOwner::ConsumeDirect(std::uintptr_t matrix, std::uintptr_t currentStack,
                                                     std::uint64_t generation) noexcept {
    constexpr std::uintptr_t kMaxCalleeFrameBytes = 0x400;
    if (!packet) return 0u;
    if (dispatchGeneration != generation || currentStack >= callerStack) {
        Clear();
        return 0u;
    }
    if (!indirect && matrix == expectedMatrix && (callerStack - currentStack) <= kMaxCalleeFrameBytes) {
        const auto resolved = packet;
        Clear();
        return resolved;
    }
    return 0u;
}

void KatanaPendingTextOwner::Clear() noexcept {
    *this = {};
}

KatanaOverheadPlacement ResolveKatanaOverheadDepth(std::span<const KatanaOverheadAnchor> markers,
                                                   float x, float y, float sortZ, float fallback,
                                                   const KatanaUiDepthMap& map) noexcept {
    KatanaOverheadPlacement result{fallback};
    float best = 1.0f;
    unsigned sameZUnitMatches = 0;
    const KatanaOverheadAnchor* uniqueSameZUnit = nullptr;
    const auto decoded = map.Decode(sortZ);
    for (const auto& marker : markers) {
        if (!(marker.depth > 0.0f) || !std::isfinite(marker.depth)) continue;
        const float dx = (x - marker.x) / 0.16f;
        const float dy = (y - marker.y) / 0.14f;
        const float score = dx * dx + dy * dy;
        // 17e87db -> 17e8335 -> 17e8a66 carries the unit's sort Z into SSL.
        // Ignore the shared far clamp and default layer. A crowded label
        // must not switch to a nearer neighbour just because a child moved.
        const bool sameZ = marker.sortZ && *marker.sortZ > -999.999f &&
                           std::fabs(*marker.sortZ) > 1.e-4f && std::fabs(sortZ - *marker.sortZ) <= kKatanaUiSortTolerance;
        if (sameZ && marker.unit && score <= 4.0f) {
            ++sameZUnitMatches;
            uniqueSameZUnit = &marker;
        }
        if (!(score <= (sameZ ? 4.0f : 1.0f)) || (result.bySortZ && !sameZ)) continue;
        const float rank = score - (marker.unit ? .35f : 0.f);
        if (result.bySortZ == sameZ && rank >= best) continue;
        best = rank;
        result = {marker.depth, true, sameZ, false, &marker};
    }
    // Unbound children can share a sort layer with a different unit.
    // Keep the calibrated depth for independent elements, while retaining
    // a unique, spatially and depth-consistent unit anchor when exactly one
    // unit owns that sortZ inside the match window.
    if (decoded && fallback > 0) {
        const float meters = *decoded / fallback * kOverheadFallbackDistanceMeters;
        if (meters >= 0.25f && meters <= 5000.0f && *decoded > 4.0f * map.p43 / -map.p34) {
            const KatanaOverheadAnchor* recoveredAnchor = nullptr;
            if (sameZUnitMatches == 1u && uniqueSameZUnit &&
                std::fabs(uniqueSameZUnit->depth - *decoded) <=
                    std::max(0.20f * uniqueSameZUnit->depth, 25.0f)) {
                recoveredAnchor = uniqueSameZUnit;
            }
            return {*decoded, true, true, true, recoveredAnchor};
        }
    }
    if (result.bySortZ && sameZUnitMatches > 1u) {
        result.anchor = nullptr;
    }
    if (result.anchor && result.anchor->unit) return result;
    if (result.matched && !result.bySortZ && best > 0.5f) {
        // Ease disparity in the outer match band. At its edge the fallback
        // and marker paths have exactly the same position in both eyes.
        const float t = (best - 0.5f) * 2.0f;
        const float blend = t * t * (3.0f - 2.0f * t);
        result.depth = 1.0f / std::lerp(1.0f / result.depth, 1.0f / fallback, blend);
    }
    return result;
}

bool BuildKatanaOverheadRayElement(std::span<const std::byte, 64> elem,
                                  std::span<const std::byte, 64> vp,
                                  std::span<const std::byte, 64> headToWorld,
                                  float tanX, float tanY, float depth,
                                  std::span<std::byte, 64> out,
                                  const KatanaOverheadAnchor* group,
                                  const std::array<float, 3>* packetPivotCanvas) noexcept {
    XMFLOAT4X4 m{}, p{}, h{};
    std::memcpy(&m, elem.data(), sizeof(m));
    std::memcpy(&p, vp.data(), sizeof(p));
    std::memcpy(&h, headToWorld.data(), sizeof(h));
    const auto head = XMLoadFloat4x4(&h);
    if (!IsFinite(m) || !IsValidKatanaUiViewProj(p) || !IsRigid(h, head) ||
        !(depth > 0.0f && tanX > 0.0f && tanY > 0.0f)) return false;

    // Mirror the implicit fourth column of the native SSL 3x4 upload.
    m._14 = m._24 = m._34 = 0;
    m._44 = 1;
    const auto canvas = XMLoadFloat4x4(&m) * XMLoadFloat4x4(&p);
    const float w0 = XMVectorGetW(canvas.r[3]);
    if (!std::isfinite(w0) || w0 <= 1.e-3f) return false;

    // In the absence of a verified owner, preserve the entire native canvas
    // in the head frustum. Never pivot a gauge around the first tile drawn.
    float ax = 0, ay = 0;
    auto pivot = XMVectorSubtract(head.r[3], XMVectorScale(head.r[2], depth));
    auto right = XMVectorScale(head.r[0], tanX * depth);
    auto up = XMVectorScale(head.r[1], tanY * depth);
    if (group) {
        ax = group->x;
        ay = group->y;
        const std::array<float, 3>* pivotCanvas =
            packetPivotCanvas ? packetPivotCanvas
            : (group->hasRootCanvas ? &group->rootCanvas : nullptr);
        if (pivotCanvas) {
            float px{}, py{};
            if (ProjectKatanaWorldToNdc(*pivotCanvas, vp, px, py)) {
                ax = px;
                ay = py;
            }
        }
        pivot = XMVectorSet(group->world[0], group->world[1], group->world[2], 1);
        const auto toHead = XMVectorSubtract(head.r[3], pivot);
        const float distance = XMVectorGetX(XMVector3Length(toHead));
        if (!(distance > 1.e-4f && XMVectorGetX(XMVector3Dot(toHead, head.r[2])) > 0)) return false;
        const float hx = XMVectorGetX(toHead);
        const float hy = XMVectorGetY(toHead);
        const float hz = XMVectorGetZ(toHead);
        const float horizDist = std::hypot(hx, hz);
        if (std::isfinite(horizDist) && horizDist >= 1.e-3f * distance) {
            // Plan-A world-locked axes: rotate strictly around world +Y to face the
            // viewer's horizontal position (0% HMD yaw/pitch/roll coupling). Keep
            // up == (0, 1, 0) strictly vertical for all battlefield elevations <= 30 deg
            // (so vertical objective beacons never lean toward the camera), and apply a
            // smooth world-space 22 deg cap only at steep top-down World Map angles.
            const XMVECTOR worldUp = XMVectorSet(0.0f, 1.0f, 0.0f, 0.0f);
            const XMVECTOR backHoriz = XMVectorSet(hx / horizDist, 0.0f, hz / horizDist, 0.0f);
            right = XMVector3Normalize(XMVector3Cross(worldUp, backHoriz));
            const float tiltRad = ComputeKatanaPlanAOverheadTiltRad(std::atan2(hy, horizDist));
            up = XMVectorSubtract(XMVectorScale(worldUp, std::cos(tiltRad)),
                                  XMVectorScale(backHoriz, std::sin(tiltRad)));
        } else {
            UprightOverheadAxes(head, right, up);
        }
        float canvasAspect = kKatanaOverheadCanvasAspect;
        const float derivedAspect = std::fabs(p._22 / p._11);
        if (std::isfinite(derivedAspect) && derivedAspect >= 0.5f && derivedAspect <= 4.0f) {
            canvasAspect = derivedAspect;
        }
        const float scale = distance * kKatanaOverheadTanHalfY;
        right = XMVectorScale(right, scale * canvasAspect);
        up = XMVectorScale(up, scale);
    }
    // 90419a..9041b6 writes a 3x4 transform. Divide the origin and
    // the local axes by the same actual W before the upload drops W.
    // For a tilted widget use the derivative of the perspective divide.
    // This is exact across a planar gauge (dw/dx = dw/dy = 0).
    const float x = XMVectorGetX(canvas.r[3]) / w0;
    const float y = XMVectorGetY(canvas.r[3]) / w0;
    XMMATRIX world{};
    for (unsigned i = 0; i < 3; ++i) {
        const float dw = XMVectorGetW(canvas.r[i]);
        world.r[i] = XMVectorAdd(XMVectorScale(right, (XMVectorGetX(canvas.r[i]) - x * dw) / w0),
                                 XMVectorScale(up, (XMVectorGetY(canvas.r[i]) - y * dw) / w0));
    }
    world.r[3] = XMVectorAdd(pivot, XMVectorAdd(XMVectorScale(right, x - ax), XMVectorScale(up, y - ay)));
    XMFLOAT4X4 result{};
    XMStoreFloat4x4(&result, world);
    if (!IsFinite(result)) return false;
    std::memcpy(out.data(), &result, sizeof(result));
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

}  // namespace dwvr
