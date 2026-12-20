#include "xr_depth_blit.hpp"

#include "log.hpp"

#include <d3dcompiler.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <limits>

namespace dwvr {
namespace {

using Microsoft::WRL::ComPtr;

constexpr char kDepthBlitShader[] = R"hlsl(
Texture2D<float> sourceDepth : register(t0);
SamplerState pointClamp : register(s0);

cbuffer DepthCropCB : register(b0) {
    float4 uvRect;  // xy = offset, zw = scale
};

struct VertexOutput {
    float4 position : SV_Position;
    float2 uv : TEXCOORD0;
};

VertexOutput vertexMain(uint vertex : SV_VertexID) {
    VertexOutput result;
    result.uv = float2((vertex << 1) & 2, vertex & 2);
    result.position = float4(result.uv * float2(2.0f, -2.0f) + float2(-1.0f, 1.0f), 0.0f, 1.0f);
    return result;
}

float pixelMain(VertexOutput input) : SV_Depth {
    float zRev = sourceDepth.SampleLevel(pointClamp, uvRect.xy + input.uv * uvRect.zw, 0);
    return saturate(1.0f - zRev);
}
)hlsl";

bool CheckDepth(HRESULT result, const char* operation) {
    if (SUCCEEDED(result)) {
        return true;
    }
    char message[160]{};
    std::snprintf(message, sizeof(message), "OpenXR depth blit: %s returned 0x%08lX.", operation,
                  static_cast<unsigned long>(result));
    Log(message);
    return false;
}

bool CompileDepthShader(const char* entry, const char* profile, ComPtr<ID3DBlob>& code) {
    ComPtr<ID3DBlob> errors;
    if (CheckDepth(D3DCompile(kDepthBlitShader, sizeof(kDepthBlitShader) - 1, "OpenXRDepthBlit.hlsl", nullptr,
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

bool CreateDepthPipeline(ID3D12Device* device, UINT nodeMask, DXGI_FORMAT targetDepthFormat,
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
    // Always use nearest-neighbor point sampling for depth so silhouettes never
    // interpolate fictitious mid-air depths between foreground and background.
    sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_POINT;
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
    if (!CheckDepth(D3D12SerializeRootSignature(&signature, D3D_ROOT_SIGNATURE_VERSION_1,
                                                serialized.GetAddressOf(), nullptr),
                    "D3D12SerializeRootSignature") ||
        !CheckDepth(device->CreateRootSignature(nodeMask, serialized->GetBufferPointer(),
                                                serialized->GetBufferSize(),
                                                IID_PPV_ARGS(rootSignature.GetAddressOf())),
                    "CreateRootSignature")) {
        return false;
    }

    ComPtr<ID3DBlob> vertex;
    ComPtr<ID3DBlob> pixel;
    if (!CompileDepthShader("vertexMain", "vs_5_0", vertex) ||
        !CompileDepthShader("pixelMain", "ps_5_0", pixel)) {
        return false;
    }

    D3D12_GRAPHICS_PIPELINE_STATE_DESC info{};
    info.pRootSignature = rootSignature.Get();
    info.VS = {vertex->GetBufferPointer(), vertex->GetBufferSize()};
    info.PS = {pixel->GetBufferPointer(), pixel->GetBufferSize()};
    info.SampleMask = std::numeric_limits<UINT>::max();
    info.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    info.NumRenderTargets = 0;
    info.DSVFormat = targetDepthFormat;
    info.SampleDesc.Count = 1;
    info.NodeMask = nodeMask;
    info.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    info.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    info.RasterizerState.DepthClipEnable = FALSE;

    const D3D12_DEPTH_STENCILOP_DESC stencil{
        D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP, D3D12_COMPARISON_FUNC_ALWAYS,
    };
    info.DepthStencilState.DepthEnable = TRUE;
    info.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
    info.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_ALWAYS;
    info.DepthStencilState.StencilEnable = FALSE;
    info.DepthStencilState.FrontFace = stencil;
    info.DepthStencilState.BackFace = stencil;

    return CheckDepth(device->CreateGraphicsPipelineState(&info, IID_PPV_ARGS(pipeline.GetAddressOf())),
                      "CreateGraphicsPipelineState");
}

D3D12_RESOURCE_BARRIER TransitionDepth(ID3D12Resource* resource, D3D12_RESOURCE_STATES before,
                                       D3D12_RESOURCE_STATES after) noexcept {
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition = {resource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, before, after};
    return barrier;
}

}  // namespace

DXGI_FORMAT TypelessDepthFormat(DXGI_FORMAT format) noexcept {
    switch (format) {
    case DXGI_FORMAT_R32_TYPELESS:
    case DXGI_FORMAT_D32_FLOAT:
    case DXGI_FORMAT_R32_FLOAT:
        return DXGI_FORMAT_R32_TYPELESS;
    case DXGI_FORMAT_R32G8X24_TYPELESS:
    case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
    case DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS:
        return DXGI_FORMAT_R32G8X24_TYPELESS;
    case DXGI_FORMAT_R24G8_TYPELESS:
    case DXGI_FORMAT_D24_UNORM_S8_UINT:
    case DXGI_FORMAT_R24_UNORM_X8_TYPELESS:
        return DXGI_FORMAT_R24G8_TYPELESS;
    case DXGI_FORMAT_R16_TYPELESS:
    case DXGI_FORMAT_D16_UNORM:
    case DXGI_FORMAT_R16_UNORM:
        return DXGI_FORMAT_R16_TYPELESS;
    default:
        return DXGI_FORMAT_UNKNOWN;
    }
}

DXGI_FORMAT ResolveDepthSrvFormat(DXGI_FORMAT resourceFormat) noexcept {
    switch (resourceFormat) {
    case DXGI_FORMAT_R32_TYPELESS:
    case DXGI_FORMAT_D32_FLOAT:
    case DXGI_FORMAT_R32_FLOAT:
        return DXGI_FORMAT_R32_FLOAT;
    case DXGI_FORMAT_R32G8X24_TYPELESS:
    case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
    case DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS:
        return DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
    case DXGI_FORMAT_R24G8_TYPELESS:
    case DXGI_FORMAT_D24_UNORM_S8_UINT:
    case DXGI_FORMAT_R24_UNORM_X8_TYPELESS:
        return DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
    case DXGI_FORMAT_R16_TYPELESS:
    case DXGI_FORMAT_D16_UNORM:
    case DXGI_FORMAT_R16_UNORM:
        return DXGI_FORMAT_R16_UNORM;
    default:
        return DXGI_FORMAT_UNKNOWN;
    }
}

bool SupportsDirectDepthSrv(DXGI_FORMAT resourceFormat) noexcept {
    switch (resourceFormat) {
    case DXGI_FORMAT_R32_TYPELESS:
    case DXGI_FORMAT_R32_FLOAT:
    case DXGI_FORMAT_R32G8X24_TYPELESS:
    case DXGI_FORMAT_R24G8_TYPELESS:
    case DXGI_FORMAT_R16_TYPELESS:
    case DXGI_FORMAT_R16_UNORM:
        return true;
    default:
        return false;
    }
}

DXGI_FORMAT ChooseOpenXrDepthFormat(std::span<const std::int64_t> formats) noexcept {
    constexpr std::array kPreferred{
        DXGI_FORMAT_D32_FLOAT,
        DXGI_FORMAT_D32_FLOAT_S8X24_UINT,
        DXGI_FORMAT_D24_UNORM_S8_UINT,
        DXGI_FORMAT_D16_UNORM,
    };
    for (const auto candidate : kPreferred) {
        if (std::find(formats.begin(), formats.end(), static_cast<std::int64_t>(candidate)) != formats.end()) {
            return candidate;
        }
    }
    return DXGI_FORMAT_UNKNOWN;
}

XrBlitUvRect ComposeDepthUvRect(const std::array<float, 4>& activeRect,
                                const XrBlitUvRect& fovRect) noexcept {
    XrBlitUvRect base{0.0f, 0.0f, 1.0f, 1.0f};
    if (std::isfinite(activeRect[0]) && std::isfinite(activeRect[1]) &&
        std::isfinite(activeRect[2]) && std::isfinite(activeRect[3]) &&
        activeRect[0] >= 0.0f && activeRect[1] >= 0.0f &&
        activeRect[2] > 0.0f && activeRect[3] > 0.0f &&
        activeRect[0] + activeRect[2] <= 1.001f && activeRect[1] + activeRect[3] <= 1.001f) {
        base = {activeRect[0], activeRect[1], activeRect[2], activeRect[3]};
    }
    XrBlitUvRect fov = fovRect;
    if (!std::isfinite(fov.uOffset) || !std::isfinite(fov.vOffset) ||
        !std::isfinite(fov.uScale) || !std::isfinite(fov.vScale) ||
        fov.uScale <= 0.0f || fov.vScale <= 0.0f) {
        fov = {};
    }
    return {
        base.uOffset + fov.uOffset * base.uScale,
        base.vOffset + fov.vOffset * base.vScale,
        base.uScale * fov.uScale,
        base.vScale * fov.vScale,
    };
}

float ConvertKatanaReverseDepthToStandard(float reverseDepth) noexcept {
    if (!std::isfinite(reverseDepth)) {
        return 1.0f;
    }
    return std::clamp(1.0f - reverseDepth, 0.0f, 1.0f);
}

bool XrDepthBlit::EnsureStaging(std::size_t slotIndex, UINT width, UINT height, DXGI_FORMAT storageFormat) {
    if (slotIndex >= staging_.size() || !device_ || width == 0 || height == 0 ||
        storageFormat == DXGI_FORMAT_UNKNOWN) {
        return false;
    }
    auto& slot = staging_[slotIndex];
    if (slot.resource && slot.width == width && slot.height == height && slot.format == storageFormat) {
        return true;
    }

    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    heap.CreationNodeMask = nodeMask_ == 0 ? 1 : nodeMask_;
    heap.VisibleNodeMask = heap.CreationNodeMask;

    D3D12_RESOURCE_DESC texture{};
    texture.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    texture.Width = width;
    texture.Height = height;
    texture.DepthOrArraySize = 1;
    texture.MipLevels = 1;
    texture.Format = storageFormat;
    texture.SampleDesc.Count = 1;
    texture.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    texture.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;

    ComPtr<ID3D12Resource> next;
    if (!CheckDepth(device_->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &texture,
                                                     D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                     IID_PPV_ARGS(next.GetAddressOf())),
                    "CreateCommittedResource")) {
        return false;
    }
    if (slot.resource) {
        retiredStaging_.push_back(std::move(slot.resource));
    }
    slot.resource = std::move(next);
    slot.width = width;
    slot.height = height;
    slot.format = storageFormat;
    return true;
}

bool XrDepthBlit::Initialize(ID3D12Device* device, UINT nodeMask, DXGI_FORMAT targetDepthFormat,
                             UINT commandSlots) {
    if (!device || commandSlots == 0 || targetDepthFormat == DXGI_FORMAT_UNKNOWN ||
        TypelessDepthFormat(targetDepthFormat) == DXGI_FORMAT_UNKNOWN) {
        return false;
    }
    device_ = device;
    nodeMask_ = nodeMask;
    targetFormat_ = targetDepthFormat;
    commandSlots_ = commandSlots;
    staging_ = {};
    retiredStaging_.clear();

    if (!CreateDepthPipeline(device, nodeMask, targetDepthFormat, rootSignature_, pipeline_)) {
        return false;
    }

    const D3D12_DESCRIPTOR_HEAP_DESC srvHeap{
        D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV,
        commandSlots,
        D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE,
        nodeMask,
    };
    const D3D12_DESCRIPTOR_HEAP_DESC dsvHeap{
        D3D12_DESCRIPTOR_HEAP_TYPE_DSV,
        commandSlots,
        D3D12_DESCRIPTOR_HEAP_FLAG_NONE,
        nodeMask,
    };
    if (!CheckDepth(device->CreateDescriptorHeap(&srvHeap, IID_PPV_ARGS(srvHeap_.GetAddressOf())),
                    "CreateDescriptorHeap(SRV)") ||
        !CheckDepth(device->CreateDescriptorHeap(&dsvHeap, IID_PPV_ARGS(dsvHeap_.GetAddressOf())),
                    "CreateDescriptorHeap(DSV)")) {
        return false;
    }

    srvStride_ = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    dsvStride_ = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_DSV);
    return true;
}

bool XrDepthBlit::Record(ID3D12GraphicsCommandList* commands, UINT commandSlot,
                         ID3D12Resource* destination, ID3D12Resource* source,
                         D3D12_RESOURCE_STATES sourceState, const XrBlitUvRect& uvRect) {
    static_assert(sizeof(XrBlitUvRect) == 4 * sizeof(UINT));
    if (!commands || !destination || !source || !device_ || !pipeline_ || !rootSignature_ ||
        !srvHeap_ || !dsvHeap_ || commandSlot >= commandSlots_) {
        return false;
    }

    const auto srcDesc = source->GetDesc();
    const auto srvFormat = ResolveDepthSrvFormat(srcDesc.Format);
    const auto storageFormat = TypelessDepthFormat(srcDesc.Format);
    if (srvFormat == DXGI_FORMAT_UNKNOWN || storageFormat == DXGI_FORMAT_UNKNOWN ||
        srcDesc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || srcDesc.Width == 0 || srcDesc.Height == 0 ||
        srcDesc.DepthOrArraySize != 1 || srcDesc.MipLevels != 1 || srcDesc.SampleDesc.Count != 1) {
        return false;
    }

    const bool directSrv = SupportsDirectDepthSrv(srcDesc.Format) &&
                           (srcDesc.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) == 0;
    ID3D12Resource* sampledResource = source;
    const std::size_t stagingIndex = commandSlot % staging_.size();
    if (!directSrv) {
        if (!EnsureStaging(stagingIndex, static_cast<UINT>(srcDesc.Width), srcDesc.Height, storageFormat)) {
            return false;
        }
        sampledResource = staging_[stagingIndex].resource.Get();
        if (sourceState != D3D12_RESOURCE_STATE_COPY_SOURCE) {
            const auto toCopy = TransitionDepth(source, sourceState, D3D12_RESOURCE_STATE_COPY_SOURCE);
            commands->ResourceBarrier(1, &toCopy);
        }
        commands->CopyResource(sampledResource, source);
        std::array<D3D12_RESOURCE_BARRIER, 2> afterCopy{};
        UINT barrierCount = 0;
        if (sourceState != D3D12_RESOURCE_STATE_COPY_SOURCE) {
            afterCopy[barrierCount++] = TransitionDepth(source, D3D12_RESOURCE_STATE_COPY_SOURCE, sourceState);
        }
        afterCopy[barrierCount++] = TransitionDepth(sampledResource, D3D12_RESOURCE_STATE_COPY_DEST,
                                                    D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        commands->ResourceBarrier(barrierCount, afterCopy.data());
    } else if ((sourceState & D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE) == 0) {
        const auto toSrv = TransitionDepth(source, sourceState, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        commands->ResourceBarrier(1, &toSrv);
    }

    D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
    srv.Format = srvFormat;
    srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srv.Texture2D.MipLevels = 1;
    srv.Texture2D.PlaneSlice = 0;
    auto srvCpu = srvHeap_->GetCPUDescriptorHandleForHeapStart();
    srvCpu.ptr += static_cast<SIZE_T>(srvStride_) * commandSlot;
    device_->CreateShaderResourceView(sampledResource, &srv, srvCpu);

    D3D12_DEPTH_STENCIL_VIEW_DESC dsv{};
    dsv.Format = targetFormat_;
    dsv.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
    dsv.Flags = D3D12_DSV_FLAG_NONE;
    auto dsvCpu = dsvHeap_->GetCPUDescriptorHandleForHeapStart();
    dsvCpu.ptr += static_cast<SIZE_T>(dsvStride_) * commandSlot;
    device_->CreateDepthStencilView(destination, &dsv, dsvCpu);

    const auto dstDesc = destination->GetDesc();
    const D3D12_VIEWPORT viewport{
        0.0f, 0.0f, static_cast<float>(dstDesc.Width), static_cast<float>(dstDesc.Height), 0.0f, 1.0f,
    };
    const D3D12_RECT scissor{0, 0, static_cast<LONG>(dstDesc.Width), static_cast<LONG>(dstDesc.Height)};
    commands->OMSetRenderTargets(0, nullptr, FALSE, &dsvCpu);
    commands->RSSetViewports(1, &viewport);
    commands->RSSetScissorRects(1, &scissor);
    commands->SetGraphicsRootSignature(rootSignature_.Get());
    commands->SetPipelineState(pipeline_.Get());
    ID3D12DescriptorHeap* heap = srvHeap_.Get();
    commands->SetDescriptorHeaps(1, &heap);
    auto srvGpu = srvHeap_->GetGPUDescriptorHandleForHeapStart();
    srvGpu.ptr += static_cast<UINT64>(srvStride_) * commandSlot;
    commands->SetGraphicsRootDescriptorTable(0, srvGpu);
    commands->SetGraphicsRoot32BitConstants(1, 4, &uvRect, 0);
    commands->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    commands->DrawInstanced(3, 1, 0, 0);

    if (!directSrv) {
        const auto backToCopyDest = TransitionDepth(sampledResource, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
                                                    D3D12_RESOURCE_STATE_COPY_DEST);
        commands->ResourceBarrier(1, &backToCopyDest);
    } else if ((sourceState & D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE) == 0) {
        const auto restore = TransitionDepth(source, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, sourceState);
        commands->ResourceBarrier(1, &restore);
    }
    return true;
}

}  // namespace dwvr
