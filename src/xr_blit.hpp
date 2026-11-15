#pragma once

#include <d3d12.h>
#include <wrl/client.h>

namespace dwvr {

class XrBlit {
public:
    bool Initialize(ID3D12Device* device, UINT nodeMask, DXGI_FORMAT sourceStorage,
                    DXGI_FORMAT sourceView, DXGI_FORMAT target, UINT width, UINT height,
                    UINT commandSlots);

    // The caller must wait for this command slot's fence before reusing its
    // RTV. All recorded work uses one DIRECT queue.
    void Record(ID3D12GraphicsCommandList* commands, UINT commandSlot,
                ID3D12Resource* destination, ID3D12Resource* source) const;

private:
    Microsoft::WRL::ComPtr<ID3D12Device> device_;
    Microsoft::WRL::ComPtr<ID3D12RootSignature> rootSignature_;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> pipeline_;
    Microsoft::WRL::ComPtr<ID3D12Resource> staging_;
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> srvHeap_;
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> rtvHeap_;
    D3D12_VIEWPORT viewport_{};
    D3D12_RECT scissor_{};
    DXGI_FORMAT target_{DXGI_FORMAT_UNKNOWN};
    UINT rtvStride_{};
};

}  // namespace dwvr
