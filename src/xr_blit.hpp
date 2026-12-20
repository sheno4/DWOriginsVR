#pragma once

#include <d3d12.h>
#include <openxr/openxr.h>
#include <wrl/client.h>

#include <array>
#include <cstdint>
#include <vector>

namespace dwvr {

struct XrBlitUvRect {
    float uOffset{0.0f};
    float vOffset{0.0f};
    float uScale{1.0f};
    float vScale{1.0f};
};

bool IsIdentityUvRect(const XrBlitUvRect& rect) noexcept;

// Computes the exact UV sub-rectangle of a symmetric bounding projection
// [-max(|tanL|,|tanR|), +max(|tanL|,|tanR|)] x [-max(|tanD|,|tanU|), +max(|tanD|,|tanU|)]
// that samples the exact asymmetric OpenXR eye frustum [tanL, tanR] x [tanD, tanU].
XrBlitUvRect ComputeSymmetricFovUvRect(const XrFovf& fov) noexcept;

// Removes pitch and roll from a head/reference pose in localSpace, keeping only
// horizontal yaw around +Y and position so the 3D world, curved HUD, and menu
// layers share one strictly level, gravity-upright horizon with zero downward tilt.
XrPosef LevelXrAnchorPose(const XrPosef& pose) noexcept;

// Computes a fixed straight-ahead upright quad pose in localSpace from the
// player's reference anchor (yaw-only horizontal forward, zero pitch/roll).
XrPosef ComputeFixedUiQuadPose(const XrPosef& anchor, float distanceMeters) noexcept;

// Aligns and bounds OpenXR's recommended eye resolution for Katana's render pipeline.
XrExtent2Di ComputeXrRenderExtent(const XrExtent2Di& recommended, std::uint32_t maxWidth = 8192,
                                  std::uint32_t maxHeight = 8192) noexcept;

// One optional scratch texture per command slot and pass. Call only after
// that slot's copy fence completes, so resize can release the old texture.
class XrBlitStaging {
public:
    ID3D12Resource* Prepare(ID3D12Device* device, UINT nodeMask, const D3D12_RESOURCE_DESC& source,
                           DXGI_FORMAT storage, D3D12_RESOURCE_FLAGS flags);

private:
    Microsoft::WRL::ComPtr<ID3D12Resource> texture_;
    UINT64 width_{};
    UINT height_{};
    DXGI_FORMAT format_{DXGI_FORMAT_UNKNOWN};
    D3D12_RESOURCE_FLAGS flags_{};
};

class XrBlit {
public:
    bool Initialize(ID3D12Device* device, UINT nodeMask, DXGI_FORMAT sourceView,
                    DXGI_FORMAT target, UINT commandSlots);

    // The caller must wait for this command slot's fence before reusing its
    // SRV, RTV and optional staging texture. sourceState must be the
    // source's actual state on that queue; it is restored after the copy.
    bool Record(ID3D12GraphicsCommandList* commands, UINT commandSlot,
                ID3D12Resource* destination, ID3D12Resource* source,
                D3D12_RESOURCE_STATES sourceState,
                const XrBlitUvRect& uvRect = {});

private:
    Microsoft::WRL::ComPtr<ID3D12Device> device_;
    Microsoft::WRL::ComPtr<ID3D12RootSignature> rootSignature_;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> pipeline_;
    std::vector<XrBlitStaging> staging_;
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> srvHeap_;
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> rtvHeap_;
    UINT nodeMask_{};
    DXGI_FORMAT sourceView_{DXGI_FORMAT_UNKNOWN};
    DXGI_FORMAT target_{DXGI_FORMAT_UNKNOWN};
    UINT srvStride_{};
    UINT rtvStride_{};
};

}  // namespace dwvr
