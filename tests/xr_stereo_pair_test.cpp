#include "xr_session.hpp"

#define XR_USE_GRAPHICS_API_D3D12
#include <openxr/openxr_platform.h>

#include <d3d12sdklayers.h>
#include <dxgi1_4.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <optional>
#include <source_location>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace {

using Microsoft::WRL::ComPtr;

constexpr UINT sourceWidth = 32;
constexpr UINT sourceHeight = 24;
constexpr auto sourceFormat = DXGI_FORMAT_R8G8B8A8_UNORM;
constexpr auto targetFormat = DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;

void Require(bool condition, const char* message,
             std::source_location location = std::source_location::current()) {
    if (!condition) {
        throw std::runtime_error(std::to_string(location.line()) + ": " + message);
    }
}

void CheckD3D(HRESULT result, const char* operation) {
    if (FAILED(result)) {
        char message[160]{};
        std::snprintf(message, sizeof(message), "%s returned 0x%08lX", operation,
                      static_cast<unsigned long>(result));
        throw std::runtime_error(message);
    }
}

ComPtr<ID3D12Resource> MakeTexture(ID3D12Device* device, UINT width, UINT height, DXGI_FORMAT format,
                                  D3D12_RESOURCE_STATES state) {
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    heap.CreationNodeMask = heap.VisibleNodeMask = 1;

    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    desc.Width = width;
    desc.Height = height;
    desc.Format = format;
    desc.DepthOrArraySize = desc.MipLevels = 1;
    desc.SampleDesc.Count = 1;
    desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;

    ComPtr<ID3D12Resource> texture;
    CheckD3D(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, state, nullptr,
                                             IID_PPV_ARGS(texture.GetAddressOf())),
             "CreateCommittedResource");
    return texture;
}

struct Gpu {
    ComPtr<ID3D12Device> device;
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12InfoQueue> debugMessages;

    Gpu() {
        ComPtr<ID3D12Debug> debug;
        if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(debug.GetAddressOf())))) {
            debug->EnableDebugLayer();
        }
        ComPtr<IDXGIFactory4> factory;
        ComPtr<IDXGIAdapter> warp;
        CheckD3D(CreateDXGIFactory2(0, IID_PPV_ARGS(factory.GetAddressOf())), "CreateDXGIFactory2");
        CheckD3D(factory->EnumWarpAdapter(IID_PPV_ARGS(warp.GetAddressOf())), "EnumWarpAdapter");
        CheckD3D(D3D12CreateDevice(warp.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(device.GetAddressOf())),
                 "D3D12CreateDevice(WARP)");
        if (debug) {
            CheckD3D(device.As(&debugMessages), "QueryInterface(ID3D12InfoQueue)");
        }
        queue = MakeQueue();
    }

    ComPtr<ID3D12CommandQueue> MakeQueue() const {
        D3D12_COMMAND_QUEUE_DESC desc{};
        desc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        ComPtr<ID3D12CommandQueue> result;
        CheckD3D(device->CreateCommandQueue(&desc, IID_PPV_ARGS(result.GetAddressOf())), "CreateCommandQueue");
        return result;
    }

    void Wait() const {
        ComPtr<ID3D12Fence> fence;
        CheckD3D(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(fence.GetAddressOf())),
                 "CreateFence");
        CheckD3D(queue->Signal(fence.Get(), 1), "Signal");
        const HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        Require(event != nullptr, "CreateEventW failed");
        const auto arm = fence->SetEventOnCompletion(1, event);
        const auto wait = SUCCEEDED(arm) ? WaitForSingleObject(event, 5000) : WAIT_FAILED;
        CloseHandle(event);
        CheckD3D(arm, "SetEventOnCompletion");
        Require(wait == WAIT_OBJECT_0, "WARP work did not finish within five seconds");
        CheckD3D(device->GetDeviceRemovedReason(), "GetDeviceRemovedReason");
    }

    void VerifyRestoredStates(const std::array<dwvr::EyeRenderSource, 2>& sources) const {
        ComPtr<ID3D12CommandAllocator> allocator;
        ComPtr<ID3D12GraphicsCommandList> commands;
        CheckD3D(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
                                                IID_PPV_ARGS(allocator.GetAddressOf())),
                 "CreateCommandAllocator for state probe");
        CheckD3D(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr,
                                           IID_PPV_ARGS(commands.GetAddressOf())),
                 "CreateCommandList for state probe");
        for (const auto& source : sources) {
            D3D12_RESOURCE_BARRIER barrier{};
            barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            barrier.Transition = {source.resource, source.subresource, source.sourceState,
                                  D3D12_RESOURCE_STATE_COPY_DEST};
            commands->ResourceBarrier(1, &barrier);
            std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
            commands->ResourceBarrier(1, &barrier);
        }
        CheckD3D(commands->Close(), "Close state probe");
        ID3D12CommandList* lists[] = {commands.Get()};
        queue->ExecuteCommandLists(1, lists);
        Wait();
    }

    bool CheckDebugMessages() const {
        if (!debugMessages) {
            return false;
        }
        bool clean = true;
        for (UINT64 i = 0; i < debugMessages->GetNumStoredMessages(); ++i) {
            SIZE_T size{};
            CheckD3D(debugMessages->GetMessage(i, nullptr, &size), "GetMessage size");
            std::vector<unsigned char> bytes(size);
            auto* message = reinterpret_cast<D3D12_MESSAGE*>(bytes.data());
            CheckD3D(debugMessages->GetMessage(i, message, &size), "GetMessage");
            if (message->Severity <= D3D12_MESSAGE_SEVERITY_ERROR) {
                std::fprintf(stderr, "D3D12 debug: %s\n", message->pDescription);
                clean = false;
            }
        }
        Require(clean, "D3D12 debug layer reported a resource or command error");
        return true;
    }
};

template <typename Handle>
Handle FakeHandle(UINT_PTR value) {
    return reinterpret_cast<Handle>(value);
}

struct Swapchain {
    ComPtr<ID3D12Resource> image;
    bool acquired{};
    bool waited{};
};

struct Submission {
    XrTime displayTime{};
    std::uint32_t layerCount{};
    XrSpace space{};
    std::uint32_t viewCount{};
    std::array<XrCompositionLayerProjectionView, 2> views{};
    std::optional<XrCompositionLayerQuad> quad;
};

struct Runtime {
    ID3D12Device* device{};
    ID3D12CommandQueue* queue{};
    std::array<Swapchain, 6> swapchains{};
    int swapchainCreates{};
    int swapchainDestroys{};
    int failSwapchainCreate{};
    std::array<UINT, 2> eyeWidth{sourceWidth, sourceWidth};
    std::array<UINT, 2> eyeHeight{sourceHeight, sourceHeight};
    bool pendingReady{true};
    std::optional<XrTime> pendingRecenter;
    bool running{};
    bool waitingToBegin{};
    bool frameOpen{};
    bool orderingError{};
    bool shouldRender{true};
    bool validViews{true};
    XrTime displayTime{100'000'000};
    XrDuration step{10'000'000};
    XrDuration period{20'000'000};
    XrTime viewsSampleTime{};
    XrTime headSampleTime{};
    int waits{};
    int begins{};
    int locateViews{};
    int locateHead{};
    int acquisitions{};
    int imageWaits{};
    int timeoutImageWait{};
    int releases{};
    std::array<XrSwapchain, 2> lastReleases{};
    std::vector<Submission> submissions;
};

Runtime runtime;

XrResult OrderingError() {
    runtime.orderingError = true;
    return XR_ERROR_CALL_ORDER_INVALID;
}

XrPosef PoseFor(XrTime time, float offset) {
    return {{0, 0, 0, 1}, {static_cast<float>(time) / 100'000'000.0f + offset, offset, -offset}};
}

XrFovf FovFor(XrTime time, std::size_t eye) {
    const auto offset = static_cast<float>(time) / 1'000'000'000.0f + static_cast<float>(eye) / 10.0f;
    return {-0.7f - offset, 0.5f + offset, 0.6f, -0.4f};
}

bool Equal(const XrPosef& first, const XrPosef& second) {
    return first.orientation.x == second.orientation.x && first.orientation.y == second.orientation.y &&
           first.orientation.z == second.orientation.z && first.orientation.w == second.orientation.w &&
           first.position.x == second.position.x && first.position.y == second.position.y &&
           first.position.z == second.position.z;
}

bool Equal(const XrFovf& first, const XrFovf& second) {
    return first.angleLeft == second.angleLeft && first.angleRight == second.angleRight &&
           first.angleUp == second.angleUp && first.angleDown == second.angleDown;
}

XrResult XRAPI_CALL GraphicsRequirements(XrInstance, XrSystemId, XrGraphicsRequirementsD3D12KHR* requirements) {
    requirements->adapterLuid = runtime.device->GetAdapterLuid();
    requirements->minFeatureLevel = D3D_FEATURE_LEVEL_11_0;
    return XR_SUCCESS;
}

XrResult XRAPI_CALL SystemProperties(XrInstance, XrSystemId, XrSystemProperties* properties) {
    properties->graphicsProperties = {2'048, 2'048, 2};
    return XR_SUCCESS;
}

}  // namespace

namespace dwvr {

void Log(const char* message) noexcept {
    std::fprintf(stderr, "%s\n", message);
}

}  // namespace dwvr

// These fixtures exercise the real D3D12 command lists without an OpenXR loader.
extern "C" {

XRAPI_ATTR XrResult XRAPI_CALL xrCreateInstance(const XrInstanceCreateInfo*, XrInstance* instance) {
    *instance = FakeHandle<XrInstance>(1);
    return XR_SUCCESS;
}

XRAPI_ATTR XrResult XRAPI_CALL xrDestroyInstance(XrInstance) { return XR_SUCCESS; }

XRAPI_ATTR XrResult XRAPI_CALL xrGetInstanceProperties(XrInstance, XrInstanceProperties* properties) {
    strcpy_s(properties->runtimeName, "stereo test fixture");
    properties->runtimeVersion = XR_MAKE_VERSION(1, 0, 0);
    return XR_SUCCESS;
}

XRAPI_ATTR XrResult XRAPI_CALL xrGetInstanceProcAddr(XrInstance, const char* name, PFN_xrVoidFunction* function) {
    if (std::strcmp(name, "xrGetD3D12GraphicsRequirementsKHR") == 0) {
        *function = reinterpret_cast<PFN_xrVoidFunction>(GraphicsRequirements);
    } else if (std::strcmp(name, "xrGetSystemProperties") == 0) {
        *function = reinterpret_cast<PFN_xrVoidFunction>(SystemProperties);
    } else {
        return XR_ERROR_FUNCTION_UNSUPPORTED;
    }
    return XR_SUCCESS;
}

XRAPI_ATTR XrResult XRAPI_CALL xrGetSystem(XrInstance, const XrSystemGetInfo*, XrSystemId* system) {
    *system = 1;
    return XR_SUCCESS;
}

XRAPI_ATTR XrResult XRAPI_CALL xrCreateSession(XrInstance, const XrSessionCreateInfo* info, XrSession* session) {
    const auto* binding = static_cast<const XrGraphicsBindingD3D12KHR*>(info->next);
    if (!binding || binding->device != runtime.device || binding->queue != runtime.queue) {
        return XR_ERROR_GRAPHICS_DEVICE_INVALID;
    }
    *session = FakeHandle<XrSession>(1);
    return XR_SUCCESS;
}

XRAPI_ATTR XrResult XRAPI_CALL xrDestroySession(XrSession) {
    return runtime.frameOpen ? OrderingError() : XR_SUCCESS;
}

XRAPI_ATTR XrResult XRAPI_CALL xrCreateReferenceSpace(XrSession, const XrReferenceSpaceCreateInfo* info,
                                                    XrSpace* space) {
    *space = FakeHandle<XrSpace>(info->referenceSpaceType);
    return XR_SUCCESS;
}

XRAPI_ATTR XrResult XRAPI_CALL xrDestroySpace(XrSpace) { return XR_SUCCESS; }

XRAPI_ATTR XrResult XRAPI_CALL xrEnumerateEnvironmentBlendModes(XrInstance, XrSystemId, XrViewConfigurationType,
                                                              std::uint32_t capacity, std::uint32_t* count,
                                                              XrEnvironmentBlendMode* modes) {
    *count = 1;
    if (capacity != 0) {
        modes[0] = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
    }
    return XR_SUCCESS;
}

XRAPI_ATTR XrResult XRAPI_CALL xrEnumerateViewConfigurationViews(XrInstance, XrSystemId, XrViewConfigurationType,
                                                                std::uint32_t capacity, std::uint32_t* count,
                                                                XrViewConfigurationView* views) {
    *count = 2;
    if (capacity < *count) {
        return XR_ERROR_SIZE_INSUFFICIENT;
    }
    for (std::uint32_t eye = 0; eye < *count; ++eye) {
        views[eye].maxImageRectWidth = views[eye].recommendedImageRectWidth = runtime.eyeWidth[eye];
        views[eye].maxImageRectHeight = views[eye].recommendedImageRectHeight = runtime.eyeHeight[eye];
        views[eye].maxSwapchainSampleCount = views[eye].recommendedSwapchainSampleCount = 1;
    }
    return XR_SUCCESS;
}

XRAPI_ATTR XrResult XRAPI_CALL xrEnumerateSwapchainFormats(XrSession, std::uint32_t capacity,
                                                         std::uint32_t* count, std::int64_t* formats) {
    *count = 1;
    if (capacity != 0) {
        formats[0] = targetFormat;
    }
    return XR_SUCCESS;
}

XRAPI_ATTR XrResult XRAPI_CALL xrCreateSwapchain(XrSession, const XrSwapchainCreateInfo* info, XrSwapchain* chain) {
    if (++runtime.swapchainCreates == runtime.failSwapchainCreate) {
        return XR_ERROR_OUT_OF_MEMORY;
    }
    const auto free = std::find_if(runtime.swapchains.begin(), runtime.swapchains.end(),
                                   [](const Swapchain& swapchain) { return !swapchain.image; });
    if (free == runtime.swapchains.end()) {
        return XR_ERROR_LIMIT_REACHED;
    }
    auto& swapchain = *free;
    try {
        swapchain.image = MakeTexture(runtime.device, info->width, info->height,
                                      static_cast<DXGI_FORMAT>(info->format), D3D12_RESOURCE_STATE_RENDER_TARGET);
    } catch (const std::exception& error) {
        std::fprintf(stderr, "%s\n", error.what());
        return XR_ERROR_RUNTIME_FAILURE;
    }
    *chain = reinterpret_cast<XrSwapchain>(&swapchain);
    return XR_SUCCESS;
}

XRAPI_ATTR XrResult XRAPI_CALL xrDestroySwapchain(XrSwapchain chain) {
    auto& swapchain = *reinterpret_cast<Swapchain*>(chain);
    if (!swapchain.image || swapchain.acquired) {
        return OrderingError();
    }
    swapchain = {};
    ++runtime.swapchainDestroys;
    return XR_SUCCESS;
}

XRAPI_ATTR XrResult XRAPI_CALL xrEnumerateSwapchainImages(XrSwapchain chain, std::uint32_t capacity,
                                                        std::uint32_t* count, XrSwapchainImageBaseHeader* images) {
    *count = 1;
    if (capacity != 0) {
        auto* typed = reinterpret_cast<XrSwapchainImageD3D12KHR*>(images);
        typed[0].texture = reinterpret_cast<Swapchain*>(chain)->image.Get();
    }
    return XR_SUCCESS;
}

XRAPI_ATTR XrResult XRAPI_CALL xrPollEvent(XrInstance, XrEventDataBuffer* event) {
    if (runtime.pendingReady) {
        runtime.pendingReady = false;
        XrEventDataSessionStateChanged change{XR_TYPE_EVENT_DATA_SESSION_STATE_CHANGED};
        change.session = FakeHandle<XrSession>(1);
        change.state = XR_SESSION_STATE_READY;
        std::memcpy(event, &change, sizeof(change));
        return XR_SUCCESS;
    }
    if (runtime.pendingRecenter) {
        XrEventDataReferenceSpaceChangePending change{XR_TYPE_EVENT_DATA_REFERENCE_SPACE_CHANGE_PENDING};
        change.session = FakeHandle<XrSession>(1);
        change.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_LOCAL;
        change.changeTime = *runtime.pendingRecenter;
        runtime.pendingRecenter.reset();
        std::memcpy(event, &change, sizeof(change));
        return XR_SUCCESS;
    }
    return XR_EVENT_UNAVAILABLE;
}

XRAPI_ATTR XrResult XRAPI_CALL xrBeginSession(XrSession, const XrSessionBeginInfo*) {
    runtime.running = true;
    return XR_SUCCESS;
}

XRAPI_ATTR XrResult XRAPI_CALL xrEndSession(XrSession) {
    runtime.running = false;
    return XR_SUCCESS;
}

XRAPI_ATTR XrResult XRAPI_CALL xrWaitFrame(XrSession, const XrFrameWaitInfo*, XrFrameState* state) {
    if (!runtime.running || runtime.waitingToBegin || runtime.frameOpen) {
        return OrderingError();
    }
    ++runtime.waits;
    runtime.waitingToBegin = true;
    runtime.displayTime += runtime.step;
    state->predictedDisplayTime = runtime.displayTime;
    state->predictedDisplayPeriod = runtime.period;
    state->shouldRender = runtime.shouldRender ? XR_TRUE : XR_FALSE;
    return XR_SUCCESS;
}

XRAPI_ATTR XrResult XRAPI_CALL xrBeginFrame(XrSession, const XrFrameBeginInfo*) {
    if (!runtime.waitingToBegin || runtime.frameOpen) {
        return OrderingError();
    }
    ++runtime.begins;
    runtime.waitingToBegin = false;
    runtime.frameOpen = true;
    return XR_SUCCESS;
}

XRAPI_ATTR XrResult XRAPI_CALL xrLocateViews(XrSession, const XrViewLocateInfo* info, XrViewState* state,
                                           std::uint32_t capacity, std::uint32_t* count, XrView* views) {
    const bool validTime = info->displayTime == runtime.displayTime ||
                           info->displayTime == runtime.displayTime + runtime.period;
    if (!validTime || info->space != FakeHandle<XrSpace>(XR_REFERENCE_SPACE_TYPE_LOCAL)) {
        return OrderingError();
    }
    ++runtime.locateViews;
    runtime.viewsSampleTime = info->displayTime;
    *count = 2;
    if (capacity < *count) {
        return XR_ERROR_SIZE_INSUFFICIENT;
    }
    state->viewStateFlags = runtime.validViews ? XR_VIEW_STATE_ORIENTATION_VALID_BIT | XR_VIEW_STATE_POSITION_VALID_BIT : 0;
    for (std::uint32_t eye = 0; eye < *count; ++eye) {
        views[eye].pose = PoseFor(info->displayTime, eye == 0 ? -0.031f : 0.031f);
        views[eye].fov = FovFor(info->displayTime, eye);
    }
    return XR_SUCCESS;
}

XRAPI_ATTR XrResult XRAPI_CALL xrLocateSpace(XrSpace space, XrSpace base, XrTime time, XrSpaceLocation* location) {
    const bool validTime = time == runtime.displayTime || time == runtime.displayTime + runtime.period;
    if (space != FakeHandle<XrSpace>(XR_REFERENCE_SPACE_TYPE_VIEW) ||
        base != FakeHandle<XrSpace>(XR_REFERENCE_SPACE_TYPE_LOCAL) || !validTime) {
        return OrderingError();
    }
    ++runtime.locateHead;
    runtime.headSampleTime = time;
    location->pose = PoseFor(time, 0);
    location->locationFlags = XR_SPACE_LOCATION_ORIENTATION_VALID_BIT | XR_SPACE_LOCATION_POSITION_VALID_BIT;
    return XR_SUCCESS;
}

XRAPI_ATTR XrResult XRAPI_CALL xrAcquireSwapchainImage(XrSwapchain chain, const XrSwapchainImageAcquireInfo*,
                                                     std::uint32_t* index) {
    auto& swapchain = *reinterpret_cast<Swapchain*>(chain);
    if (!runtime.frameOpen || swapchain.acquired) {
        return OrderingError();
    }
    ++runtime.acquisitions;
    swapchain.acquired = true;
    *index = 0;
    return XR_SUCCESS;
}

XRAPI_ATTR XrResult XRAPI_CALL xrWaitSwapchainImage(XrSwapchain chain, const XrSwapchainImageWaitInfo*) {
    auto& swapchain = *reinterpret_cast<Swapchain*>(chain);
    if (!swapchain.acquired || swapchain.waited) {
        return OrderingError();
    }
    if (++runtime.imageWaits == runtime.timeoutImageWait) {
        return XR_TIMEOUT_EXPIRED;
    }
    swapchain.waited = true;
    return XR_SUCCESS;
}

XRAPI_ATTR XrResult XRAPI_CALL xrReleaseSwapchainImage(XrSwapchain chain, const XrSwapchainImageReleaseInfo*) {
    auto& swapchain = *reinterpret_cast<Swapchain*>(chain);
    if (!swapchain.acquired || !swapchain.waited) {
        return OrderingError();
    }
    ++runtime.releases;
    runtime.lastReleases[0] = runtime.lastReleases[1];
    runtime.lastReleases[1] = chain;
    swapchain.acquired = swapchain.waited = false;
    return XR_SUCCESS;
}

XRAPI_ATTR XrResult XRAPI_CALL xrEndFrame(XrSession, const XrFrameEndInfo* info) {
    if (!runtime.frameOpen || info->displayTime != runtime.displayTime ||
        info->environmentBlendMode != XR_ENVIRONMENT_BLEND_MODE_OPAQUE) {
        return OrderingError();
    }
    runtime.frameOpen = false;
    Submission result{info->displayTime, info->layerCount};
    if (info->layerCount > 0 && info->layers) {
        for (std::uint32_t i = 0; i < info->layerCount; ++i) {
            const auto* header = info->layers[i];
            if (!header) {
                continue;
            }
            if (header->type == XR_TYPE_COMPOSITION_LAYER_PROJECTION) {
                const auto& layer = *reinterpret_cast<const XrCompositionLayerProjection*>(header);
                result.space = layer.space;
                result.viewCount = layer.viewCount;
                if (layer.viewCount == result.views.size()) {
                    std::copy_n(layer.views, result.views.size(), result.views.begin());
                }
            } else if (header->type == XR_TYPE_COMPOSITION_LAYER_QUAD) {
                result.quad = *reinterpret_cast<const XrCompositionLayerQuad*>(header);
            }
        }
    }
    runtime.submissions.push_back(result);
    return XR_SUCCESS;
}

}  // extern "C"

namespace {

void StartRuntime(const Gpu& gpu, bool scaled = false) {
    runtime = {};
    runtime.device = gpu.device.Get();
    runtime.queue = gpu.queue.Get();
    if (scaled) {
        for (std::size_t eye = 0; eye < runtime.eyeWidth.size(); ++eye) {
            runtime.eyeWidth[eye] /= 2;
            runtime.eyeHeight[eye] /= 2;
        }
    }
}

dwvr::StereoFrame BeginStereo(dwvr::XrSession& session) {
    const auto views = runtime.locateViews;
    const auto head = runtime.locateHead;
    const auto frame = session.BeginStereoFrame();
    Require(frame.has_value(), "BeginStereoFrame did not return a frame");
    Require(frame->serial != 0 && runtime.locateViews == views + 1 && runtime.locateHead == head + 1,
            "one stereo frame must locate both views once and the head once");
    Require(frame->predictedDisplayTime == runtime.viewsSampleTime &&
            frame->predictedDisplayTime == runtime.headSampleTime,
            "head and eyes were sampled at different display times");
    Require(Equal(frame->head, PoseFor(frame->predictedDisplayTime, 0)), "head pose differs from the tracking sample");
    for (std::size_t eye = 0; eye < frame->views.size(); ++eye) {
        const auto offset = eye == 0 ? -0.031f : 0.031f;
        Require(Equal(frame->views[eye].pose, PoseFor(frame->predictedDisplayTime, offset)) &&
                Equal(frame->views[eye].fov, FovFor(frame->predictedDisplayTime, eye)),
                "eye pose or FOV differs from the tracking sample");
    }
    return *frame;
}

void CheckLayer(const std::array<XrView, 2>& sourceViews, XrTime displayTime) {
    Require(!runtime.submissions.empty(), "there was no xrEndFrame submission");
    const auto& submitted = runtime.submissions.back();
    Require(submitted.layerCount == 1 && submitted.viewCount == 2 && submitted.displayTime == displayTime,
            "xrEndFrame must submit one projection layer containing two views for the current display time");
    Require(submitted.space == FakeHandle<XrSpace>(XR_REFERENCE_SPACE_TYPE_LOCAL), "incorrect projection space");
    Require(submitted.views[0].subImage.swapchain != submitted.views[1].subImage.swapchain,
            "projection views share a swapchain");
    for (std::size_t eye = 0; eye < submitted.views.size(); ++eye) {
        const auto& view = submitted.views[eye];
        Require(view.subImage.swapchain == runtime.lastReleases[eye] && view.subImage.imageArrayIndex == 0 &&
                view.subImage.imageRect.extent.width == static_cast<std::int32_t>(runtime.eyeWidth[eye]) &&
                view.subImage.imageRect.extent.height == static_cast<std::int32_t>(runtime.eyeHeight[eye]),
                "projection view references the wrong image region");
        Require(Equal(view.pose, sourceViews[eye].pose) && Equal(view.fov, sourceViews[eye].fov),
                "projection view differs from its rendered eye pose or FOV");
    }
}

void CheckEmptyEnded(std::size_t previousEnds) {
    Require(runtime.submissions.size() == previousEnds + 1 && runtime.submissions.back().layerCount == 0,
            "the frame did not end once with zero layers");
}

void CheckBalanced() {
    Require(!runtime.orderingError && !runtime.frameOpen && !runtime.waitingToBegin &&
            runtime.waits == runtime.begins && static_cast<std::size_t>(runtime.begins) == runtime.submissions.size(),
            "OpenXR wait/begin/end calls were out of order or unbalanced");
}

struct Sources {
    ComPtr<ID3D12Resource> left;
    ComPtr<ID3D12Resource> right;
    ID3D12CommandQueue* queue;

    explicit Sources(const Gpu& gpu)
        : left(MakeTexture(gpu.device.Get(), sourceWidth, sourceHeight, sourceFormat, D3D12_RESOURCE_STATE_RENDER_TARGET)),
          right(MakeTexture(gpu.device.Get(), sourceWidth, sourceHeight, sourceFormat, D3D12_RESOURCE_STATE_COPY_SOURCE)),
          queue(gpu.queue.Get()) {}

    std::array<dwvr::EyeRenderSource, 2> For(const dwvr::StereoFrame& frame) const {
        return {{{left.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, 0, queue, 1, frame.serial, 0},
                 {right.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, 0, queue, 1, frame.serial, 1}}};
    }
};

class QueueGate {
public:
    explicit QueueGate(const Gpu& gpu) {
        CheckD3D(gpu.device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(fence_.GetAddressOf())),
                 "CreateFence for blocked queue");
        CheckD3D(gpu.queue->Wait(fence_.Get(), 1), "Block WARP queue");
    }

    ~QueueGate() { fence_->Signal(1); }

private:
    ComPtr<ID3D12Fence> fence_;
};

void TestStereo(const Gpu& gpu) {
    StartRuntime(gpu);
    Sources sources(gpu);
    dwvr::XrSession session;
    Require(session.Configure(gpu.device.Get(), gpu.queue.Get(), sourceFormat, sourceWidth, sourceHeight),
            "stereo configuration failed");

    const auto first = BeginStereo(session);
    const auto pair = sources.For(first);
    Require(session.EndStereoFrame(first, pair) && runtime.releases == 2,
            "a valid pair did not copy and release both eyes");
    Require(runtime.locateViews == 1 && runtime.locateHead == 1, "submitting a stereo pair resampled tracking");
    CheckLayer(first.views, first.predictedDisplayTime);
    gpu.VerifyRestoredStates(pair);

    runtime.pendingRecenter = runtime.displayTime + runtime.step;
    const auto next = BeginStereo(session);
    Require(next.serial > first.serial && next.trackingOrigin != first.trackingOrigin,
            "the new frame did not reflect the reference-space change");
    const auto ends = runtime.submissions.size();
    Require(!session.EndStereoFrame(first, pair) && runtime.submissions.size() == ends && runtime.frameOpen,
            "a stale frame token ended the current frame");
    Require(session.EndStereoFrame(next, sources.For(next)), "the current token could not complete the frame");
    CheckLayer(next.views, next.predictedDisplayTime);
    gpu.Wait();

    auto rejectMutatedTracking = [&](auto corrupt, const char* failure) {
        auto frame = BeginStereo(session);
        const auto previousEnds = runtime.submissions.size();
        const auto previousAcquisitions = runtime.acquisitions;
        corrupt(frame);
        Require(!session.EndStereoFrame(frame, sources.For(frame)), failure);
        CheckEmptyEnded(previousEnds);
        Require(runtime.acquisitions == previousAcquisitions, "mutated tracking acquired a swapchain image");
    };
    rejectMutatedTracking([](auto& frame) { frame.head.position.y += 1; }, "modified head pose was accepted");
    rejectMutatedTracking([](auto& frame) { frame.views[0].pose.position.x += 1; }, "modified eye pose was accepted");
    rejectMutatedTracking([](auto& frame) { frame.views[1].fov.angleUp += 0.1f; }, "modified eye FOV was accepted");
    rejectMutatedTracking([](auto& frame) { ++frame.renderExtents[1].width; }, "modified eye extent was accepted");

    auto reject = [&](auto corrupt, const char* failure) {
        const auto frame = BeginStereo(session);
        auto incoming = sources.For(frame);
        corrupt(incoming);
        const auto previousEnds = runtime.submissions.size();
        const auto previousAcquisitions = runtime.acquisitions;
        Require(!session.EndStereoFrame(frame, incoming), failure);
        CheckEmptyEnded(previousEnds);
        Require(runtime.acquisitions == previousAcquisitions, "invalid pair acquired a swapchain image");
    };

    const auto otherQueue = gpu.MakeQueue();
    const auto wrongSize = MakeTexture(gpu.device.Get(), sourceWidth + 1, sourceHeight, sourceFormat,
                                       D3D12_RESOURCE_STATE_COPY_SOURCE);
    const auto wrongFormat = MakeTexture(gpu.device.Get(), sourceWidth, sourceHeight, DXGI_FORMAT_R16G16B16A16_FLOAT,
                                         D3D12_RESOURCE_STATE_COPY_SOURCE);
    reject([](auto& eyes) { std::swap(eyes[0], eyes[1]); }, "swapped eyes were accepted");
    reject([](auto& eyes) { eyes[1].sceneEpoch++; }, "different scene epochs were accepted");
    reject([](auto& eyes) { eyes[1].frameSerial--; }, "different frame serials were accepted");
    reject([](auto& eyes) { eyes[1].resource = eyes[0].resource; }, "the same texture for both eyes was accepted");
    reject([](auto& eyes) { eyes[1].subresource = 1; }, "an invalid subresource was accepted");
    reject([&](auto& eyes) { eyes[1].producerQueue = otherQueue.Get(); }, "another producer queue was accepted");
    reject([&](auto& eyes) { eyes[1].resource = wrongSize.Get(); }, "an incorrect source size was accepted");
    reject([&](auto& eyes) { eyes[1].resource = wrongFormat.Get(); }, "an incorrect source format was accepted");
    reject([](auto& eyes) { eyes[1].sourceState = D3D12_RESOURCE_STATE_DEPTH_WRITE; }, "a depth state was accepted");

    const auto partial = BeginStereo(session);
    const auto partialEnds = runtime.submissions.size();
    const auto partialReleases = runtime.releases;
    runtime.timeoutImageWait = runtime.imageWaits + 2;
    Require(!session.EndStereoFrame(partial, sources.For(partial)), "a pair with a timed-out right eye was accepted");
    CheckEmptyEnded(partialEnds);
    Require(runtime.releases == partialReleases + 1, "the left eye did not finish before the right eye timed out");
    gpu.Wait();

    const auto recovery = BeginStereo(session);
    const auto recoveryAcquisitions = runtime.acquisitions;
    Require(session.EndStereoFrame(recovery, sources.For(recovery)), "a later stereo frame did not recover");
    CheckLayer(recovery.views, recovery.predictedDisplayTime);
    Require(runtime.acquisitions == recoveryAcquisitions + 1,
            "the right eye's prior acquisition was not reused after timeout");

    runtime.shouldRender = false;
    const auto skippedEnds = runtime.submissions.size();
    const auto skippedSamples = runtime.locateViews;
    Require(!session.BeginStereoFrame() && runtime.locateViews == skippedSamples,
            "a shouldRender=false frame returned a token or sampled tracking");
    CheckEmptyEnded(skippedEnds);
    runtime.shouldRender = true;
    runtime.validViews = false;
    const auto invalidTrackingEnds = runtime.submissions.size();
    Require(!session.BeginStereoFrame(), "invalid tracking returned a stereo token");
    CheckEmptyEnded(invalidTrackingEnds);
    runtime.validViews = true;

    const auto abandoned = BeginStereo(session);
    const auto abandonedEnds = runtime.submissions.size();
    session.InvalidateSource();
    CheckEmptyEnded(abandonedEnds);
    const auto afterInvalidation = BeginStereo(session);
    Require(!session.EndStereoFrame(abandoned, sources.For(abandoned)) && runtime.frameOpen,
            "an invalidated token ended the next frame");
    const auto resetEnds = runtime.submissions.size();
    Require(afterInvalidation.serial > abandoned.serial, "serial did not advance after invalidation");
    session.Reset();
    CheckEmptyEnded(resetEnds);
    CheckBalanced();
    std::puts("PASS: stereo tracking, rejected sources and tokens, partial copy recovery, and frame balance");
}

void TestCopyCapacity(const Gpu& gpu) {
    StartRuntime(gpu);
    const Sources sources(gpu);
    const auto afrSource = MakeTexture(gpu.device.Get(), sourceWidth, sourceHeight, sourceFormat,
                                       D3D12_RESOURCE_STATE_PRESENT);
    dwvr::XrSession session;
    Require(session.Configure(gpu.device.Get(), gpu.queue.Get(), sourceFormat, sourceWidth, sourceHeight),
            "copy capacity configuration failed");
    {
        const QueueGate blocked(gpu);
        const auto left = session.BeginFrame();
        Require(left && left->eye == 0, "unpaired AFR eye did not start");
        session.EndFrame(afrSource.Get(), 1);
        Require(runtime.releases == 1, "unpaired AFR eye did not use one copy slot");
        CheckEmptyEnded(0);

        // One AFR eye and two complete pairs occupy five of the six copy slots,
        // leaving only one slot so the next stereo pair is rejected without acquiring.
        for (int pair = 0; pair < 2; ++pair) {
            const auto frame = BeginStereo(session);
            Require(session.EndStereoFrame(frame, sources.For(frame)), "available slots did not accept a full pair");
            CheckLayer(frame.views, frame.predictedDisplayTime);
        }
        const auto frame = BeginStereo(session);
        const auto previousEnds = runtime.submissions.size();
        const auto previousAcquisitions = runtime.acquisitions;
        Require(!session.EndStereoFrame(frame, sources.For(frame)), "exhausted copy slots accepted a stereo pair");
        CheckEmptyEnded(previousEnds);
        Require(runtime.acquisitions == previousAcquisitions, "exhausted copy slots acquired an image");
    }
    gpu.Wait();
    const auto recovery = BeginStereo(session);
    Require(session.EndStereoFrame(recovery, sources.For(recovery)), "drained copy slots did not accept a new pair");
    CheckLayer(recovery.views, recovery.predictedDisplayTime);
    session.Reset();
    CheckBalanced();
    std::puts("PASS: pair copy capacity and recovery after GPU work drains");
}

void TestScaledBlit(const Gpu& gpu) {
    StartRuntime(gpu, true);
    const Sources sources(gpu);
    dwvr::XrSession session;
    Require(session.Configure(gpu.device.Get(), gpu.queue.Get(), sourceFormat, sourceWidth, sourceHeight),
            "scaled stereo configuration failed");
    const auto frame = BeginStereo(session);
    const auto pair = sources.For(frame);
    Require(session.EndStereoFrame(frame, pair) && runtime.releases == 2, "scaled stereo blit failed");
    CheckLayer(frame.views, frame.predictedDisplayTime);
    gpu.VerifyRestoredStates(pair);
    session.Reset();
    CheckBalanced();
    std::puts("PASS: scaled stereo blit and frame balance");
}

void TestMenuSubmission(const Gpu& gpu) {
    StartRuntime(gpu);
    runtime.eyeWidth = {16, 16};
    runtime.eyeHeight = {9, 9};
    const Sources sources(gpu);
    const auto menuTexture = MakeTexture(gpu.device.Get(), sourceWidth, sourceHeight, sourceFormat,
                                         D3D12_RESOURCE_STATE_PRESENT);
    const auto wrongTexture = MakeTexture(gpu.device.Get(), runtime.eyeWidth[0], runtime.eyeHeight[0], sourceFormat,
                                          D3D12_RESOURCE_STATE_PRESENT);
    dwvr::XrSession session;
    Require(session.Configure(gpu.device.Get(), gpu.queue.Get(), sourceFormat, sourceWidth, sourceHeight),
            "menu configuration failed");

    const auto beforeMenu = BeginStereo(session);
    Require(session.EndStereoFrame(beforeMenu, sources.For(beforeMenu)), "could not seed stereo before the menu");

    const auto frame = BeginStereo(session);
    const auto menuEnds = runtime.submissions.size();
    const auto acquisitions = runtime.acquisitions;
    const auto releases = runtime.releases;
    menuTexture->AddRef();
    const auto menuReferences = menuTexture->Release();
    // Pass a pitched/rolled anchor with stale vertical height (+0.4m) to verify
    // EndMenuFrame strips pitch/roll and anchors vertically at current head eye level.
    const XrPosef pitchedStaleAnchor{{-0.17364818f, 0.0f, 0.0f, 0.98480775f}, {0.0f, 0.4f, 0.0f}};
    Require(session.EndMenuFrame(frame, menuTexture.Get(), &pitchedStaleAnchor),
            "the desktop-size texture did not submit the menu");
    menuTexture->AddRef();
    Require(menuTexture->Release() == menuReferences, "menu submission retained the game back buffer");
    Require(runtime.submissions.size() == menuEnds + 1 && runtime.acquisitions == acquisitions + 1 &&
            runtime.releases == releases + 1, "the menu did not acquire and release exactly one swapchain image");
    const auto& submitted = runtime.submissions.back();
    Require(submitted.layerCount == 1 && submitted.quad && submitted.viewCount == 0 &&
            submitted.displayTime == frame.predictedDisplayTime, "the menu did not submit just one quad at display time");
    const auto& quad = *submitted.quad;
    Require(quad.space == FakeHandle<XrSpace>(XR_REFERENCE_SPACE_TYPE_LOCAL) &&
            quad.eyeVisibility == XR_EYE_VISIBILITY_BOTH, "the menu quad was not fixed in localSpace for both eyes");
    Require(quad.pose.position.z < frame.head.position.z &&
                Equal(quad.pose, {{0, 0, 0, 1}, {frame.head.position.x, frame.head.position.y, quad.pose.position.z}}),
            "the menu was not anchored straight ahead upright at current head eye level");
    const auto& image = quad.subImage;
    Require(image.swapchain == runtime.lastReleases[1] && image.imageArrayIndex == 0 &&
            image.imageRect.offset.x == 0 && image.imageRect.offset.y == 0 &&
            image.imageRect.extent.width == static_cast<std::int32_t>(sourceWidth) &&
            image.imageRect.extent.height == static_cast<std::int32_t>(sourceHeight),
            "the menu did not reference the entire released desktop-size image");
    const float sourceAspect = static_cast<float>(sourceWidth) / static_cast<float>(sourceHeight);
    Require(quad.size.width > 0.0f && quad.size.height > 0.0f &&
            std::abs(quad.size.width / quad.size.height - sourceAspect) < 0.0001f,
            "the menu size did not preserve the desktop aspect ratio");

    const auto missingPair = BeginStereo(session);
    Require(!session.EndStereoFrame(missingPair, {}, true), "a missing pair was reported as fresh stereo");
    CheckEmptyEnded(menuEnds + 1);

    const auto afterMenu = BeginStereo(session);
    Require(session.EndStereoFrame(afterMenu, sources.For(afterMenu)),
            "fresh stereo submission after menu failed");
    CheckLayer(afterMenu.views, afterMenu.predictedDisplayTime);
    gpu.Wait();

    const auto rejected = BeginStereo(session);
    const auto previousEnds = runtime.submissions.size();
    const auto previousAcquisitions = runtime.acquisitions;
    Require(!session.EndMenuFrame(rejected, wrongTexture.Get()), "the eye-size texture was accepted as a menu source");
    CheckEmptyEnded(previousEnds);
    Require(runtime.acquisitions == previousAcquisitions, "invalid menu source acquired a swapchain image");

    session.Reset();
    CheckBalanced();
    std::puts("PASS: one head-locked menu quad using the desktop source, followed by fresh stereo");
}

void TestAfr(const Gpu& gpu) {
    StartRuntime(gpu);
    const auto source = MakeTexture(gpu.device.Get(), sourceWidth, sourceHeight, sourceFormat,
                                     D3D12_RESOURCE_STATE_PRESENT);
    dwvr::XrSession session;
    Require(session.Configure(gpu.device.Get(), gpu.queue.Get(), sourceFormat, sourceWidth, sourceHeight),
            "AFR configuration failed");
    const auto left = session.BeginFrame();
    Require(left && left->eye == 0 && session.PrepareStereoSubmission(), "AFR left eye preparation failed");
    session.EndFrame(source.Get(), 10);
    CheckEmptyEnded(0);
    gpu.Wait();

    runtime.step = 50'000'000;
    const auto right = session.BeginFrame();
    Require(right && right->eye == 1 && Equal(right->head, left->head),
            "AFR right eye did not retain the left eye's tracking sample");
    session.EndFrame(source.Get(), 11);
    CheckLayer(left->views, runtime.displayTime);
    gpu.Wait();

    runtime.step = 11'000'000;
    Require(session.BeginFrame().has_value(), "the next AFR frame did not start");
    session.EndFrame(nullptr);
    CheckEmptyEnded(2);
    session.Reset();
    CheckBalanced();
    std::puts("PASS: alternating eyes and cache expiry measured from the original tracking sample");
}

void TestSourceReplacement(const Gpu& gpu) {
    StartRuntime(gpu);
    const Sources sources(gpu);
    dwvr::XrSession session;
    Require(session.Configure(gpu.device.Get(), gpu.queue.Get(), sourceFormat, sourceWidth, sourceHeight),
            "source replacement configuration failed");

    // One swapchain was already created when the runtime hit the error.
    runtime.failSwapchainCreate = 2;
    const auto failed = BeginStereo(session);
    Require(!session.EndStereoFrame(failed, sources.For(failed)), "accepted a partial swapchain allocation");
    CheckEmptyEnded(0);
    Require(runtime.swapchainCreates == 2 && runtime.swapchainDestroys == 1 && runtime.acquisitions == 0,
            "partial swapchain allocation was not rolled back");

    // DXGI can replace the source buffers with identical dimensions and format.
    session.InvalidateSource();
    Require(session.Configure(gpu.device.Get(), gpu.queue.Get(), sourceFormat, sourceWidth, sourceHeight),
            "same-size source replacement did not retain its session");
    const auto recovered = BeginStereo(session);
    Require(session.EndStereoFrame(recovered, sources.For(recovered)), "source replacement did not recover");
    CheckLayer(recovered.views, recovered.predictedDisplayTime);
    session.Reset();
    Require(runtime.swapchainCreates == 6 && runtime.swapchainDestroys == 5,
            "source replacement leaked a swapchain");
    CheckBalanced();
    std::puts("PASS: partial initialization rollback and same-size source replacement recovery");
}

void TestNativeEyeExtents(const Gpu& gpu) {
    StartRuntime(gpu);
    runtime.eyeWidth = {20, 25};
    runtime.eyeHeight = {21, 30};
    dwvr::XrSession session;
    Require(session.Configure(gpu.device.Get(), gpu.queue.Get(), sourceFormat, sourceWidth, sourceHeight),
            "native eye extent configuration failed");
    const auto frame = BeginStereo(session);
    std::array<ComPtr<ID3D12Resource>, 2> textures;
    std::array<dwvr::EyeRenderSource, 2> pair;
    for (std::uint32_t eye = 0; eye < pair.size(); ++eye) {
        const auto& extent = frame.renderExtents[eye];
        Require(extent.width == static_cast<std::int32_t>(runtime.eyeWidth[eye]) &&
                extent.height == static_cast<std::int32_t>(runtime.eyeHeight[eye]),
                "engine producer did not receive the runtime's native eye extent");
        textures[eye] = MakeTexture(gpu.device.Get(), runtime.eyeWidth[eye], runtime.eyeHeight[eye], sourceFormat,
                                    D3D12_RESOURCE_STATE_RENDER_TARGET);
        pair[eye] = {textures[eye].Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, 0, gpu.queue.Get(),
                     1, frame.serial, eye};
    }
    Require(session.EndStereoFrame(frame, pair) && runtime.releases == 2, "asymmetric native eye copy failed");
    CheckLayer(frame.views, frame.predictedDisplayTime);
    gpu.VerifyRestoredStates(pair);

    // Katana's offscreen HdrOutput RT is allocated as *_TYPELESS (e.g. B8G8R8A8_TYPELESS = 90)
    // while the DXGI swapchain is UNORM. Verify typeless eye sources validate and blit cleanly.
    const auto typelessFrame = BeginStereo(session);
    std::array<ComPtr<ID3D12Resource>, 2> typelessTextures;
    std::array<dwvr::EyeRenderSource, 2> typelessPair;
    for (std::uint32_t eye = 0; eye < typelessPair.size(); ++eye) {
        typelessTextures[eye] = MakeTexture(gpu.device.Get(), runtime.eyeWidth[eye], runtime.eyeHeight[eye],
                                            DXGI_FORMAT_B8G8R8A8_TYPELESS, D3D12_RESOURCE_STATE_COPY_DEST);
        typelessPair[eye] = {typelessTextures[eye].Get(), D3D12_RESOURCE_STATE_COPY_DEST, 0, gpu.queue.Get(),
                             1, typelessFrame.serial, eye};
    }
    Require(session.EndStereoFrame(typelessFrame, typelessPair) && runtime.releases == 4,
            "typeless offscreen eye source was rejected or failed to blit");
    CheckLayer(typelessFrame.views, typelessFrame.predictedDisplayTime);
    gpu.Wait();

    session.Reset();
    CheckBalanced();
    std::puts("PASS: same-frame textures at two distinct OpenXR eye sizes (including TYPELESS)");
}

void TestMissingStereoPair(const Gpu& gpu) {
    StartRuntime(gpu);
    runtime.step = runtime.period;
    Sources sources(gpu);
    dwvr::XrSession session;
    Require(session.Configure(gpu.device.Get(), gpu.queue.Get(), sourceFormat, sourceWidth, sourceHeight),
            "missing-pair configuration failed");
    const auto complete = BeginStereo(session);
    Require(session.EndStereoFrame(complete, sources.For(complete)), "the initial eye pair was rejected");

    const auto acquisitions = runtime.acquisitions;
    const auto missing = BeginStereo(session);
    Require(!session.EndStereoFrame(missing, {}, true), "reprojection counted as a new eye pair");
    CheckLayer(complete.views, missing.predictedDisplayTime);
    Require(runtime.acquisitions == acquisitions, "reprojection acquired a new swapchain image");

    const auto incomplete = BeginStereo(session);
    auto oneSource = sources.For(incomplete);
    oneSource[1] = {};
    auto ends = runtime.submissions.size();
    Require(!session.EndStereoFrame(incomplete, oneSource, true), "one eye was accepted as an eye pair");
    CheckEmptyEnded(ends);

    runtime.step = 260'000'000;
    const auto expired = BeginStereo(session);
    runtime.step = runtime.period;
    ends = runtime.submissions.size();
    Require(!session.EndStereoFrame(expired, {}, true), "expired reprojection counted as a new eye pair");
    CheckEmptyEnded(ends);

    gpu.Wait();
    const auto refreshed = BeginStereo(session);
    Require(session.EndStereoFrame(refreshed, sources.For(refreshed)), "fresh stereo did not recover");
    session.DiscardStereoHistory();
    const auto changedScene = BeginStereo(session);
    ends = runtime.submissions.size();
    Require(!session.EndStereoFrame(changedScene, {}, true), "discarded reprojection counted as new stereo");
    CheckEmptyEnded(ends);
    session.Reset();
    CheckBalanced();
    std::puts("PASS: transient missing pairs reproject only fresh complete stereo within the scene");
}

void TestPipelinedStereo(const Gpu& gpu) {
    StartRuntime(gpu);
    const Sources sources(gpu);
    dwvr::XrSession session;
    Require(session.Configure(gpu.device.Get(), gpu.queue.Get(), sourceFormat, sourceWidth, sourceHeight),
            "pipelined stereo configuration failed");

    const auto frame1 = BeginStereo(session);
    const auto pipelined = session.SampleNextStereoViews();
    Require(pipelined && pipelined->serial == frame1.serial + 1 &&
            pipelined->predictedDisplayTime == frame1.predictedDisplayTime + runtime.period,
            "SampleNextStereoViews did not sample the next display period");
    Require(session.EndStereoFrame(frame1, frame1, sources.For(frame1)), "first stereo frame failed");
    CheckLayer(frame1.views, frame1.predictedDisplayTime);

    const auto frame2 = BeginStereo(session);
    Require(session.EndStereoFrame(frame2, *pipelined, sources.For(*pipelined)),
            "pipelined stereo submission with earlier rendered pose failed");
    CheckLayer(pipelined->views, frame2.predictedDisplayTime);
    gpu.Wait();
    session.Reset();
    CheckBalanced();
    std::puts("PASS: pipelined stereo pose sampling and exact rendered-pose submission");
}

void TestCurvedHudOverlay(const Gpu& gpu) {
    StartRuntime(gpu);
    const Sources sources(gpu);
    // Create a HUD texture in COPY_DEST state (matching Katana's captured HUD texture),
    // Create dual-background HUD textures (black pass + mid-gray pass) matching
    // Katana's lossless difference-matting #334 capture: outer border is untouched
    // (0,0,0 on black pass; 128,128,128 on gray pass -> transparent), central box
    // is opaque bright green (0,255,0 on both passes -> cov=1, green).
    D3D12_HEAP_PROPERTIES defaultHeap{};
    defaultHeap.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC hudDesc{};
    hudDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    hudDesc.Width = sourceWidth;
    hudDesc.Height = sourceHeight;
    hudDesc.DepthOrArraySize = 1;
    hudDesc.MipLevels = 1;
    hudDesc.Format = sourceFormat;
    hudDesc.SampleDesc.Count = 1;
    ComPtr<ID3D12Resource> hudBlackTex;
    ComPtr<ID3D12Resource> hudGrayTex;
    CheckD3D(gpu.device->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &hudDesc,
                                                 D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                 IID_PPV_ARGS(hudBlackTex.GetAddressOf())),
             "CreateCommittedResource(HUD black)");
    CheckD3D(gpu.device->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &hudDesc,
                                                 D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                 IID_PPV_ARGS(hudGrayTex.GetAddressOf())),
             "CreateCommittedResource(HUD gray)");

    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
    UINT64 uploadBytes{};
    gpu.device->GetCopyableFootprints(&hudDesc, 0, 1, 0, &footprint, nullptr, nullptr, &uploadBytes);
    D3D12_HEAP_PROPERTIES uploadHeap{};
    uploadHeap.Type = D3D12_HEAP_TYPE_UPLOAD;
    D3D12_RESOURCE_DESC bufDesc{};
    bufDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bufDesc.Width = uploadBytes;
    bufDesc.Height = 1;
    bufDesc.DepthOrArraySize = 1;
    bufDesc.MipLevels = 1;
    bufDesc.SampleDesc.Count = 1;
    bufDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ComPtr<ID3D12Resource> uploadBlackBuf;
    ComPtr<ID3D12Resource> uploadGrayBuf;
    CheckD3D(gpu.device->CreateCommittedResource(&uploadHeap, D3D12_HEAP_FLAG_NONE, &bufDesc,
                                                 D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                                 IID_PPV_ARGS(uploadBlackBuf.GetAddressOf())),
             "CreateCommittedResource(HUD black upload)");
    CheckD3D(gpu.device->CreateCommittedResource(&uploadHeap, D3D12_HEAP_FLAG_NONE, &bufDesc,
                                                 D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                                 IID_PPV_ARGS(uploadGrayBuf.GetAddressOf())),
             "CreateCommittedResource(HUD gray upload)");
    const auto fillHudBuffer = [&](ID3D12Resource* buf, unsigned char bgVal) {
        unsigned char* mapped{};
        CheckD3D(buf->Map(0, nullptr, reinterpret_cast<void**>(&mapped)), "Map HUD upload");
        for (UINT y = 0; y < sourceHeight; ++y) {
            auto* row = mapped + footprint.Offset + static_cast<std::size_t>(y) * footprint.Footprint.RowPitch;
            for (UINT x = 0; x < sourceWidth; ++x) {
                const bool inCenter = x >= sourceWidth / 4 && x < (sourceWidth * 3) / 4 &&
                                      y >= sourceHeight / 4 && y < (sourceHeight * 3) / 4;
                row[x * 4 + 0] = inCenter ? 0 : bgVal;
                row[x * 4 + 1] = inCenter ? 255 : bgVal;
                row[x * 4 + 2] = inCenter ? 0 : bgVal;
                row[x * 4 + 3] = 255;
            }
        }
        buf->Unmap(0, nullptr);
    };
    fillHudBuffer(uploadBlackBuf.Get(), 0);
    fillHudBuffer(uploadGrayBuf.Get(), 128);
    {
        ComPtr<ID3D12CommandAllocator> alloc;
        ComPtr<ID3D12GraphicsCommandList> cmd;
        CheckD3D(gpu.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(alloc.GetAddressOf())),
                 "HUD upload alloc");
        CheckD3D(gpu.device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(), nullptr,
                                               IID_PPV_ARGS(cmd.GetAddressOf())),
                 "HUD upload list");
        D3D12_TEXTURE_COPY_LOCATION srcBlack{uploadBlackBuf.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
        srcBlack.PlacedFootprint = footprint;
        D3D12_TEXTURE_COPY_LOCATION dstBlack{hudBlackTex.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {0}};
        cmd->CopyTextureRegion(&dstBlack, 0, 0, 0, &srcBlack, nullptr);

        D3D12_TEXTURE_COPY_LOCATION srcGray{uploadGrayBuf.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
        srcGray.PlacedFootprint = footprint;
        D3D12_TEXTURE_COPY_LOCATION dstGray{hudGrayTex.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {0}};
        cmd->CopyTextureRegion(&dstGray, 0, 0, 0, &srcGray, nullptr);
        CheckD3D(cmd->Close(), "HUD upload close");
        ID3D12CommandList* lists[] = {cmd.Get()};
        gpu.queue->ExecuteCommandLists(1, lists);
        gpu.Wait();
    }

    dwvr::XrSession session;
    Require(session.Configure(gpu.device.Get(), gpu.queue.Get(), sourceFormat, sourceWidth, sourceHeight),
            "curved HUD configuration failed");
    const auto frame = BeginStereo(session);
    const auto pair = sources.For(frame);
    const dwvr::HudOverlaySource hud{hudBlackTex.Get(), hudGrayTex.Get(), D3D12_RESOURCE_STATE_COPY_DEST,
                                     D3D12_RESOURCE_STATE_COPY_DEST, gpu.queue.Get()};
    Require(session.EndStereoFrame(frame, frame, pair, false, &hud, &frame.head) && runtime.releases == 2,
            "curved HUD stereo submission failed");
    CheckLayer(frame.views, frame.predictedDisplayTime);
    gpu.VerifyRestoredStates(pair);
    // Read back rendered left-eye swapchain pixels and verify that the opaque
    // green HUD center composited cleanly while dual-background transparent border stayed black.
    {
        auto* leftSwapchain = reinterpret_cast<Swapchain*>(runtime.lastReleases[0]);
        Require(leftSwapchain && leftSwapchain->image, "missing left swapchain image for HUD readback");
        const auto dstDesc = leftSwapchain->image->GetDesc();
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT readFootprint{};
        UINT64 readBytes{};
        gpu.device->GetCopyableFootprints(&dstDesc, 0, 1, 0, &readFootprint, nullptr, nullptr, &readBytes);
        D3D12_HEAP_PROPERTIES readbackHeap{};
        readbackHeap.Type = D3D12_HEAP_TYPE_READBACK;
        D3D12_RESOURCE_DESC rbDesc{};
        rbDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        rbDesc.Width = readBytes;
        rbDesc.Height = 1;
        rbDesc.DepthOrArraySize = 1;
        rbDesc.MipLevels = 1;
        rbDesc.SampleDesc.Count = 1;
        rbDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        ComPtr<ID3D12Resource> readbackBuf;
        CheckD3D(gpu.device->CreateCommittedResource(&readbackHeap, D3D12_HEAP_FLAG_NONE, &rbDesc,
                                                     D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                     IID_PPV_ARGS(readbackBuf.GetAddressOf())),
                 "CreateCommittedResource(HUD readback)");
        ComPtr<ID3D12CommandAllocator> alloc;
        ComPtr<ID3D12GraphicsCommandList> cmd;
        CheckD3D(gpu.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(alloc.GetAddressOf())),
                 "HUD readback alloc");
        CheckD3D(gpu.device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(), nullptr,
                                               IID_PPV_ARGS(cmd.GetAddressOf())),
                 "HUD readback list");
        D3D12_RESOURCE_BARRIER b{};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition = {leftSwapchain->image.Get(), 0, D3D12_RESOURCE_STATE_RENDER_TARGET,
                        D3D12_RESOURCE_STATE_COPY_SOURCE};
        cmd->ResourceBarrier(1, &b);
        D3D12_TEXTURE_COPY_LOCATION srcLoc{leftSwapchain->image.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {0}};
        D3D12_TEXTURE_COPY_LOCATION dstLoc{readbackBuf.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
        dstLoc.PlacedFootprint = readFootprint;
        cmd->CopyTextureRegion(&dstLoc, 0, 0, 0, &srcLoc, nullptr);
        std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
        cmd->ResourceBarrier(1, &b);
        // Also verify BOTH hudBlackTex and hudGrayTex were restored cleanly back to COPY_DEST.
        std::array<D3D12_RESOURCE_BARRIER, 2> hb{};
        hb[0].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        hb[0].Transition = {hudBlackTex.Get(), 0, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE};
        hb[1].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        hb[1].Transition = {hudGrayTex.Get(), 0, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE};
        cmd->ResourceBarrier(static_cast<UINT>(hb.size()), hb.data());
        for (auto& barrier : hb) {
            std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
        }
        cmd->ResourceBarrier(static_cast<UINT>(hb.size()), hb.data());
        CheckD3D(cmd->Close(), "HUD readback close");
        ID3D12CommandList* lists[] = {cmd.Get()};
        gpu.queue->ExecuteCommandLists(1, lists);
        gpu.Wait();

        const unsigned char* px{};
        CheckD3D(readbackBuf->Map(0, nullptr, reinterpret_cast<void**>(const_cast<unsigned char**>(&px))),
                 "Map HUD readback");
        const auto sample = [&](UINT x, UINT y) {
            const auto* p = px + readFootprint.Offset + static_cast<std::size_t>(y) * readFootprint.Footprint.RowPitch +
                            static_cast<std::size_t>(x) * 4;
            return std::array<unsigned char, 4>{p[0], p[1], p[2], p[3]};
        };
        const auto corner = sample(0, 0);
        // Center pixel of the asymmetric frustum sits near the middle of the rendered eye.
        bool sawGreenHud = false;
        for (UINT y = sourceHeight / 3; y < (sourceHeight * 2) / 3; ++y) {
            for (UINT x = sourceWidth / 3; x < (sourceWidth * 2) / 3; ++x) {
                const auto c = sample(x, y);
                if (c[1] > 200 && c[0] < 32 && c[2] < 32) {
                    sawGreenHud = true;
                    break;
                }
            }
        }
        readbackBuf->Unmap(0, nullptr);
        Require(sawGreenHud, "curved HUD green pixels were not composited onto the left eye swapchain");
        Require(corner[0] == 0 && corner[1] == 0 && corner[2] == 0,
                "curved HUD corrupted pixels outside the curved cylinder bounds");
    }
    session.Reset();
    CheckBalanced();
    std::puts("PASS: curved cylindrical 3D HUD composite on both stereo eyes with GPU pixel + state verification");
}

}  // namespace

int main(int argc, char** argv) {
    try {
        const Gpu gpu;
        if (argc == 2 && std::strcmp(argv[1], "--missing-pair") == 0) {
            TestMissingStereoPair(gpu);
            return 0;
        }
        TestStereo(gpu);
        TestCopyCapacity(gpu);
        TestScaledBlit(gpu);
        TestMenuSubmission(gpu);
        TestAfr(gpu);
        TestSourceReplacement(gpu);
        TestNativeEyeExtents(gpu);
        TestMissingStereoPair(gpu);
        TestPipelinedStereo(gpu);
        TestCurvedHudOverlay(gpu);
        if (gpu.CheckDebugMessages()) {
            std::puts("PASS: D3D12 debug validation of source-state restoration and command submissions");
        } else {
            std::puts("SKIP: the Windows D3D12 debug layer is unavailable");
        }
    } catch (const std::exception& error) {
        std::fprintf(stderr, "FAIL: %s\n", error.what());
        return 1;
    }
    return 0;
}
