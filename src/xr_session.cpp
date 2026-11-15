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
    DXGI_FORMAT sourceView = DXGI_FORMAT_UNKNOWN;
};

std::optional<ColorTransfer> ChooseColorTransfer(DXGI_FORMAT source,
                                                const std::vector<std::int64_t>& formats) {
    const auto offered = [&formats](DXGI_FORMAT format) {
        return std::find(formats.begin(), formats.end(), static_cast<std::int64_t>(format)) != formats.end();
    };
    if (source == DXGI_FORMAT_R16G16B16A16_FLOAT && offered(source)) {
        return ColorTransfer{source};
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
        return ColorTransfer{sourceSrgb};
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
    struct EyeSwapchain {
        XrSwapchain handle{XR_NULL_HANDLE};
        std::vector<XrSwapchainImageD3D12KHR> images;
        std::optional<std::uint32_t> acquired;
        XrView view{};
        XrTime displayTime{};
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
    XrBlit blit;
    std::uint32_t width{};
    std::uint32_t height{};
    Clock::time_point retryAfter{};

    XrInstance instance{XR_NULL_HANDLE};
    ::XrSession session{XR_NULL_HANDLE};
    XrSpace localSpace{XR_NULL_HANDLE};
    XrSpace viewSpace{XR_NULL_HANDLE};
    std::array<EyeSwapchain, 2> eyes;
    bool running{};
    bool reopen{};
    bool exiting{};
    bool frameBegun{};
    bool canSubmit{};
    bool submissionInitialized{};
    bool loggedStereo{};
    std::uint32_t loggedCopiedEyes{};
    XrFrameState frameState{XR_TYPE_FRAME_STATE};
    std::optional<XrTime> spaceChange;
    std::optional<EyeFrame> pendingEye;
    std::uint32_t nextEye{};
    std::uint64_t trackingOrigin{};

    std::array<CopyCommands, 3> copies;
    ComPtr<ID3D12Fence> fence;
    std::uint64_t lastFence{};
    bool signalFailed{};
    bool warnedSource{};

    bool Open();
    bool CheckGraphicsRequirements(XrSystemId system);
    bool ConfigureComposition(XrSystemId system);
    bool CreateSpace(XrReferenceSpaceType type, XrSpace* space);
    bool CreateSwapchains();
    bool CreateEyeSwapchain(EyeSwapchain& eye);
    bool CreateCopyCommands();
    void RecordDirectCopy(ID3D12GraphicsCommandList* commands, ID3D12Resource* destination,
                          ID3D12Resource* source);
    void Close();
    void DrainCopies();

    void PollEvents();
    void SessionStateChanged(XrSessionState state);
    bool CheckSession(XrResult result, const char* operation);
    std::optional<EyeFrame> BeginFrame();
    bool PrepareStereoSubmission();
    void EndFrame(ID3D12Resource* renderedEye);
    bool CopyEye(EyeSwapchain& eye, ID3D12Resource* source);
    CopyCommands* GetCopyCommands();
    bool CopyImage(CopyCommands& commands, ID3D12Resource* destination, ID3D12Resource* source);
    void ClearHistory();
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
    XrSystemId system{XR_NULL_SYSTEM_ID};
    if (!CheckXr(xrGetSystem(instance, &systemInfo, &system), "xrGetSystem") ||
        !CheckGraphicsRequirements(system)) {
        return false;
    }

    XrGraphicsBindingD3D12KHR binding{XR_TYPE_GRAPHICS_BINDING_D3D12_KHR};
    binding.device = device.Get();
    binding.queue = queue.Get();
    XrSessionCreateInfo sessionInfo{XR_TYPE_SESSION_CREATE_INFO};
    sessionInfo.next = &binding;
    sessionInfo.systemId = system;
    return CheckXr(xrCreateSession(instance, &sessionInfo, &session), "xrCreateSession") &&
           CreateSpace(XR_REFERENCE_SPACE_TYPE_LOCAL, &localSpace) &&
           CreateSpace(XR_REFERENCE_SPACE_TYPE_VIEW, &viewSpace) &&
           ConfigureComposition(system);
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
    canSubmit = TypelessFormat(format) != DXGI_FORMAT_UNKNOWN &&
        std::all_of(views.begin(), views.end(), [this](const auto& view) {
            return width <= view.maxImageRectWidth && height <= view.maxImageRectHeight;
        });
    return true;
}

bool XrSession::Impl::CreateSwapchains() {
    std::uint32_t count{};
    if (!CheckXr(xrEnumerateSwapchainFormats(session, 0, &count, nullptr), "xrEnumerateSwapchainFormats")) {
        return false;
    }
    std::vector<std::int64_t> formats(count);
    if (!CheckXr(xrEnumerateSwapchainFormats(session, count, &count, formats.data()), "xrEnumerateSwapchainFormats")) {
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

    for (auto& eye : eyes) {
        if (!CreateEyeSwapchain(eye)) {
            return false;
        }
    }
    return true;
}

bool XrSession::Impl::CreateEyeSwapchain(EyeSwapchain& eye) {
    XrSwapchainCreateInfo info{XR_TYPE_SWAPCHAIN_CREATE_INFO};
    info.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT;
    if (blitSourceView == DXGI_FORMAT_UNKNOWN) {
        info.usageFlags |= XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT;
    }
    info.format = submissionFormat;
    info.sampleCount = 1;
    info.width = width;
    info.height = height;
    info.faceCount = 1;
    info.arraySize = 1;
    info.mipCount = 1;
    if (!CheckXr(xrCreateSwapchain(session, &info, &eye.handle), "xrCreateSwapchain")) {
        return false;
    }

    std::uint32_t count{};
    if (!CheckXr(xrEnumerateSwapchainImages(eye.handle, 0, &count, nullptr), "xrEnumerateSwapchainImages") ||
        count == 0) {
        return false;
    }
    eye.images.assign(count, XrSwapchainImageD3D12KHR{XR_TYPE_SWAPCHAIN_IMAGE_D3D12_KHR});
    auto* images = reinterpret_cast<XrSwapchainImageBaseHeader*>(eye.images.data());
    if (!CheckXr(xrEnumerateSwapchainImages(eye.handle, count, &count, images), "xrEnumerateSwapchainImages")) {
        return false;
    }
    for (const auto& image : eye.images) {
        const auto desc = image.texture ? image.texture->GetDesc() : D3D12_RESOURCE_DESC{};
        // OpenXR exposes typed swapchain formats but D3D12 images may have
        // corresponding typeless storage. D3D12 permits same-family copies.
        if (!HasCopyDimensions(desc, width, height) ||
            (desc.Format != submissionFormat && desc.Format != TypelessFormat(submissionFormat)) ||
            (desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) == 0) {
            Log("An OpenXR swapchain texture is incompatible with the selected color path.");
            return false;
        }
    }
    return true;
}

bool XrSession::Impl::CreateCopyCommands() {
    if (!CheckD3D(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(fence.GetAddressOf())),
                  "CreateFence")) {
        return false;
    }
    const auto nodeMask = queue->GetDesc().NodeMask;
    if (blitSourceView != DXGI_FORMAT_UNKNOWN &&
        !blit.Initialize(device.Get(), nodeMask, TypelessFormat(format), blitSourceView, submissionFormat,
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

void XrSession::Impl::Close() {
    EndFrame(nullptr);
    DrainCopies();
    for (auto& eye : eyes) {
        if (eye.handle != XR_NULL_HANDLE) {
            CheckXr(xrDestroySwapchain(eye.handle), "xrDestroySwapchain");
        }
        eye = {};
    }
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
    copies = {};
    blit = {};
    submissionFormat = DXGI_FORMAT_UNKNOWN;
    blitSourceView = DXGI_FORMAT_UNKNOWN;
    fence.Reset();
    lastFence = 0;
    signalFailed = false;
    running = false;
    reopen = false;
    canSubmit = false;
    submissionInitialized = false;
    loggedStereo = false;
    loggedCopiedEyes = 0;
    spaceChange.reset();
    nextEye = 0;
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
    for (auto& eye : eyes) {
        eye.displayTime = 0;
    }
    nextEye = 0;
}

std::optional<EyeFrame> XrSession::Impl::BeginFrame() {
    if (frameBegun) {
        EndFrame(nullptr);
    }
    PollEvents();
    if (reopen || exiting) {
        Close();
        return std::nullopt;
    }
    if (!running) {
        return std::nullopt;
    }

    XrFrameWaitInfo wait{XR_TYPE_FRAME_WAIT_INFO};
    if (!CheckSession(xrWaitFrame(session, &wait, &frameState), "xrWaitFrame")) {
        return std::nullopt;
    }
    XrFrameBeginInfo begin{XR_TYPE_FRAME_BEGIN_INFO};
    const auto beginResult = xrBeginFrame(session, &begin);
    if (beginResult != XR_FRAME_DISCARDED && !CheckSession(beginResult, "xrBeginFrame")) {
        reopen = true;
        return std::nullopt;
    }
    frameBegun = true;
    if (frameState.shouldRender == XR_FALSE) {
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
    EyeFrame result{};
    result.eye = nextEye;
    result.trackingOrigin = trackingOrigin;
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
    pendingEye = result;
    return result;
}

XrSession::Impl::CopyCommands* XrSession::Impl::GetCopyCommands() {
    const auto completed = fence->GetCompletedValue();
    if (completed == std::numeric_limits<std::uint64_t>::max()) {
        Log("The D3D12 device was removed while copying to OpenXR.");
        reopen = true;
        return nullptr;
    }
    CopyCommands* ready = nullptr;
    for (auto& copy : copies) {
        if (copy.fenceValue <= completed) {
            copy.source.Reset();
            if (!ready) {
                ready = &copy;
            }
        }
    }
    return ready;
}

void XrSession::Impl::RecordDirectCopy(ID3D12GraphicsCommandList* commands,
                                     ID3D12Resource* destination, ID3D12Resource* source) {
    // XR_KHR_D3D12_enable requires RENDER_TARGET when the color image is
    // handed off in either direction. The game back buffer comes from Present.
    std::array transitions{
        Transition(source, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_SOURCE),
        Transition(destination, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_DEST),
    };
    commands->ResourceBarrier(static_cast<UINT>(transitions.size()), transitions.data());
    commands->CopyResource(destination, source);
    for (auto& barrier : transitions) {
        std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
    }
    commands->ResourceBarrier(static_cast<UINT>(transitions.size()), transitions.data());
}

bool XrSession::Impl::CopyImage(CopyCommands& commands, ID3D12Resource* destination, ID3D12Resource* source) {
    if (!CheckD3D(commands.allocator->Reset(), "ID3D12CommandAllocator::Reset") ||
        !CheckD3D(commands.list->Reset(commands.allocator.Get(), nullptr), "ID3D12GraphicsCommandList::Reset")) {
        reopen = true;
        return false;
    }

    if (blitSourceView == DXGI_FORMAT_UNKNOWN) {
        RecordDirectCopy(commands.list.Get(), destination, source);
    } else {
        const auto commandSlot = static_cast<UINT>(&commands - copies.data());
        blit.Record(commands.list.Get(), commandSlot, destination, source);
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
    return true;
}

bool XrSession::Impl::CopyEye(EyeSwapchain& eye, ID3D12Resource* source) {
    const auto desc = source->GetDesc();
    if (!HasCopyDimensions(desc, width, height) || desc.Format != format) {
        if (!warnedSource) {
            Log("Skipped an OpenXR frame because the game back buffer changed format or dimensions.");
            warnedSource = true;
        }
        return false;
    }
    auto* commands = GetCopyCommands();
    if (!commands) {
        return false;
    }
    if (!eye.acquired) {
        XrSwapchainImageAcquireInfo acquire{XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
        std::uint32_t index{};
        if (!CheckSession(xrAcquireSwapchainImage(eye.handle, &acquire, &index), "xrAcquireSwapchainImage")) {
            return false;
        }
        eye.acquired = index;
    }
    XrSwapchainImageWaitInfo wait{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
    wait.timeout = std::clamp(frameState.predictedDisplayPeriod / 2, XrDuration{0}, kMaxImageWait);
    const auto waitResult = xrWaitSwapchainImage(eye.handle, &wait);
    if (waitResult == XR_TIMEOUT_EXPIRED) {
        return false;
    }
    if (!CheckSession(waitResult, "xrWaitSwapchainImage")) {
        reopen = true;
        return false;
    }

    // Releasing any new image supersedes the old image, even if copying fails.
    eye.displayTime = 0;
    const auto index = *eye.acquired;
    const bool validIndex = index < eye.images.size();
    if (!validIndex) {
        Log("The OpenXR runtime acquired an unknown swapchain image index.");
        reopen = true;
    }
    const bool copied = validIndex && CopyImage(*commands, eye.images[index].texture, source);
    XrSwapchainImageReleaseInfo release{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
    if (!CheckSession(xrReleaseSwapchainImage(eye.handle, &release), "xrReleaseSwapchainImage")) {
        reopen = true;
        return false;
    }
    eye.acquired.reset();
    return copied;
}

bool XrSession::Impl::PrepareStereoSubmission() {
    if (!frameBegun || !pendingEye || reopen || !canSubmit) {
        return false;
    }
    if (!submissionInitialized) {
        canSubmit = CreateSwapchains() && CreateCopyCommands();
        submissionInitialized = true;
        if (canSubmit) {
            char message[180]{};
            std::snprintf(message, sizeof(message), "OpenXR selected DXGI %u -> %u via %s.",
                          static_cast<unsigned>(format), static_cast<unsigned>(submissionFormat),
                          blitSourceView == DXGI_FORMAT_UNKNOWN ? "direct copy" : "color blit");
            Log(message);
        }
    }
    return canSubmit;
}

void XrSession::Impl::EndFrame(ID3D12Resource* renderedEye) {
    if (!frameBegun) {
        return;
    }
    std::array<XrCompositionLayerProjectionView, 2> views;
    views.fill(XrCompositionLayerProjectionView{XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW});
    XrCompositionLayerProjection projection{XR_TYPE_COMPOSITION_LAYER_PROJECTION};
    projection.space = localSpace;
    projection.viewCount = static_cast<std::uint32_t>(views.size());
    projection.views = views.data();
    const auto* layer = reinterpret_cast<const XrCompositionLayerBaseHeader*>(&projection);

    XrFrameEndInfo info{XR_TYPE_FRAME_END_INFO};
    info.displayTime = frameState.predictedDisplayTime;
    info.environmentBlendMode = kBlendMode;
    if (renderedEye && PrepareStereoSubmission()) {
        const auto eyeIndex = pendingEye->eye;
        auto& eye = eyes[eyeIndex];
        if (CopyEye(eye, renderedEye)) {
            const auto eyeBit = 1U << eyeIndex;
            if ((loggedCopiedEyes & eyeBit) == 0) {
                loggedCopiedEyes |= eyeBit;
                Log(eyeIndex == 0 ? "Copied a game-rendered left eye to OpenXR."
                                  : "Copied a game-rendered right eye to OpenXR.");
            }
            eye.view = pendingEye->views[eyeIndex];
            eye.displayTime = info.displayTime;
            nextEye = eyeIndex ^ 1U;
            const auto period = std::clamp(frameState.predictedDisplayPeriod, XrDuration{1}, kMaxCachedAge);
            const auto maxAge = std::min(period * 3, kMaxCachedAge);
            const auto& other = eyes[nextEye];
            // Use each image's own pose and FOV. The other eye's swapchain
            // still references the image it most recently released.
            if (other.displayTime > 0 && other.displayTime <= info.displayTime &&
                info.displayTime - other.displayTime <= maxAge) {
                for (std::size_t i = 0; i < views.size(); ++i) {
                    views[i].pose = eyes[i].view.pose;
                    views[i].fov = eyes[i].view.fov;
                    views[i].subImage.swapchain = eyes[i].handle;
                    views[i].subImage.imageRect.extent.width = static_cast<std::int32_t>(width);
                    views[i].subImage.imageRect.extent.height = static_cast<std::int32_t>(height);
                }
                info.layerCount = 1;
                info.layers = &layer;
            }
        }
    }

    frameBegun = false;
    pendingEye.reset();
    if (CheckSession(xrEndFrame(session, &info), "xrEndFrame") && info.layerCount != 0 && !loggedStereo) {
        loggedStereo = true;
        Log("OpenXR accepted a stereo projection layer with two game-rendered eye images.");
    }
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
    if (!impl_ || impl_->device.Get() != device || impl_->queue.Get() != queue || impl_->format != format ||
        impl_->width != width || impl_->height != height) {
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

void XrSession::EndFrame(ID3D12Resource* renderedEye) {
    if (impl_) {
        impl_->EndFrame(renderedEye);
    }
}

void XrSession::Reset() {
    if (impl_) {
        impl_->Close();
        impl_.reset();
    }
}

}  // namespace dwvr
