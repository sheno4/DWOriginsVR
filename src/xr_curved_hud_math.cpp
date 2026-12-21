#include "xr_curved_hud.hpp"

#include "xr_blit.hpp"

#include <algorithm>
#include <cmath>
#include <numbers>

namespace dwvr {
namespace {

bool FiniteVec3(const XrVector3f& v) noexcept {
    return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z);
}

bool NormalizeQuat(const XrQuaternionf& q, float& nx, float& ny, float& nz, float& nw) noexcept {
    if (!std::isfinite(q.x) || !std::isfinite(q.y) || !std::isfinite(q.z) || !std::isfinite(q.w)) {
        return false;
    }
    const float normSq = q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w;
    if (!std::isfinite(normSq) || normSq <= 1.0e-6f) {
        return false;
    }
    const float invNorm = 1.0f / std::sqrt(normSq);
    nx = q.x * invNorm;
    ny = q.y * invNorm;
    nz = q.z * invNorm;
    nw = q.w * invNorm;
    return true;
}

float SrgbToLinearChannel(float c) noexcept {
    const float clamped = std::clamp(c, 0.0f, 1.0f);
    if (clamped < 0.04045f) {
        return clamped / 12.92f;
    }
    return std::pow((clamped + 0.055f) / 1.055f, 2.4f);
}

}  // namespace

FullscreenHudFade DetectFullscreenHudFadeFromProbes(
    const std::array<std::array<float, 3>, 13>& blackProbes,
    const std::array<std::array<float, 3>, 13>& grayProbes) noexcept {
    constexpr float kInvGrayBg = 255.0f / 128.0f;
    std::array<float, 13> ts{};
    float maxT = 0.0f;
    for (std::size_t i = 0; i < 13; ++i) {
        const float tr = std::clamp((grayProbes[i][0] - blackProbes[i][0]) * kInvGrayBg, 0.0f, 1.0f);
        const float tg = std::clamp((grayProbes[i][1] - blackProbes[i][1]) * kInvGrayBg, 0.0f, 1.0f);
        const float tb = std::clamp((grayProbes[i][2] - blackProbes[i][2]) * kInvGrayBg, 0.0f, 1.0f);
        ts[i] = std::max({tr, tg, tb});
        maxT = std::max(maxT, ts[i]);
    }
    const float fadeAlpha = std::clamp(1.0f - maxT, 0.0f, 1.0f);
    if (fadeAlpha < 0.015f) {
        return {};
    }
    constexpr std::array<std::size_t, 6> kAnchors{0u, 1u, 2u, 3u, 5u, 8u};
    std::size_t bestCount = 0;
    std::array<float, 3> bestSum{};
    for (const std::size_t idx : kAnchors) {
        if (ts[idx] < maxT - 0.03f) {
            continue;
        }
        const auto& refColor = blackProbes[idx];
        std::size_t count = 0;
        std::array<float, 3> sum{};
        for (std::size_t j = 0; j < 13; ++j) {
            if (ts[j] >= maxT - 0.03f) {
                const float dr = std::fabs(blackProbes[j][0] - refColor[0]);
                const float dg = std::fabs(blackProbes[j][1] - refColor[1]);
                const float db = std::fabs(blackProbes[j][2] - refColor[2]);
                if (std::max({dr, dg, db}) <= 0.05f) {
                    ++count;
                    sum[0] += blackProbes[j][0];
                    sum[1] += blackProbes[j][1];
                    sum[2] += blackProbes[j][2];
                }
            }
        }
        if (count > bestCount) {
            bestCount = count;
            bestSum = sum;
        }
    }
    if (bestCount < 6u) {
        return {};
    }
    const float inv = 1.0f / static_cast<float>(bestCount);
    return {{bestSum[0] * inv, bestSum[1] * inv, bestSum[2] * inv}, fadeAlpha};
}

std::array<float, 4> EvaluateFullscreenHudFadePass(const FullscreenHudFade& fade,
                                                   bool convertSrgbToLinear) noexcept {
    if (fade.alpha < 0.015f) {
        return {0.0f, 0.0f, 0.0f, 0.0f};
    }
    if (!convertSrgbToLinear) {
        return {fade.premulSrgb[0], fade.premulSrgb[1], fade.premulSrgb[2], fade.alpha};
    }
    const float denom = std::max(fade.alpha, 1.0e-4f);
    std::array<float, 4> out{0.0f, 0.0f, 0.0f, fade.alpha};
    for (std::size_t i = 0; i < 3; ++i) {
        const float base = std::clamp(fade.premulSrgb[i] / denom, 0.0f, 1.0f);
        out[i] = SrgbToLinearChannel(base) * fade.alpha;
    }
    return out;
}

std::array<float, 4> RecoverDualBackgroundHudSampleWithFade(const std::array<float, 3>& blackSrgb,
                                                            const std::array<float, 3>& graySrgb,
                                                            const FullscreenHudFade& fade,
                                                            bool convertSrgbToLinear) noexcept {
    constexpr float kInvGrayBg = 255.0f / 128.0f;
    std::array<float, 3> t{};
    for (std::size_t i = 0; i < 3; ++i) {
        t[i] = std::clamp((graySrgb[i] - blackSrgb[i]) * kInvGrayBg, 0.0f, 1.0f);
    }
    const float maxTrans = std::max({t[0], t[1], t[2]});
    float cov = 0.0f;
    std::array<float, 3> hudPremul{};
    if (fade.alpha < 0.015f) {
        cov = std::clamp(1.0f - maxTrans, 0.0f, 1.0f);
        hudPremul = blackSrgb;
    } else if (1.0f - fade.alpha > 0.004f) {
        const float tHud = std::clamp(maxTrans / (1.0f - fade.alpha), 0.0f, 1.0f);
        cov = std::clamp(1.0f - tHud, 0.0f, 1.0f);
        for (std::size_t i = 0; i < 3; ++i) {
            hudPremul[i] = std::max(blackSrgb[i] - fade.premulSrgb[i] * tHud, 0.0f);
        }
    } else {
        const float dr = std::fabs(blackSrgb[0] - fade.premulSrgb[0]);
        const float dg = std::fabs(blackSrgb[1] - fade.premulSrgb[1]);
        const float db = std::fabs(blackSrgb[2] - fade.premulSrgb[2]);
        if (std::max({dr, dg, db}) < 0.004f) {
            return {0.0f, 0.0f, 0.0f, 0.0f};
        }
        cov = 1.0f;
        hudPremul = blackSrgb;
    }
    const float maxPremul = std::max({hudPremul[0], hudPremul[1], hudPremul[2]});
    if (cov < 0.002f && maxPremul < 0.002f) {
        return {0.0f, 0.0f, 0.0f, 0.0f};
    }
    if (!convertSrgbToLinear) {
        return {hudPremul[0], hudPremul[1], hudPremul[2], cov};
    }
    std::array<float, 4> out{0.0f, 0.0f, 0.0f, cov};
    for (std::size_t i = 0; i < 3; ++i) {
        const float base = cov > 1.0e-4f ? std::clamp(hudPremul[i] / cov, 0.0f, 1.0f) : 0.0f;
        const float add = std::max(hudPremul[i] - base * cov, 0.0f);
        out[i] = SrgbToLinearChannel(base) * cov + SrgbToLinearChannel(add);
    }
    return out;
}

std::array<float, 4> RecoverDualBackgroundHudSample(const std::array<float, 3>& blackSrgb,
                                                    const std::array<float, 3>& graySrgb,
                                                    bool convertSrgbToLinear) noexcept {
    return RecoverDualBackgroundHudSampleWithFade(blackSrgb, graySrgb, {}, convertSrgbToLinear);
}

bool BuildCurvedHudConstants(const XrPosef& anchor, const std::array<XrView, 2>& views,
                             std::uint32_t eyeIndex, const CurvedHudParams& params,
                             bool sourceIsSrgb, bool targetIsSrgb,
                             CurvedHudConstants& out,
                             float nearZ, float farZ) noexcept {
    if (eyeIndex >= views.size() || !std::isfinite(params.distanceMeters) || params.distanceMeters <= 0.1f ||
        !std::isfinite(params.arcWidthMeters) || params.arcWidthMeters <= 0.1f ||
        !std::isfinite(params.heightMeters) || params.heightMeters <= 0.1f ||
        !std::isfinite(params.cylinderRadiusMeters) || params.cylinderRadiusMeters <= 0.2f) {
        return false;
    }
    const float halfArcAngle = 0.5f * params.arcWidthMeters / params.cylinderRadiusMeters;
    constexpr float kRightAngle = std::numbers::pi_v<float> * 0.5f;
    if (!std::isfinite(halfArcAngle) || halfArcAngle <= 0.0f || halfArcAngle >= kRightAngle) {
        return false;
    }
    if (!FiniteVec3(views[0].pose.position) || !FiniteVec3(views[1].pose.position)) {
        return false;
    }

    // Extract horizontal forward (yaw-only) from anchor orientation, ignoring pitch/roll
    // (including straight-up/down fallback via LevelXrAnchorPose).
    const XrPosef leveledAnchor = LevelXrAnchorPose(anchor);
    const float qy = leveledAnchor.orientation.y;
    const float qw = leveledAnchor.orientation.w;
    const float fx = -2.0f * qw * qy;
    const float fz = -(1.0f - 2.0f * qy * qy);
    // Right-handed horizontal basis: forward=(fx,0,fz), up=(0,1,0), right=forward x up=(-fz,0,fx).
    const float rx = -fz;
    const float rz = fx;

    const auto& eye = views[eyeIndex];
    float eqx{}, eqy{}, eqz{}, eqw{};
    if (!NormalizeQuat(eye.pose.orientation, eqx, eqy, eqz, eqw)) {
        return false;
    }
    const auto validAngle = [](float value) noexcept {
        return std::isfinite(value) && std::fabs(value) < kRightAngle;
    };
    if (!validAngle(eye.fov.angleLeft) || !validAngle(eye.fov.angleRight) ||
        !validAngle(eye.fov.angleDown) || !validAngle(eye.fov.angleUp)) {
        return false;
    }
    const float tanL = std::tan(eye.fov.angleLeft);
    const float tanR = std::tan(eye.fov.angleRight);
    const float tanB = std::tan(eye.fov.angleDown);
    const float tanT = std::tan(eye.fov.angleUp);
    if (!std::isfinite(tanL) || !std::isfinite(tanR) || !std::isfinite(tanB) || !std::isfinite(tanT) ||
        tanR <= tanL || tanT <= tanB) {
        return false;
    }

    // Eye orientation basis columns in localSpace (OpenXR eye looks down -Z).
    const std::array<float, 3> ex{
        1.0f - 2.0f * (eqy * eqy + eqz * eqz),
        2.0f * (eqx * eqy + eqw * eqz),
        2.0f * (eqx * eqz - eqw * eqy),
    };
    const std::array<float, 3> ey{
        2.0f * (eqx * eqy - eqw * eqz),
        1.0f - 2.0f * (eqx * eqx + eqz * eqz),
        2.0f * (eqy * eqz + eqw * eqx),
    };
    const std::array<float, 3> ez{
        2.0f * (eqx * eqz + eqw * eqy),
        2.0f * (eqy * eqz - eqw * eqx),
        1.0f - 2.0f * (eqx * eqx + eqy * eqy),
    };
    const auto& ep = eye.pose.position;
    const float tx = -(ex[0] * ep.x + ex[1] * ep.y + ex[2] * ep.z);
    const float ty = -(ey[0] * ep.x + ey[1] * ep.y + ey[2] * ep.z);
    const float tz = -(ez[0] * ep.x + ez[1] * ep.y + ez[2] * ep.z);

    const float effectiveNearZ = (std::isfinite(nearZ) && nearZ > 0.005f) ? nearZ : 0.05f;
    const float effectiveFarZ =
        (std::isfinite(farZ) && farZ > effectiveNearZ + 0.5f) ? farZ : std::max(100.0f, effectiveNearZ + 10.0f);
    const float invRL = 1.0f / (tanR - tanL);
    const float invTB = 1.0f / (tanT - tanB);
    const float sx = 2.0f * invRL;
    const float ax = (tanR + tanL) * invRL;
    const float sy = 2.0f * invTB;
    const float ay = (tanT + tanB) * invTB;
    const float sz = -effectiveFarZ / (effectiveFarZ - effectiveNearZ);
    const float az = -(effectiveFarZ * effectiveNearZ) / (effectiveFarZ - effectiveNearZ);

    out.vpRow0 = {sx * ex[0] + ax * ez[0], sx * ex[1] + ax * ez[1], sx * ex[2] + ax * ez[2], sx * tx + ax * tz};
    out.vpRow1 = {sy * ey[0] + ay * ez[0], sy * ey[1] + ay * ez[1], sy * ey[2] + ay * ez[2], sy * ty + ay * tz};
    out.vpRow2 = {sz * ez[0], sz * ez[1], sz * ez[2], sz * tz + az};
    out.vpRow3 = {-ez[0], -ez[1], -ez[2], -tz};

    const float midX = 0.5f * (views[0].pose.position.x + views[1].pose.position.x);
    const float midY = 0.5f * (views[0].pose.position.y + views[1].pose.position.y);
    const float midZ = 0.5f * (views[0].pose.position.z + views[1].pose.position.z);
    out.originAndDistance = {midX, midY, midZ, params.distanceMeters};
    out.rightAndRadius = {rx, 0.0f, rz, params.cylinderRadiusMeters};
    out.upAndHeight = {0.0f, 1.0f, 0.0f, params.heightMeters};
    out.forwardAndHalfArcAngle = {fx, 0.0f, fz, halfArcAngle};
    out.colorFlags = {sourceIsSrgb ? 1.0f : 0.0f, targetIsSrgb ? 1.0f : 0.0f, 0.0f, 0.0f};
    return true;
}

bool EvaluateCurvedHudPoint(const CurvedHudConstants& constants, float u, float v,
                            std::array<float, 3>& outWorldPos,
                            std::array<float, 3>& outNdc) noexcept {
    const float phi = (u * 2.0f - 1.0f) * constants.forwardAndHalfArcAngle[3];
    const float radius = constants.rightAndRadius[3];
    const float forwardDist = constants.originAndDistance[3] - radius * (1.0f - std::cos(phi));
    const float rightOffset = radius * std::sin(phi);
    const float upOffset = (0.5f - v) * constants.upAndHeight[3];

    for (std::size_t i = 0; i < 3; ++i) {
        outWorldPos[i] = constants.originAndDistance[i] +
                         constants.rightAndRadius[i] * rightOffset +
                         constants.upAndHeight[i] * upOffset +
                         constants.forwardAndHalfArcAngle[i] * forwardDist;
    }

    const auto dot4 = [&](const std::array<float, 4>& row) noexcept {
        return row[0] * outWorldPos[0] + row[1] * outWorldPos[1] + row[2] * outWorldPos[2] + row[3];
    };
    const float clipW = dot4(constants.vpRow3);
    if (!std::isfinite(clipW) || clipW <= 1.0e-5f) {
        return false;
    }
    outNdc = {dot4(constants.vpRow0) / clipW, dot4(constants.vpRow1) / clipW, dot4(constants.vpRow2) / clipW};
    return std::isfinite(outNdc[0]) && std::isfinite(outNdc[1]) && std::isfinite(outNdc[2]);
}

bool BuildNativeCylinderHudGeometry(const XrPosef& anchor, const std::array<XrView, 2>& views,
                                    const CurvedHudParams& params,
                                    NativeCylinderHudGeometry& out) noexcept {
    if (!std::isfinite(params.distanceMeters) || params.distanceMeters <= 0.1f ||
        !std::isfinite(params.arcWidthMeters) || params.arcWidthMeters <= 0.1f ||
        !std::isfinite(params.heightMeters) || params.heightMeters <= 0.1f ||
        !std::isfinite(params.cylinderRadiusMeters) || params.cylinderRadiusMeters <= 0.2f) {
        return false;
    }
    const float centralAngle = params.arcWidthMeters / params.cylinderRadiusMeters;
    constexpr float kPi = std::numbers::pi_v<float>;
    if (!std::isfinite(centralAngle) || centralAngle <= 0.0f || centralAngle >= kPi) {
        return false;
    }
    const float aspectRatio = params.arcWidthMeters / params.heightMeters;
    if (!std::isfinite(aspectRatio) || aspectRatio <= 0.0f) {
        return false;
    }
    if (!FiniteVec3(views[0].pose.position) || !FiniteVec3(views[1].pose.position)) {
        return false;
    }

    const XrPosef leveledAnchor = LevelXrAnchorPose(anchor);
    const float qy = leveledAnchor.orientation.y;
    const float qw = leveledAnchor.orientation.w;
    const float fx = -2.0f * qw * qy;
    const float fz = -(1.0f - 2.0f * qy * qy);

    const float midX = 0.5f * (views[0].pose.position.x + views[1].pose.position.x);
    const float midY = 0.5f * (views[0].pose.position.y + views[1].pose.position.y);
    const float midZ = 0.5f * (views[0].pose.position.z + views[1].pose.position.z);
    // In XR_KHR_composition_layer_cylinder, the image center (u=0.5) lies at
    // local (0, 0, -radius) = pose.position + forward * radius. Offset the axis
    // along forward by (distance - radius) so the front center sits at distance.
    const float axisOffset = params.distanceMeters - params.cylinderRadiusMeters;
    out.pose.orientation = leveledAnchor.orientation;
    out.pose.position = {
        midX + fx * axisOffset,
        midY,
        midZ + fz * axisOffset,
    };
    out.radius = params.cylinderRadiusMeters;
    out.centralAngle = centralAngle;
    out.aspectRatio = aspectRatio;
    return std::isfinite(out.pose.position.x) && std::isfinite(out.pose.position.y) &&
           std::isfinite(out.pose.position.z);
}

XrExtent2Di ComputeHudCylinderSwapchainExtent(std::uint32_t hudWidth, std::uint32_t hudHeight,
                                              std::uint32_t maxWidth, std::uint32_t maxHeight) noexcept {
    if (hudWidth == 0 || hudHeight == 0 || maxWidth == 0 || maxHeight == 0) {
        return {};
    }
    std::uint32_t outW = hudWidth;
    std::uint32_t outH = hudHeight;
    if (outW > maxWidth || outH > maxHeight) {
        const double scaleW = static_cast<double>(maxWidth) / static_cast<double>(outW);
        const double scaleH = static_cast<double>(maxHeight) / static_cast<double>(outH);
        const double scale = std::min(scaleW, scaleH);
        outW = std::max(2u, static_cast<std::uint32_t>(std::lround(static_cast<double>(outW) * scale)));
        outH = std::max(2u, static_cast<std::uint32_t>(std::lround(static_cast<double>(outH) * scale)));
        // Keep even dimensions for clean hardware filtering/compression.
        if (outW > 2u && (outW & 1u) != 0u) outW -= 1u;
        if (outH > 2u && (outH & 1u) != 0u) outH -= 1u;
    }
    return {static_cast<std::int32_t>(outW), static_cast<std::int32_t>(outH)};
}

}  // namespace dwvr
