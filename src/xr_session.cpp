#include "xr_session_internal.hpp"
#include "stereo_perf.hpp"
#ifndef DWORIGINSVR_XR_SESSION_TEST_ONLY
#include "katana_xr_resolution.hpp"
#endif

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <limits>
#include <string>
#include <vector>

namespace dwvr {

using namespace xr_detail;

namespace {

bool IsSteamVrOpenXrRuntimeName(const char* runtimeName) noexcept {
    if (!runtimeName || runtimeName[0] == '\0') {
        return false;
    }
    std::string lowered;
    for (const unsigned char* p = reinterpret_cast<const unsigned char*>(runtimeName); *p != '\0'; ++p) {
        lowered.push_back(static_cast<char>(std::tolower(*p)));
    }
    return lowered.find("steamvr") != std::string::npos ||
           lowered.find("steamxr") != std::string::npos ||
           lowered.find("openvr") != std::string::npos;
}

}  // namespace

bool XrSession::Impl::Open() {
    depthExtensionEnabled = false;
    cylinderExtensionEnabled = false;
    bool runtimeOffersDepth = false;
    bool runtimeOffersCylinder = false;
    std::uint32_t extensionCount{};
    if (xrEnumerateInstanceExtensionProperties(nullptr, 0, &extensionCount, nullptr) == XR_SUCCESS &&
        extensionCount > 0) {
        std::vector<XrExtensionProperties> available(
            extensionCount, XrExtensionProperties{XR_TYPE_EXTENSION_PROPERTIES});
        if (xrEnumerateInstanceExtensionProperties(nullptr, extensionCount, &extensionCount,
                                                   available.data()) == XR_SUCCESS) {
            for (std::uint32_t i = 0; i < extensionCount; ++i) {
                if (options.depthEnabled &&
                    std::strcmp(available[i].extensionName, XR_KHR_COMPOSITION_LAYER_DEPTH_EXTENSION_NAME) == 0) {
                    runtimeOffersDepth = true;
                } else if (options.preferCylinderHud &&
                           std::strcmp(available[i].extensionName,
                                       XR_KHR_COMPOSITION_LAYER_CYLINDER_EXTENSION_NAME) == 0) {
                    runtimeOffersCylinder = true;
                }
            }
        }
    }

    std::array<const char*, 3> extensions{XR_KHR_D3D12_ENABLE_EXTENSION_NAME, nullptr, nullptr};
    std::uint32_t enabledCount = 1;
    if (runtimeOffersDepth) {
        extensions[enabledCount++] = XR_KHR_COMPOSITION_LAYER_DEPTH_EXTENSION_NAME;
    }
    if (runtimeOffersCylinder) {
        extensions[enabledCount++] = XR_KHR_COMPOSITION_LAYER_CYLINDER_EXTENSION_NAME;
    }

    XrInstanceCreateInfo instanceInfo{XR_TYPE_INSTANCE_CREATE_INFO};
    std::snprintf(instanceInfo.applicationInfo.applicationName,
                  sizeof(instanceInfo.applicationInfo.applicationName), "DWOriginsVR");
    instanceInfo.applicationInfo.applicationVersion = 1;
    instanceInfo.applicationInfo.apiVersion = XR_MAKE_VERSION(1, 0, 0);
    instanceInfo.enabledExtensionCount = enabledCount;
    instanceInfo.enabledExtensionNames = extensions.data();
    XrResult createResult = xrCreateInstance(&instanceInfo, &instance);
    if (createResult == XR_ERROR_EXTENSION_NOT_PRESENT && enabledCount > 1) {
        // Retry with depth-only first if cylinder was rejected, then core D3D12 only.
        if (runtimeOffersCylinder && runtimeOffersDepth) {
            runtimeOffersCylinder = false;
            extensions[1] = XR_KHR_COMPOSITION_LAYER_DEPTH_EXTENSION_NAME;
            instanceInfo.enabledExtensionCount = 2;
            createResult = xrCreateInstance(&instanceInfo, &instance);
        }
        if (createResult == XR_ERROR_EXTENSION_NOT_PRESENT) {
            runtimeOffersDepth = false;
            runtimeOffersCylinder = false;
            instanceInfo.enabledExtensionCount = 1;
            createResult = xrCreateInstance(&instanceInfo, &instance);
        }
    }
    if (!CheckXr(createResult, "xrCreateInstance")) {
        return false;
    }
    depthExtensionEnabled = runtimeOffersDepth;
    cylinderExtensionEnabled = runtimeOffersCylinder;

    XrInstanceProperties runtime{XR_TYPE_INSTANCE_PROPERTIES};
    bool haveRuntimeProperties = false;
    if (CheckXr(xrGetInstanceProperties(instance, &runtime), "xrGetInstanceProperties")) {
        haveRuntimeProperties = true;
        char message[XR_MAX_RUNTIME_NAME_SIZE + 80]{};
        std::snprintf(message, sizeof(message), "OpenXR runtime %s %u.%u.%u.",
                      runtime.runtimeName, static_cast<unsigned>(XR_VERSION_MAJOR(runtime.runtimeVersion)),
                      static_cast<unsigned>(XR_VERSION_MINOR(runtime.runtimeVersion)),
                      static_cast<unsigned>(XR_VERSION_PATCH(runtime.runtimeVersion)));
        Log(message);
    }

    bool steamVrCylinderFallback = false;
    if (cylinderExtensionEnabled && !options.forceCylinderHud && haveRuntimeProperties &&
        IsSteamVrOpenXrRuntimeName(runtime.runtimeName)) {
        // SteamVR's OpenXR cylinder composition layer mishandles premultiplied +
        // additive sRGB alpha transparency on HUD panels; automatically route
        // SteamVR to the exact D3D12 shader curved HUD (with full alpha parity
        // and curved depth stamping) unless the user explicitly forced cylinder.
        cylinderExtensionEnabled = false;
        steamVrCylinderFallback = true;
    }

    if (!options.depthEnabled) {
        Log("OpenXR depth layer disabled by user option (--vr-no-depth / DWORIGINSVR_DEPTH=off); using color-only submission.");
    } else {
        Log(depthExtensionEnabled
                ? "OpenXR enabled XR_KHR_composition_layer_depth for hardware reprojection/SSW."
                : "OpenXR runtime does not advertise XR_KHR_composition_layer_depth; using color-only submission.");
    }
    if (!options.preferCylinderHud) {
        Log("OpenXR native cylinder HUD disabled by user option (--vr-hud-shader / DWORIGINSVR_HUD_LAYER=shader); using shader HUD composite.");
    } else if (steamVrCylinderFallback) {
        Log("OpenXR detected SteamVR runtime; using exact D3D12 shader curved HUD instead of native cylinder layer for full alpha transparency parity.");
    } else {
        Log(cylinderExtensionEnabled
                ? "OpenXR enabled XR_KHR_composition_layer_cylinder for single-pass native 4:3 curved HUD."
                : "OpenXR runtime does not advertise XR_KHR_composition_layer_cylinder; using shader curved HUD composite.");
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
#ifndef DWORIGINSVR_XR_SESSION_TEST_ONLY
    const auto xrRenderExtent = ComputeXrRenderExtent(eyeExtents[0]);
    if (xrRenderExtent.width > 0 && xrRenderExtent.height > 0) {
        char message[192]{};
        std::snprintf(message, sizeof(message),
                      "OpenXR recommended eye resolution %dx%d -> Katana target %dx%d.",
                      eyeExtents[0].width, eyeExtents[0].height, xrRenderExtent.width, xrRenderExtent.height);
        Log(message);
        SetKatanaXrRenderExtent(static_cast<std::uint32_t>(xrRenderExtent.width),
                                static_cast<std::uint32_t>(xrRenderExtent.height));
    }
#endif
    canSubmit = TypelessFormat(format) != DXGI_FORMAT_UNKNOWN;
    return true;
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
    depthExtensionEnabled = false;
    cylinderExtensionEnabled = false;
    hudSwapchainFailed = false;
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
}

const XrSession::Impl::StereoPair* XrSession::Impl::RecentPair(XrDuration maxAge) const noexcept {
    if (!displayedPair) {
        return nullptr;
    }
    const auto& pair = stereoPairs[*displayedPair];
    const auto age = frameState.predictedDisplayTime - pair.displayTime;
    return age >= 0 && age <= maxAge ? &pair : nullptr;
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
    const auto waitResult = stereo_perf::Timed(stereo_perf::waitFrameNs, [&] {
        return xrWaitFrame(session, &wait, &frameState);
    });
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

std::optional<StereoFrame> XrSession::Impl::BeginStereoFrame(std::uint64_t serial) {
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
    const auto period = std::clamp(frameState.predictedDisplayPeriod, XrDuration{1}, kMaxDisplayPeriodClamp);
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

bool XrSession::Impl::FinishFrame(const StereoPair* pair, const XrCompositionLayerQuad* quad) {
    if (!frameBegun) {
        return false;
    }
    std::array<XrCompositionLayerProjectionView, 2> views;
    views.fill(XrCompositionLayerProjectionView{XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW});
    std::array<XrCompositionLayerDepthInfoKHR, 2> depthInfos;
    depthInfos.fill(XrCompositionLayerDepthInfoKHR{XR_TYPE_COMPOSITION_LAYER_DEPTH_INFO_KHR});
    XrCompositionLayerProjection projection{XR_TYPE_COMPOSITION_LAYER_PROJECTION};
    std::array<const XrCompositionLayerBaseHeader*, 3> layers{};
    std::uint32_t layerCount = 0;
    bool submittedDepth = false;

    XrFrameEndInfo info{XR_TYPE_FRAME_END_INFO};
    info.displayTime = frameState.predictedDisplayTime;
    info.environmentBlendMode = kBlendMode;
    if (pair && !reopen) {
        const bool attachDepth = pair->hasDepth && depthExtensionEnabled &&
                                 pair->depthEyes[0].handle != XR_NULL_HANDLE &&
                                 pair->depthEyes[1].handle != XR_NULL_HANDLE;
        for (std::size_t i = 0; i < views.size(); ++i) {
            views[i].pose = pair->views[i].pose;
            views[i].fov = pair->views[i].fov;
            views[i].subImage.swapchain = pair->eyes[i].handle;
            views[i].subImage.imageRect.extent = eyeExtents[i];
            if (attachDepth) {
                depthInfos[i].subImage.swapchain = pair->depthEyes[i].handle;
                depthInfos[i].subImage.imageRect.offset = {0, 0};
                depthInfos[i].subImage.imageRect.extent = eyeExtents[i];
                depthInfos[i].subImage.imageArrayIndex = 0;
                depthInfos[i].minDepth = 0.0f;
                depthInfos[i].maxDepth = 1.0f;
                depthInfos[i].nearZ = pair->depthNearZ[i];
                depthInfos[i].farZ = pair->depthFarZ[i];
                views[i].next = &depthInfos[i];
            }
        }
        submittedDepth = attachDepth;
        projection.space = localSpace;
        projection.viewCount = static_cast<std::uint32_t>(views.size());
        projection.views = views.data();
        layers[layerCount++] = reinterpret_cast<const XrCompositionLayerBaseHeader*>(&projection);
        if (pair->hasHudCylinder && cylinderExtensionEnabled && hudSwapchain.handle != XR_NULL_HANDLE) {
            layers[layerCount++] = reinterpret_cast<const XrCompositionLayerBaseHeader*>(&pair->hudCylinder);
        }
    }
    if (quad && !reopen) {
        layers[layerCount++] = reinterpret_cast<const XrCompositionLayerBaseHeader*>(quad);
    }
    if (layerCount > 0) {
        info.layerCount = layerCount;
        info.layers = layers.data();
    }

    frameBegun = false;
    pendingStereo.reset();
    const auto result = stereo_perf::Timed(stereo_perf::endFrameNs, [&] { return xrEndFrame(session, &info); });
    const bool accepted = CheckSession(result, "xrEndFrame");
    if (accepted && layerCount > 0) {
        if (!pair && quad && !loggedMenu) {
            loggedMenu = true;
            Log("OpenXR accepted a fixed straight-ahead game menu layer.");
        }
        if (pair && !loggedStereo) {
            loggedStereo = true;
            Log("OpenXR accepted a same-frame stereo projection layer.");
        }
        if (pair && submittedDepth && !loggedDepthSubmission) {
            loggedDepthSubmission = true;
            char message[192]{};
            std::snprintf(message, sizeof(message),
                          "OpenXR accepted stereo depth layer (DXGI %u, near=%.3fm, far=%.1fm).",
                          static_cast<unsigned>(depthSubmissionFormat),
                          static_cast<double>(pair->depthNearZ[0]),
                          static_cast<double>(pair->depthFarZ[0]));
            Log(message);
        }
    }
    return accepted && ((!pair && !quad) || layerCount > 0);
}

XrSession::XrSession() = default;

XrSession::~XrSession() {
    Reset();
}

bool XrSession::Configure(ID3D12Device* device, ID3D12CommandQueue* queue, DXGI_FORMAT format,
                          std::uint32_t width, std::uint32_t height, const XrSessionOptions& options) {
    constexpr auto maxExtent = static_cast<std::uint32_t>(std::numeric_limits<std::int32_t>::max());
    if (!device || !queue || width == 0 || width > maxExtent || height == 0 || height > maxExtent) {
        return false;
    }
    if (!impl_ || impl_->device.Get() != device || impl_->queue.Get() != queue ||
        impl_->options.depthEnabled != options.depthEnabled ||
        impl_->options.preferCylinderHud != options.preferCylinderHud ||
        impl_->options.forceCylinderHud != options.forceCylinderHud) {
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
        impl_->options = options;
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

bool XrSession::PrepareStereoSubmission() {
    return impl_ && impl_->PrepareStereoSubmission();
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
                               const std::array<EyeRenderSource, 2>& sources, bool repeatOnMissing,
                               const HudOverlaySource* hudOverlay, const XrPosef* hudAnchor,
                               const std::array<EyeDepthSource, 2>* depthSources) {
    return impl_ && impl_->EndStereoFrame(frame, rendered, sources, repeatOnMissing, hudOverlay,
                                          hudAnchor, depthSources);
}

bool XrSession::EndMenuFrame(const StereoFrame& frame, ID3D12Resource* presentedMenu,
                             const XrPosef* menuAnchor) {
    return impl_ && impl_->EndMenuFrame(frame, presentedMenu, menuAnchor);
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
