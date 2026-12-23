#include "xr_mock_runtime.hpp"

namespace xr_test {

Runtime runtime;

XrResult OrderingError() {
    runtime.orderingError = true;
    return XR_ERROR_CALL_ORDER_INVALID;
}

XrPosef PoseFor(XrTime time, float offset) {
    return {{0, 0, 0, 1}, {static_cast<float>(time) / 100'000'000.0f + offset, offset, -offset}};
}

XrFovf FovFor(XrTime time, std::size_t eye) {
    if (runtime.symmetricFov) return {-0.7f, 0.7f, 0.5f, -0.5f};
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


void StartRuntime(const Gpu& gpu, bool scaled) {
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


}  // namespace xr_test

namespace dwvr {

void Log(const char* message) noexcept {
    std::fprintf(stderr, "%s\n", message);
}

}  // namespace dwvr


using namespace xr_test;

// These fixtures exercise the real D3D12 command lists without an OpenXR loader.
extern "C" {

XRAPI_ATTR XrResult XRAPI_CALL xrEnumerateInstanceExtensionProperties(
    const char*, std::uint32_t capacity, std::uint32_t* count, XrExtensionProperties* properties) {
    const std::uint32_t total =
        1u + (runtime.offerDepthExtension ? 1u : 0u) + (runtime.offerCylinderExtension ? 1u : 0u);
    *count = total;
    if (capacity == 0) {
        return XR_SUCCESS;
    }
    if (capacity < total || !properties) {
        return XR_ERROR_SIZE_INSUFFICIENT;
    }
    std::uint32_t idx = 0;
    strcpy_s(properties[idx].extensionName, XR_KHR_D3D12_ENABLE_EXTENSION_NAME);
    properties[idx++].extensionVersion = 1;
    if (runtime.offerDepthExtension) {
        strcpy_s(properties[idx].extensionName, XR_KHR_COMPOSITION_LAYER_DEPTH_EXTENSION_NAME);
        properties[idx++].extensionVersion = 1;
    }
    if (runtime.offerCylinderExtension) {
        strcpy_s(properties[idx].extensionName, XR_KHR_COMPOSITION_LAYER_CYLINDER_EXTENSION_NAME);
        properties[idx++].extensionVersion = 1;
    }
    return XR_SUCCESS;
}

XRAPI_ATTR XrResult XRAPI_CALL xrCreateInstance(const XrInstanceCreateInfo* info, XrInstance* instance) {
    runtime.depthExtensionEnabled = false;
    runtime.cylinderExtensionEnabled = false;
    if (info && info->enabledExtensionNames) {
        for (std::uint32_t i = 0; i < info->enabledExtensionCount; ++i) {
            if (!info->enabledExtensionNames[i]) {
                continue;
            }
            if (std::strcmp(info->enabledExtensionNames[i], XR_KHR_COMPOSITION_LAYER_DEPTH_EXTENSION_NAME) == 0) {
                if (!runtime.offerDepthExtension) {
                    return XR_ERROR_EXTENSION_NOT_PRESENT;
                }
                runtime.depthExtensionEnabled = true;
            } else if (std::strcmp(info->enabledExtensionNames[i],
                                   XR_KHR_COMPOSITION_LAYER_CYLINDER_EXTENSION_NAME) == 0) {
                if (!runtime.offerCylinderExtension) {
                    return XR_ERROR_EXTENSION_NOT_PRESENT;
                }
                runtime.cylinderExtensionEnabled = true;
            }
        }
    }
    *instance = FakeHandle<XrInstance>(1);
    return XR_SUCCESS;
}

XRAPI_ATTR XrResult XRAPI_CALL xrDestroyInstance(XrInstance) { return XR_SUCCESS; }

XRAPI_ATTR XrResult XRAPI_CALL xrGetInstanceProperties(XrInstance, XrInstanceProperties* properties) {
    strcpy_s(properties->runtimeName, runtime.runtimeName.c_str());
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
    const bool includeDepth = runtime.offerDepthExtension && runtime.offerDepthFormat;
    const std::uint32_t total = includeDepth ? 3u : 1u;
    *count = total;
    if (capacity != 0) {
        if (capacity < total) {
            return XR_ERROR_SIZE_INSUFFICIENT;
        }
        formats[0] = targetFormat;
        if (includeDepth) {
            formats[1] = DXGI_FORMAT_D24_UNORM_S8_UINT;
            formats[2] = DXGI_FORMAT_D32_FLOAT;
        }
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
    const bool isDepth = (info->usageFlags & XR_SWAPCHAIN_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT) != 0;
    const bool isHud = !isDepth && (info->usageFlags & XR_SWAPCHAIN_USAGE_SAMPLED_BIT) != 0;
    try {
        if (isDepth) {
            swapchain.image = MakeDepthTexture(runtime.device, info->width, info->height,
                                               static_cast<DXGI_FORMAT>(info->format),
                                               D3D12_RESOURCE_STATE_DEPTH_WRITE);
        } else {
            swapchain.image = MakeTexture(runtime.device, info->width, info->height,
                                          static_cast<DXGI_FORMAT>(info->format), D3D12_RESOURCE_STATE_RENDER_TARGET);
        }
        swapchain.isDepth = isDepth;
        swapchain.isHud = isHud;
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
    if (swapchain.isDepth) {
        ++runtime.depthReleases;
        runtime.lastDepthReleases[0] = runtime.lastDepthReleases[1];
        runtime.lastDepthReleases[1] = chain;
    } else if (swapchain.isHud) {
        ++runtime.hudReleases;
        runtime.lastHudRelease = chain;
    } else {
        ++runtime.releases;
        runtime.lastReleases[0] = runtime.lastReleases[1];
        runtime.lastReleases[1] = chain;
    }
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
                    for (std::size_t v = 0; v < result.views.size(); ++v) {
                        const auto* next = static_cast<const XrBaseInStructure*>(result.views[v].next);
                        while (next) {
                            if (next->type == XR_TYPE_COMPOSITION_LAYER_DEPTH_INFO_KHR) {
                                result.depthInfos[v] = *reinterpret_cast<const XrCompositionLayerDepthInfoKHR*>(next);
                                break;
                            }
                            next = next->next;
                        }
                    }
                }
            } else if (header->type == XR_TYPE_COMPOSITION_LAYER_CYLINDER_KHR) {
                result.cylinder = *reinterpret_cast<const XrCompositionLayerCylinderKHR*>(header);
            } else if (header->type == XR_TYPE_COMPOSITION_LAYER_QUAD) {
                result.quad = *reinterpret_cast<const XrCompositionLayerQuad*>(header);
            }
        }
    }
    runtime.submissions.push_back(result);
    return XR_SUCCESS;
}

}  // extern "C"

