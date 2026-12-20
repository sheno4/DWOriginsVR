#include "xr_curved_hud.hpp"

#include "log.hpp"
#include "xr_blit.hpp"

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
    nointerpolation float4 fadeInfo : TEXCOORD1;
};

struct FadeVertexOutput {
    float4 position : SV_Position;
    nointerpolation float4 fadeInfo : TEXCOORD0;
};

float3 SrgbToLinearExact(float3 c) {
    float3 lo = c / 12.92f;
    float3 hi = pow(max((c + 0.055f) / 1.055f, 0.0f), 2.4f);
    return lerp(lo, hi, step(0.04045f, c));
}

// Samples 13 widely-spaced points across the #334 canvas in the vertex shader
// (zero per-pixel overhead) to detect uniform fullscreen fades (black fade,
// white fade, or uniform dark transition curtain). Any transparent point yields
// fadeAlpha == 0 so normal gameplay HUD and letterbox bars are untouched.
float4 DetectFullscreenHudFade() {
    static const float2 kProbes[13] = {
        float2(0.02f, 0.02f), float2(0.98f, 0.02f), float2(0.02f, 0.98f), float2(0.98f, 0.98f),
        float2(0.15f, 0.18f), float2(0.50f, 0.18f), float2(0.85f, 0.18f),
        float2(0.15f, 0.50f), float2(0.50f, 0.50f), float2(0.85f, 0.50f),
        float2(0.15f, 0.82f), float2(0.50f, 0.82f), float2(0.85f, 0.82f),
    };
    float3 p0s[13];
    float ts[13];
    float maxT = 0.0f;
    [unroll]
    for (uint i = 0u; i < 13u; ++i) {
        float3 p0 = hudBlackImage.SampleLevel(linearClamp, kProbes[i], 0).rgb;
        float3 p1 = hudGrayImage.SampleLevel(linearClamp, kProbes[i], 0).rgb;
        float3 tr = saturate((p1 - p0) * (255.0f / 128.0f));
        float t = max(tr.r, max(tr.g, tr.b));
        p0s[i] = p0;
        ts[i] = t;
        maxT = max(maxT, t);
    }
    float fadeAlpha = saturate(1.0f - maxT);
    if (fadeAlpha < 0.015f) {
        return float4(0.0f, 0.0f, 0.0f, 0.0f);
    }
    static const uint kAnchors[6] = { 0u, 1u, 2u, 3u, 5u, 8u };
    uint bestCount = 0u;
    float3 bestSum = float3(0.0f, 0.0f, 0.0f);
    [unroll]
    for (uint a = 0u; a < 6u; ++a) {
        uint idx = kAnchors[a];
        if (ts[idx] < maxT - 0.03f) {
            continue;
        }
        float3 refColor = p0s[idx];
        uint count = 0u;
        float3 sum = float3(0.0f, 0.0f, 0.0f);
        [unroll]
        for (uint j = 0u; j < 13u; ++j) {
            if (ts[j] >= maxT - 0.03f) {
                float3 diff = abs(p0s[j] - refColor);
                if (max(diff.r, max(diff.g, diff.b)) <= 0.05f) {
                    ++count;
                    sum += p0s[j];
                }
            }
        }
        if (count > bestCount) {
            bestCount = count;
            bestSum = sum;
        }
    }
    if (bestCount < 6u) {
        return float4(0.0f, 0.0f, 0.0f, 0.0f);
    }
    return float4(bestSum / (float)bestCount, fadeAlpha);
}

FadeVertexOutput fadeVertexMain(uint vid : SV_VertexID) {
    FadeVertexOutput result;
    float2 uv = float2((vid << 1) & 2, vid & 2);
    result.position = float4(uv * float2(2.0f, -2.0f) + float2(-1.0f, 1.0f), 0.0f, 1.0f);
    result.fadeInfo = DetectFullscreenHudFade();
    return result;
}

float4 fadePixelMain(FadeVertexOutput input) : SV_Target {
    float af = input.fadeInfo.a;
    if (af < 0.015f) {
        discard;
    }
    float3 fadePremulSrgb = input.fadeInfo.rgb;
    if (colorFlags.x > 0.5f && colorFlags.y > 0.5f) {
        float3 fadeBaseSrgb = saturate(fadePremulSrgb / max(af, 1.0e-4f));
        return float4(SrgbToLinearExact(fadeBaseSrgb) * af, af);
    }
    return float4(fadePremulSrgb, af);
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
    result.fadeInfo = DetectFullscreenHudFade();
    return result;
}

void RecoverHudMatte(float2 uv, float4 fadeInfo, out float cov, out float3 hudPremul) {
    // Exact dual-background difference matting:
    //   Pass 0 was cleared to 0xFF000000 (RGB=0, A=1) -> P0 = premul + add
    //   Pass 1 was cleared to 0xFF808080 (RGB=128/255, A=1) -> P1 = premul + add + T * (128/255)
    // Any uniform fullscreen fade was already applied across 100% of the eye
    // FOV in fadePixelMain and is factored out here so no dark HUD box appears.
    float3 p0 = hudBlackImage.SampleLevel(linearClamp, uv, 0).rgb;
    float3 p1 = hudGrayImage.SampleLevel(linearClamp, uv, 0).rgb;
    float3 transmittance = saturate((p1 - p0) * (255.0f / 128.0f));
    float maxTrans = max(transmittance.r, max(transmittance.g, transmittance.b));
    float af = fadeInfo.a;
    float3 fadePremul = fadeInfo.rgb;
    cov = 0.0f;
    hudPremul = float3(0.0f, 0.0f, 0.0f);
    if (af < 0.015f) {
        cov = saturate(1.0f - maxTrans);
        hudPremul = p0;
    } else if (1.0f - af > 0.004f) {
        float tHud = saturate(maxTrans / (1.0f - af));
        cov = saturate(1.0f - tHud);
        hudPremul = max(p0 - fadePremul * tHud, 0.0f);
    } else {
        float3 diff = abs(p0 - fadePremul);
        if (max(diff.r, max(diff.g, diff.b)) >= 0.004f) {
            cov = 1.0f;
            hudPremul = p0;
        }
    }
}

float4 pixelMain(VertexOutput input) : SV_Target {
    float cov = 0.0f;
    float3 hudPremul = float3(0.0f, 0.0f, 0.0f);
    RecoverHudMatte(input.uv, input.fadeInfo, cov, hudPremul);
    float maxPremul = max(hudPremul.r, max(hudPremul.g, hudPremul.b));
    if (cov < 0.002f && maxPremul < 0.002f) {
        return float4(0.0f, 0.0f, 0.0f, 0.0f);
    }
    if (colorFlags.x > 0.5f && colorFlags.y > 0.5f) {
        // Exact sRGB-encoded premultiplied + additive conversion to linear RTV.
        float3 baseSrgb = cov > 1.0e-4f ? saturate(hudPremul / cov) : float3(0.0f, 0.0f, 0.0f);
        float3 addSrgb = max(hudPremul - baseSrgb * cov, 0.0f);
        float3 outLinear = SrgbToLinearExact(baseSrgb) * cov + SrgbToLinearExact(addSrgb);
        return float4(outLinear, cov);
    }
    return float4(hudPremul, cov);
}

void depthStampPixelMain(VertexOutput input) {
    float cov = 0.0f;
    float3 hudPremul = float3(0.0f, 0.0f, 0.0f);
    RecoverHudMatte(input.uv, input.fadeInfo, cov, hudPremul);
    float maxPremul = max(hudPremul.r, max(hudPremul.g, hudPremul.b));
    if (cov < 0.12f && maxPremul < 0.12f) {
        discard;
    }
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
                       DXGI_FORMAT depthFormat,
                       ComPtr<ID3D12RootSignature>& rootSignature,
                       ComPtr<ID3D12PipelineState>& pipeline,
                       ComPtr<ID3D12PipelineState>& fadePipeline,
                       ComPtr<ID3D12PipelineState>& depthStampPipeline) {
    D3D12_DESCRIPTOR_RANGE range{};
    range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    range.NumDescriptors = kSrvsPerCommandSlot;

    std::array<D3D12_ROOT_PARAMETER, 2> parameters{};
    parameters[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    parameters[0].DescriptorTable = {1, &range};
    parameters[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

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
    sampler.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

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
    ComPtr<ID3DBlob> fadeVertex;
    ComPtr<ID3DBlob> fadePixel;
    if (!CompileHudShader("vertexMain", "vs_5_0", vertex) ||
        !CompileHudShader("pixelMain", "ps_5_0", pixel) ||
        !CompileHudShader("fadeVertexMain", "vs_5_0", fadeVertex) ||
        !CompileHudShader("fadePixelMain", "ps_5_0", fadePixel)) {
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

    if (!CheckHud(device->CreateGraphicsPipelineState(&info, IID_PPV_ARGS(pipeline.GetAddressOf())),
                  "CreateGraphicsPipelineState(HUD)")) {
        return false;
    }
    info.VS = {fadeVertex->GetBufferPointer(), fadeVertex->GetBufferSize()};
    info.PS = {fadePixel->GetBufferPointer(), fadePixel->GetBufferSize()};
    if (!CheckHud(device->CreateGraphicsPipelineState(&info, IID_PPV_ARGS(fadePipeline.GetAddressOf())),
                  "CreateGraphicsPipelineState(FullFovFade)")) {
        return false;
    }
    if (depthFormat != DXGI_FORMAT_UNKNOWN) {
        ComPtr<ID3DBlob> depthPixel;
        if (!CompileHudShader("depthStampPixelMain", "ps_5_0", depthPixel)) {
            return false;
        }
        D3D12_GRAPHICS_PIPELINE_STATE_DESC depthInfo{};
        depthInfo.pRootSignature = rootSignature.Get();
        depthInfo.VS = {vertex->GetBufferPointer(), vertex->GetBufferSize()};
        depthInfo.PS = {depthPixel->GetBufferPointer(), depthPixel->GetBufferSize()};
        depthInfo.SampleMask = std::numeric_limits<UINT>::max();
        depthInfo.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        depthInfo.NumRenderTargets = 0;
        depthInfo.DSVFormat = depthFormat;
        depthInfo.SampleDesc.Count = 1;
        depthInfo.NodeMask = nodeMask;
        depthInfo.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
        depthInfo.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
        depthInfo.RasterizerState.DepthClipEnable = TRUE;
        depthInfo.DepthStencilState.DepthEnable = TRUE;
        depthInfo.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
        depthInfo.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_ALWAYS;
        depthInfo.DepthStencilState.StencilEnable = FALSE;
        depthInfo.DepthStencilState.FrontFace = stencil;
        depthInfo.DepthStencilState.BackFace = stencil;
        if (!CheckHud(device->CreateGraphicsPipelineState(&depthInfo, IID_PPV_ARGS(depthStampPipeline.GetAddressOf())),
                      "CreateGraphicsPipelineState(HUDDepthStamp)")) {
            return false;
        }
    }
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

bool XrCurvedHud::Initialize(ID3D12Device* device, UINT nodeMask, DXGI_FORMAT targetFormat, UINT commandSlots,
                             DXGI_FORMAT depthFormat) {
    if (!device || commandSlots == 0 || targetFormat == DXGI_FORMAT_UNKNOWN) {
        return false;
    }
    device_ = device;
    targetFormat_ = targetFormat;
    depthFormat_ = depthFormat;
    commandSlots_ = commandSlots;
    depthStampPipeline_.Reset();
    dsvHeap_.Reset();
    dsvStride_ = 0;
    if (!CreateHudPipeline(device, nodeMask, targetFormat, depthFormat, rootSignature_, pipeline_, fadePipeline_,
                           depthStampPipeline_)) {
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
    if (depthFormat != DXGI_FORMAT_UNKNOWN) {
        const D3D12_DESCRIPTOR_HEAP_DESC dsvHeap{
            D3D12_DESCRIPTOR_HEAP_TYPE_DSV,
            commandSlots,
            D3D12_DESCRIPTOR_HEAP_FLAG_NONE,
            nodeMask,
        };
        if (!CheckHud(device->CreateDescriptorHeap(&dsvHeap, IID_PPV_ARGS(dsvHeap_.GetAddressOf())),
                      "CreateDescriptorHeap(DSV)")) {
            return false;
        }
        dsvStride_ = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_DSV);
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
                         std::uint32_t eyeIndex, const CurvedHudParams& params,
                         ID3D12Resource* depthDestination, float depthNearZ, float depthFarZ) {
    if (!commands || !destination || !hudBlackTexture || !hudGrayTexture ||
        hudBlackTexture == hudGrayTexture || !device_ || !pipeline_ || !fadePipeline_ ||
        !rootSignature_ || !srvHeap_ || !rtvHeap_ || commandSlot >= commandSlots_) {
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

    const auto dstDesc = destination->GetDesc();
    const bool stampDepth = depthDestination != nullptr && depthStampPipeline_ != nullptr &&
                            dsvHeap_ != nullptr && depthFormat_ != DXGI_FORMAT_UNKNOWN &&
                            depthDestination->GetDesc().Width == dstDesc.Width &&
                            depthDestination->GetDesc().Height == dstDesc.Height &&
                            std::isfinite(depthNearZ) && std::isfinite(depthFarZ) &&
                            depthNearZ > 0.005f && depthFarZ > depthNearZ &&
                            depthNearZ < params.distanceMeters * 0.5f &&
                            depthFarZ > params.distanceMeters * 2.0f;

    CurvedHudConstants constants{};
    if (!BuildCurvedHudConstants(anchor, views, eyeIndex, params, sourceIsSrgb,
                                 IsSrgbFormat(targetFormat_), constants,
                                 stampDepth ? depthNearZ : 0.05f,
                                 stampDepth ? depthFarZ : 100.0f)) {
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

    constexpr D3D12_RESOURCE_STATES kHudShaderReadState =
        D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    std::array<D3D12_RESOURCE_BARRIER, 2> beforeBarriers{};
    UINT barrierCount = 0;
    if ((hudBlackState & kHudShaderReadState) != kHudShaderReadState) {
        beforeBarriers[barrierCount++] =
            TransitionHud(hudBlackTexture, hudBlackState, kHudShaderReadState);
    }
    if ((hudGrayState & kHudShaderReadState) != kHudShaderReadState) {
        beforeBarriers[barrierCount++] =
            TransitionHud(hudGrayTexture, hudGrayState, kHudShaderReadState);
    }
    if (barrierCount > 0) {
        commands->ResourceBarrier(barrierCount, beforeBarriers.data());
    }

    commands->OMSetRenderTargets(1, &rtvCpu, FALSE, nullptr);
    commands->SetGraphicsRootSignature(rootSignature_.Get());
    ID3D12DescriptorHeap* heap = srvHeap_.Get();
    commands->SetDescriptorHeaps(1, &heap);
    auto srvGpu = srvHeap_->GetGPUDescriptorHandleForHeapStart();
    srvGpu.ptr += static_cast<UINT64>(srvStride_) * baseSrvIndex;
    commands->SetGraphicsRootDescriptorTable(0, srvGpu);
    commands->SetGraphicsRoot32BitConstants(1, static_cast<UINT>(sizeof(constants) / sizeof(UINT)), &constants, 0);

    const D3D12_VIEWPORT viewport{
        0.0f, 0.0f, static_cast<float>(dstDesc.Width), static_cast<float>(dstDesc.Height), 0.0f, 1.0f,
    };
    const D3D12_RECT scissor{0, 0, static_cast<LONG>(dstDesc.Width), static_cast<LONG>(dstDesc.Height)};
    commands->RSSetViewports(1, &viewport);
    commands->RSSetScissorRects(1, &scissor);

    // Pass 1: apply any uniform fullscreen #334 fade across 100% of the eye FOV
    // so screen fades never appear as a dark 4:3 rectangle floating in mid-air.
    commands->SetPipelineState(fadePipeline_.Get());
    commands->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    commands->DrawInstanced(3, 1, 0, 0);

    // Pass 2: draw the curved 4:3 HUD with any uniform fullscreen fade factored out.
    commands->SetPipelineState(pipeline_.Get());
    commands->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
    commands->DrawInstanced(kCylinderVertexCount, 1, 0, 0);

    // Pass 3 (optional): stamp exact cylinder depth onto the OpenXR depth
    // swapchain for visible HUD elements only (skipping transparent gaps and
    // full-FOV fade) so SSW/ASW reprojects HUD cleanly without background warp.
    if (stampDepth) {
        D3D12_DEPTH_STENCIL_VIEW_DESC dsvDesc{};
        dsvDesc.Format = depthFormat_;
        dsvDesc.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
        dsvDesc.Flags = D3D12_DSV_FLAG_NONE;
        auto dsvCpu = dsvHeap_->GetCPUDescriptorHandleForHeapStart();
        dsvCpu.ptr += static_cast<SIZE_T>(dsvStride_) * commandSlot;
        device_->CreateDepthStencilView(depthDestination, &dsvDesc, dsvCpu);
        commands->OMSetRenderTargets(0, nullptr, FALSE, &dsvCpu);
        commands->SetPipelineState(depthStampPipeline_.Get());
        commands->DrawInstanced(kCylinderVertexCount, 1, 0, 0);
    }

    if (barrierCount > 0) {
        for (UINT i = 0; i < barrierCount; ++i) {
            std::swap(beforeBarriers[i].Transition.StateBefore, beforeBarriers[i].Transition.StateAfter);
        }
        commands->ResourceBarrier(barrierCount, beforeBarriers.data());
    }
    return true;
}

}  // namespace dwvr
