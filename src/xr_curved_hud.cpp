#include "xr_curved_hud.hpp"

#include "log.hpp"

#include <d3dcompiler.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <limits>
#include <numbers>

namespace dwvr {
namespace {

using Microsoft::WRL::ComPtr;

constexpr UINT kCylinderColumns = 64u;
constexpr UINT kCylinderVertexCount = (kCylinderColumns + 1u) * 2u;
constexpr UINT kSrvsPerCommandSlot = 2u;

constexpr char kCurvedHudShader[] = R"hlsl(
Texture2D<float4> hudBlackImage : register(t0);
Texture2D<float4> hudGrayImage : register(t1);
SamplerState linearClamp : register(s0);

cbuffer CurvedHudCB : register(b0) {
    float4 vpRow0;
    float4 vpRow1;
    float4 vpRow2;
    float4 vpRow3;
    float4 originAndDistance;
    float4 rightAndRadius;
    float4 upAndHeight;
    float4 forwardAndHalfArcAngle;
    float4 colorFlags;
};

struct VertexOutput {
    float4 position : SV_Position;
    float2 uv : TEXCOORD0;
};

float3 SrgbToLinearExact(float3 c) {
    float3 lo = c / 12.92f;
    float3 hi = pow(max((c + 0.055f) / 1.055f, 0.0f), 2.4f);
    return lerp(lo, hi, step(0.04045f, c));
}

VertexOutput vertexMain(uint vid : SV_VertexID) {
    uint col = vid >> 1;
    uint row = vid & 1;
    float u = (float)col / 64.0f;
    float v = (float)row;
    float phi = (u * 2.0f - 1.0f) * forwardAndHalfArcAngle.w;
    float radius = rightAndRadius.w;
    float forwardDist = originAndDistance.w - radius * (1.0f - cos(phi));
    float3 worldPos = originAndDistance.xyz
                    + rightAndRadius.xyz * (radius * sin(phi))
                    + upAndHeight.xyz * ((0.5f - v) * upAndHeight.w)
                    + forwardAndHalfArcAngle.xyz * forwardDist;
    float4 p = float4(worldPos, 1.0f);
    VertexOutput result;
    result.position = float4(dot(vpRow0, p), dot(vpRow1, p), dot(vpRow2, p), dot(vpRow3, p));
    result.uv = float2(u, v);
    return result;
}

float4 pixelMain(VertexOutput input) : SV_Target {
    // Exact dual-background difference matting:
    //   Pass 0 was cleared to 0xFF000000 (RGB=0, A=1) -> P0 = premul + add
    //   Pass 1 was cleared to 0xFF808080 (RGB=128/255, A=1) -> P1 = premul + add + T * (128/255)
    // Because Katana renders both passes with 100% stock PSOs and stock RT0.A,
    // all DEST_ALPHA/INV_DEST_ALPHA masks, portraits, dialogue boxes, gauges,
    // minimaps, and frosted-blur panels are recovered without artifacts.
    float3 p0 = hudBlackImage.SampleLevel(linearClamp, input.uv, 0).rgb;
    float3 p1 = hudGrayImage.SampleLevel(linearClamp, input.uv, 0).rgb;
    float3 transmittance = saturate((p1 - p0) * (255.0f / 128.0f));
    float maxTrans = max(transmittance.r, max(transmittance.g, transmittance.b));
    float cov = saturate(1.0f - maxTrans);
    float maxP0 = max(p0.r, max(p0.g, p0.b));
    if (cov < 0.002f && maxP0 < 0.002f) {
        return float4(0.0f, 0.0f, 0.0f, 0.0f);
    }
    if (colorFlags.x > 0.5f && colorFlags.y > 0.5f) {
        // Exact sRGB-encoded premultiplied + additive conversion to linear RTV.
        float3 baseSrgb = cov > 1.0e-4f ? saturate(p0 / cov) : float3(0.0f, 0.0f, 0.0f);
        float3 addSrgb = max(p0 - baseSrgb * cov, 0.0f);
        float3 outLinear = SrgbToLinearExact(baseSrgb) * cov + SrgbToLinearExact(addSrgb);
        return float4(outLinear, cov);
    }
    return float4(p0, cov);
}
)hlsl";

bool CheckHud(HRESULT result, const char* operation) {
    if (SUCCEEDED(result)) {
        return true;
    }
    char message[160]{};
    std::snprintf(message, sizeof(message), "OpenXR curved HUD: %s returned 0x%08lX.", operation,
                  static_cast<unsigned long>(result));
    Log(message);
    return false;
}

bool CompileHudShader(const char* entry, const char* profile, ComPtr<ID3DBlob>& code) {
    ComPtr<ID3DBlob> errors;
    if (CheckHud(D3DCompile(kCurvedHudShader, sizeof(kCurvedHudShader) - 1, "OpenXRCurvedHud.hlsl", nullptr,
                            nullptr, entry, profile, D3DCOMPILE_OPTIMIZATION_LEVEL3, 0,
                            code.GetAddressOf(), errors.GetAddressOf()),
                 "D3DCompile")) {
        return true;
    }
    if (errors) {
        char message[800]{};
        const auto length = errors->GetBufferSize();
        const auto limit = length < sizeof(message) ? length : sizeof(message) - 1;
        std::snprintf(message, sizeof(message), "%.*s", static_cast<int>(limit),
                      static_cast<const char*>(errors->GetBufferPointer()));
        Log(message);
    }
    return false;
}

bool IsSrgbFormat(DXGI_FORMAT format) noexcept {
    return format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB || format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
}

bool ResolveLinearHudSrvFormat(DXGI_FORMAT resourceFormat, DXGI_FORMAT& outSrvFormat,
                               bool& outSourceIsSrgb) noexcept {
    switch (resourceFormat) {
    case DXGI_FORMAT_B8G8R8A8_TYPELESS:
    case DXGI_FORMAT_B8G8R8A8_UNORM:
        outSrvFormat = DXGI_FORMAT_B8G8R8A8_UNORM;
        outSourceIsSrgb = true;
        return true;
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
        outSrvFormat = DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
        outSourceIsSrgb = false;
        return true;
    case DXGI_FORMAT_R8G8B8A8_TYPELESS:
    case DXGI_FORMAT_R8G8B8A8_UNORM:
        outSrvFormat = DXGI_FORMAT_R8G8B8A8_UNORM;
        outSourceIsSrgb = true;
        return true;
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
        outSrvFormat = DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
        outSourceIsSrgb = false;
        return true;
    case DXGI_FORMAT_R10G10B10A2_TYPELESS:
    case DXGI_FORMAT_R10G10B10A2_UNORM:
        outSrvFormat = DXGI_FORMAT_R10G10B10A2_UNORM;
        outSourceIsSrgb = true;
        return true;
    case DXGI_FORMAT_R16G16B16A16_TYPELESS:
    case DXGI_FORMAT_R16G16B16A16_FLOAT:
        outSrvFormat = DXGI_FORMAT_R16G16B16A16_FLOAT;
        outSourceIsSrgb = false;
        return true;
    default:
        return false;
    }
}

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

D3D12_RESOURCE_BARRIER TransitionHud(ID3D12Resource* resource, D3D12_RESOURCE_STATES before,
                                     D3D12_RESOURCE_STATES after) noexcept {
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition = {resource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, before, after};
    return barrier;
}

bool CreateHudPipeline(ID3D12Device* device, UINT nodeMask, DXGI_FORMAT targetFormat,
                       ComPtr<ID3D12RootSignature>& rootSignature, ComPtr<ID3D12PipelineState>& pipeline) {
    D3D12_DESCRIPTOR_RANGE range{};
    range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    range.NumDescriptors = kSrvsPerCommandSlot;

    std::array<D3D12_ROOT_PARAMETER, 2> parameters{};
    parameters[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    parameters[0].DescriptorTable = {1, &range};
    parameters[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;

    parameters[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    parameters[1].Constants = {0, 0, static_cast<UINT>(sizeof(CurvedHudConstants) / sizeof(UINT))};
    parameters[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

    D3D12_STATIC_SAMPLER_DESC sampler{};
    sampler.Filter = D3D12_FILTER_MIN_MAG_LINEAR_MIP_POINT;
    sampler.AddressU = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    sampler.AddressV = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    sampler.MaxAnisotropy = 1;
    sampler.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
    sampler.BorderColor = D3D12_STATIC_BORDER_COLOR_TRANSPARENT_BLACK;
    sampler.MaxLOD = D3D12_FLOAT32_MAX;
    sampler.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;

    D3D12_ROOT_SIGNATURE_DESC signature{};
    signature.NumParameters = static_cast<UINT>(parameters.size());
    signature.pParameters = parameters.data();
    signature.NumStaticSamplers = 1;
    signature.pStaticSamplers = &sampler;

    ComPtr<ID3DBlob> serialized;
    if (!CheckHud(D3D12SerializeRootSignature(&signature, D3D_ROOT_SIGNATURE_VERSION_1,
                                              serialized.GetAddressOf(), nullptr),
                  "D3D12SerializeRootSignature") ||
        !CheckHud(device->CreateRootSignature(nodeMask, serialized->GetBufferPointer(),
                                              serialized->GetBufferSize(),
                                              IID_PPV_ARGS(rootSignature.GetAddressOf())),
                  "CreateRootSignature")) {
        return false;
    }

    ComPtr<ID3DBlob> vertex;
    ComPtr<ID3DBlob> pixel;
    if (!CompileHudShader("vertexMain", "vs_5_0", vertex) || !CompileHudShader("pixelMain", "ps_5_0", pixel)) {
        return false;
    }

    D3D12_GRAPHICS_PIPELINE_STATE_DESC info{};
    info.pRootSignature = rootSignature.Get();
    info.VS = {vertex->GetBufferPointer(), vertex->GetBufferSize()};
    info.PS = {pixel->GetBufferPointer(), pixel->GetBufferSize()};
    info.SampleMask = std::numeric_limits<UINT>::max();
    info.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    info.NumRenderTargets = 1;
    info.RTVFormats[0] = targetFormat;
    info.SampleDesc.Count = 1;
    info.NodeMask = nodeMask;
    info.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    info.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    info.RasterizerState.DepthClipEnable = TRUE;

    const D3D12_RENDER_TARGET_BLEND_DESC blend{
        TRUE, FALSE,
        D3D12_BLEND_ONE, D3D12_BLEND_INV_SRC_ALPHA, D3D12_BLEND_OP_ADD,
        D3D12_BLEND_ZERO, D3D12_BLEND_ONE, D3D12_BLEND_OP_ADD,
        D3D12_LOGIC_OP_NOOP,
        D3D12_COLOR_WRITE_ENABLE_ALL,
    };
    for (auto& renderTarget : info.BlendState.RenderTarget) {
        renderTarget = blend;
    }
    const D3D12_DEPTH_STENCILOP_DESC stencil{
        D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP, D3D12_COMPARISON_FUNC_ALWAYS,
    };
    info.DepthStencilState.DepthEnable = FALSE;
    info.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
    info.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_ALWAYS;
    info.DepthStencilState.FrontFace = stencil;
    info.DepthStencilState.BackFace = stencil;

    return CheckHud(device->CreateGraphicsPipelineState(&info, IID_PPV_ARGS(pipeline.GetAddressOf())),
                    "CreateGraphicsPipelineState");
}

float SrgbToLinearChannel(float c) noexcept {
    const float clamped = std::clamp(c, 0.0f, 1.0f);
    if (clamped < 0.04045f) {
        return clamped / 12.92f;
    }
    return std::pow((clamped + 0.055f) / 1.055f, 2.4f);
}

}  // namespace

std::array<float, 4> RecoverDualBackgroundHudSample(const std::array<float, 3>& blackSrgb,
                                                    const std::array<float, 3>& graySrgb,
                                                    bool convertSrgbToLinear) noexcept {
    constexpr float kInvGrayBg = 255.0f / 128.0f;
    std::array<float, 3> t{};
    for (std::size_t i = 0; i < 3; ++i) {
        t[i] = std::clamp((graySrgb[i] - blackSrgb[i]) * kInvGrayBg, 0.0f, 1.0f);
    }
    const float maxTrans = std::max({t[0], t[1], t[2]});
    const float cov = std::clamp(1.0f - maxTrans, 0.0f, 1.0f);
    const float maxP0 = std::max({blackSrgb[0], blackSrgb[1], blackSrgb[2]});
    if (cov < 0.002f && maxP0 < 0.002f) {
        return {0.0f, 0.0f, 0.0f, 0.0f};
    }
    if (!convertSrgbToLinear) {
        return {blackSrgb[0], blackSrgb[1], blackSrgb[2], cov};
    }
    std::array<float, 4> out{0.0f, 0.0f, 0.0f, cov};
    for (std::size_t i = 0; i < 3; ++i) {
        const float base = cov > 1.0e-4f ? std::clamp(blackSrgb[i] / cov, 0.0f, 1.0f) : 0.0f;
        const float add = std::max(blackSrgb[i] - base * cov, 0.0f);
        out[i] = SrgbToLinearChannel(base) * cov + SrgbToLinearChannel(add);
    }
    return out;
}

bool BuildCurvedHudConstants(const XrPosef& anchor, const std::array<XrView, 2>& views,
                             std::uint32_t eyeIndex, const CurvedHudParams& params,
                             bool sourceIsSrgb, bool targetIsSrgb,
                             CurvedHudConstants& out) noexcept {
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

    // Extract horizontal forward (yaw-only) from anchor orientation, ignoring pitch/roll.
    float fx = 0.0f;
    float fz = -1.0f;
    float anx{}, any{}, anz{}, anw{};
    if (NormalizeQuat(anchor.orientation, anx, any, anz, anw)) {
        const float rx = -2.0f * (anx * anz + anw * any);
        const float rz = -(1.0f - 2.0f * (anx * anx + any * any));
        const float horizLen = std::hypot(rx, rz);
        if (std::isfinite(horizLen) && horizLen > 1.0e-4f) {
            fx = rx / horizLen;
            fz = rz / horizLen;
        }
    }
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

    constexpr float kNearZ = 0.05f;
    constexpr float kFarZ = 100.0f;
    const float invRL = 1.0f / (tanR - tanL);
    const float invTB = 1.0f / (tanT - tanB);
    const float sx = 2.0f * invRL;
    const float ax = (tanR + tanL) * invRL;
    const float sy = 2.0f * invTB;
    const float ay = (tanT + tanB) * invTB;
    const float sz = -kFarZ / (kFarZ - kNearZ);
    const float az = -(kFarZ * kNearZ) / (kFarZ - kNearZ);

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

bool XrCurvedHud::Initialize(ID3D12Device* device, UINT nodeMask, DXGI_FORMAT targetFormat, UINT commandSlots) {
    if (!device || commandSlots == 0 || targetFormat == DXGI_FORMAT_UNKNOWN) {
        return false;
    }
    device_ = device;
    targetFormat_ = targetFormat;
    commandSlots_ = commandSlots;
    if (!CreateHudPipeline(device, nodeMask, targetFormat, rootSignature_, pipeline_)) {
        return false;
    }

    const D3D12_DESCRIPTOR_HEAP_DESC srvHeap{
        D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV,
        commandSlots * kSrvsPerCommandSlot,
        D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE,
        nodeMask,
    };
    const D3D12_DESCRIPTOR_HEAP_DESC rtvHeap{
        D3D12_DESCRIPTOR_HEAP_TYPE_RTV,
        commandSlots,
        D3D12_DESCRIPTOR_HEAP_FLAG_NONE,
        nodeMask,
    };
    if (!CheckHud(device->CreateDescriptorHeap(&srvHeap, IID_PPV_ARGS(srvHeap_.GetAddressOf())),
                  "CreateDescriptorHeap(SRV)") ||
        !CheckHud(device->CreateDescriptorHeap(&rtvHeap, IID_PPV_ARGS(rtvHeap_.GetAddressOf())),
                  "CreateDescriptorHeap(RTV)")) {
        return false;
    }

    srvStride_ = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    rtvStride_ = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    return true;
}

bool XrCurvedHud::Record(ID3D12GraphicsCommandList* commands, UINT commandSlot,
                         ID3D12Resource* destination,
                         ID3D12Resource* hudBlackTexture, D3D12_RESOURCE_STATES hudBlackState,
                         ID3D12Resource* hudGrayTexture, D3D12_RESOURCE_STATES hudGrayState,
                         const XrPosef& anchor, const std::array<XrView, 2>& views,
                         std::uint32_t eyeIndex, const CurvedHudParams& params) {
    if (!commands || !destination || !hudBlackTexture || !hudGrayTexture ||
        hudBlackTexture == hudGrayTexture || !device_ || !pipeline_ || !rootSignature_ ||
        !srvHeap_ || !rtvHeap_ || commandSlot >= commandSlots_) {
        return false;
    }

    const auto blackDesc = hudBlackTexture->GetDesc();
    const auto grayDesc = hudGrayTexture->GetDesc();
    if (blackDesc.Width != grayDesc.Width || blackDesc.Height != grayDesc.Height ||
        blackDesc.Format != grayDesc.Format) {
        return false;
    }
    DXGI_FORMAT srvFormat = DXGI_FORMAT_UNKNOWN;
    bool sourceIsSrgb = true;
    if (!ResolveLinearHudSrvFormat(blackDesc.Format, srvFormat, sourceIsSrgb)) {
        return false;
    }

    CurvedHudConstants constants{};
    if (!BuildCurvedHudConstants(anchor, views, eyeIndex, params, sourceIsSrgb,
                                 IsSrgbFormat(targetFormat_), constants)) {
        return false;
    }

    D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
    srv.Format = srvFormat;
    srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srv.Texture2D.MipLevels = 1;
    const auto baseSrvIndex = static_cast<SIZE_T>(commandSlot) * kSrvsPerCommandSlot;
    auto srvCpu0 = srvHeap_->GetCPUDescriptorHandleForHeapStart();
    srvCpu0.ptr += static_cast<SIZE_T>(srvStride_) * baseSrvIndex;
    auto srvCpu1 = srvCpu0;
    srvCpu1.ptr += srvStride_;
    device_->CreateShaderResourceView(hudBlackTexture, &srv, srvCpu0);
    device_->CreateShaderResourceView(hudGrayTexture, &srv, srvCpu1);

    D3D12_RENDER_TARGET_VIEW_DESC rtvDesc{};
    rtvDesc.Format = targetFormat_;
    rtvDesc.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
    auto rtvCpu = rtvHeap_->GetCPUDescriptorHandleForHeapStart();
    rtvCpu.ptr += static_cast<SIZE_T>(rtvStride_) * commandSlot;
    device_->CreateRenderTargetView(destination, &rtvDesc, rtvCpu);

    std::array<D3D12_RESOURCE_BARRIER, 2> beforeBarriers{};
    UINT barrierCount = 0;
    if ((hudBlackState & D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE) == 0) {
        beforeBarriers[barrierCount++] =
            TransitionHud(hudBlackTexture, hudBlackState, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    }
    if ((hudGrayState & D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE) == 0) {
        beforeBarriers[barrierCount++] =
            TransitionHud(hudGrayTexture, hudGrayState, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    }
    if (barrierCount > 0) {
        commands->ResourceBarrier(barrierCount, beforeBarriers.data());
    }

    commands->OMSetRenderTargets(1, &rtvCpu, FALSE, nullptr);
    commands->SetPipelineState(pipeline_.Get());
    commands->SetGraphicsRootSignature(rootSignature_.Get());
    ID3D12DescriptorHeap* heap = srvHeap_.Get();
    commands->SetDescriptorHeaps(1, &heap);
    auto srvGpu = srvHeap_->GetGPUDescriptorHandleForHeapStart();
    srvGpu.ptr += static_cast<UINT64>(srvStride_) * baseSrvIndex;
    commands->SetGraphicsRootDescriptorTable(0, srvGpu);
    commands->SetGraphicsRoot32BitConstants(1, static_cast<UINT>(sizeof(constants) / sizeof(UINT)), &constants, 0);

    const auto dstDesc = destination->GetDesc();
    const D3D12_VIEWPORT viewport{
        0.0f, 0.0f, static_cast<float>(dstDesc.Width), static_cast<float>(dstDesc.Height), 0.0f, 1.0f,
    };
    const D3D12_RECT scissor{0, 0, static_cast<LONG>(dstDesc.Width), static_cast<LONG>(dstDesc.Height)};
    commands->RSSetViewports(1, &viewport);
    commands->RSSetScissorRects(1, &scissor);
    commands->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
    commands->DrawInstanced(kCylinderVertexCount, 1, 0, 0);

    if (barrierCount > 0) {
        for (UINT i = 0; i < barrierCount; ++i) {
            std::swap(beforeBarriers[i].Transition.StateBefore, beforeBarriers[i].Transition.StateAfter);
        }
        commands->ResourceBarrier(barrierCount, beforeBarriers.data());
    }
    return true;
}

}  // namespace dwvr
