#pragma once

#include "color_formats.hpp"
#include "log.hpp"
#include "xr_blit.hpp"
#include "xr_curved_hud.hpp"
#include "xr_depth_blit.hpp"
#include "xr_session.hpp"

#ifndef XR_USE_GRAPHICS_API_D3D12
#define XR_USE_GRAPHICS_API_D3D12
#endif
#include <openxr/openxr_platform.h>

#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <optional>
#include <vector>
#include <wrl/client.h>

namespace dwvr {

namespace xr_detail {

using Microsoft::WRL::ComPtr;
using Clock = std::chrono::steady_clock;

inline constexpr auto kViewConfiguration = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
inline constexpr auto kBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
inline constexpr auto kRetryDelay = std::chrono::seconds(2);
inline constexpr XrDuration kMaxImageWait = 5'000'000;
inline constexpr XrDuration kMaxDisplayPeriodClamp = 60'000'000;
inline constexpr XrDuration kMaxStereoReprojectAge = 250'000'000;
inline constexpr float kMenuDistanceMeters = 1.8f;
inline constexpr float kMenuMaxWidthMeters = 2.0f;
inline constexpr float kMenuMaxHeightMeters = 1.15f;
inline constexpr XrViewStateFlags kValidViews =
    XR_VIEW_STATE_ORIENTATION_VALID_BIT | XR_VIEW_STATE_POSITION_VALID_BIT;
inline constexpr XrSpaceLocationFlags kValidLocation =
    XR_SPACE_LOCATION_ORIENTATION_VALID_BIT | XR_SPACE_LOCATION_POSITION_VALID_BIT;

inline bool CheckXr(XrResult result, const char* operation) {
    if (result == XR_SUCCESS) {
        return true;
    }
    char message[160]{};
    std::snprintf(message, sizeof(message), "%s returned OpenXR result %d.", operation,
                  static_cast<int>(result));
    Log(message);
    return false;
}

inline bool CheckD3D(HRESULT result, const char* operation) {
    if (SUCCEEDED(result)) {
        return true;
    }
    char message[160]{};
    std::snprintf(message, sizeof(message), "%s returned HRESULT 0x%08lX.", operation,
                  static_cast<unsigned long>(result));
    Log(message);
    return false;
}

inline bool HasCopyDimensions(const D3D12_RESOURCE_DESC& desc, std::uint32_t width, std::uint32_t height) {
    return desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D && desc.Width == width &&
           desc.Height == height && desc.DepthOrArraySize == 1 && desc.MipLevels == 1 &&
           desc.SampleDesc.Count == 1 && desc.SampleDesc.Quality == 0;
}

inline bool HasEyeDimensions(const D3D12_RESOURCE_DESC& desc, const XrExtent2Di& extent) {
    return extent.width > 0 && extent.height > 0 &&
           HasCopyDimensions(desc, static_cast<std::uint32_t>(extent.width),
                             static_cast<std::uint32_t>(extent.height));
}

inline bool HasAcceptedEyeDimensions(const D3D12_RESOURCE_DESC& desc, const XrExtent2Di& eyeExtent,
                                     std::uint32_t desktopWidth, std::uint32_t desktopHeight) {
    if (HasEyeDimensions(desc, eyeExtent) || HasCopyDimensions(desc, desktopWidth, desktopHeight)) {
        return true;
    }
    const auto aligned = ComputeXrRenderExtent(eyeExtent);
    return aligned.width > 0 && aligned.height > 0 && HasEyeDimensions(desc, aligned);
}

inline bool HasValidRenderDimensions(const D3D12_RESOURCE_DESC& desc) {
    return desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D &&
           desc.Width > 0 && desc.Width <= 8192 && desc.Height > 0 && desc.Height <= 8192 &&
           desc.DepthOrArraySize == 1 && desc.MipLevels == 1 &&
           desc.SampleDesc.Count == 1 && desc.SampleDesc.Quality == 0;
}

inline bool CompatibleColorFormat(DXGI_FORMAT candidate, DXGI_FORMAT configured) {
    if (candidate == configured) {
        return true;
    }
    const auto candFamily = TypelessFormat(candidate);
    const auto confFamily = TypelessFormat(configured);
    if (candFamily == DXGI_FORMAT_UNKNOWN || confFamily == DXGI_FORMAT_UNKNOWN) {
        return false;
    }
    if (candFamily == confFamily) {
        return true;
    }
    const auto is8BitSdr = [](DXGI_FORMAT family) {
        return family == DXGI_FORMAT_R8G8B8A8_TYPELESS || family == DXGI_FORMAT_B8G8R8A8_TYPELESS;
    };
    return is8BitSdr(candFamily) && is8BitSdr(confFamily);
}

inline ComPtr<IUnknown> ComIdentity(IUnknown* object) {
    ComPtr<IUnknown> identity;
    object->QueryInterface(IID_PPV_ARGS(identity.GetAddressOf()));
    return identity;
}

inline bool SupportsStereoSourceState(const D3D12_RESOURCE_DESC& desc, D3D12_RESOURCE_STATES state) {
    constexpr auto shaderRead = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE |
                                D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    constexpr auto readStates = shaderRead | D3D12_RESOURCE_STATE_COPY_SOURCE;
    switch (state) {
    case D3D12_RESOURCE_STATE_COMMON:
    case D3D12_RESOURCE_STATE_COPY_DEST:
        return true;
    case D3D12_RESOURCE_STATE_RENDER_TARGET:
        return (desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) != 0;
    case D3D12_RESOURCE_STATE_UNORDERED_ACCESS:
        return (desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) != 0;
    default:
        return (state & ~readStates) == 0 &&
               ((state & shaderRead) == 0 || (desc.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) == 0);
    }
}

inline bool SupportsStereoDepthSourceState(const D3D12_RESOURCE_DESC& desc,
                                           D3D12_RESOURCE_STATES state) {
    constexpr auto shaderRead = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE |
                                D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    constexpr auto readStates = D3D12_RESOURCE_STATE_DEPTH_READ | shaderRead |
                                D3D12_RESOURCE_STATE_COPY_SOURCE;
    switch (state) {
    case D3D12_RESOURCE_STATE_COMMON:
    case D3D12_RESOURCE_STATE_COPY_DEST:
        return true;
    case D3D12_RESOURCE_STATE_DEPTH_WRITE:
        return (desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) != 0;
    default:
        return (state & ~readStates) == 0 &&
               ((state & D3D12_RESOURCE_STATE_DEPTH_READ) == 0 ||
                (desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) != 0) &&
               ((state & shaderRead) == 0 || (desc.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) == 0);
    }
}

inline bool SamePose(const XrPosef& first, const XrPosef& second) {
    return first.orientation.x == second.orientation.x && first.orientation.y == second.orientation.y &&
           first.orientation.z == second.orientation.z && first.orientation.w == second.orientation.w &&
           first.position.x == second.position.x && first.position.y == second.position.y &&
           first.position.z == second.position.z;
}

inline bool SameView(const XrView& first, const XrView& second) {
    return first.type == second.type && first.next == second.next && SamePose(first.pose, second.pose) &&
           first.fov.angleLeft == second.fov.angleLeft && first.fov.angleRight == second.fov.angleRight &&
           first.fov.angleUp == second.fov.angleUp && first.fov.angleDown == second.fov.angleDown;
}

inline D3D12_RESOURCE_BARRIER Transition(ID3D12Resource* texture, D3D12_RESOURCE_STATES before,
                                         D3D12_RESOURCE_STATES after) {
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition.pResource = texture;
    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    barrier.Transition.StateBefore = before;
    barrier.Transition.StateAfter = after;
    return barrier;
}

}  // namespace xr_detail

struct XrSession::Impl {
    enum class CopySourceLifetime { Retained, Borrowed };

    struct Swapchain {
        XrSwapchain handle{XR_NULL_HANDLE};
        XrExtent2Di extent{};
        std::vector<XrSwapchainImageD3D12KHR> images;
        std::optional<std::uint32_t> acquired;
    };

    struct StereoPair {
        std::array<Swapchain, 2> eyes;
        std::array<Swapchain, 2> depthEyes;
        std::array<XrView, 2> views{};
        std::array<float, 2> depthNearZ{};
        std::array<float, 2> depthFarZ{};
        bool hasDepth{};
        bool hasHudCylinder{};
        XrCompositionLayerCylinderKHR hudCylinder{XR_TYPE_COMPOSITION_LAYER_CYLINDER_KHR};
        XrTime displayTime{};
    };

    struct CopyCommands {
        xr_detail::ComPtr<ID3D12CommandAllocator> allocator;
        xr_detail::ComPtr<ID3D12GraphicsCommandList> list;
        // Color, depth, black HUD and gray HUD in this order. Resource
        // reference counts alone cannot protect a texture against reuse.
        std::array<std::shared_ptr<ID3D12Resource>, 4> leases{};
        std::array<xr_detail::ComPtr<ID3D12Resource>, 4> external{};
        std::uint64_t fenceValue{};

        void Retain(std::size_t slot, ID3D12Resource* resource) noexcept {
            if (leases[slot].get() != resource) {
                leases[slot].reset();
                external[slot] = resource;
            }
        }
        void ReleaseSources() noexcept {
            leases = {};
            external = {};
        }
    };

    struct DepthDrawArgs {
        ID3D12Resource* resource{};
        D3D12_RESOURCE_STATES state{D3D12_RESOURCE_STATE_COMMON};
        XrBlitUvRect uvRect{};
        float nearZ{};
        float farZ{};
    };

    struct HudDrawArgs {
        ID3D12Resource* blackResource{};
        ID3D12Resource* grayResource{};
        D3D12_RESOURCE_STATES blackState{D3D12_RESOURCE_STATE_COMMON};
        D3D12_RESOURCE_STATES grayState{D3D12_RESOURCE_STATE_COMMON};
        XrPosef anchor{};
        std::array<XrView, 2> views{};
        std::uint32_t eyeIndex{};
    };

    xr_detail::ComPtr<ID3D12Device> device;
    xr_detail::ComPtr<ID3D12CommandQueue> queue;
    DXGI_FORMAT format{DXGI_FORMAT_UNKNOWN};
    DXGI_FORMAT submissionFormat{DXGI_FORMAT_UNKNOWN};
    DXGI_FORMAT blitSourceView{DXGI_FORMAT_UNKNOWN};
    DXGI_FORMAT depthSubmissionFormat{DXGI_FORMAT_UNKNOWN};
    bool directCopyCompatible{};
    bool depthExtensionEnabled{};
    bool cylinderExtensionEnabled{};
    XrSessionOptions options{};
    XrBlit blit;
    XrDepthBlit depthBlit;
    XrCurvedHud curvedHud;
    std::uint32_t width{};
    std::uint32_t height{};
    std::array<XrExtent2Di, 2> eyeExtents{};
    xr_detail::Clock::time_point retryAfter{};
    xr_detail::Clock::time_point menuRetryAfter{};

    XrInstance instance{XR_NULL_HANDLE};
    XrSystemId systemId{XR_NULL_SYSTEM_ID};
    ::XrSession session{XR_NULL_HANDLE};
    XrSpace localSpace{XR_NULL_HANDLE};
    XrSpace viewSpace{XR_NULL_HANDLE};
    std::array<StereoPair, 2> stereoPairs;
    Swapchain menuSwapchain;
    Swapchain hudSwapchain;
    bool hudSwapchainFailed{};
    std::optional<std::size_t> displayedPair;
    bool running{};
    bool reopen{};
    bool exiting{};
    bool frameBegun{};
    bool canSubmit{};
    bool swapchainsReady{};
    bool depthSwapchainsReady{};
    bool stereoAllocationFailed{};
    bool copyCommandsReady{};
    bool loggedStereo{};
    bool loggedDepthSubmission{};
    bool loggedSymmetricCrop{};
    bool loggedCurvedHud{};
    bool loggedCylinderHud{};
    bool loggedMenu{};
    XrFrameState frameState{XR_TYPE_FRAME_STATE};
    std::optional<XrTime> spaceChange;
    std::optional<StereoFrame> pendingStereo;
    std::uint64_t trackingOrigin{};

    // Three in-flight stereo frames, with command slots for left and right eyes.
    std::array<CopyCommands, 6> copies;
    xr_detail::ComPtr<ID3D12Fence> fence;
    std::uint64_t lastFence{};
    bool signalFailed{};
    bool warnedSource{};

    bool Open();
    bool CheckGraphicsRequirements(XrSystemId system);
    bool ConfigureComposition(XrSystemId system);
    bool CreateSpace(XrReferenceSpaceType type, XrSpace* space);
    bool SelectColorTransfer();
    bool CreateSwapchains();
    bool CreateSwapchain(Swapchain& swapchain, const XrExtent2Di& extent);
    bool CreateDepthSwapchain(Swapchain& swapchain, const XrExtent2Di& extent);
    bool PrepareHudSwapchain(std::uint32_t hudWidth, std::uint32_t hudHeight);
    void DestroySwapchain(Swapchain& swapchain);
    bool CreateCopyCommands();
    void RecordDirectCopy(ID3D12GraphicsCommandList* commands, ID3D12Resource* destination,
                          ID3D12Resource* source, D3D12_RESOURCE_STATES sourceState);
    void Close();
    void DrainCopies();
    void InvalidateSource();
    void ReleaseCopyCommands();
    void ReleaseStereoSwapchains();
    void ReleaseSubmission();
    void UpdateSourceFormat(DXGI_FORMAT newFormat, std::uint32_t newWidth, std::uint32_t newHeight);

    void PollEvents();
    void SessionStateChanged(XrSessionState state);
    bool CheckSession(XrResult result, const char* operation);
    std::optional<StereoFrame> BeginTrackedFrame();
    std::optional<StereoFrame> BeginStereoFrame(std::uint64_t serial);
    std::optional<StereoFrame> SampleNextStereoViews(std::uint64_t serial);
    bool PrepareTransfer();
    bool PrepareStereoSubmission();
    std::optional<XrExtent2Di> GetMenuExtent();
    bool PrepareMenuSubmission();
    bool EndStereoFrame(const StereoFrame& frame, const StereoFrame& rendered,
                        const std::array<EyeRenderSource, 2>& sources, bool repeatOnMissing,
                        const HudOverlaySource* hudOverlay = nullptr,
                        const XrPosef* hudAnchor = nullptr,
                        const std::array<EyeDepthSource, 2>* depthSources = nullptr);
    bool EndMenuFrame(const StereoFrame& frame, ID3D12Resource* presentedMenu,
                      const XrPosef* menuAnchor = nullptr);
    bool MatchesPendingStereoFrame(const StereoFrame& frame) const;
    bool HasUnchangedStereoFrame(const StereoFrame& frame) const;
    bool ValidateStereoSources(const StereoFrame& frame, const std::array<EyeRenderSource, 2>& sources) const;
    bool ValidateStereoDepthSources(const std::array<EyeDepthSource, 2>* depthSources) const;
    bool ValidateHudOverlay(const HudOverlaySource* hudOverlay) const;
    bool FinishFrame(const StereoPair* pair = nullptr, const XrCompositionLayerQuad* quad = nullptr);
    bool CopyEye(CopyCommands& commands, Swapchain& eye, Swapchain* depthEye, ID3D12Resource* source,
                 D3D12_RESOURCE_STATES sourceState, const XrBlitUvRect& uvRect = {},
                 const HudDrawArgs* hudDraw = nullptr, const DepthDrawArgs* depthDraw = nullptr,
                 bool* outDepthCopied = nullptr);
    bool CopySwapchainImage(CopyCommands& commands, Swapchain& swapchain, Swapchain* depthSwapchain,
                            ID3D12Resource* source, D3D12_RESOURCE_STATES sourceState,
                            CopySourceLifetime lifetime, const XrBlitUvRect& uvRect = {},
                            const HudDrawArgs* hudDraw = nullptr, const DepthDrawArgs* depthDraw = nullptr,
                            bool* outDepthCopied = nullptr);
    std::array<CopyCommands*, 2> GetReadyCopies();
    bool RecordEyeList(CopyCommands& commands, ID3D12Resource* destination, ID3D12Resource* depthDestination,
                       ID3D12Resource* source, D3D12_RESOURCE_STATES sourceState,
                       const XrBlitUvRect& uvRect, const HudDrawArgs* hudDraw,
                       bool hudFadeOnly, ID3D12Resource* hudCylinderDestination,
                       const DepthDrawArgs* depthDraw, bool* outDepthCopied,
                       ID3D12Resource** outRetainedDepth,
                       ID3D12Resource** outRetainedHudBlack,
                       ID3D12Resource** outRetainedHudGray);
    bool CopyStereoPairBatched(std::array<CopyCommands*, 2> commands, StereoPair& pair,
                               const std::array<EyeRenderSource, 2>& sources,
                               const std::array<XrBlitUvRect, 2>& uvs,
                               const std::array<HudDrawArgs, 2>* hudDraws,
                               bool useCylinderHud,
                               const std::array<DepthDrawArgs, 2>* depthDraws,
                               std::array<bool, 2>& outDepthCopied,
                               bool& outHudCylinderWritten);
    bool CopyImage(CopyCommands& commands, ID3D12Resource* destination, ID3D12Resource* depthDestination,
                   ID3D12Resource* source, D3D12_RESOURCE_STATES sourceState, CopySourceLifetime lifetime,
                   const XrBlitUvRect& uvRect = {}, const HudDrawArgs* hudDraw = nullptr,
                   const DepthDrawArgs* depthDraw = nullptr, bool* outDepthCopied = nullptr);
    void ClearHistory();
    const StereoPair* RecentPair(XrDuration maxAge) const noexcept;
};

}  // namespace dwvr
