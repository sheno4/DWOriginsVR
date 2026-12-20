#include "xr_blit.hpp"

#include "color_formats.hpp"
#include "log.hpp"
#include "stereo_perf.hpp"

#include <d3dcompiler.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <limits>
#include <numbers>

namespace dwvr {
namespace {

using Microsoft::WRL::ComPtr;

constexpr char shaderSource[] = R"hlsl(
Texture2D<float4> sourceImage : register(t0);
SamplerState linearClamp : register(s0);

cbuffer CropConstants : register(b0) {
    float4 uvRect;  // xy = offset, zw = scale
};

struct VertexOutput {
    float4 position : SV_Position;
    float2 uv : TEXCOORD0;
};

VertexOutput vertexMain(uint vertex : SV_VertexID) {
    VertexOutput result;
    result.uv = float2((vertex << 1) & 2, vertex & 2);
    result.position = float4(result.uv * float2(2, -2) + float2(-1, 1), 0, 1);
    return result;
}

float4 pixelMain(VertexOutput input) : SV_Target {
    return sourceImage.SampleLevel(linearClamp, uvRect.xy + input.uv * uvRect.zw, 0);
}
)hlsl";

bool Check(HRESULT result, const char* operation) {
    if (SUCCEEDED(result)) {
        return true;
    }
    char message[160]{};
    std::snprintf(message, sizeof(message), "OpenXR color blit: %s returned 0x%08lX.", operation,
                  static_cast<unsigned long>(result));
    Log(message);
    return false;
}

bool Compile(const char* entry, const char* profile, ComPtr<ID3DBlob>& code) {
    ComPtr<ID3DBlob> errors;
    if (Check(D3DCompile(shaderSource, sizeof(shaderSource) - 1, "OpenXRColorBlit.hlsl", nullptr,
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

bool CreatePipeline(ID3D12Device* device, UINT nodeMask, DXGI_FORMAT target,
                    ComPtr<ID3D12RootSignature>& rootSignature, ComPtr<ID3D12PipelineState>& pipeline) {
    D3D12_DESCRIPTOR_RANGE range{};
    range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    range.NumDescriptors = 1;

    std::array<D3D12_ROOT_PARAMETER, 2> parameters{};
    parameters[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    parameters[0].DescriptorTable = {1, &range};
    parameters[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;

    parameters[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    parameters[1].Constants = {0, 0, 4};
    parameters[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;

    D3D12_STATIC_SAMPLER_DESC sampler{};
    sampler.Filter = D3D12_FILTER_MIN_MAG_LINEAR_MIP_POINT;
    sampler.AddressU = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    sampler.AddressV = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    sampler.MaxAnisotropy = 1;
    sampler.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
    sampler.BorderColor = D3D12_STATIC_BORDER_COLOR_OPAQUE_BLACK;
    sampler.MaxLOD = D3D12_FLOAT32_MAX;
    sampler.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;

    D3D12_ROOT_SIGNATURE_DESC signature{};
    signature.NumParameters = static_cast<UINT>(parameters.size());
    signature.pParameters = parameters.data();
    signature.NumStaticSamplers = 1;
    signature.pStaticSamplers = &sampler;
    ComPtr<ID3DBlob> serialized;
    if (!Check(D3D12SerializeRootSignature(&signature, D3D_ROOT_SIGNATURE_VERSION_1,
                                           serialized.GetAddressOf(), nullptr),
               "D3D12SerializeRootSignature") ||
        !Check(device->CreateRootSignature(nodeMask, serialized->GetBufferPointer(),
                                           serialized->GetBufferSize(),
                                           IID_PPV_ARGS(rootSignature.GetAddressOf())),
               "CreateRootSignature")) {
        return false;
    }

    ComPtr<ID3DBlob> vertex;
    ComPtr<ID3DBlob> pixel;
    if (!Compile("vertexMain", "vs_5_0", vertex) || !Compile("pixelMain", "ps_5_0", pixel)) {
        return false;
    }

    D3D12_GRAPHICS_PIPELINE_STATE_DESC info{};
    info.pRootSignature = rootSignature.Get();
    info.VS = {vertex->GetBufferPointer(), vertex->GetBufferSize()};
    info.PS = {pixel->GetBufferPointer(), pixel->GetBufferSize()};
    info.SampleMask = std::numeric_limits<UINT>::max();
    info.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    info.NumRenderTargets = 1;
    info.RTVFormats[0] = target;
    info.SampleDesc.Count = 1;
    info.NodeMask = nodeMask;
    info.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    info.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    info.RasterizerState.DepthClipEnable = TRUE;

    const D3D12_RENDER_TARGET_BLEND_DESC blend{
        FALSE, FALSE, D3D12_BLEND_ONE, D3D12_BLEND_ZERO, D3D12_BLEND_OP_ADD,
        D3D12_BLEND_ONE, D3D12_BLEND_ZERO, D3D12_BLEND_OP_ADD, D3D12_LOGIC_OP_NOOP,
        D3D12_COLOR_WRITE_ENABLE_ALL,
    };
    for (auto& renderTarget : info.BlendState.RenderTarget) {
        renderTarget = blend;
    }
    const D3D12_DEPTH_STENCILOP_DESC stencil{
        D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP, D3D12_COMPARISON_FUNC_ALWAYS,
    };
    info.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
    info.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_ALWAYS;
    info.DepthStencilState.FrontFace = stencil;
    info.DepthStencilState.BackFace = stencil;

    return Check(device->CreateGraphicsPipelineState(&info, IID_PPV_ARGS(pipeline.GetAddressOf())),
                 "CreateGraphicsPipelineState");
}

D3D12_RESOURCE_BARRIER Transition(ID3D12Resource* resource, D3D12_RESOURCE_STATES before,
                                  D3D12_RESOURCE_STATES after) {
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition = {resource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, before, after};
    return barrier;
}

}  // namespace

bool IsIdentityUvRect(const XrBlitUvRect& rect) noexcept {
    constexpr float kEpsilon = 1.0e-5f;
    return std::fabs(rect.uOffset) <= kEpsilon && std::fabs(rect.vOffset) <= kEpsilon &&
           std::fabs(rect.uScale - 1.0f) <= kEpsilon && std::fabs(rect.vScale - 1.0f) <= kEpsilon;
}

XrBlitUvRect ComputeSymmetricFovUvRect(const XrFovf& fov) noexcept {
    constexpr float kRightAngle = std::numbers::pi_v<float> / 2.0f;
    const auto validAngle = [](float value) {
        return std::isfinite(value) && std::fabs(value) < kRightAngle;
    };
    if (!validAngle(fov.angleLeft) || !validAngle(fov.angleRight) ||
        !validAngle(fov.angleDown) || !validAngle(fov.angleUp)) {
        return {};
    }
    const float left = std::tan(fov.angleLeft);
    const float right = std::tan(fov.angleRight);
    const float bottom = std::tan(fov.angleDown);
    const float top = std::tan(fov.angleUp);
    if (right <= left || top <= bottom) {
        return {};
    }
    const float tanHalfX = std::fmax(std::fabs(left), std::fabs(right));
    const float tanHalfY = std::fmax(std::fabs(bottom), std::fabs(top));
    if (!std::isfinite(tanHalfX) || !std::isfinite(tanHalfY) || tanHalfX <= 0.0f || tanHalfY <= 0.0f) {
        return {};
    }
    // D3D texture space has u=0 at ndcX=-1, u=1 at ndcX=+1, v=0 at ndcY=+1 (top), v=1 at ndcY=-1 (bottom).
    const float u0 = 0.5f + 0.5f * (left / tanHalfX);
    const float u1 = 0.5f + 0.5f * (right / tanHalfX);
    const float v0 = 0.5f - 0.5f * (top / tanHalfY);
    const float v1 = 0.5f - 0.5f * (bottom / tanHalfY);
    const XrBlitUvRect rect{u0, v0, u1 - u0, v1 - v0};
    if (!std::isfinite(rect.uOffset) || !std::isfinite(rect.vOffset) ||
        !std::isfinite(rect.uScale) || !std::isfinite(rect.vScale) ||
        rect.uScale <= 0.0f || rect.vScale <= 0.0f) {
        return {};
    }
    return rect;
}

namespace {

void ExtractHorizontalForward(const XrQuaternionf& orientation, float& outFx, float& outFz) noexcept {
    outFx = 0.0f;
    outFz = -1.0f;
    const float qx = orientation.x;
    const float qy = orientation.y;
    const float qz = orientation.z;
    const float qw = orientation.w;
    if (!std::isfinite(qx) || !std::isfinite(qy) || !std::isfinite(qz) || !std::isfinite(qw)) {
        return;
    }
    const float normSq = qx * qx + qy * qy + qz * qz + qw * qw;
    if (!std::isfinite(normSq) || normSq <= 1.0e-6f) {
        return;
    }
    const float invNorm = 1.0f / std::sqrt(normSq);
    const float nx = qx * invNorm;
    const float ny = qy * invNorm;
    const float nz = qz * invNorm;
    const float nw = qw * invNorm;
    // Local forward (0, 0, -1) rotated by orientation, projected onto XZ.
    float rx = -2.0f * (nx * nz + nw * ny);
    float rz = -(1.0f - 2.0f * (nx * nx + ny * ny));
    float horizLen = std::hypot(rx, rz);
    if (!std::isfinite(horizLen) || horizLen <= 1.0e-4f) {
        // Looking straight up or down: recover horizontal forward from +X right projected onto XZ.
        // Right-handed: cross(+Y, right) = (rightZ, 0, -rightX).
        const float rightX = 1.0f - 2.0f * (ny * ny + nz * nz);
        const float rightZ = 2.0f * (nx * nz - nw * ny);
        rx = rightZ;
        rz = -rightX;
        horizLen = std::hypot(rx, rz);
    }
    if (std::isfinite(horizLen) && horizLen > 1.0e-4f) {
        outFx = rx / horizLen;
        outFz = rz / horizLen;
    }
}

}  // namespace

XrPosef LevelXrAnchorPose(const XrPosef& pose) noexcept {
    float fx = 0.0f;
    float fz = -1.0f;
    ExtractHorizontalForward(pose.orientation, fx, fz);
    const float yaw = std::atan2(-fx, -fz);
    const float halfYaw = 0.5f * yaw;
    return {
        {0.0f, std::sin(halfYaw), 0.0f, std::cos(halfYaw)},
        {
            std::isfinite(pose.position.x) ? pose.position.x : 0.0f,
            std::isfinite(pose.position.y) ? pose.position.y : 0.0f,
            std::isfinite(pose.position.z) ? pose.position.z : 0.0f,
        },
    };
}

XrPosef ComputeFixedUiQuadPose(const XrPosef& anchor, float distanceMeters) noexcept {
    float fx = 0.0f;
    float fz = -1.0f;
    ExtractHorizontalForward(anchor.orientation, fx, fz);
    const float yaw = std::atan2(-fx, -fz);
    const float halfYaw = 0.5f * yaw;
    const float dist = (std::isfinite(distanceMeters) && distanceMeters > 0.1f) ? distanceMeters : 2.0f;
    const float px = std::isfinite(anchor.position.x) ? anchor.position.x : 0.0f;
    const float py = std::isfinite(anchor.position.y) ? anchor.position.y : 0.0f;
    const float pz = std::isfinite(anchor.position.z) ? anchor.position.z : 0.0f;
    return {
        {0.0f, std::sin(halfYaw), 0.0f, std::cos(halfYaw)},
        {px + fx * dist, py, pz + fz * dist},
    };
}

XrExtent2Di ComputeXrRenderExtent(const XrExtent2Di& recommended, std::uint32_t maxWidth,
                                  std::uint32_t maxHeight) noexcept {
    if (recommended.width <= 0 || recommended.height <= 0) {
        return {0, 0};
    }
    static constexpr std::uint32_t kMinExtent = 640;
    static constexpr std::uint32_t kHardMaxExtent = 8192;
    const auto alignAndClamp = [](std::int32_t value, std::uint32_t maxDim) noexcept -> std::int32_t {
        const std::uint32_t cap = std::min(maxDim, kHardMaxExtent) & ~7u;
        const std::uint32_t upper = cap >= kMinExtent ? cap : kMinExtent;
        const auto raw = static_cast<std::uint32_t>(value);
        const std::uint32_t clamped = std::clamp(raw, kMinExtent, upper);
        const std::uint32_t aligned = ((clamped + 4u) & ~7u);
        return static_cast<std::int32_t>(std::clamp(aligned, kMinExtent, upper));
    };
    return {
        alignAndClamp(recommended.width, maxWidth),
        alignAndClamp(recommended.height, maxHeight),
    };
}

ID3D12Resource* XrBlitStaging::Prepare(ID3D12Device* device, UINT nodeMask,
                                        const D3D12_RESOURCE_DESC& source, DXGI_FORMAT storage,
                                        D3D12_RESOURCE_FLAGS flags) {
    if (!device || !source.Width || !source.Height || storage == DXGI_FORMAT_UNKNOWN ||
        source.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || source.DepthOrArraySize != 1 ||
        source.MipLevels != 1 || source.SampleDesc.Count != 1) return nullptr;
    if (texture_ && width_ == source.Width && height_ == source.Height &&
        format_ == storage && flags_ == flags) return texture_.Get();

    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    heap.CreationNodeMask = nodeMask == 0 ? 1 : nodeMask;
    heap.VisibleNodeMask = heap.CreationNodeMask;
    auto desc = source;
    desc.Alignment = 0;
    desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    desc.Format = storage;
    desc.Flags = flags;
    ComPtr<ID3D12Resource> next;
    if (!Check(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
                                               D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                               IID_PPV_ARGS(next.GetAddressOf())),
               "CreateCommittedResource(blit staging)")) return nullptr;
    texture_ = std::move(next);
    width_ = source.Width;
    height_ = source.Height;
    format_ = storage;
    flags_ = flags;
    return texture_.Get();
}

bool XrBlit::Initialize(ID3D12Device* device, UINT nodeMask, DXGI_FORMAT sourceView,
                        DXGI_FORMAT target, UINT commandSlots) {
    if (!device || !commandSlots) return false;
    device_ = device;
    nodeMask_ = nodeMask;
    sourceView_ = sourceView;
    target_ = target;
    staging_.assign(commandSlots, {});
    if (!CreatePipeline(device, nodeMask, target, rootSignature_, pipeline_)) {
        return false;
    }

    const D3D12_DESCRIPTOR_HEAP_DESC srvHeap{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV,
                                           static_cast<UINT>(staging_.size()),
                                           D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, nodeMask};
    const D3D12_DESCRIPTOR_HEAP_DESC rtvHeap{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, commandSlots,
                                           D3D12_DESCRIPTOR_HEAP_FLAG_NONE, nodeMask};
    if (!Check(device->CreateDescriptorHeap(&srvHeap, IID_PPV_ARGS(srvHeap_.GetAddressOf())),
               "CreateDescriptorHeap(SRV)") ||
        !Check(device->CreateDescriptorHeap(&rtvHeap, IID_PPV_ARGS(rtvHeap_.GetAddressOf())),
               "CreateDescriptorHeap(RTV)")) {
        return false;
    }

    srvStride_ = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    rtvStride_ = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    return true;
}

bool XrBlit::Record(ID3D12GraphicsCommandList* commands, UINT commandSlot,
                    ID3D12Resource* destination, ID3D12Resource* source,
                    D3D12_RESOURCE_STATES sourceState,
                    const XrBlitUvRect& uvRect) {
    static_assert(sizeof(XrBlitUvRect) == 4 * sizeof(UINT));
    if (!commands || !destination || !source || commandSlot >= staging_.size()) return false;
    const auto descIn = source->GetDesc();
    const auto view = ColorSampleFormat(descIn.Format, sourceView_);
    auto* sampled = source;
    auto prior = sourceState;
    if (!CanSampleColorDirectly(descIn, view)) {
        // Borrowed flip buffers can forbid SRVs, or be strictly typed
        // UNORM. Preserve the exact sRGB view through typeless storage.
        const auto storage = TypelessFormat(descIn.Format);
        if (storage != TypelessFormat(view)) return false;
        sampled = staging_[commandSlot].Prepare(device_.Get(), nodeMask_, descIn, storage, D3D12_RESOURCE_FLAG_NONE);
        if (!sampled) return false;
        prior = D3D12_RESOURCE_STATE_COPY_DEST;
        const auto copy = Transition(source, sourceState, D3D12_RESOURCE_STATE_COPY_SOURCE);
        const bool change = (sourceState & D3D12_RESOURCE_STATE_COPY_SOURCE) == 0;
        if (change) commands->ResourceBarrier(1, &copy);
        commands->CopyResource(sampled, source);
        stereo_perf::stagedSamples.Add();
        if (change) {
            const auto restore = Transition(source, D3D12_RESOURCE_STATE_COPY_SOURCE, sourceState);
            commands->ResourceBarrier(1, &restore);
        }
    } else {
        stereo_perf::directSamples.Add();
    }

    // GetReadyCopies has retired this slot's last reader. Never rewrite
    // another in-flight list's descriptor, even when the eye extents match.
    D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
    srv.Format = view;
    srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srv.Texture2D.MipLevels = 1;
    auto cpu = srvHeap_->GetCPUDescriptorHandleForHeapStart();
    cpu.ptr += static_cast<SIZE_T>(srvStride_) * commandSlot;
    device_->CreateShaderResourceView(sampled, &srv, cpu);
    const bool transition = (prior & D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE) == 0;
    if (transition) {
        const auto barrier = Transition(sampled, prior, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        commands->ResourceBarrier(1, &barrier);
    }

    auto rtv = rtvHeap_->GetCPUDescriptorHandleForHeapStart();
    rtv.ptr += static_cast<SIZE_T>(rtvStride_) * commandSlot;
    D3D12_RENDER_TARGET_VIEW_DESC output{};
    output.Format = target_;
    output.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
    device_->CreateRenderTargetView(destination, &output, rtv);
    commands->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
    commands->SetPipelineState(pipeline_.Get());
    commands->SetGraphicsRootSignature(rootSignature_.Get());
    ID3D12DescriptorHeap* srvHeap = srvHeap_.Get();
    commands->SetDescriptorHeaps(1, &srvHeap);
    auto srvGpu = srvHeap_->GetGPUDescriptorHandleForHeapStart();
    srvGpu.ptr += static_cast<UINT64>(srvStride_) * commandSlot;
    commands->SetGraphicsRootDescriptorTable(0, srvGpu);
    commands->SetGraphicsRoot32BitConstants(1, 4, &uvRect, 0);
    const auto desc = destination->GetDesc();
    const D3D12_VIEWPORT viewport{0.0f, 0.0f, static_cast<float>(desc.Width),
                                  static_cast<float>(desc.Height), 0.0f, 1.0f};
    const D3D12_RECT scissor{0, 0, static_cast<LONG>(desc.Width), static_cast<LONG>(desc.Height)};
    commands->RSSetViewports(1, &viewport);
    commands->RSSetScissorRects(1, &scissor);
    commands->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    // Typed views expose logical RGBA regardless of memory ordering and apply
    // the appropriate sRGB transfer at the sample and render target.
    commands->DrawInstanced(3, 1, 0, 0);

    if (transition) {
        const auto restore = Transition(sampled, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, prior);
        commands->ResourceBarrier(1, &restore);
    }
    return true;
}

}  // namespace dwvr
