#pragma once

#include <d3d12.h>
#include <openxr/openxr.h>
#include <wrl/client.h>

#include <array>
#include <cstdint>

namespace dwvr {

struct CurvedHudParams {
    float distanceMeters{2.0f};         // Distance from head center to cylinder center
    float arcWidthMeters{2.48f};        // Arc width (~69.5 deg horizontal FOV at 2.0 m)
    float heightMeters{1.395f};         // Exact 16:9 height (2.48 / 1.395 = 16 / 9)
    float cylinderRadiusMeters{2.80f};  // Gentle inward wrap (~0.27 m at left/right edges)
};

struct CurvedHudConstants {
    std::array<float, 4> vpRow0{};
    std::array<float, 4> vpRow1{};
    std::array<float, 4> vpRow2{};
    std::array<float, 4> vpRow3{};
    std::array<float, 4> originAndDistance{};       // xyz = headMidPos, w = distanceMeters
    std::array<float, 4> rightAndRadius{};          // xyz = horizontal right, w = radiusMeters
    std::array<float, 4> upAndHeight{};             // xyz = (0,1,0), w = heightMeters
    std::array<float, 4> forwardAndHalfArcAngle{};  // xyz = horizontal forward, w = halfArcAngleRad
    std::array<float, 4> colorFlags{};              // x = sourceIsSrgb, y = targetIsSrgb, zw = 0
};
static_assert(sizeof(CurvedHudConstants) == 36 * sizeof(float));

// Builds exact world-locked (horizontal anchor yaw only, zero pitch/roll)
// cylindrical HUD basis and OpenXR asymmetric eye ViewProjection rows.
bool BuildCurvedHudConstants(const XrPosef& anchor, const std::array<XrView, 2>& views,
                             std::uint32_t eyeIndex, const CurvedHudParams& params,
                             bool sourceIsSrgb, bool targetIsSrgb,
                             CurvedHudConstants& out) noexcept;

// Evaluates a point (u, v) in [0, 1]^2 on the curved HUD in localSpace and
// projects it to D3D12 NDC (x, y in [-1, 1], z in [0, 1]).
bool EvaluateCurvedHudPoint(const CurvedHudConstants& constants, float u, float v,
                            std::array<float, 3>& outWorldPos,
                            std::array<float, 3>& outNdc) noexcept;

class XrCurvedHud {
public:
    bool Initialize(ID3D12Device* device, UINT nodeMask, DXGI_FORMAT targetFormat, UINT commandSlots);

    // Draws the transparent 2D HUD onto `destination` (already in RENDER_TARGET
    // state) using a 64-column tessellated curved cylinder mesh. Restores
    // `hudTexture` to `hudState` before returning.
    bool Record(ID3D12GraphicsCommandList* commands, UINT commandSlot,
                ID3D12Resource* destination, ID3D12Resource* hudTexture,
                D3D12_RESOURCE_STATES hudState, const XrPosef& anchor,
                const std::array<XrView, 2>& views, std::uint32_t eyeIndex,
                const CurvedHudParams& params = {});

private:
    Microsoft::WRL::ComPtr<ID3D12Device> device_;
    Microsoft::WRL::ComPtr<ID3D12RootSignature> rootSignature_;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> pipeline_;
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> srvHeap_;
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> rtvHeap_;
    DXGI_FORMAT targetFormat_{DXGI_FORMAT_UNKNOWN};
    UINT commandSlots_{};
    UINT srvStride_{};
    UINT rtvStride_{};
};

}  // namespace dwvr
