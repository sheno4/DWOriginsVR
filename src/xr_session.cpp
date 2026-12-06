#include "xr_session.hpp"

#include "log.hpp"
#include "xr_blit.hpp"

#ifndef XR_USE_GRAPHICS_API_D3D12
#define XR_USE_GRAPHICS_API_D3D12
#endif
#include <openxr/openxr_platform.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <limits>
#include <string>
#include <vector>
#include <wrl/client.h>

namespace dwvr {
namespace {

using Microsoft::WRL::ComPtr;
using Clock = std::chrono::steady_clock;

constexpr auto kViewConfiguration = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
constexpr auto kBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
constexpr auto kRetryDelay = std::chrono::seconds(2);
constexpr XrDuration kMaxImageWait = 5'000'000;
constexpr XrDuration kMaxCachedAge = 60'000'000;
constexpr float kMenuDistanceMeters = 1.4f;
constexpr float kMenuMaxWidthMeters = 1.6f;
constexpr float kMenuMaxHeightMeters = 0.95f;
constexpr XrViewStateFlags kValidViews =
    XR_VIEW_STATE_ORIENTATION_VALID_BIT | XR_VIEW_STATE_POSITION_VALID_BIT;
constexpr XrSpaceLocationFlags kValidLocation =
    XR_SPACE_LOCATION_ORIENTATION_VALID_BIT | XR_SPACE_LOCATION_POSITION_VALID_BIT;

bool CheckXr(XrResult result, const char* operation) {
    if (result == XR_SUCCESS) {
        return true;
    }
    char message[160]{};
    std::snprintf(message, sizeof(message), "%s returned OpenXR result %d.", operation,
                  static_cast<int>(result));
    Log(message);
    return false;
}

bool CheckD3D(HRESULT result, const char* operation) {
    if (SUCCEEDED(result)) {
        return true;
    }
    char message[160]{};
    std::snprintf(message, sizeof(message), "%s returned HRESULT 0x%08lX.", operation,
                  static_cast<unsigned long>(result));
    Log(message);
    return false;
}

DXGI_FORMAT TypelessFormat(DXGI_FORMAT format) {
    switch (format) {
    case DXGI_FORMAT_R8G8B8A8_UNORM:
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
        return DXGI_FORMAT_R8G8B8A8_TYPELESS;
    case DXGI_FORMAT_B8G8R8A8_UNORM:
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
        return DXGI_FORMAT_B8G8R8A8_TYPELESS;
    case DXGI_FORMAT_R10G10B10A2_UNORM:
        return DXGI_FORMAT_R10G10B10A2_TYPELESS;
    case DXGI_FORMAT_R16G16B16A16_FLOAT:
        return DXGI_FORMAT_R16G16B16A16_TYPELESS;
    default:
        return DXGI_FORMAT_UNKNOWN;
    }
}

struct ColorTransfer {
    DXGI_FORMAT target;
    DXGI_FORMAT sourceView;
    bool directCopyCompatible = false;
};

std::optional<ColorTransfer> ChooseColorTransfer(DXGI_FORMAT source,
                                                const std::vector<std::int64_t>& formats) {
    const auto offered = [&formats](DXGI_FORMAT format) {
        return std::find(formats.begin(), formats.end(), static_cast<std::int64_t>(format)) != formats.end();
    };
    if (source == DXGI_FORMAT_R16G16B16A16_FLOAT && offered(source)) {
        return ColorTransfer{source, source, true};
    }

    const auto storage = TypelessFormat(source);
    if (storage != DXGI_FORMAT_B8G8R8A8_TYPELESS && storage != DXGI_FORMAT_R8G8B8A8_TYPELESS) {
        return std::nullopt;
    }
    // The game's 8-bit SDR flip buffers contain sRGB values even when DXGI
    // allocates an UNORM surface. OpenXR interprets the requested typed format.
    const bool bgra = storage == DXGI_FORMAT_B8G8R8A8_TYPELESS;
    const auto sourceSrgb = bgra ? DXGI_FORMAT_B8G8R8A8_UNORM_SRGB : DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
    if (offered(sourceSrgb)) {
        return ColorTransfer{sourceSrgb, sourceSrgb, true};
    }

    const std::array blitTargets{
        bgra ? DXGI_FORMAT_R8G8B8A8_UNORM_SRGB : DXGI_FORMAT_B8G8R8A8_UNORM_SRGB,
        DXGI_FORMAT_R8G8B8A8_UNORM,
        DXGI_FORMAT_B8G8R8A8_UNORM,
    };
    for (const auto target : blitTargets) {
        if (offered(target)) {
            return ColorTransfer{target, sourceSrgb};
        }
    }
    return std::nullopt;
}

bool HasCopyDimensions(const D3D12_RESOURCE_DESC& desc, std::uint32_t width, std::uint32_t height) {
    return desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D && desc.Width == width &&
           desc.Height == height && desc.DepthOrArraySize == 1 && desc.MipLevels == 1 &&
           desc.SampleDesc.Count == 1 && desc.SampleDesc.Quality == 0;
}

bool HasEyeDimensions(const D3D12_RESOURCE_DESC& desc, const XrExtent2Di& extent) {
    return extent.width > 0 && extent.height > 0 &&
           HasCopyDimensions(desc, static_cast<std::uint32_t>(extent.width),
                             static_cast<std::uint32_t>(extent.height));
}

ComPtr<IUnknown> ComIdentity(IUnknown* object) {
    ComPtr<IUnknown> identity;
    object->QueryInterface(IID_PPV_ARGS(identity.GetAddressOf()));
    return identity;
}

bool SupportsStereoSourceState(const D3D12_RESOURCE_DESC& desc, D3D12_RESOURCE_STATES state) {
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

bool SamePose(const XrPosef& first, const XrPosef& second) {
    return first.orientation.x == second.orientation.x && first.orientation.y == second.orientation.y &&
           first.orientation.z == second.orientation.z && first.orientation.w == second.orientation.w &&
           first.position.x == second.position.x && first.position.y == second.position.y &&
           first.position.z == second.position.z;
}

bool SameView(const XrView& first, const XrView& second) {
    return first.type == second.type && first.next == second.next && SamePose(first.pose, second.pose) &&
           first.fov.angleLeft == second.fov.angleLeft && first.fov.angleRight == second.fov.angleRight &&
           first.fov.angleUp == second.fov.angleUp && first.fov.angleDown == second.fov.angleDown;
}

D3D12_RESOURCE_BARRIER Transition(ID3D12Resource* texture, D3D12_RESOURCE_STATES before,
                                  D3D12_RESOURCE_STATES after) {
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition.pResource = texture;
    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    barrier.Transition.StateBefore = before;
    barrier.Transition.StateAfter = after;
    return barrier;
}

}  // namespace

struct XrSession::Impl {
    enum class Mode { None, Alternating, SameFrame };
    enum class CopySourceLifetime { Retained, Borrowed };

    struct Swapchain {
        XrSwapchain handle{XR_NULL_HANDLE};
        XrExtent2Di extent{};
        std::vector<XrSwapchainImageD3D12KHR> images;
        std::optional<std::uint32_t> acquired;
    };

    struct StereoPair {
        std::array<Swapchain, 2> eyes;
        std::array<XrView, 2> views{};
        XrTime displayTime{};
    };

    struct IncompletePair {
        EyeFrame poses;
        XrTime displayTime;
        std::uint64_t present;
    };

    struct CopyCommands {
        ComPtr<ID3D12CommandAllocator> allocator;
        ComPtr<ID3D12GraphicsCommandList> list;
        ComPtr<ID3D12Resource> source;
        std::uint64_t fenceValue{};
    };

    ComPtr<ID3D12Device> device;
    ComPtr<ID3D12CommandQueue> queue;
    DXGI_FORMAT format{DXGI_FORMAT_UNKNOWN};
    DXGI_FORMAT submissionFormat{DXGI_FORMAT_UNKNOWN};
    DXGI_FORMAT blitSourceView{DXGI_FORMAT_UNKNOWN};
    bool directCopyCompatible{};
    XrBlit blit;
    std::uint32_t width{};
    std::uint32_t height{};
    std::array<XrExtent2Di, 2> eyeExtents{};
    Clock::time_point retryAfter{};
    Clock::time_point menuRetryAfter{};

    XrInstance instance{XR_NULL_HANDLE};
    XrSystemId systemId{XR_NULL_SYSTEM_ID};
    ::XrSession session{XR_NULL_HANDLE};
    XrSpace localSpace{XR_NULL_HANDLE};
    XrSpace viewSpace{XR_NULL_HANDLE};
    std::array<StereoPair, 2> stereoPairs;
    Swapchain menuSwapchain;
    std::optional<std::size_t> displayedPair;
    std::optional<IncompletePair> incompletePair;
    Mode mode{Mode::None};
    bool running{};
    bool reopen{};
    bool exiting{};
    bool frameBegun{};
    bool canSubmit{};
    bool swapchainsReady{};
    bool stereoAllocationFailed{};
    bool copyCommandsReady{};
    bool loggedStereo{};
    bool loggedSymmetricCrop{};
    bool loggedMenu{};
    std::uint32_t loggedCopiedEyes{};
    XrFrameState frameState{XR_TYPE_FRAME_STATE};
    std::optional<XrTime> spaceChange;
    std::optional<EyeFrame> pendingEye;
    std::optional<StereoFrame> pendingStereo;
    std::uint64_t trackingOrigin{};

    // Three in-flight stereo pairs, with one command slot per eye.
    std::array<CopyCommands, 6> copies;
    ComPtr<ID3D12Fence> fence;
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
    void SetMode(Mode requested);
    std::optional<StereoFrame> BeginTrackedFrame();
    std::optional<EyeFrame> BeginFrame();
    std::optional<StereoFrame> BeginStereoFrame(std::uint64_t serial);
    std::optional<StereoFrame> SampleNextStereoViews(std::uint64_t serial);
    bool PrepareTransfer();
    bool PrepareStereoSubmission();
    std::optional<XrExtent2Di> GetMenuExtent();
    bool PrepareMenuSubmission();
    void EndFrame(ID3D12Resource* renderedEye, std::uint64_t present = 0);
    bool EndStereoFrame(const StereoFrame& frame, const StereoFrame& rendered,
                        const std::array<EyeRenderSource, 2>& sources, bool repeatOnMissing);
    bool EndMenuFrame(const StereoFrame& frame, ID3D12Resource* presentedMenu);
    bool MatchesPendingStereoFrame(const StereoFrame& frame) const;
    bool HasUnchangedStereoFrame(const StereoFrame& frame) const;
    bool ValidateStereoSources(const StereoFrame& frame, const std::array<EyeRenderSource, 2>& sources) const;
    bool FinishFrame(const StereoPair* pair = nullptr, const XrCompositionLayerQuad* menu = nullptr);
    bool CopyEye(CopyCommands& commands, Swapchain& eye, ID3D12Resource* source,
                 D3D12_RESOURCE_STATES sourceState, const XrBlitUvRect& uvRect = {});
    bool CopySwapchainImage(CopyCommands& commands, Swapchain& swapchain, ID3D12Resource* source,
                            D3D12_RESOURCE_STATES sourceState, CopySourceLifetime lifetime,
                            const XrBlitUvRect& uvRect = {});
    std::array<CopyCommands*, 2> GetReadyCopies();
    bool CopyImage(CopyCommands& commands, ID3D12Resource* destination, ID3D12Resource* source,
                   D3D12_RESOURCE_STATES sourceState, CopySourceLifetime lifetime,
                   const XrBlitUvRect& uvRect = {});
    void ClearHistory();
    const StereoPair* RecentPair(XrDuration maxAge) const noexcept;
};

bool XrSession::Impl::Open() {
    const char* extension = XR_KHR_D3D12_ENABLE_EXTENSION_NAME;
    XrInstanceCreateInfo instanceInfo{XR_TYPE_INSTANCE_CREATE_INFO};
    std::snprintf(instanceInfo.applicationInfo.applicationName,
                  sizeof(instanceInfo.applicationInfo.applicationName), "DWOriginsVR");
    instanceInfo.applicationInfo.applicationVersion = 1;
    instanceInfo.applicationInfo.apiVersion = XR_MAKE_VERSION(1, 0, 0);
    instanceInfo.enabledExtensionCount = 1;
    instanceInfo.enabledExtensionNames = &extension;
    if (!CheckXr(xrCreateInstance(&instanceInfo, &instance), "xrCreateInstance")) {
        return false;
    }
    XrInstanceProperties runtime{XR_TYPE_INSTANCE_PROPERTIES};
    if (CheckXr(xrGetInstanceProperties(instance, &runtime), "xrGetInstanceProperties")) {
        char message[XR_MAX_RUNTIME_NAME_SIZE + 80]{};
        std::snprintf(message, sizeof(message), "OpenXR runtime %s %u.%u.%u.",
                      runtime.runtimeName, static_cast<unsigned>(XR_VERSION_MAJOR(runtime.runtimeVersion)),
                      static_cast<unsigned>(XR_VERSION_MINOR(runtime.runtimeVersion)),
                      static_cast<unsigned>(XR_VERSION_PATCH(runtime.runtimeVersion)));
        Log(message);
    }

    XrSystemGetInfo systemInfo{XR_TYPE_SYSTEM_GET_INFO};
    systemInfo.formFactor = XR_FORM_FACTOR_HEAD_MOUNTED_DISPLAY;
    if (!CheckXr(xrGetSystem(instance, &systemInfo, &systemId), "xrGetSystem") ||
        !CheckGraphicsRequirements(systemId)) {
        return false;
    }

    XrGraphicsBindingD3D12KHR binding{XR_TYPE_GRAPHICS_BINDING_D3D12_KHR};
    binding.device = device.Get();
    binding.queue = queue.Get();
    XrSessionCreateInfo sessionInfo{XR_TYPE_SESSION_CREATE_INFO};
    sessionInfo.next = &binding;
    sessionInfo.systemId = systemId;
    return CheckXr(xrCreateSession(instance, &sessionInfo, &session), "xrCreateSession") &&
           CreateSpace(XR_REFERENCE_SPACE_TYPE_LOCAL, &localSpace) &&
           CreateSpace(XR_REFERENCE_SPACE_TYPE_VIEW, &viewSpace) &&
           ConfigureComposition(systemId);
}

bool XrSession::Impl::CheckGraphicsRequirements(XrSystemId system) {
    PFN_xrVoidFunction function{};
    if (!CheckXr(xrGetInstanceProcAddr(instance, "xrGetD3D12GraphicsRequirementsKHR", &function),
                 "xrGetInstanceProcAddr(xrGetD3D12GraphicsRequirementsKHR)") || !function) {
        return false;
    }
    const auto getRequirements = reinterpret_cast<PFN_xrGetD3D12GraphicsRequirementsKHR>(function);
    XrGraphicsRequirementsD3D12KHR requirements{XR_TYPE_GRAPHICS_REQUIREMENTS_D3D12_KHR};
    if (!CheckXr(getRequirements(instance, system, &requirements), "xrGetD3D12GraphicsRequirementsKHR")) {
        return false;
    }

    const LUID adapter = device->GetAdapterLuid();
    if (adapter.LowPart != requirements.adapterLuid.LowPart ||
        adapter.HighPart != requirements.adapterLuid.HighPart) {
        Log("The game GPU adapter differs from the adapter required by OpenXR.");
        return false;
    }

    D3D12_FEATURE_DATA_FEATURE_LEVELS levels{};
    levels.NumFeatureLevels = 1;
    levels.pFeatureLevelsRequested = &requirements.minFeatureLevel;
    if (!CheckD3D(device->CheckFeatureSupport(D3D12_FEATURE_FEATURE_LEVELS, &levels,
                                              static_cast<UINT>(sizeof(levels))),
                  "CheckFeatureSupport(D3D12_FEATURE_FEATURE_LEVELS)")) {
        return false;
    }
    if (levels.MaxSupportedFeatureLevel < requirements.minFeatureLevel) {
        Log("The game device cannot use the D3D12 feature level required by OpenXR.");
        return false;
    }
    return true;
}

bool XrSession::Impl::CreateSpace(XrReferenceSpaceType type, XrSpace* space) {
    XrReferenceSpaceCreateInfo info{XR_TYPE_REFERENCE_SPACE_CREATE_INFO};
    info.referenceSpaceType = type;
    info.poseInReferenceSpace.orientation.w = 1.0f;
    return CheckXr(xrCreateReferenceSpace(session, &info, space), "xrCreateReferenceSpace");
}

bool XrSession::Impl::ConfigureComposition(XrSystemId system) {
    std::uint32_t count{};
    if (!CheckXr(xrEnumerateEnvironmentBlendModes(instance, system, kViewConfiguration, 0, &count, nullptr),
                 "xrEnumerateEnvironmentBlendModes")) {
        return false;
    }
    std::vector<XrEnvironmentBlendMode> blendModes(count);
    if (!CheckXr(xrEnumerateEnvironmentBlendModes(instance, system, kViewConfiguration, count, &count,
                                                  blendModes.data()),
                 "xrEnumerateEnvironmentBlendModes") ||
        std::find(blendModes.begin(), blendModes.end(), kBlendMode) == blendModes.end()) {
        Log("The OpenXR runtime did not offer opaque stereo composition.");
        return false;
    }

    std::array<XrViewConfigurationView, 2> views;
    views.fill(XrViewConfigurationView{XR_TYPE_VIEW_CONFIGURATION_VIEW});
    if (!CheckXr(xrEnumerateViewConfigurationViews(instance, system, kViewConfiguration,
                                                   static_cast<std::uint32_t>(views.size()), &count, views.data()),
                 "xrEnumerateViewConfigurationViews") || count != views.size()) {
        return false;
    }
    constexpr auto maxExtent = static_cast<std::uint32_t>(std::numeric_limits<std::int32_t>::max());
    for (std::size_t i = 0; i < views.size(); ++i) {
        const auto& view = views[i];
        const auto eyeWidth = std::min({view.recommendedImageRectWidth, view.maxImageRectWidth, maxExtent});
        const auto eyeHeight = std::min({view.recommendedImageRectHeight, view.maxImageRectHeight, maxExtent});
        if (eyeWidth == 0 || eyeHeight == 0) {
            Log("The OpenXR runtime provided an invalid recommended eye resolution.");
            return false;
        }
        eyeExtents[i] = {static_cast<std::int32_t>(eyeWidth), static_cast<std::int32_t>(eyeHeight)};
    }
    canSubmit = TypelessFormat(format) != DXGI_FORMAT_UNKNOWN;
    return true;
}

bool XrSession::Impl::SelectColorTransfer() {
    std::uint32_t count{};
    if (!CheckSession(xrEnumerateSwapchainFormats(session, 0, &count, nullptr), "xrEnumerateSwapchainFormats")) {
        return false;
    }
    std::vector<std::int64_t> formats(count);
    if (!CheckSession(xrEnumerateSwapchainFormats(session, count, &count, formats.data()),
                      "xrEnumerateSwapchainFormats")) {
        return false;
    }
    std::string offered = "OpenXR offered swapchain DXGI formats:";
    for (const auto available : formats) {
        offered += ' ';
        offered += std::to_string(available);
    }
    Log(offered.c_str());

    const auto transfer = ChooseColorTransfer(format, formats);
    if (!transfer) {
        Log("The OpenXR runtime has no supported color path for the game back buffer.");
        return false;
    }
    submissionFormat = transfer->target;
    blitSourceView = transfer->sourceView;
    directCopyCompatible = transfer->directCopyCompatible;
    return true;
}

bool XrSession::Impl::CreateSwapchains() {
    for (auto& pair : stereoPairs) {
        for (std::size_t i = 0; i < pair.eyes.size(); ++i) {
            if (!CreateSwapchain(pair.eyes[i], eyeExtents[i])) {
                return false;
            }
        }
    }
    return true;
}

bool XrSession::Impl::CreateSwapchain(Swapchain& swapchain, const XrExtent2Di& extent) {
    XrSwapchainCreateInfo info{XR_TYPE_SWAPCHAIN_CREATE_INFO};
    info.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT;
    if (directCopyCompatible) {
        info.usageFlags |= XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT;
    }
    info.format = submissionFormat;
    info.sampleCount = 1;
    info.width = static_cast<std::uint32_t>(extent.width);
    info.height = static_cast<std::uint32_t>(extent.height);
    info.faceCount = 1;
    info.arraySize = 1;
    info.mipCount = 1;
    if (!CheckSession(xrCreateSwapchain(session, &info, &swapchain.handle), "xrCreateSwapchain")) {
        return false;
    }

    std::uint32_t count{};
    if (!CheckSession(xrEnumerateSwapchainImages(swapchain.handle, 0, &count, nullptr),
                      "xrEnumerateSwapchainImages") || count == 0) {
        return false;
    }
    swapchain.images.assign(count, XrSwapchainImageD3D12KHR{XR_TYPE_SWAPCHAIN_IMAGE_D3D12_KHR});
    auto* images = reinterpret_cast<XrSwapchainImageBaseHeader*>(swapchain.images.data());
    if (!CheckSession(xrEnumerateSwapchainImages(swapchain.handle, count, &count, images),
                      "xrEnumerateSwapchainImages")) {
        return false;
    }
    for (const auto& image : swapchain.images) {
        const auto desc = image.texture ? image.texture->GetDesc() : D3D12_RESOURCE_DESC{};
        // OpenXR exposes typed swapchain formats but D3D12 images may have
        // corresponding typeless storage. D3D12 permits same-family copies.
        if (!HasCopyDimensions(desc, info.width, info.height) ||
            (desc.Format != submissionFormat && desc.Format != TypelessFormat(submissionFormat)) ||
            (desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) == 0) {
            Log("An OpenXR swapchain texture is incompatible with the selected color path.");
            return false;
        }
    }
    swapchain.extent = extent;
    return true;
}

void XrSession::Impl::DestroySwapchain(Swapchain& swapchain) {
    if (swapchain.handle != XR_NULL_HANDLE) {
        CheckXr(xrDestroySwapchain(swapchain.handle), "xrDestroySwapchain");
    }
    swapchain = {};
}

bool XrSession::Impl::CreateCopyCommands() {
    if (!CheckD3D(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(fence.GetAddressOf())),
                  "CreateFence")) {
        return false;
    }
    const auto nodeMask = queue->GetDesc().NodeMask;
    if (!blit.Initialize(device.Get(), nodeMask, TypelessFormat(format), blitSourceView, submissionFormat,
                         width, height, static_cast<UINT>(copies.size()))) {
        return false;
    }
    for (auto& copy : copies) {
        if (!CheckD3D(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
                                                     IID_PPV_ARGS(copy.allocator.GetAddressOf())),
                      "CreateCommandAllocator") ||
            !CheckD3D(device->CreateCommandList(nodeMask, D3D12_COMMAND_LIST_TYPE_DIRECT, copy.allocator.Get(), nullptr,
                                                IID_PPV_ARGS(copy.list.GetAddressOf())),
                      "CreateCommandList") ||
            !CheckD3D(copy.list->Close(), "ID3D12GraphicsCommandList::Close")) {
            return false;
        }
    }
    return true;
}

void XrSession::Impl::DrainCopies() {
    if (!fence || FAILED(device->GetDeviceRemovedReason())) {
        return;
    }
    if (signalFailed) {
        const auto nextFence = lastFence + 1;
        if (CheckD3D(queue->Signal(fence.Get(), nextFence), "ID3D12CommandQueue::Signal during shutdown")) {
            lastFence = nextFence;
        }
    }
    if (fence->GetCompletedValue() < lastFence) {
        // The runtime owns the destination images. Finish all enqueued copies
        // before destroying their swapchains or releasing the game buffers.
        CheckD3D(fence->SetEventOnCompletion(lastFence, nullptr), "ID3D12Fence::SetEventOnCompletion");
    }
}

void XrSession::Impl::InvalidateSource() {
    SetMode(Mode::None);
    DrainCopies();
    for (auto& copy : copies) {
        copy.source.Reset();
    }
    stereoAllocationFailed = false;
    menuRetryAfter = {};
}

void XrSession::Impl::ReleaseStereoSwapchains() {
    ClearHistory();
    for (auto& pair : stereoPairs) {
        for (auto& eye : pair.eyes) {
            DestroySwapchain(eye);
        }
    }
    swapchainsReady = false;
}

void XrSession::Impl::ReleaseSubmission() {
    ReleaseCopyCommands();
    ReleaseStereoSwapchains();
    DestroySwapchain(menuSwapchain);
    submissionFormat = DXGI_FORMAT_UNKNOWN;
    blitSourceView = DXGI_FORMAT_UNKNOWN;
    directCopyCompatible = false;
    canSubmit = false;
}

void XrSession::Impl::ReleaseCopyCommands() {
    InvalidateSource();
    copies = {};
    blit = {};
    fence.Reset();
    lastFence = 0;
    signalFailed = false;
    copyCommandsReady = false;
    loggedStereo = false;
    loggedSymmetricCrop = false;
    loggedMenu = false;
    loggedCopiedEyes = 0;
    warnedSource = false;
}

void XrSession::Impl::UpdateSourceFormat(DXGI_FORMAT newFormat, std::uint32_t newWidth,
                                         std::uint32_t newHeight) {
    if (format == newFormat) {
        ReleaseCopyCommands();
        DestroySwapchain(menuSwapchain);
    } else {
        ReleaseSubmission();
    }
    format = newFormat;
    width = newWidth;
    height = newHeight;
    canSubmit = TypelessFormat(format) != DXGI_FORMAT_UNKNOWN;
}

void XrSession::Impl::Close() {
    ReleaseSubmission();
    if (viewSpace != XR_NULL_HANDLE) {
        CheckXr(xrDestroySpace(viewSpace), "xrDestroySpace(VIEW)");
        viewSpace = XR_NULL_HANDLE;
    }
    if (localSpace != XR_NULL_HANDLE) {
        CheckXr(xrDestroySpace(localSpace), "xrDestroySpace(LOCAL)");
        localSpace = XR_NULL_HANDLE;
    }
    if (session != XR_NULL_HANDLE) {
        CheckXr(xrDestroySession(session), "xrDestroySession");
        session = XR_NULL_HANDLE;
    }
    if (instance != XR_NULL_HANDLE) {
        CheckXr(xrDestroyInstance(instance), "xrDestroyInstance");
        instance = XR_NULL_HANDLE;
    }
    systemId = XR_NULL_SYSTEM_ID;
    running = false;
    reopen = false;
    spaceChange.reset();
    retryAfter = Clock::now() + kRetryDelay;
}

bool XrSession::Impl::CheckSession(XrResult result, const char* operation) {
    if (result == XR_SESSION_LOSS_PENDING || result == XR_ERROR_SESSION_LOST ||
        result == XR_ERROR_INSTANCE_LOST || result == XR_ERROR_RUNTIME_FAILURE) {
        reopen = true;
    }
    return CheckXr(result, operation);
}

void XrSession::Impl::PollEvents() {
    while (!reopen && !exiting) {
        XrEventDataBuffer event{XR_TYPE_EVENT_DATA_BUFFER};
        const auto result = xrPollEvent(instance, &event);
        if (result == XR_EVENT_UNAVAILABLE || !CheckSession(result, "xrPollEvent")) {
            return;
        }
        switch (event.type) {
        case XR_TYPE_EVENT_DATA_SESSION_STATE_CHANGED: {
            const auto& change = reinterpret_cast<const XrEventDataSessionStateChanged&>(event);
            if (change.session == session) {
                SessionStateChanged(change.state);
            }
            break;
        }
        case XR_TYPE_EVENT_DATA_REFERENCE_SPACE_CHANGE_PENDING: {
            const auto& change = reinterpret_cast<const XrEventDataReferenceSpaceChangePending&>(event);
            if (change.session == session && change.referenceSpaceType == XR_REFERENCE_SPACE_TYPE_LOCAL) {
                ClearHistory();
                spaceChange = change.changeTime;
            }
            break;
        }
        case XR_TYPE_EVENT_DATA_INSTANCE_LOSS_PENDING:
            reopen = true;
            break;
        case XR_TYPE_EVENT_DATA_EVENTS_LOST:
            ClearHistory();
            Log("The OpenXR runtime discarded pending events.");
            break;
        default:
            break;
        }
    }
}

void XrSession::Impl::SessionStateChanged(XrSessionState state) {
    switch (state) {
    case XR_SESSION_STATE_READY:
        if (!running) {
            XrSessionBeginInfo info{XR_TYPE_SESSION_BEGIN_INFO};
            info.primaryViewConfigurationType = kViewConfiguration;
            running = CheckSession(xrBeginSession(session, &info), "xrBeginSession");
            reopen = !running;
            ClearHistory();
        }
        break;
    case XR_SESSION_STATE_STOPPING:
        if (running) {
            reopen = !CheckSession(xrEndSession(session), "xrEndSession");
            running = false;
            ClearHistory();
        }
        break;
    case XR_SESSION_STATE_EXITING:
        exiting = true;
        break;
    case XR_SESSION_STATE_LOSS_PENDING:
        reopen = true;
        break;
    default:
        break;
    }
}

void XrSession::Impl::ClearHistory() {
    displayedPair.reset();
    incompletePair.reset();
}

const XrSession::Impl::StereoPair* XrSession::Impl::RecentPair(XrDuration maxAge) const noexcept {
    if (!displayedPair) {
        return nullptr;
    }
    const auto& pair = stereoPairs[*displayedPair];
    const auto age = frameState.predictedDisplayTime - pair.displayTime;
    return age >= 0 && age <= maxAge ? &pair : nullptr;
}

void XrSession::Impl::SetMode(Mode requested) {
    if (mode != requested) {
        FinishFrame();
        ClearHistory();
        loggedStereo = false;
        loggedSymmetricCrop = false;
        mode = requested;
    }
}

std::optional<StereoFrame> XrSession::Impl::BeginTrackedFrame() {
    PollEvents();
    if (reopen || exiting) {
        Close();
        return std::nullopt;
    }
    if (!running) {
        return std::nullopt;
    }

    XrFrameWaitInfo wait{XR_TYPE_FRAME_WAIT_INFO};
    const auto waitResult = xrWaitFrame(session, &wait, &frameState);
    if (!CheckSession(waitResult, "xrWaitFrame") && waitResult != XR_SESSION_LOSS_PENDING) {
        return std::nullopt;
    }
    XrFrameBeginInfo begin{XR_TYPE_FRAME_BEGIN_INFO};
    const auto beginResult = xrBeginFrame(session, &begin);
    frameBegun = XR_SUCCEEDED(beginResult);
    if (beginResult != XR_FRAME_DISCARDED && !CheckSession(beginResult, "xrBeginFrame")) {
        reopen = true;
        return std::nullopt;
    }
    if (reopen || frameState.shouldRender == XR_FALSE) {
        return std::nullopt;
    }
    if (spaceChange && frameState.predictedDisplayTime >= *spaceChange) {
        ClearHistory();
        spaceChange.reset();
        ++trackingOrigin;
    }

    XrViewLocateInfo locate{XR_TYPE_VIEW_LOCATE_INFO};
    locate.viewConfigurationType = kViewConfiguration;
    locate.displayTime = frameState.predictedDisplayTime;
    locate.space = localSpace;
    XrViewState state{XR_TYPE_VIEW_STATE};
    StereoFrame result{};
    result.predictedDisplayTime = frameState.predictedDisplayTime;
    result.trackingOrigin = trackingOrigin;
    result.renderExtents = eyeExtents;
    result.views.fill(XrView{XR_TYPE_VIEW});
    std::uint32_t count{};
    if (!CheckSession(xrLocateViews(session, &locate, &state, static_cast<std::uint32_t>(result.views.size()),
                                    &count, result.views.data()),
                      "xrLocateViews") ||
        count != result.views.size() || (state.viewStateFlags & kValidViews) != kValidViews) {
        return std::nullopt;
    }
    XrSpaceLocation head{XR_TYPE_SPACE_LOCATION};
    if (!CheckSession(xrLocateSpace(viewSpace, localSpace, locate.displayTime, &head), "xrLocateSpace(VIEW)") ||
        (head.locationFlags & kValidLocation) != kValidLocation) {
        return std::nullopt;
    }
    result.head = head.pose;
    return result;
}

std::optional<EyeFrame> XrSession::Impl::BeginFrame() {
    SetMode(Mode::Alternating);
    EndFrame(nullptr);
    const auto sample = BeginTrackedFrame();
    if (!sample) {
        return std::nullopt;
    }
    EyeFrame result{0, sample->trackingOrigin, sample->head, sample->views};
    if (incompletePair) {
        const auto period = std::clamp(frameState.predictedDisplayPeriod, XrDuration{1}, kMaxCachedAge);
        const auto age = sample->predictedDisplayTime - incompletePair->displayTime;
        if (age > 0 && age <= std::min(period * 3, kMaxCachedAge)) {
            // Draw the other eye from the same tracking sample as the first.
            result = incompletePair->poses;
            result.eye = 1;
        } else {
            incompletePair.reset();
        }
    }
    pendingEye = result;
    return result;
}

std::optional<StereoFrame> XrSession::Impl::BeginStereoFrame(std::uint64_t serial) {
    SetMode(Mode::SameFrame);
    FinishFrame();
    auto sample = BeginTrackedFrame();
    if (!sample) {
        FinishFrame();
        return std::nullopt;
    }
    sample->serial = serial;
    pendingStereo = sample;
    return sample;
}

std::optional<StereoFrame> XrSession::Impl::SampleNextStereoViews(std::uint64_t serial) {
    if (session == XR_NULL_HANDLE || !running || reopen || exiting ||
        frameState.shouldRender == XR_FALSE || frameState.predictedDisplayTime <= 0) {
        return std::nullopt;
    }
    const auto period = std::clamp(frameState.predictedDisplayPeriod, XrDuration{1}, kMaxCachedAge);
    const auto targetTime = frameState.predictedDisplayTime + period;

    XrViewLocateInfo locate{XR_TYPE_VIEW_LOCATE_INFO};
    locate.viewConfigurationType = kViewConfiguration;
    locate.displayTime = targetTime;
    locate.space = localSpace;
    XrViewState state{XR_TYPE_VIEW_STATE};
    StereoFrame result{};
    result.serial = serial;
    result.predictedDisplayTime = targetTime;
    result.trackingOrigin = trackingOrigin;
    result.renderExtents = eyeExtents;
    result.views.fill(XrView{XR_TYPE_VIEW});
    std::uint32_t count{};
    if (!CheckSession(xrLocateViews(session, &locate, &state, static_cast<std::uint32_t>(result.views.size()),
                                    &count, result.views.data()),
                      "xrLocateViews(next)") ||
        count != result.views.size() || (state.viewStateFlags & kValidViews) != kValidViews) {
        return std::nullopt;
    }
    XrSpaceLocation head{XR_TYPE_SPACE_LOCATION};
    if (!CheckSession(xrLocateSpace(viewSpace, localSpace, targetTime, &head), "xrLocateSpace(VIEW, next)") ||
        (head.locationFlags & kValidLocation) != kValidLocation) {
        return std::nullopt;
    }
    result.head = head.pose;
    return result;
}

std::array<XrSession::Impl::CopyCommands*, 2> XrSession::Impl::GetReadyCopies() {
    const auto completed = fence->GetCompletedValue();
    if (completed == std::numeric_limits<std::uint64_t>::max()) {
        Log("The D3D12 device was removed while copying to OpenXR.");
        reopen = true;
        return {};
    }
    std::array<CopyCommands*, 2> ready{};
    std::size_t count{};
    for (auto& copy : copies) {
        if (copy.fenceValue <= completed) {
            copy.source.Reset();
            if (count < ready.size()) {
                ready[count++] = &copy;
            }
        }
    }
    return ready;
}

void XrSession::Impl::RecordDirectCopy(ID3D12GraphicsCommandList* commands,
                                      ID3D12Resource* destination, ID3D12Resource* source,
                                      D3D12_RESOURCE_STATES sourceState) {
    // XR_KHR_D3D12_enable requires RENDER_TARGET when the color image is
    // handed off in either direction.
    std::array transitions{
        Transition(destination, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_DEST),
        Transition(source, sourceState, D3D12_RESOURCE_STATE_COPY_SOURCE),
    };
    const UINT count = sourceState == D3D12_RESOURCE_STATE_COPY_SOURCE ? 1 : 2;
    commands->ResourceBarrier(count, transitions.data());
    commands->CopyResource(destination, source);
    for (auto& barrier : transitions) {
        std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
    }
    commands->ResourceBarrier(count, transitions.data());
}

bool XrSession::Impl::CopyImage(CopyCommands& commands, ID3D12Resource* destination, ID3D12Resource* source,
                               D3D12_RESOURCE_STATES sourceState, CopySourceLifetime lifetime,
                               const XrBlitUvRect& uvRect) {
    if (!CheckD3D(commands.allocator->Reset(), "ID3D12CommandAllocator::Reset") ||
        !CheckD3D(commands.list->Reset(commands.allocator.Get(), nullptr), "ID3D12GraphicsCommandList::Reset")) {
        reopen = true;
        return false;
    }

    const auto sourceDesc = source->GetDesc();
    const bool needsCrop = !IsIdentityUvRect(uvRect);
    const bool matchesStaging = HasCopyDimensions(sourceDesc, width, height);
    if (directCopyCompatible && (!needsCrop || !matchesStaging) &&
        HasCopyDimensions(destination->GetDesc(), static_cast<std::uint32_t>(sourceDesc.Width), sourceDesc.Height)) {
        RecordDirectCopy(commands.list.Get(), destination, source, sourceState);
    } else {
        const auto commandSlot = static_cast<UINT>(&commands - copies.data());
        blit.Record(commands.list.Get(), commandSlot, destination, source, sourceState, uvRect);
    }

    if (!CheckD3D(commands.list->Close(), "ID3D12GraphicsCommandList::Close")) {
        reopen = true;
        return false;
    }

    commands.source = source;
    ID3D12CommandList* list = commands.list.Get();
    queue->ExecuteCommandLists(1, &list);
    const auto value = lastFence + 1;
    if (!CheckD3D(queue->Signal(fence.Get(), value), "ID3D12CommandQueue::Signal")) {
        signalFailed = true;
        reopen = true;
        return false;
    }
    commands.fenceValue = value;
    lastFence = value;
    if (lifetime == CopySourceLifetime::Borrowed) {
        // Katana can replace its flip-model swapchain after Present. Finish
        // all GPU access to its borrowed backbuffer while the caller owns it.
        if (!CheckD3D(fence->SetEventOnCompletion(value, nullptr), "Wait for borrowed game backbuffer copy") ||
            !CheckD3D(device->GetDeviceRemovedReason(), "Complete borrowed game backbuffer copy")) {
            reopen = true;
            return false;
        }
        commands.source.Reset();
    }
    return true;
}

bool XrSession::Impl::CopyEye(CopyCommands& commands, Swapchain& eye, ID3D12Resource* source,
                             D3D12_RESOURCE_STATES sourceState, const XrBlitUvRect& uvRect) {
    const auto desc = source->GetDesc();
    const bool nativeExtent = mode == Mode::SameFrame && directCopyCompatible && HasEyeDimensions(desc, eye.extent);
    if ((!nativeExtent && !HasCopyDimensions(desc, width, height)) || desc.Format != format) {
        if (!warnedSource) {
            Log("Skipped an OpenXR frame because its source size or format has no compatible transfer path.");
            warnedSource = true;
        }
        return false;
    }
    return CopySwapchainImage(commands, eye, source, sourceState, CopySourceLifetime::Retained, uvRect);
}

bool XrSession::Impl::CopySwapchainImage(CopyCommands& commands, Swapchain& swapchain, ID3D12Resource* source,
                                        D3D12_RESOURCE_STATES sourceState, CopySourceLifetime lifetime,
                                        const XrBlitUvRect& uvRect) {
    if (!swapchain.acquired) {
        XrSwapchainImageAcquireInfo acquire{XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
        std::uint32_t index{};
        if (!CheckSession(xrAcquireSwapchainImage(swapchain.handle, &acquire, &index), "xrAcquireSwapchainImage")) {
            return false;
        }
        swapchain.acquired = index;
    }
    XrSwapchainImageWaitInfo wait{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
    wait.timeout = std::clamp(frameState.predictedDisplayPeriod / 2, XrDuration{0}, kMaxImageWait);
    const auto waitResult = xrWaitSwapchainImage(swapchain.handle, &wait);
    if (waitResult == XR_TIMEOUT_EXPIRED) {
        return false;
    }
    if (!CheckSession(waitResult, "xrWaitSwapchainImage")) {
        reopen = true;
        return false;
    }

    const auto index = *swapchain.acquired;
    const bool validIndex = index < swapchain.images.size();
    if (!validIndex) {
        Log("The OpenXR runtime acquired an unknown swapchain image index.");
        reopen = true;
    }
    const bool copied = validIndex && CopyImage(commands, swapchain.images[index].texture, source, sourceState,
                                                lifetime, uvRect);
    XrSwapchainImageReleaseInfo release{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
    if (!CheckSession(xrReleaseSwapchainImage(swapchain.handle, &release), "xrReleaseSwapchainImage")) {
        reopen = true;
        return false;
    }
    swapchain.acquired.reset();
    return copied;
}

bool XrSession::Impl::PrepareTransfer() {
    if (reopen || !canSubmit) {
        return false;
    }
    if (!copyCommandsReady) {
        try {
            if ((submissionFormat == DXGI_FORMAT_UNKNOWN && !SelectColorTransfer()) || !CreateCopyCommands()) {
                ReleaseSubmission();
                return false;
            }
        } catch (...) {
            ReleaseSubmission();
            throw;
        }
        copyCommandsReady = true;
    }
    return true;
}

bool XrSession::Impl::PrepareStereoSubmission() {
    if (!frameBegun || (!pendingEye && !pendingStereo) || stereoAllocationFailed || !PrepareTransfer()) {
        return false;
    }
    if (!swapchainsReady) {
        try {
            if (!CreateSwapchains()) {
                ReleaseStereoSwapchains();
                stereoAllocationFailed = true;
                return false;
            }
        } catch (...) {
            ReleaseStereoSwapchains();
            stereoAllocationFailed = true;
            FinishFrame();
            throw;
        }
        swapchainsReady = true;
        char message[200]{};
        std::snprintf(message, sizeof(message),
                      "OpenXR eyes %dx%d and %dx%d from game %ux%u, DXGI %u -> %u.",
                      eyeExtents[0].width, eyeExtents[0].height, eyeExtents[1].width, eyeExtents[1].height,
                      width, height, static_cast<unsigned>(format), static_cast<unsigned>(submissionFormat));
        Log(message);
    }
    return true;
}

std::optional<XrExtent2Di> XrSession::Impl::GetMenuExtent() {
    PFN_xrVoidFunction function{};
    if (!CheckXr(xrGetInstanceProcAddr(instance, "xrGetSystemProperties", &function),
                 "xrGetInstanceProcAddr(xrGetSystemProperties)") || !function) {
        return std::nullopt;
    }
    const auto getProperties = reinterpret_cast<PFN_xrGetSystemProperties>(function);
    XrSystemProperties properties{XR_TYPE_SYSTEM_PROPERTIES};
    if (!CheckSession(getProperties(instance, systemId, &properties), "xrGetSystemProperties")) {
        return std::nullopt;
    }

    auto menuWidth = std::min(width, properties.graphicsProperties.maxSwapchainImageWidth);
    auto menuHeight = std::min(height, properties.graphicsProperties.maxSwapchainImageHeight);
    if (menuWidth == 0 || menuHeight == 0) {
        Log("The OpenXR runtime reported an invalid maximum menu swapchain extent.");
        return std::nullopt;
    }
    if (std::uint64_t{menuWidth} * height <= std::uint64_t{menuHeight} * width) {
        menuHeight = std::max(1U, static_cast<std::uint32_t>(std::uint64_t{menuWidth} * height / width));
    } else {
        menuWidth = std::max(1U, static_cast<std::uint32_t>(std::uint64_t{menuHeight} * width / height));
    }
    return XrExtent2Di{static_cast<std::int32_t>(menuWidth), static_cast<std::int32_t>(menuHeight)};
}

bool XrSession::Impl::PrepareMenuSubmission() {
    if (Clock::now() < menuRetryAfter || !PrepareTransfer()) {
        return false;
    }
    if (menuSwapchain.handle != XR_NULL_HANDLE) {
        return true;
    }
    try {
        const auto extent = GetMenuExtent();
        if (extent && CreateSwapchain(menuSwapchain, *extent)) {
            return true;
        }
    } catch (...) {
        DestroySwapchain(menuSwapchain);
        menuRetryAfter = Clock::now() + kRetryDelay;
        throw;
    }
    DestroySwapchain(menuSwapchain);
    menuRetryAfter = Clock::now() + kRetryDelay;
    return false;
}

void XrSession::Impl::EndFrame(ID3D12Resource* renderedEye, std::uint64_t present) {
    if (!frameBegun || mode != Mode::Alternating) {
        return;
    }
    const auto displayTime = frameState.predictedDisplayTime;
    if (renderedEye && present != 0 && PrepareStereoSubmission()) {
        const auto writePair = displayedPair ? 1 - *displayedPair : 0;
        auto& pair = stereoPairs[writePair];
        const auto eyeIndex = pendingEye->eye;
        const bool followsLeft = incompletePair && present == incompletePair->present + 1;
        auto* commands = eyeIndex == 0 || followsLeft ? GetReadyCopies()[0] : nullptr;
        const auto uvRect = ComputeSymmetricFovUvRect(pendingEye->views[eyeIndex].fov);
        if (commands && CopyEye(*commands, pair.eyes[eyeIndex], renderedEye, D3D12_RESOURCE_STATE_PRESENT, uvRect)) {
            const auto eyeBit = 1U << eyeIndex;
            if ((loggedCopiedEyes & eyeBit) == 0) {
                loggedCopiedEyes |= eyeBit;
                Log(eyeIndex == 0 ? "Copied a game-rendered left eye to OpenXR."
                                  : "Copied a game-rendered right eye to OpenXR.");
            }
            if (eyeIndex == 0) {
                incompletePair = IncompletePair{*pendingEye, displayTime, present};
            } else {
                pair.views = pendingEye->views;
                pair.displayTime = incompletePair->displayTime;
                displayedPair = writePair;
            }
        }
    }
    if (pendingEye && pendingEye->eye == 1) {
        incompletePair.reset();
    }
    FinishFrame(pendingEye ? RecentPair(kMaxCachedAge) : nullptr);
}

bool XrSession::Impl::ValidateStereoSources(const StereoFrame& frame,
                                          const std::array<EyeRenderSource, 2>& sources) const {
    const auto epoch = sources[0].sceneEpoch;
    if (epoch == 0 || sources[1].sceneEpoch != epoch) {
        return false;
    }

    const auto boundQueue = ComIdentity(queue.Get());
    const auto boundDevice = ComIdentity(device.Get());
    if (!boundQueue || !boundDevice) {
        return false;
    }

    std::array<ComPtr<IUnknown>, 2> resources;
    for (std::size_t eye = 0; eye < sources.size(); ++eye) {
        const auto& source = sources[eye];
        if (!source.resource || !source.producerQueue || source.subresource != 0 ||
            source.frameSerial != frame.serial || source.eye != eye ||
            ComIdentity(source.producerQueue).Get() != boundQueue.Get()) {
            return false;
        }
        const auto desc = source.resource->GetDesc();
        if ((!HasEyeDimensions(desc, frame.renderExtents[eye]) && !HasCopyDimensions(desc, width, height)) ||
            desc.Format != format ||
            !SupportsStereoSourceState(desc, source.sourceState)) {
            return false;
        }
        ComPtr<ID3D12Device> resourceDevice;
        if (FAILED(source.resource->GetDevice(IID_PPV_ARGS(resourceDevice.GetAddressOf()))) || !resourceDevice ||
            ComIdentity(resourceDevice.Get()).Get() != boundDevice.Get()) {
            return false;
        }
        resources[eye] = ComIdentity(source.resource);
        if (!resources[eye]) {
            return false;
        }
    }
    return resources[0].Get() != resources[1].Get();
}

bool XrSession::Impl::MatchesPendingStereoFrame(const StereoFrame& frame) const {
    return frameBegun && pendingStereo && frame.serial == pendingStereo->serial &&
           frame.predictedDisplayTime == pendingStereo->predictedDisplayTime &&
           frame.trackingOrigin == pendingStereo->trackingOrigin;
}

bool XrSession::Impl::HasUnchangedStereoFrame(const StereoFrame& frame) const {
    return SamePose(frame.head, pendingStereo->head) &&
        std::equal(frame.views.begin(), frame.views.end(), pendingStereo->views.begin(), SameView) &&
        std::equal(frame.renderExtents.begin(), frame.renderExtents.end(),
                   pendingStereo->renderExtents.begin(), [](const XrExtent2Di& a, const XrExtent2Di& b) {
                       return a.width == b.width && a.height == b.height;
                   });
}

bool XrSession::Impl::EndStereoFrame(const StereoFrame& frame, const StereoFrame& rendered,
                                     const std::array<EyeRenderSource, 2>& sources, bool repeatOnMissing) {
    if (!MatchesPendingStereoFrame(frame)) {
        return false;
    }

    const bool unchanged = HasUnchangedStereoFrame(frame);
    if (unchanged && repeatOnMissing && !sources[0].resource && !sources[1].resource) {
        const auto period = std::clamp(frameState.predictedDisplayPeriod, XrDuration{1}, kMaxCachedAge / 2);
        FinishFrame(RecentPair(period * 2));
        return false;
    }
    const auto writePair = displayedPair ? 1 - *displayedPair : 0;
    auto& pair = stereoPairs[writePair];
    bool copied = false;
    try {
        const bool validRendered = rendered.serial != 0 &&
                                   rendered.trackingOrigin == pendingStereo->trackingOrigin;
        if (unchanged && validRendered && ValidateStereoSources(rendered, sources) && PrepareStereoSubmission()) {
            const auto commands = GetReadyCopies();
            const auto uv0 = ComputeSymmetricFovUvRect(rendered.views[0].fov);
            const auto uv1 = ComputeSymmetricFovUvRect(rendered.views[1].fov);
            copied = commands[1] &&
                     CopyEye(*commands[0], pair.eyes[0], sources[0].resource, sources[0].sourceState, uv0) &&
                     CopyEye(*commands[1], pair.eyes[1], sources[1].resource, sources[1].sourceState, uv1);
            if (copied && !loggedSymmetricCrop) {
                loggedSymmetricCrop = true;
                char message[192]{};
                std::snprintf(message, sizeof(message),
                              "OpenXR symmetric-frustum UV crop L=(%.4f,%.4f)+(%.4f,%.4f) R=(%.4f,%.4f)+(%.4f,%.4f).",
                              uv0.uOffset, uv0.vOffset, uv0.uScale, uv0.vScale,
                              uv1.uOffset, uv1.vOffset, uv1.uScale, uv1.vScale);
                Log(message);
            }
        }
    } catch (...) {
        FinishFrame();
        throw;
    }
    if (!copied) {
        FinishFrame();
        return false;
    }

    pair.views = rendered.views;
    pair.displayTime = pendingStereo->predictedDisplayTime;
    if (!FinishFrame(&pair)) {
        return false;
    }
    displayedPair = writePair;
    return true;
}

bool XrSession::Impl::EndMenuFrame(const StereoFrame& frame, ID3D12Resource* presentedMenu) {
    if (!MatchesPendingStereoFrame(frame)) {
        return false;
    }
    if (!HasUnchangedStereoFrame(frame)) {
        FinishFrame();
        return false;
    }

    // A projection from before the menu must not be reused on return to play.
    ClearHistory();
    bool copied = false;
    try {
        if (presentedMenu) {
            const auto desc = presentedMenu->GetDesc();
            ComPtr<ID3D12Device> resourceDevice;
            const auto boundDevice = ComIdentity(device.Get());
            if (HasCopyDimensions(desc, width, height) && desc.Format == format &&
                SUCCEEDED(presentedMenu->GetDevice(IID_PPV_ARGS(resourceDevice.GetAddressOf()))) && resourceDevice &&
                boundDevice && ComIdentity(resourceDevice.Get()).Get() == boundDevice.Get() && PrepareMenuSubmission()) {
                auto* commands = GetReadyCopies()[0];
                copied = commands && CopySwapchainImage(*commands, menuSwapchain, presentedMenu,
                                                         D3D12_RESOURCE_STATE_PRESENT, CopySourceLifetime::Borrowed);
            }
        }
    } catch (...) {
        FinishFrame();
        throw;
    }
    if (!copied) {
        FinishFrame();
        return false;
    }

    const float aspect = static_cast<float>(width) / static_cast<float>(height);
    XrCompositionLayerQuad menu{XR_TYPE_COMPOSITION_LAYER_QUAD};
    // The back buffer already contains the composited game image.
    menu.layerFlags = 0;
    menu.space = viewSpace;
    menu.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
    menu.subImage.swapchain = menuSwapchain.handle;
    menu.subImage.imageRect.extent = menuSwapchain.extent;
    menu.pose.orientation.w = 1.0f;
    menu.pose.position.z = -kMenuDistanceMeters;
    menu.size = {std::min(kMenuMaxWidthMeters, kMenuMaxHeightMeters * aspect),
                 std::min(kMenuMaxHeightMeters, kMenuMaxWidthMeters / aspect)};
    return FinishFrame(nullptr, &menu);
}

bool XrSession::Impl::FinishFrame(const StereoPair* pair, const XrCompositionLayerQuad* menu) {
    if (!frameBegun) {
        return false;
    }
    std::array<XrCompositionLayerProjectionView, 2> views;
    views.fill(XrCompositionLayerProjectionView{XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW});
    XrCompositionLayerProjection projection{XR_TYPE_COMPOSITION_LAYER_PROJECTION};
    const XrCompositionLayerBaseHeader* layer{};

    XrFrameEndInfo info{XR_TYPE_FRAME_END_INFO};
    info.displayTime = frameState.predictedDisplayTime;
    info.environmentBlendMode = kBlendMode;
    if (pair && !reopen) {
        for (std::size_t i = 0; i < views.size(); ++i) {
            views[i].pose = pair->views[i].pose;
            views[i].fov = pair->views[i].fov;
            views[i].subImage.swapchain = pair->eyes[i].handle;
            views[i].subImage.imageRect.extent = eyeExtents[i];
        }
        projection.space = localSpace;
        projection.viewCount = static_cast<std::uint32_t>(views.size());
        projection.views = views.data();
        layer = reinterpret_cast<const XrCompositionLayerBaseHeader*>(&projection);
    } else if (menu && !reopen) {
        layer = reinterpret_cast<const XrCompositionLayerBaseHeader*>(menu);
    }
    if (layer) {
        info.layerCount = 1;
        info.layers = &layer;
    }

    frameBegun = false;
    pendingEye.reset();
    pendingStereo.reset();
    const bool accepted = CheckSession(xrEndFrame(session, &info), "xrEndFrame");
    if (accepted && layer) {
        if (menu && !loggedMenu) {
            loggedMenu = true;
            Log("OpenXR accepted a head-locked game menu layer.");
        } else if (pair && !loggedStereo) {
            loggedStereo = true;
            Log(mode == Mode::SameFrame ? "OpenXR accepted a same-frame stereo projection layer."
                                        : "OpenXR accepted an alternating-frame stereo projection layer.");
        }
    }
    return accepted && ((!pair && !menu) || layer);
}

XrSession::XrSession() = default;

XrSession::~XrSession() {
    Reset();
}

bool XrSession::Configure(ID3D12Device* device, ID3D12CommandQueue* queue, DXGI_FORMAT format,
                          std::uint32_t width, std::uint32_t height) {
    constexpr auto maxExtent = static_cast<std::uint32_t>(std::numeric_limits<std::int32_t>::max());
    if (!device || !queue || width == 0 || width > maxExtent || height == 0 || height > maxExtent) {
        return false;
    }
    if (!impl_ || impl_->device.Get() != device || impl_->queue.Get() != queue) {
        Reset();
        ComPtr<ID3D12Device> queueDevice;
        if (queue->GetDesc().Type != D3D12_COMMAND_LIST_TYPE_DIRECT ||
            FAILED(queue->GetDevice(IID_PPV_ARGS(queueDevice.GetAddressOf()))) || queueDevice.Get() != device) {
            Log("OpenXR requires the D3D12 DIRECT queue associated with the game device.");
            return false;
        }
        impl_ = std::make_unique<Impl>();
        impl_->device = device;
        impl_->queue = queue;
        impl_->format = format;
        impl_->width = width;
        impl_->height = height;
    } else if (impl_->format != format || impl_->width != width || impl_->height != height) {
        impl_->UpdateSourceFormat(format, width, height);
    }
    if (impl_->exiting) {
        return false;
    }
    if (impl_->reopen) {
        impl_->Close();
    }
    if (impl_->session != XR_NULL_HANDLE) {
        return true;
    }
    if (Clock::now() < impl_->retryAfter) {
        return false;
    }
    try {
        if (impl_->Open()) {
            Log("OpenXR D3D12 stereo session configured.");
            return true;
        }
    } catch (...) {
        impl_->Close();
        throw;
    }
    impl_->Close();
    return false;
}

bool XrSession::NeedsReconfigure() const noexcept {
    return !impl_ || (!impl_->exiting && (impl_->session == XR_NULL_HANDLE || impl_->reopen));
}

std::optional<EyeFrame> XrSession::BeginFrame() {
    return impl_ && impl_->session != XR_NULL_HANDLE ? impl_->BeginFrame() : std::nullopt;
}

bool XrSession::PrepareStereoSubmission() {
    return impl_ && impl_->PrepareStereoSubmission();
}

void XrSession::EndFrame(ID3D12Resource* renderedEye, std::uint64_t present) {
    if (impl_) {
        impl_->EndFrame(renderedEye, present);
    }
}

std::optional<StereoFrame> XrSession::BeginStereoFrame() {
    return impl_ && impl_->session != XR_NULL_HANDLE ? impl_->BeginStereoFrame(++stereoSerial_) : std::nullopt;
}

std::optional<StereoFrame> XrSession::SampleNextStereoViews() {
    return impl_ && impl_->session != XR_NULL_HANDLE ? impl_->SampleNextStereoViews(++stereoSerial_) : std::nullopt;
}

bool XrSession::EndStereoFrame(const StereoFrame& frame, const std::array<EyeRenderSource, 2>& sources,
                               bool repeatOnMissing) {
    return impl_ && impl_->EndStereoFrame(frame, frame, sources, repeatOnMissing);
}

bool XrSession::EndStereoFrame(const StereoFrame& frame, const StereoFrame& rendered,
                               const std::array<EyeRenderSource, 2>& sources, bool repeatOnMissing) {
    return impl_ && impl_->EndStereoFrame(frame, rendered, sources, repeatOnMissing);
}

bool XrSession::EndMenuFrame(const StereoFrame& frame, ID3D12Resource* presentedMenu) {
    return impl_ && impl_->EndMenuFrame(frame, presentedMenu);
}

void XrSession::DiscardStereoHistory() {
    if (impl_) {
        impl_->ClearHistory();
    }
}

void XrSession::InvalidateSource() {
    if (impl_) {
        impl_->InvalidateSource();
        // Replacing a game swapchain may retain the old width, height and
        // format. Allow allocation to recover even if Configure sees no change.
        if (!impl_->copyCommandsReady) {
            impl_->canSubmit = TypelessFormat(impl_->format) != DXGI_FORMAT_UNKNOWN;
        }
    }
}

void XrSession::Reset() {
    if (impl_) {
        impl_->Close();
        impl_.reset();
    }
}

}  // namespace dwvr
