#include "xr_blit.hpp"

#include "log.hpp"

#include <d3dcompiler.h>

#include <array>
#include <cstdio>
#include <limits>

namespace dwvr {
namespace {

using Microsoft::WRL::ComPtr;

constexpr char shaderSource[] = R"hlsl(
Texture2D<float4> sourceImage : register(t0);
SamplerState linearClamp : register(s0);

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
    return sourceImage.SampleLevel(linearClamp, input.uv, 0);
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

    D3D12_ROOT_PARAMETER parameter{};
    parameter.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    parameter.DescriptorTable = {1, &range};
    parameter.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;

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
    signature.NumParameters = 1;
    signature.pParameters = &parameter;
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

bool XrBlit::Initialize(ID3D12Device* device, UINT nodeMask, DXGI_FORMAT sourceStorage,
                        DXGI_FORMAT sourceView, DXGI_FORMAT target, UINT width, UINT height,
                        UINT commandSlots) {
    device_ = device;
    target_ = target;
    if (!CreatePipeline(device, nodeMask, target, rootSignature_, pipeline_)) {
        return false;
    }

    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    heap.CreationNodeMask = nodeMask == 0 ? 1 : nodeMask;
    heap.VisibleNodeMask = heap.CreationNodeMask;

    D3D12_RESOURCE_DESC texture{};
    texture.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    texture.Width = width;
    texture.Height = height;
    texture.DepthOrArraySize = 1;
    texture.MipLevels = 1;
    texture.Format = sourceStorage;
    texture.SampleDesc.Count = 1;
    texture.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    if (!Check(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &texture,
                                                D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                IID_PPV_ARGS(staging_.GetAddressOf())),
               "CreateCommittedResource")) {
        return false;
    }

    const D3D12_DESCRIPTOR_HEAP_DESC srvHeap{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1,
                                           D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, nodeMask};
    const D3D12_DESCRIPTOR_HEAP_DESC rtvHeap{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, commandSlots,
                                           D3D12_DESCRIPTOR_HEAP_FLAG_NONE, nodeMask};
    if (!Check(device->CreateDescriptorHeap(&srvHeap, IID_PPV_ARGS(srvHeap_.GetAddressOf())),
               "CreateDescriptorHeap(SRV)") ||
        !Check(device->CreateDescriptorHeap(&rtvHeap, IID_PPV_ARGS(rtvHeap_.GetAddressOf())),
               "CreateDescriptorHeap(RTV)")) {
        return false;
    }

    D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
    srv.Format = sourceView;
    srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srv.Texture2D.MipLevels = 1;
    device->CreateShaderResourceView(staging_.Get(), &srv, srvHeap_->GetCPUDescriptorHandleForHeapStart());
    rtvStride_ = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    return true;
}

void XrBlit::Record(ID3D12GraphicsCommandList* commands, UINT commandSlot,
                    ID3D12Resource* destination, ID3D12Resource* source,
                    D3D12_RESOURCE_STATES sourceState) const {
    if (sourceState != D3D12_RESOURCE_STATE_COPY_SOURCE) {
        const auto beforeCopy = Transition(source, sourceState, D3D12_RESOURCE_STATE_COPY_SOURCE);
        commands->ResourceBarrier(1, &beforeCopy);
    }
    commands->CopyResource(staging_.Get(), source);
    if (sourceState != D3D12_RESOURCE_STATE_COPY_SOURCE) {
        const auto restoreSource = Transition(source, D3D12_RESOURCE_STATE_COPY_SOURCE, sourceState);
        commands->ResourceBarrier(1, &restoreSource);
    }
    const auto beforeDraw = Transition(staging_.Get(), D3D12_RESOURCE_STATE_COPY_DEST,
                                       D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    commands->ResourceBarrier(1, &beforeDraw);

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
    commands->SetGraphicsRootDescriptorTable(0, srvHeap_->GetGPUDescriptorHandleForHeapStart());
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

    // Queue ordering serializes the staging texture across command slots.
    const auto afterDraw = Transition(staging_.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
                                      D3D12_RESOURCE_STATE_COPY_DEST);
    commands->ResourceBarrier(1, &afterDraw);
}

}  // namespace dwvr
