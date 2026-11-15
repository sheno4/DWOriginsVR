#pragma once

#include <d3d12.h>
#include <dxgi1_4.h>

namespace dwvr {

void OnGamePresent(IDXGISwapChain3* swapchain, ID3D12CommandQueue* queue) noexcept;
void OnGameResize(IDXGISwapChain3* swapchain) noexcept;

}
