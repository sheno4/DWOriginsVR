#pragma once

#include <cstdint>
#include <d3d12.h>
#include <dxgi1_4.h>

namespace dwvr {

void OnGamePresent(IDXGISwapChain3* swapchain, ID3D12CommandQueue* queue) noexcept;
void OnGameResize(IDXGISwapChain3* swapchain) noexcept;
#ifdef DWORIGINSVR_EXPERIMENTAL_STEREO
void OnKatanaGameFrame(IDXGISwapChain3* swapchain, ID3D12CommandQueue* queue,
                       ID3D12Resource* renderedBuffer, std::uint64_t present) noexcept;
#endif

}
