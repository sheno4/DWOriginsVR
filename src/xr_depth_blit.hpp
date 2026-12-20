#pragma once

#include "xr_blit.hpp"

#include <d3d12.h>
#include <wrl/client.h>

#include <array>
#include <cstdint>
#include <span>
#include <vector>

namespace dwvr {

// Maps a D3D12 depth/stencil resource format to its typeless storage format.
DXGI_FORMAT TypelessDepthFormat(DXGI_FORMAT format) noexcept;

// Maps a D3D12 depth resource format to the SRV format that reads plane 0 depth.
DXGI_FORMAT ResolveDepthSrvFormat(DXGI_FORMAT resourceFormat) noexcept;

// True when a resource with this format can bind a depth SRV directly without
// copying through a typeless staging texture.
bool SupportsDirectDepthSrv(DXGI_FORMAT resourceFormat) noexcept;

// Selects the highest-precision OpenXR depth swapchain format offered by the runtime.
DXGI_FORMAT ChooseOpenXrDepthFormat(std::span<const std::int64_t> formats) noexcept;

// Composes a normalized active depth sub-rectangle (handling DRS / oversized DS)
// with the symmetric-frustum -> asymmetric-OpenXR FOV crop rectangle.
XrBlitUvRect ComposeDepthUvRect(const std::array<float, 4>& activeRect,
                                const XrBlitUvRect& fovRect) noexcept;

// Converts Katana finite reverse-Z depth (near=1, far=0) to exact standard
// forward-Z depth (near=0, far=1): 1 - n*(f - d)/(d*(f - n)) == f*(d - n)/(d*(f - n)).
float ConvertKatanaReverseDepthToStandard(float reverseDepth) noexcept;

class XrDepthBlit {
public:
    bool Initialize(ID3D12Device* device, UINT nodeMask, DXGI_FORMAT targetDepthFormat,
                    UINT commandSlots);

    // Resamples and crops Katana reverse-Z depth (`source`) using point sampling
    // into the OpenXR depth swapchain image (`destination`, already in DEPTH_WRITE),
    // converting reverse-Z to standard [0, 1] depth and restoring `sourceState`.
    bool Record(ID3D12GraphicsCommandList* commands, UINT commandSlot,
                ID3D12Resource* destination, ID3D12Resource* source,
                D3D12_RESOURCE_STATES sourceState, const XrBlitUvRect& uvRect = {});

    DXGI_FORMAT TargetFormat() const noexcept { return targetFormat_; }

private:
    struct StagingSlot {
        Microsoft::WRL::ComPtr<ID3D12Resource> resource;
        UINT width{};
        UINT height{};
        DXGI_FORMAT format{DXGI_FORMAT_UNKNOWN};
    };

    bool EnsureStaging(std::size_t slotIndex, UINT width, UINT height, DXGI_FORMAT storageFormat);

    Microsoft::WRL::ComPtr<ID3D12Device> device_;
    Microsoft::WRL::ComPtr<ID3D12RootSignature> rootSignature_;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> pipeline_;
    std::array<StagingSlot, 2> staging_{};
    std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>> retiredStaging_;
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> srvHeap_;
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> dsvHeap_;
    UINT nodeMask_{};
    DXGI_FORMAT targetFormat_{DXGI_FORMAT_UNKNOWN};
    UINT commandSlots_{};
    UINT srvStride_{};
    UINT dsvStride_{};
};

}  // namespace dwvr
