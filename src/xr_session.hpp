#pragma once

#include <array>
#include <cstdint>
#include <memory>
#include <optional>

#include <d3d12.h>
#include <openxr/openxr.h>

namespace dwvr {

struct StereoFrame {
    std::uint64_t serial{};
    XrTime predictedDisplayTime{};
    std::uint64_t trackingOrigin{};
    XrPosef head{};
    std::array<XrView, 2> views{};
    std::array<XrExtent2Di, 2> renderExtents{};
};

struct EyeRenderSource {
    ID3D12Resource* resource{};
    D3D12_RESOURCE_STATES sourceState{D3D12_RESOURCE_STATE_COMMON};
    std::uint32_t subresource{};
    ID3D12CommandQueue* producerQueue{};
    std::uint64_t sceneEpoch{};
    std::uint64_t frameSerial{};
    std::uint32_t eye{};
    // Optional pool pin. Raw callers still use the ordinary COM lifetime.
    std::shared_ptr<ID3D12Resource> lease{};
};

struct HudOverlaySource {
    ID3D12Resource* blackResource{};
    ID3D12Resource* grayResource{};
    D3D12_RESOURCE_STATES blackState{D3D12_RESOURCE_STATE_COMMON};
    D3D12_RESOURCE_STATES grayState{D3D12_RESOURCE_STATE_COMMON};
    ID3D12CommandQueue* producerQueue{};
    std::array<std::shared_ptr<ID3D12Resource>, 2> leases{};
};

struct EyeDepthSource {
    ID3D12Resource* resource{};
    D3D12_RESOURCE_STATES sourceState{D3D12_RESOURCE_STATE_COMMON};
    ID3D12CommandQueue* producerQueue{};
    float nearZ{};
    float farZ{};
    std::array<float, 4> activeUvRect{0.0f, 0.0f, 1.0f, 1.0f};
    std::shared_ptr<ID3D12Resource> lease{};
};

struct XrSessionOptions {
    bool depthEnabled{true};
    bool preferCylinderHud{true};
    bool forceCylinderHud{false};
};

// Serialize calls on the render path. A new source size or format can use the
// existing session as long as the D3D12 graphics binding stays the same.
class XrSession {
public:
    XrSession();
    ~XrSession();
    XrSession(const XrSession&) = delete;
    XrSession& operator=(const XrSession&) = delete;

    bool Configure(ID3D12Device* device, ID3D12CommandQueue* queue, DXGI_FORMAT format,
                   std::uint32_t width, std::uint32_t height,
                   const XrSessionOptions& options = {});
    bool NeedsReconfigure() const noexcept;
    bool PrepareStereoSubmission();

    // Sample both eyes once, before the engine builds either view. A returned
    // frame must be ended unchanged, even when the producer has no eyes.
    std::optional<StereoFrame> BeginStereoFrame();

    // Non-blocking pose prediction for the next pipelined engine frame while
    // the current frame is still being rendered or presented.
    std::optional<StereoFrame> SampleNextStereoViews();

    // The engine producer supplies one nonzero sceneEpoch from the snapshot
    // used to render both views and enqueues both writes on the bound queue
    // before ending the frame. Pass the left and right sources in that order,
    // as distinct, non-overlapping textures in the configured format, each
    // with one subresource (0). Use the corresponding renderExtents size
    // where the format supports a direct copy, or the configured source size
    // for the conversion path. States are COMMON/PRESENT, COPY_DEST,
    // RENDER_TARGET, UNORDERED_ACCESS, or a combination of COPY_SOURCE and
    // pixel/non-pixel shader read states. The producer supplies the actual state
    // and guarantees ownership and disjoint backing memory until transfer.
    // An invalid pair ends with zero layers. The caller can reproject a recent
    // complete pair when both sources are missing and the scene still matches.
    // An outdated token leaves the current frame open. True means OpenXR
    // accepted the newly rendered pair.
    bool EndStereoFrame(const StereoFrame& frame, const std::array<EyeRenderSource, 2>& sources,
                        bool repeatOnMissing = false);

    // Ends the active OpenXR frame using sources rendered for a pipelined
    // StereoFrame sample (supplying its exact rendered eye poses and FOVs),
    // optionally compositing a transparent 2D HUD onto a curved 3D cylinder
    // and submitting per-eye scene depth via XR_KHR_composition_layer_depth.
    bool EndStereoFrame(const StereoFrame& frame, const StereoFrame& rendered,
                        const std::array<EyeRenderSource, 2>& sources,
                        bool repeatOnMissing = false,
                        const HudOverlaySource* hudOverlay = nullptr,
                        const XrPosef* hudAnchor = nullptr,
                        const std::array<EyeDepthSource, 2>* depthSources = nullptr);

    // End the tracked frame with a fixed straight-ahead menu panel in localSpace
    // using the final game back buffer in PRESENT state on the bound queue.
    // A successful copy releases the buffer before returning so DXGI can replace
    // the chain. A null source ends the frame without submitting a layer.
    // True means OpenXR accepted the menu layer.
    bool EndMenuFrame(const StereoFrame& frame, ID3D12Resource* presentedMenu,
                      const XrPosef* menuAnchor = nullptr);

    void DiscardStereoHistory();
    void InvalidateSource();
    void Reset();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
    std::uint64_t stereoSerial_{};
};

}  // namespace dwvr
