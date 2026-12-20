#pragma once

#include "katana_native_views.hpp"

#include <array>
#include <cstdint>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <memory>
#include <optional>
#include <wrl/client.h>

namespace dwvr {

void OnGamePresent(IDXGISwapChain3* swapchain, ID3D12CommandQueue* queue) noexcept;
void OnGameResize(IDXGISwapChain3* swapchain) noexcept;
void OnKatanaGameFrame(IDXGISwapChain3* swapchain, ID3D12CommandQueue* queue,
                       ID3D12Resource* renderedBuffer) noexcept;

struct KatanaEyeOutput {
    std::shared_ptr<ID3D12Resource> texture;
    D3D12_RESOURCE_STATES state{};
    std::uint32_t subresource{};
    ID3D12CommandQueue* queue{};
};

struct KatanaEyeDepthOutput {
    std::shared_ptr<ID3D12Resource> texture;
    D3D12_RESOURCE_STATES state{};
    ID3D12CommandQueue* queue{};
    float nearZ{};
    float farZ{};
    std::array<float, 4> activeUvRect{0.0f, 0.0f, 1.0f, 1.0f};
};

struct KatanaEyeTargets {
    Microsoft::WRL::ComPtr<ID3D12CommandQueue> queue;
    std::array<XrExtent2Di, 2> renderExtents{};
    XrExtent2Di gameExtent{};
    DXGI_FORMAT sourceFormat{};
};

// A native graph recorder calls this only while its identified scene and
// the corresponding resources are ready, and clears it during graph teardown.
void SetKatanaStereoScene(const void* scene) noexcept;
bool TrySupplyKatanaNativeViews(const void* scene) noexcept;
std::optional<KatanaNativeViewPair> ClaimKatanaStereoViews(const KatanaScenePackage& frame) noexcept;
std::optional<KatanaEyeTargets> GetKatanaEyeTargets(const KatanaNativeViewPair& pair) noexcept;

// The recorder has enqueued both eye writes (and optional dual-background HUD
// pair: [0] = black bg, [1] = gray bg, plus optional per-eye 3D scene depth
// snapshots for OpenXR XR_KHR_composition_layer_depth) and retained their final
// resources. The Katana Present callback will close the corresponding OpenXR frame.
bool PublishKatanaStereoEyes(const KatanaNativeViewPair& pair,
                             const std::array<KatanaEyeOutput, 2>& outputs,
                             const std::array<KatanaEyeOutput, 2>& hud = {},
                             const std::array<KatanaEyeDepthOutput, 2>& depth = {}) noexcept;

}
