#pragma once

#include <d3d12.h>
#include <openxr/openxr.h>
#include <wrl/client.h>

#include <array>
#include <cstdint>

namespace dwvr {

struct CurvedHudParams {
    float distanceMeters{2.0f};         // Distance from head center to cylinder center
    float arcWidthMeters{3.36f};        // Arc width (+35.5% > +1/3 over 2.48 m; ~93.2 deg H FOV, +34.3% angle)
    float heightMeters{2.52f};          // Exact 4:3 height (3.36 / 2.52 = 4 / 3; ~64.4 deg V FOV)
    float cylinderRadiusMeters{2.65f};  // Gentle inward wrap (~0.51 m at left/right edges)
};

struct NativeCylinderHudGeometry {
    XrPosef pose{};
    float radius{};
    float centralAngle{};
    float aspectRatio{};
};

// Computes exact OpenXR XR_KHR_composition_layer_cylinder parameters matching
// the world-locked curved 4:3 HUD mesh (BuildCurvedHudConstants) point-for-point.
bool BuildNativeCylinderHudGeometry(const XrPosef& anchor, const std::array<XrView, 2>& views,
                                    const CurvedHudParams& params,
                                    NativeCylinderHudGeometry& out) noexcept;

// Computes the swapchain extent for the native OpenXR cylinder HUD layer,
// preserving aspect ratio and keeping 1:1 resolution up to maxWidth x maxHeight.
XrExtent2Di ComputeHudCylinderSwapchainExtent(std::uint32_t hudWidth, std::uint32_t hudHeight,
                                              std::uint32_t maxWidth = 2560u,
                                              std::uint32_t maxHeight = 2160u) noexcept;

struct FullscreenHudFade {
    std::array<float, 3> premulSrgb{};  // Premultiplied sRGB fade color (0 for black; a for white)
    float alpha{};                       // [0, 1] uniform fullscreen fade coverage
};

// Detects a uniform fullscreen fade (black fade, white fade, or dark curtain)
// across 13 widely-spaced probe points on the dual-background #334 HUD canvas.
// Matches the GPU vertex shader DetectFullscreenHudFade() bit-for-bit.
FullscreenHudFade DetectFullscreenHudFadeFromProbes(
    const std::array<std::array<float, 3>, 13>& blackProbes,
    const std::array<std::array<float, 3>, 13>& grayProbes) noexcept;

// Computes the premultiplied RGB + alpha output of the full-FOV fade pass
// drawn across 100% of each eye swapchain before the curved HUD cylinder.
std::array<float, 4> EvaluateFullscreenHudFadePass(const FullscreenHudFade& fade,
                                                   bool convertSrgbToLinear) noexcept;

// Recovers premultiplied RGB + opacity coverage (outRgba[0..3]) from a pair of
// identical 2D HUD renders captured over opaque black (0xFF000000) and opaque
// mid-gray (0xFF808080, 128/255), factoring out any uniform fullscreen fade so
// the fade spans 100% of the VR eye FOV instead of forming a dark HUD box.
std::array<float, 4> RecoverDualBackgroundHudSampleWithFade(const std::array<float, 3>& blackSrgb,
                                                            const std::array<float, 3>& graySrgb,
                                                            const FullscreenHudFade& fade,
                                                            bool convertSrgbToLinear) noexcept;

// Recovers premultiplied RGB + opacity coverage (outRgba[0..3]) from a pair of
// identical 2D HUD renders captured over opaque black (0xFF000000) and opaque
// mid-gray (0xFF808080, 128/255). Matches the GPU pixel shader exactly.
std::array<float, 4> RecoverDualBackgroundHudSample(const std::array<float, 3>& blackSrgb,
                                                    const std::array<float, 3>& graySrgb,
                                                    bool convertSrgbToLinear) noexcept;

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
                             CurvedHudConstants& out,
                             float nearZ = 0.05f, float farZ = 100.0f) noexcept;

// Evaluates a point (u, v) in [0, 1]^2 on the curved HUD in localSpace and
// projects it to D3D12 NDC (x, y in [-1, 1], z in [0, 1]).
bool EvaluateCurvedHudPoint(const CurvedHudConstants& constants, float u, float v,
                            std::array<float, 3>& outWorldPos,
                            std::array<float, 3>& outNdc) noexcept;

class XrCurvedHud {
public:
    bool Initialize(ID3D12Device* device, UINT nodeMask, DXGI_FORMAT targetFormat, UINT commandSlots,
                    DXGI_FORMAT depthFormat = DXGI_FORMAT_UNKNOWN);

    // Draws the dual-background matted 2D HUD onto `destination` (already in
    // RENDER_TARGET state) using a 64-column tessellated curved cylinder mesh.
    // When `depthDestination` (already in DEPTH_WRITE state) is supplied with
    // valid eye near/far planes, stamps exact curved-cylinder depth for visible
    // HUD pixels (excluding full-FOV fade and transparent gaps) for SSW/ASW.
    // Restores both HUD textures to their original states before returning.
    bool Record(ID3D12GraphicsCommandList* commands, UINT commandSlot,
                ID3D12Resource* destination,
                ID3D12Resource* hudBlackTexture, D3D12_RESOURCE_STATES hudBlackState,
                ID3D12Resource* hudGrayTexture, D3D12_RESOURCE_STATES hudGrayState,
                const XrPosef& anchor, const std::array<XrView, 2>& views,
                std::uint32_t eyeIndex, const CurvedHudParams& params = {},
                ID3D12Resource* depthDestination = nullptr,
                float depthNearZ = 0.05f, float depthFarZ = 100.0f);

    // Applies ONLY the vertex-culled full-FOV fade pass onto `destination`
    // (0 pixels rasterized when no fullscreen fade is active). Used per eye
    // when the curved HUD itself is submitted via XR_KHR_composition_layer_cylinder.
    bool RecordFullFovFadeOnly(ID3D12GraphicsCommandList* commands, UINT commandSlot,
                               ID3D12Resource* destination,
                               ID3D12Resource* hudBlackTexture, D3D12_RESOURCE_STATES hudBlackState,
                               ID3D12Resource* hudGrayTexture, D3D12_RESOURCE_STATES hudGrayState);

    // Resolves the dual-background (black/gray) #334 HUD pair ONCE per frame
    // into a premultiplied RGBA cylinder swapchain texture (with any uniform
    // fullscreen fade factored out). Uses a disjoint descriptor slot so it can
    // share the same command list with RecordFullFovFadeOnly on `commandSlot`.
    bool RecordMatteResolve(ID3D12GraphicsCommandList* commands, UINT commandSlot,
                            ID3D12Resource* hudDestination,
                            ID3D12Resource* hudBlackTexture, D3D12_RESOURCE_STATES hudBlackState,
                            ID3D12Resource* hudGrayTexture, D3D12_RESOURCE_STATES hudGrayState);

    // Combined Eye-0 cylinder-HUD path: transitions the dual 4K HUD pair once,
    // binds one SRV pair, runs the vertex-culled full-FOV fade onto `eyeDestination`,
    // then resolves the cylinder HUD matte onto `hudDestination`, and restores
    // both HUD textures once (eliminating redundant mid-list barrier round-trips).
    bool RecordFullFovFadeAndMatteResolve(ID3D12GraphicsCommandList* commands, UINT commandSlot,
                                          ID3D12Resource* eyeDestination,
                                          ID3D12Resource* hudDestination,
                                          ID3D12Resource* hudBlackTexture, D3D12_RESOURCE_STATES hudBlackState,
                                          ID3D12Resource* hudGrayTexture, D3D12_RESOURCE_STATES hudGrayState);

private:
    Microsoft::WRL::ComPtr<ID3D12Device> device_;
    Microsoft::WRL::ComPtr<ID3D12RootSignature> rootSignature_;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> pipeline_;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> fadePipeline_;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> matteResolvePipeline_;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> depthStampPipeline_;
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> srvHeap_;
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> rtvHeap_;
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> dsvHeap_;
    DXGI_FORMAT targetFormat_{DXGI_FORMAT_UNKNOWN};
    DXGI_FORMAT depthFormat_{DXGI_FORMAT_UNKNOWN};
    UINT commandSlots_{};
    UINT srvStride_{};
    UINT rtvStride_{};
    UINT dsvStride_{};
};

}  // namespace dwvr
