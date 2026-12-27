#include "katana_stereo_sky_math.hpp"
#include "katana_stereo_internal.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace dwvr {

using namespace stereo_math_detail;

bool KatanaCloudWindPair::Match(unsigned eye, std::uintptr_t stateAddress, KatanaCloudWindState& values) noexcept {
    if (eye > 1 || !stateAddress) return false;
    if (!eye) {
        primary = values;
        primaryState = stateAddress;
        return false;
    }
    if (!primary) {
        return false;
    }
    bool changed = false;
    std::array<bool, KatanaCloudWindState::kCount> copyChannel{};
    for (std::size_t i = 0; i < KatanaCloudWindState::kCount; ++i) {
        const float lp = primary->period[i];
        const float rp = values.period[i];
        const bool leftActive = std::isfinite(lp) && lp > 0.0f && std::isfinite(primary->offset[i]);
        const bool rightActive = std::isfinite(rp) && rp > 0.0f && std::isfinite(values.offset[i]);
        if (!leftActive && !rightActive) continue;
        if (!leftActive || !rightActive || lp != rp) {
            rejected = true;
            return false;
        }
        const float delta = std::fabs(values.offset[i] - primary->offset[i]);
        maxDelta = std::max(maxDelta, delta);
        if (delta > 0.0f) {
            copyChannel[i] = true;
            changed = true;
        }
    }
    if (!changed) return false;
    for (std::size_t i = 0; i < KatanaCloudWindState::kCount; ++i) {
        if (copyChannel[i]) {
            values.offset[i] = primary->offset[i];
        }
    }
    aligned = true;
    return true;
}

bool KatanaCloudCoordinatePair::Match(unsigned eye, unsigned path, KatanaCloudCoordinates& values) noexcept {
    if (eye > 1 || path >= primary.size() || values.layers > 2) return false;
    const unsigned bit = 1u << path;
    seen |= bit << (2 * eye);
    auto& source = primary[path];
    if (!eye) {
        source = values;
        return false;
    }
    if (!source || source->layers != values.layers) {
        rejected |= bit;
        return false;
    }
    bool changed = false;
    std::array<bool, KatanaCloudCoordinates::kTotal> copyChannel{};
    // Offset and reciprocal period form one coordinate. Never mix weather
    // presets, inactive layers, or a partially initialised set of constants.
    const std::size_t activeLayerFloats = KatanaCloudCoordinates::kPerLayer * values.layers;
    for (std::size_t i = 0; i < values.offset.size(); ++i) {
        if (i >= activeLayerFloats && i < KatanaCloudCoordinates::kGlobalStart) continue;
        const bool leftValid = std::isfinite(source->scale[i]) && std::isfinite(source->offset[i]);
        const bool rightValid = std::isfinite(values.scale[i]) && std::isfinite(values.offset[i]);
        // Disabled optional 2D weather/cirrus maps (period == 0) yield non-finite
        // reciprocal scale on both eyes; skip them without blocking active channels.
        const bool optional2d = i >= KatanaCloudCoordinates::kGlobalStart ||
                                (i % KatanaCloudCoordinates::kPerLayer) >= 8;
        if (optional2d && !leftValid && !rightValid) continue;
        if (!leftValid || !rightValid || values.scale[i] != source->scale[i]) {
            rejected |= bit;
            return false;
        }
        const float delta = std::fabs(values.offset[i] - source->offset[i]);
        maxDelta = std::max(maxDelta, delta);
        if (delta > 0.0f) {
            copyChannel[i] = true;
            changed = true;
        }
    }
    if (!changed) return false;
    for (std::size_t i = 0; i < values.offset.size(); ++i) {
        if (copyChannel[i]) {
            values.offset[i] = source->offset[i];
        }
    }
    aligned |= bit;
    return true;
}

void KatanaCloudHistoryPair::Match(unsigned eye, unsigned path, std::uintptr_t renderer,
                                   std::span<const std::byte, 64> current,
                                   std::span<std::byte, 64> previous) noexcept {
    if (eye > 1 || path >= inputs.size() || !renderer) return;
    const unsigned bit = 1u << path;
    const unsigned visit = bit << (eye * 2);
    if (seen & visit) return;
    if (!seen) std::memcpy(primaryVp.data(), current.data(), primaryVp.size());
    seen |= visit;
    auto& source = inputs[path];
    if (eye == 0) {
        if (std::memcmp(primaryVp.data(), current.data(), current.size())) return;
        source.renderer = renderer;
        std::memcpy(source.previous.data(), previous.data(), previous.size());
        return;
    }
    if (!source.renderer) return;
    if (renderer == source.renderer) shared |= bit;
    if (!std::memcmp(source.previous.data(), previous.data(), previous.size())) return;
    changed |= bit;
    // Never join independent histories, unlike lenses or different passes.
    // Require the exact signature of the native post-draw VP store.
    if (!(shared & bit) || std::memcmp(primaryVp.data(), current.data(), current.size()) ||
        std::memcmp(primaryVp.data(), previous.data(), previous.size())) return;
    XMFLOAT4X4 old{};
    std::memcpy(&old, source.previous.data(), sizeof(old));
    // Reverse-depth VP column W contains the unit forward vector. Reject
    // first-frame zero/identity sentinels and uninitialised camera data.
    const float lengthSq = old._14 * old._14 + old._24 * old._24 + old._34 * old._34;
    if (!IsFinite(old) || std::fabs(lengthSq - 1.0f) > .001f) return;
    std::memcpy(previous.data(), source.previous.data(), previous.size());
    restored |= bit;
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
                           std::span<const std::byte> otherEye,
                           const KatanaCameraBasis* pairedSky) noexcept {
    if (camera.data() == eye.data() || camera.data() == otherEye.data() ||
        camera.size() < KatanaCameraBasis{}.size() || eye.size() < KatanaCameraBasis{}.size() ||
        otherEye.size() < KatanaCameraBasis{}.size()) {
        return false;
    }
    CameraFields local{};
    XMFLOAT4 origin{}, other{}, renderedAt{}, renderedUp{};
    XMFLOAT4X4 renderedView{};
    std::memcpy(&local, camera.data() + cameraFieldsOffset, sizeof(local));
    std::memcpy(&origin, eye.data() + cameraFieldsOffset, sizeof(origin));
    std::memcpy(&renderedAt, eye.data() + 0x20, sizeof(renderedAt));
    std::memcpy(&renderedUp, eye.data() + 0x30, sizeof(renderedUp));
    std::memcpy(&renderedView, eye.data() + 0x80, sizeof(renderedView));
    std::memcpy(&other, otherEye.data() + cameraFieldsOffset, sizeof(other));
    if (!IsFinite(origin) || !IsFinite(other) || !IsFinite(renderedAt) || !IsFinite(renderedUp) ||
        !IsUsableView(local) ||
        !IsRigid(renderedView, XMLoadFloat4x4(&renderedView)) ||
        !IsRigid(local.baseView, XMLoadFloat4x4(&local.baseView)) || !IsReverseDepthPerspective(local)) {
        return false;
    }
    const auto center = XMVectorScale(XMVectorAdd(XMLoadFloat4(&origin), XMLoadFloat4(&other)), 0.5f);
    // Rebuild translation from a common position. Adding the IPD to two
    // previously rounded translations leaves different inverse VPs at altitude.
    const auto eyePos = XMLoadFloat4(&local.eye);
    auto skyPos = XMVectorAdd(center, XMVectorSubtract(eyePos, XMLoadFloat4(&origin)));
    // The atmosphere copy can have rebuilt a roll-free look-at basis. Use
    // this eye's actual rendered rotation even on a canted headset.
    const auto axes = XMMatrixTranspose(XMLoadFloat4x4(&renderedView));
    const auto distance = XMVector3Length(XMVectorSubtract(XMLoadFloat4(&renderedAt), XMLoadFloat4(&origin)));
    auto direction = XMVectorMultiply(XMVectorNegate(axes.r[2]), distance);
    StoreXyz(local.up, XMLoadFloat4(&renderedUp));
    local.view = local.baseView = renderedView;
    if (pairedSky) {
        CameraFields primary{};
        std::memcpy(&primary, pairedSky->data() + cameraFieldsOffset, sizeof(primary));
        const auto leftPos = XMLoadFloat4(&primary.eye);
        // 1ee1f91 adds camera[210] * 100000 to Y independently per slot.
        // Use one atmospheric height per paired pass, even when the authored
        // altitude differs. Do not join unrelated horizontal origins.
        if (IsUsableView(primary) && std::fabs(primary.eye.x - XMVectorGetX(skyPos)) < .125f &&
            std::fabs(primary.eye.z - XMVectorGetZ(skyPos)) < .125f) {
            skyPos = leftPos;
            // Only parallel eyes with the same symmetric render lens share
            // a sample centre. Canted displays keep their individual axes.
            bool parallel = true;
            for (unsigned i = 0; i < 3; ++i) {
                for (unsigned j = 0; j < 3; ++j) {
                    parallel &= std::fabs(primary.view.m[i][j] - local.view.m[i][j]) < 1.e-6f;
                }
            }
            if (parallel) {
                // Even a sub-ulp rotation difference becomes a visible
                // translation in the high-altitude reprojection matrix.
                local.view = local.baseView = primary.view;
                local.up = primary.up;
                direction = XMVectorSubtract(XMLoadFloat4(&primary.at), leftPos);
                if (MatchesKatanaProjectionIgnoringJitter(camera.subspan(0xc0, 64),
                        std::span{*pairedSky}.subspan(0xc0, 64), .002f) &&
                    std::fabs(primary.projection._31) <= .002f && std::fabs(primary.projection._32) <= .002f) {
                    local.projection._31 = primary.projection._31;
                    local.projection._32 = primary.projection._32;
                }
            }
        }
    }
    StoreXyz(local.eye, skyPos);
    StoreXyz(local.at, XMVectorAdd(skyPos, direction));
    const auto recenter = [&](XMFLOAT4X4& m) {
        auto matrix = XMLoadFloat4x4(&m);
        matrix.r[3] = XMVectorSetW(XMVectorNegate(XMVector3TransformNormal(skyPos, matrix)), 1.0f);
        XMStoreFloat4x4(&m, matrix);
        return matrix;
    };
    recenter(local.baseView);
    const auto view = recenter(local.view);
    XMStoreFloat4x4(&local.viewProjection, view * XMLoadFloat4x4(&local.projection));
    if (!IsFinite(local.baseView) || !IsUsableView(local)) {
        return false;
    }
    std::memcpy(camera.data() + cameraFieldsOffset, &local, offsetof(CameraFields, nearPlane));
    return true;
}

bool KatanaSkyRays::Align(unsigned eye, std::span<const std::byte> camera,
                          std::span<std::byte, 64> corners) noexcept {
    if (eye > 1 || camera.size() < KatanaCameraBasis{}.size()) return false;
    CameraFields fields{};
    std::memcpy(&fields, camera.data() + cameraFieldsOffset, sizeof(fields));
    if (!IsUsableView(fields) || !IsReverseDepthPerspective(fields)) return false;

    const auto view = XMLoadFloat4x4(&fields.view);
    const auto axes = XMMatrixTranspose(view);
    const auto& p = fields.projection;
    std::array<XMFLOAT4, 4> native{};
    std::memcpy(native.data(), corners.data(), sizeof(native));
    float scale = 0.0f, error = 0.0f;
    std::array<XMFLOAT3, 4> corrected{};
    for (unsigned i = 0; i < native.size(); ++i) {
        const float x = (i & 2) ? 1.0f : -1.0f;
        const float y = (i & 1) ? -1.0f : 1.0f;
        const auto local = XMVector3TransformNormal(XMLoadFloat4(&native[i]), view);
        const float d = -XMVectorGetZ(local);
        if (!std::isfinite(d) || std::fabs(d) < 1.e-6f) return false;
        const float nx = (XMVectorGetX(local) / d * p._11 - p._31) / -p._34;
        const float ny = (XMVectorGetY(local) / d * p._22 - p._32) / -p._34;
        // Refuse a different payload/order. Do not partially rewrite corners.
        if (!std::isfinite(nx) || !std::isfinite(ny) || nx * x < .5f || ny * y < .5f ||
            std::fabs(nx) > 1.5f || std::fabs(ny) > 1.5f ||
            (i && std::fabs(d / (scale / i) - 1.0f) > .05f)) return false;
        error = std::max({error, std::fabs(nx - x), std::fabs(ny - y)});
        scale += d;
        // Solve in view space. No inversion of a translated world VP and
        // no subtraction of two positions near the atmosphere's origin.
        const auto ray = XMVectorSet((p._31 - p._34 * x) / p._11,
                                     (p._32 - p._34 * y) / p._22, -1.0f, 0.0f);
        XMStoreFloat3(&corrected[i], XMVector3TransformNormal(ray, axes));
    }
    scale *= .25f;
    if (!std::isfinite(scale) || std::fabs(scale) < 1.e-6f) return false;
    if (eye == 1 && primaryScale && std::fabs(scale / *primaryScale - 1.0f) <= .001f) {
        scale = *primaryScale;
    }
    for (auto& v : corrected) {
        XMStoreFloat3(&v, XMVectorScale(XMLoadFloat3(&v), scale));
        if (!std::isfinite(v.x) || !std::isfinite(v.y) || !std::isfinite(v.z)) return false;
    }
    for (unsigned i = 0; i < corrected.size(); ++i) {
        std::memcpy(corners.data() + i * sizeof(XMFLOAT4), &corrected[i], sizeof(XMFLOAT3));
    }
    if (eye == 0) primaryScale = scale;
    inputError[eye] = error;
    eyes |= 1u << eye;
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

bool ApplyKatanaAsymmetricFarNormalizedLens(std::span<std::byte> targetProjection,
                                            std::span<const std::byte> sourceProjection) noexcept {
    if (targetProjection.size() < sizeof(XMFLOAT4X4) || sourceProjection.size() < sizeof(XMFLOAT4X4)) {
        return false;
    }
    XMFLOAT4X4 dst{};
    XMFLOAT4X4 src{};
    std::memcpy(&dst, targetProjection.data(), sizeof(dst));
    std::memcpy(&src, sourceProjection.data(), sizeof(src));
    if (!IsFinite(dst) || !IsFinite(src) || src._34 != -1.0f ||
        src._11 <= 0.0f || src._22 <= 0.0f || (src._31 == 0.0f && src._32 == 0.0f)) {
        return false;
    }
    const float invFar = -dst._34;
    if (!std::isfinite(invFar) || invFar <= 0.0f || invFar > 1.0f) {
        return false;
    }
    const float m11 = src._11 * invFar;
    const float m22 = src._22 * invFar;
    const float m31 = src._31 * invFar;
    const float m32 = src._32 * invFar;
    if (!std::isfinite(m11) || !std::isfinite(m22) || !std::isfinite(m31) || !std::isfinite(m32)) {
        return false;
    }
    dst._11 = m11;
    dst._22 = m22;
    dst._31 = m31;
    dst._32 = m32;
    std::memcpy(targetProjection.data(), &dst, sizeof(dst));
    return true;
}

bool ApplyKatanaAsymmetricInvViewShear(std::span<const float, 4> row0,
                                       std::span<const float, 4> row1,
                                       std::span<float, 4> row2,
                                       std::span<const std::byte> sourceProjection) noexcept {
    if (sourceProjection.size() < sizeof(XMFLOAT4X4)) {
        return false;
    }
    XMFLOAT4X4 p{};
    std::memcpy(&p, sourceProjection.data(), sizeof(p));
    if (!IsFinite(p) || p._11 <= 0.0f || p._22 <= 0.0f || p._34 != -1.0f ||
        (std::fabs(p._31) <= 1.0e-5f && std::fabs(p._32) <= 1.0e-5f)) {
        return false;
    }
    for (std::size_t i = 0; i < 4; ++i) {
        if (!std::isfinite(row0[i]) || !std::isfinite(row1[i]) || !std::isfinite(row2[i])) {
            return false;
        }
    }
    const float sx = -p._31 / p._11;
    const float sy = -p._32 / p._22;
    if (!std::isfinite(sx) || !std::isfinite(sy)) {
        return false;
    }
    std::array<float, 4> sheared{};
    for (std::size_t i = 0; i < 3; ++i) {
        sheared[i] = row2[i] + sx * row0[i] + sy * row1[i];
        if (!std::isfinite(sheared[i])) {
            return false;
        }
    }
    sheared[3] = row2[3];
    for (std::size_t i = 0; i < 4; ++i) {
        row2[i] = sheared[i];
    }
    return true;
}

bool ApplyKatanaAsymmetricInvViewShearMatrix(std::span<std::byte> invViewMatrix,
                                             std::span<const std::byte> sourceProjection) noexcept {
    if (invViewMatrix.size() < sizeof(XMFLOAT4X4)) {
        return false;
    }
    std::array<float, 16> m{};
    std::memcpy(m.data(), invViewMatrix.data(), sizeof(m));
    if (!ApplyKatanaAsymmetricInvViewShear(std::span<const float, 4>{m.data() + 0, 4},
                                           std::span<const float, 4>{m.data() + 4, 4},
                                           std::span<float, 4>{m.data() + 8, 4},
                                           sourceProjection)) {
        return false;
    }
    std::memcpy(invViewMatrix.data() + 8 * sizeof(float), m.data() + 8, 4 * sizeof(float));
    return true;
}

bool ComputeKatanaAsymmetricSsaoRadiusScale(float rayX, float rayY, float rayZ,
                                            float& outScale) noexcept {
    if (!std::isfinite(rayX) || !std::isfinite(rayY) || !std::isfinite(rayZ) ||
        rayX <= 1.0e-4f || rayY >= -1.0e-4f) {
        return false;
    }
    const float symScale = -0.5f * rayX;
    if (!std::isfinite(symScale) || std::fabs(rayZ - symScale) <= 1.0e-5f) {
        return false;
    }
    outScale = symScale;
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

bool ComputeKatanaAsymmetricWidenTanY(std::span<const std::byte> projection,
                                      float aspect, float currentTanY,
                                      float& outTanY) noexcept {
    if (!std::isfinite(aspect) || aspect <= 1.0e-4f || !std::isfinite(currentTanY) || currentTanY <= 0.0f) {
        return false;
    }
    float maxTanX = 0.0f;
    float maxTanY = 0.0f;
    if (!ComputeKatanaAsymmetricMaxTan(projection, maxTanX, maxTanY)) {
        return false;
    }
    const float needed = std::fmax(maxTanY, maxTanX / aspect);
    if (!std::isfinite(needed) || needed <= currentTanY + 1.0e-6f) {
        return false;
    }
    outTanY = needed;
    return true;
}

bool ComputeKatanaAsymmetricRadialBlurCenterNdc(std::span<const std::byte> projection,
                                                float inNdcX, float inNdcY,
                                                float& outNdcX, float& outNdcY) noexcept {
    if (projection.size() < sizeof(XMFLOAT4X4) ||
        !std::isfinite(inNdcX) || !std::isfinite(inNdcY)) {
        return false;
    }
    XMFLOAT4X4 p{};
    std::memcpy(&p, projection.data(), sizeof(p));
    if (!IsFinite(p) || p._11 <= 0.0f || p._22 <= 0.0f || p._34 != -1.0f ||
        (std::fabs(p._31) <= 1.0e-5f && std::fabs(p._32) <= 1.0e-5f)) {
        return false;
    }
    const float shiftedX = inNdcX - p._31;
    const float shiftedY = inNdcY - p._32;
    if (!std::isfinite(shiftedX) || !std::isfinite(shiftedY)) {
        return false;
    }
    outNdcX = shiftedX;
    outNdcY = shiftedY;
    return true;
}

bool ShiftKatanaAsymmetricComposite2RadialBlurCenter(std::span<const std::byte> projection,
                                                     float uScale, float vScale,
                                                     float& inOutCenterX,
                                                     float& inOutCenterY) noexcept {
    if (projection.size() < sizeof(XMFLOAT4X4) ||
        !std::isfinite(uScale) || uScale <= 0.0f || uScale > 4.0f ||
        !std::isfinite(vScale) || vScale <= 0.0f || vScale > 4.0f ||
        !std::isfinite(inOutCenterX) || !std::isfinite(inOutCenterY)) {
        return false;
    }
    XMFLOAT4X4 p{};
    std::memcpy(&p, projection.data(), sizeof(p));
    if (!IsFinite(p) || p._11 <= 0.0f || p._22 <= 0.0f || p._34 != -1.0f ||
        (std::fabs(p._31) <= 1.0e-5f && std::fabs(p._32) <= 1.0e-5f)) {
        return false;
    }
    const float shiftedX = inOutCenterX - p._31 * uScale;
    const float shiftedY = inOutCenterY + p._32 * vScale;
    if (!std::isfinite(shiftedX) || !std::isfinite(shiftedY)) {
        return false;
    }
    inOutCenterX = shiftedX;
    inOutCenterY = shiftedY;
    return true;
}

bool NeutralizeKatanaStereoLimbDarkenningWeight(std::span<const std::byte> projection,
                                                float& inOutWeight) noexcept {
    if (projection.size() < sizeof(XMFLOAT4X4) || !std::isfinite(inOutWeight) || inOutWeight <= 0.0f) {
        return false;
    }
    XMFLOAT4X4 p{};
    std::memcpy(&p, projection.data(), sizeof(p));
    if (!IsFinite(p) || p._11 <= 0.0f || p._22 <= 0.0f || p._34 != -1.0f) {
        return false;
    }
    inOutWeight = 0.0f;
    return true;
}

bool ComputeKatanaStereoLensFlareAspect(std::span<const std::byte> projection,
                                        float& outAspect) noexcept {
    if (projection.size() < sizeof(XMFLOAT4X4)) {
        return false;
    }
    XMFLOAT4X4 p{};
    std::memcpy(&p, projection.data(), sizeof(p));
    if (!IsFinite(p) || p._11 <= 0.0f || p._22 <= 0.0f || p._34 != -1.0f) {
        return false;
    }
    const float aspect = p._22 / p._11;
    if (!std::isfinite(aspect) || aspect < 0.25f || aspect > 4.0f) {
        return false;
    }
    outAspect = aspect;
    return true;
}

bool NeutralizeKatanaStereoLensHalo(std::span<const std::byte> projection,
                                    std::span<float, 4> inOutHaloInfo) noexcept {
    if (projection.size() < sizeof(XMFLOAT4X4)) {
        return false;
    }
    XMFLOAT4X4 p{};
    std::memcpy(&p, projection.data(), sizeof(p));
    if (!IsFinite(p) || p._11 <= 0.0f || p._22 <= 0.0f || p._34 != -1.0f) {
        return false;
    }
    bool anyNonZero = false;
    for (float v : inOutHaloInfo) {
        if (!std::isfinite(v) || v != 0.0f) {
            anyNonZero = true;
            break;
        }
    }
    if (!anyNonZero) {
        return false;
    }
    for (float& v : inOutHaloInfo) {
        v = 0.0f;
    }
    return true;
}

bool RemapKatanaAsymmetricComposite2VerticalLimbDarkenning(
    std::span<const std::byte> projection,
    float vOffset, float vScale,
    float topWeight, float& inOutTopStart, float& inOutTopInvSpan,
    float botWeight, float& inOutBotStart, float& inOutBotInvSpan) noexcept {
    if (projection.size() < sizeof(XMFLOAT4X4) ||
        !std::isfinite(vOffset) || !std::isfinite(vScale) || vScale <= 0.0f || vScale > 4.0f) {
        return false;
    }
    XMFLOAT4X4 p{};
    std::memcpy(&p, projection.data(), sizeof(p));
    if (!IsFinite(p) || p._11 <= 0.0f || p._22 <= 0.0f || p._34 != -1.0f ||
        std::fabs(p._32) <= 1.0e-5f) {
        return false;
    }
    const float absP32 = std::fabs(p._32);
    const float k = 1.0f + absP32;
    const float negP32 = std::fmax(0.0f, -p._32);
    bool applied = false;
    if (std::isfinite(topWeight) && topWeight > 0.0f &&
        std::isfinite(inOutTopStart) && std::isfinite(inOutTopInvSpan)) {
        const float newStart = inOutTopStart * k - absP32 * (1.0f - vOffset) + vScale * negP32;
        const float newInvSpan = inOutTopInvSpan / k;
        if (std::isfinite(newStart) && std::isfinite(newInvSpan)) {
            inOutTopStart = newStart;
            inOutTopInvSpan = newInvSpan;
            applied = true;
        }
    }
    if (std::isfinite(botWeight) && botWeight > 0.0f &&
        std::isfinite(inOutBotStart) && std::isfinite(inOutBotInvSpan)) {
        const float newStart = inOutBotStart * k - absP32 * vOffset - vScale * negP32;
        const float newInvSpan = inOutBotInvSpan / k;
        if (std::isfinite(newStart) && std::isfinite(newInvSpan)) {
            inOutBotStart = newStart;
            inOutBotInvSpan = newInvSpan;
            applied = true;
        }
    }
    return applied;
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

}  // namespace dwvr
