#include "xr_session_internal.hpp"
#include "stereo_perf.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <limits>
#include <string>
#include <vector>

namespace dwvr {
namespace {

using namespace xr_detail;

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

}  // namespace

using namespace xr_detail;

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
    depthSubmissionFormat = depthExtensionEnabled ? ChooseOpenXrDepthFormat(formats) : DXGI_FORMAT_UNKNOWN;
    if (depthExtensionEnabled) {
        if (depthSubmissionFormat != DXGI_FORMAT_UNKNOWN) {
            char msg[128]{};
            std::snprintf(msg, sizeof(msg), "OpenXR selected depth swapchain format DXGI %u.",
                          static_cast<unsigned>(depthSubmissionFormat));
            Log(msg);
        } else {
            Log("OpenXR runtime did not offer a compatible D3D12 depth swapchain format; continuing color-only.");
        }
    }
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
    depthSwapchainsReady = false;
    if (depthExtensionEnabled && depthSubmissionFormat != DXGI_FORMAT_UNKNOWN) {
        bool allDepthOk = true;
        for (auto& pair : stereoPairs) {
            for (std::size_t i = 0; i < pair.depthEyes.size(); ++i) {
                if (!CreateDepthSwapchain(pair.depthEyes[i], eyeExtents[i])) {
                    allDepthOk = false;
                    break;
                }
            }
            if (!allDepthOk) {
                break;
            }
        }
        if (allDepthOk) {
            depthSwapchainsReady = true;
        } else {
            for (auto& pair : stereoPairs) {
                for (auto& depthEye : pair.depthEyes) {
                    DestroySwapchain(depthEye);
                }
            }
            Log("OpenXR depth swapchain creation failed; falling back to color-only submission.");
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

bool XrSession::Impl::CreateDepthSwapchain(Swapchain& swapchain, const XrExtent2Di& extent) {
    if (depthSubmissionFormat == DXGI_FORMAT_UNKNOWN) {
        return false;
    }
    XrSwapchainCreateInfo info{XR_TYPE_SWAPCHAIN_CREATE_INFO};
    info.usageFlags = XR_SWAPCHAIN_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
    info.format = depthSubmissionFormat;
    info.sampleCount = 1;
    info.width = static_cast<std::uint32_t>(extent.width);
    info.height = static_cast<std::uint32_t>(extent.height);
    info.faceCount = 1;
    info.arraySize = 1;
    info.mipCount = 1;
    if (!CheckSession(xrCreateSwapchain(session, &info, &swapchain.handle), "xrCreateSwapchain(depth)")) {
        return false;
    }

    std::uint32_t count{};
    if (!CheckSession(xrEnumerateSwapchainImages(swapchain.handle, 0, &count, nullptr),
                      "xrEnumerateSwapchainImages(depth)") || count == 0) {
        return false;
    }
    swapchain.images.assign(count, XrSwapchainImageD3D12KHR{XR_TYPE_SWAPCHAIN_IMAGE_D3D12_KHR});
    auto* images = reinterpret_cast<XrSwapchainImageBaseHeader*>(swapchain.images.data());
    if (!CheckSession(xrEnumerateSwapchainImages(swapchain.handle, count, &count, images),
                      "xrEnumerateSwapchainImages(depth)")) {
        return false;
    }
    for (const auto& image : swapchain.images) {
        const auto desc = image.texture ? image.texture->GetDesc() : D3D12_RESOURCE_DESC{};
        if (!HasCopyDimensions(desc, info.width, info.height) ||
            (desc.Format != depthSubmissionFormat && desc.Format != TypelessDepthFormat(depthSubmissionFormat)) ||
            (desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) == 0) {
            Log("An OpenXR depth swapchain texture is incompatible with the selected depth format.");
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
    DXGI_FORMAT activeDepthFormat = DXGI_FORMAT_UNKNOWN;
    if (depthExtensionEnabled && depthSubmissionFormat != DXGI_FORMAT_UNKNOWN) {
        if (depthBlit.Initialize(device.Get(), nodeMask, depthSubmissionFormat, static_cast<UINT>(copies.size()))) {
            activeDepthFormat = depthSubmissionFormat;
        } else {
            Log("OpenXR depth blit pipeline failed to initialize; continuing color-only.");
            depthSubmissionFormat = DXGI_FORMAT_UNKNOWN;
        }
    }
    if (!blit.Initialize(device.Get(), nodeMask, blitSourceView, submissionFormat, static_cast<UINT>(copies.size())) ||
        !curvedHud.Initialize(device.Get(), nodeMask, submissionFormat, static_cast<UINT>(copies.size()),
                              activeDepthFormat)) {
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
    FinishFrame();
    ClearHistory();
    loggedStereo = false;
    loggedDepthSubmission = false;
    loggedSymmetricCrop = false;
    DrainCopies();
    for (auto& copy : copies) {
        copy.ReleaseSources();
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
        for (auto& depthEye : pair.depthEyes) {
            DestroySwapchain(depthEye);
        }
        pair.hasDepth = false;
    }
    swapchainsReady = false;
    depthSwapchainsReady = false;
}

void XrSession::Impl::ReleaseSubmission() {
    ReleaseCopyCommands();
    ReleaseStereoSwapchains();
    DestroySwapchain(menuSwapchain);
    submissionFormat = DXGI_FORMAT_UNKNOWN;
    blitSourceView = DXGI_FORMAT_UNKNOWN;
    depthSubmissionFormat = DXGI_FORMAT_UNKNOWN;
    directCopyCompatible = false;
    canSubmit = false;
}

void XrSession::Impl::ReleaseCopyCommands() {
    InvalidateSource();
    copies = {};
    blit = {};
    depthBlit = {};
    curvedHud = {};
    fence.Reset();
    lastFence = 0;
    signalFailed = false;
    copyCommandsReady = false;
    loggedStereo = false;
    loggedDepthSubmission = false;
    loggedSymmetricCrop = false;
    loggedCurvedHud = false;
    loggedMenu = false;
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
            copy.ReleaseSources();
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

bool XrSession::Impl::CopyImage(CopyCommands& commands, ID3D12Resource* destination,
                                ID3D12Resource* depthDestination, ID3D12Resource* source,
                                D3D12_RESOURCE_STATES sourceState, CopySourceLifetime lifetime,
                                const XrBlitUvRect& uvRect, const HudDrawArgs* hudDraw,
                                const DepthDrawArgs* depthDraw, bool* outDepthCopied) {
    if (outDepthCopied) {
        *outDepthCopied = false;
    }
    if (!CheckD3D(commands.allocator->Reset(), "ID3D12CommandAllocator::Reset") ||
        !CheckD3D(commands.list->Reset(commands.allocator.Get(), nullptr), "ID3D12GraphicsCommandList::Reset")) {
        reopen = true;
        return false;
    }

    const auto commandSlot = static_cast<UINT>(&commands - copies.data());
    const auto sourceDesc = source->GetDesc();
    const bool needsCrop = !IsIdentityUvRect(uvRect);
    // Validation also accepts BGRA eyes for an RGBA session (and vice
    // versa). Only a typed blit can convert between those channel orders.
    if (directCopyCompatible && !needsCrop && TypelessFormat(sourceDesc.Format) == TypelessFormat(submissionFormat) &&
        HasCopyDimensions(destination->GetDesc(), static_cast<std::uint32_t>(sourceDesc.Width), sourceDesc.Height)) {
        RecordDirectCopy(commands.list.Get(), destination, source, sourceState);
    } else {
        if (!blit.Record(commands.list.Get(), commandSlot, destination, source, sourceState, uvRect)) {
            reopen = true;
            return false;
        }
    }

    ID3D12Resource* retainedDepth = nullptr;
    bool depthCopied = false;
    if (depthDestination && depthDraw && depthDraw->resource) {
        if (depthBlit.Record(commands.list.Get(), commandSlot, depthDestination, depthDraw->resource,
                             depthDraw->state, depthDraw->uvRect)) {
            retainedDepth = depthDraw->resource;
            depthCopied = true;
        }
    }

    ID3D12Resource* retainedHudBlack = nullptr;
    ID3D12Resource* retainedHudGray = nullptr;
    if (hudDraw && hudDraw->blackResource && hudDraw->grayResource) {
        const CurvedHudParams hudParams{};
        if (curvedHud.Record(commands.list.Get(), commandSlot, destination,
                             hudDraw->blackResource, hudDraw->blackState,
                             hudDraw->grayResource, hudDraw->grayState,
                             hudDraw->anchor, hudDraw->views, hudDraw->eyeIndex, hudParams,
                             depthCopied ? depthDestination : nullptr,
                             depthCopied ? depthDraw->nearZ : 0.05f,
                             depthCopied ? depthDraw->farZ : 100.0f)) {
            retainedHudBlack = hudDraw->blackResource;
            retainedHudGray = hudDraw->grayResource;
            if (!loggedCurvedHud) {
                loggedCurvedHud = true;
                const auto hudDesc = hudDraw->blackResource->GetDesc();
                char msg[224]{};
                std::snprintf(msg, sizeof(msg),
                              "OpenXR compositing dual-matted 4:3 curved 3D HUD (%llux%u, dist=%.2fm, arc=%.2fx%.2fm, R=%.2fm).",
                              static_cast<unsigned long long>(hudDesc.Width), hudDesc.Height,
                              static_cast<double>(hudParams.distanceMeters),
                              static_cast<double>(hudParams.arcWidthMeters),
                              static_cast<double>(hudParams.heightMeters),
                              static_cast<double>(hudParams.cylinderRadiusMeters));
                Log(msg);
            }
        }
    }

    if (!CheckD3D(commands.list->Close(), "ID3D12GraphicsCommandList::Close")) {
        reopen = true;
        return false;
    }

    commands.Retain(0, source);
    commands.Retain(1, retainedDepth);
    commands.Retain(2, retainedHudBlack);
    commands.Retain(3, retainedHudGray);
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
        commands.ReleaseSources();
    }
    if (outDepthCopied) {
        *outDepthCopied = depthCopied;
    }
    return true;
}

bool XrSession::Impl::CopyEye(CopyCommands& commands, Swapchain& eye, Swapchain* depthEye,
                              ID3D12Resource* source, D3D12_RESOURCE_STATES sourceState,
                              const XrBlitUvRect& uvRect, const HudDrawArgs* hudDraw,
                              const DepthDrawArgs* depthDraw, bool* outDepthCopied) {
    const auto desc = source->GetDesc();
    if (!HasAcceptedEyeDimensions(desc, eye.extent, width, height) || !CompatibleColorFormat(desc.Format, format)) {
        if (!warnedSource) {
            Log("Skipped an OpenXR frame because its source size or format has no compatible transfer path.");
            warnedSource = true;
        }
        return false;
    }
    return CopySwapchainImage(commands, eye, depthEye, source, sourceState, CopySourceLifetime::Retained,
                              uvRect, hudDraw, depthDraw, outDepthCopied);
}

bool XrSession::Impl::CopySwapchainImage(CopyCommands& commands, Swapchain& swapchain, Swapchain* depthSwapchain,
                                         ID3D12Resource* source, D3D12_RESOURCE_STATES sourceState,
                                         CopySourceLifetime lifetime, const XrBlitUvRect& uvRect,
                                         const HudDrawArgs* hudDraw, const DepthDrawArgs* depthDraw,
                                         bool* outDepthCopied) {
    if (outDepthCopied) {
        *outDepthCopied = false;
    }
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
    const auto waitResult = stereo_perf::Timed(stereo_perf::waitImageNs, [&] {
        return xrWaitSwapchainImage(swapchain.handle, &wait);
    });
    if (waitResult == XR_TIMEOUT_EXPIRED) {
        stereo_perf::colorTimeouts.Add();
        return false;
    }
    if (!CheckSession(waitResult, "xrWaitSwapchainImage")) {
        reopen = true;
        return false;
    }

    ID3D12Resource* depthTarget = nullptr;
    bool depthWaited = false;
    if (depthSwapchain && depthSwapchain->handle != XR_NULL_HANDLE && depthDraw && depthDraw->resource) {
        bool acquiredOk = depthSwapchain->acquired.has_value();
        if (!acquiredOk) {
            XrSwapchainImageAcquireInfo acquire{XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
            std::uint32_t dIndex{};
            if (CheckSession(xrAcquireSwapchainImage(depthSwapchain->handle, &acquire, &dIndex),
                             "xrAcquireSwapchainImage(depth)")) {
                depthSwapchain->acquired = dIndex;
                acquiredOk = true;
            }
        }
        if (acquiredOk) {
            const auto dWait = stereo_perf::Timed(stereo_perf::waitImageNs, [&] {
                return xrWaitSwapchainImage(depthSwapchain->handle, &wait);
            });
            if (dWait == XR_SUCCESS) {
                depthWaited = true;
                const auto dIndex = *depthSwapchain->acquired;
                if (dIndex < depthSwapchain->images.size()) {
                    depthTarget = depthSwapchain->images[dIndex].texture;
                }
            } else if (dWait == XR_TIMEOUT_EXPIRED) {
                stereo_perf::depthTimeouts.Add();
            } else {
                CheckSession(dWait, "xrWaitSwapchainImage(depth)");
            }
        }
    }

    const auto index = *swapchain.acquired;
    const bool validIndex = index < swapchain.images.size();
    if (!validIndex) {
        Log("The OpenXR runtime acquired an unknown swapchain image index.");
        reopen = true;
    }
    bool depthCopied = false;
    const bool copied = validIndex && CopyImage(commands, swapchain.images[index].texture, depthTarget,
                                                source, sourceState, lifetime, uvRect, hudDraw,
                                                depthTarget ? depthDraw : nullptr, &depthCopied);
    if (depthWaited) {
        XrSwapchainImageReleaseInfo depthRelease{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
        if (!CheckSession(xrReleaseSwapchainImage(depthSwapchain->handle, &depthRelease),
                          "xrReleaseSwapchainImage(depth)")) {
            depthCopied = false;
        }
        depthSwapchain->acquired.reset();
    }
    XrSwapchainImageReleaseInfo release{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
    if (!CheckSession(xrReleaseSwapchainImage(swapchain.handle, &release), "xrReleaseSwapchainImage")) {
        reopen = true;
        return false;
    }
    swapchain.acquired.reset();
    if (outDepthCopied) {
        *outDepthCopied = copied && depthCopied;
    }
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
    if (!frameBegun || !pendingStereo || stereoAllocationFailed || !PrepareTransfer()) {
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
        if (!HasAcceptedEyeDimensions(desc, frame.renderExtents[eye], width, height) ||
            !CompatibleColorFormat(desc.Format, format) ||
            !SupportsStereoSourceState(desc, source.sourceState)) {
            static bool loggedReject = false;
            if (!loggedReject) {
                loggedReject = true;
                char msg[224]{};
                std::snprintf(msg, sizeof(msg),
                              "OpenXR rejected stereo eye %zu source: %llux%u fmt=%u state=%u "
                              "(expected eye=%dx%d desktop=%ux%u fmt=%u).",
                              eye, static_cast<unsigned long long>(desc.Width), desc.Height,
                              static_cast<unsigned>(desc.Format), static_cast<unsigned>(source.sourceState),
                              frame.renderExtents[eye].width, frame.renderExtents[eye].height,
                              width, height, static_cast<unsigned>(format));
                Log(msg);
            }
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

bool XrSession::Impl::ValidateStereoDepthSources(
    const std::array<EyeDepthSource, 2>* depthSources) const {
    if (!depthSources || !depthExtensionEnabled || !depthSwapchainsReady ||
        depthSubmissionFormat == DXGI_FORMAT_UNKNOWN) {
        return false;
    }
    const auto boundQueue = ComIdentity(queue.Get());
    const auto boundDevice = ComIdentity(device.Get());
    if (!boundQueue || !boundDevice) {
        return false;
    }
    std::array<ComPtr<IUnknown>, 2> ids;
    for (std::size_t eye = 0; eye < depthSources->size(); ++eye) {
        const auto& src = (*depthSources)[eye];
        if (!src.resource || !src.producerQueue ||
            !std::isfinite(src.nearZ) || !std::isfinite(src.farZ) ||
            src.nearZ <= 0.0f || src.farZ <= src.nearZ ||
            ComIdentity(src.producerQueue).Get() != boundQueue.Get()) {
            return false;
        }
        const auto desc = src.resource->GetDesc();
        if (!HasValidRenderDimensions(desc) ||
            ResolveDepthSrvFormat(desc.Format) == DXGI_FORMAT_UNKNOWN ||
            !SupportsStereoDepthSourceState(desc, src.sourceState)) {
            return false;
        }
        ComPtr<ID3D12Device> resDevice;
        if (FAILED(src.resource->GetDevice(IID_PPV_ARGS(resDevice.GetAddressOf()))) || !resDevice ||
            ComIdentity(resDevice.Get()).Get() != boundDevice.Get()) {
            return false;
        }
        ids[eye] = ComIdentity(src.resource);
        if (!ids[eye]) {
            return false;
        }
    }
    return ids[0].Get() != ids[1].Get();
}

bool XrSession::Impl::ValidateHudOverlay(const HudOverlaySource* hudOverlay) const {
    if (!hudOverlay || !hudOverlay->blackResource || !hudOverlay->grayResource || !hudOverlay->producerQueue) {
        return false;
    }
    const auto boundQueue = ComIdentity(queue.Get());
    const auto boundDevice = ComIdentity(device.Get());
    if (!boundQueue || !boundDevice || ComIdentity(hudOverlay->producerQueue).Get() != boundQueue.Get()) {
        return false;
    }
    const auto blackId = ComIdentity(hudOverlay->blackResource);
    const auto grayId = ComIdentity(hudOverlay->grayResource);
    if (!blackId || !grayId || blackId.Get() == grayId.Get()) {
        return false;
    }
    const auto blackDesc = hudOverlay->blackResource->GetDesc();
    const auto grayDesc = hudOverlay->grayResource->GetDesc();
    if (!HasValidRenderDimensions(blackDesc) || !HasValidRenderDimensions(grayDesc) ||
        blackDesc.Width != grayDesc.Width || blackDesc.Height != grayDesc.Height ||
        blackDesc.Format != grayDesc.Format || !CompatibleColorFormat(blackDesc.Format, format) ||
        !SupportsStereoSourceState(blackDesc, hudOverlay->blackState) ||
        !SupportsStereoSourceState(grayDesc, hudOverlay->grayState) ||
        (blackDesc.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) != 0 ||
        (grayDesc.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) != 0) {
        return false;
    }
    ComPtr<ID3D12Device> blackDevice;
    ComPtr<ID3D12Device> grayDevice;
    return SUCCEEDED(hudOverlay->blackResource->GetDevice(IID_PPV_ARGS(blackDevice.GetAddressOf()))) &&
           SUCCEEDED(hudOverlay->grayResource->GetDevice(IID_PPV_ARGS(grayDevice.GetAddressOf()))) &&
           blackDevice && grayDevice &&
           ComIdentity(blackDevice.Get()).Get() == boundDevice.Get() &&
           ComIdentity(grayDevice.Get()).Get() == boundDevice.Get();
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
                                     const std::array<EyeRenderSource, 2>& sources, bool repeatOnMissing,
                                     const HudOverlaySource* hudOverlay, const XrPosef* hudAnchor,
                                     const std::array<EyeDepthSource, 2>* depthSources) {
    if (!MatchesPendingStereoFrame(frame)) {
        return false;
    }

    const bool unchanged = HasUnchangedStereoFrame(frame);
    if (unchanged && repeatOnMissing && !sources[0].resource && !sources[1].resource) {
        FinishFrame(RecentPair(kMaxStereoReprojectAge));
        return false;
    }
    const auto writePair = displayedPair ? 1 - *displayedPair : 0;
    auto& pair = stereoPairs[writePair];
    bool copied = false;
    bool depthCopied0 = false;
    bool depthCopied1 = false;
    try {
        const bool validRendered = rendered.serial != 0 &&
                                   rendered.trackingOrigin == pendingStereo->trackingOrigin;
        if (unchanged && validRendered && ValidateStereoSources(rendered, sources) && PrepareStereoSubmission()) {
            const auto commands = GetReadyCopies();
            if (!commands[1]) stereo_perf::slotsBusy.Add();
            const auto uv0 = ComputeSymmetricFovUvRect(rendered.views[0].fov);
            const auto uv1 = ComputeSymmetricFovUvRect(rendered.views[1].fov);
            const bool useHud = ValidateHudOverlay(hudOverlay);
            HudDrawArgs hud0{};
            HudDrawArgs hud1{};
            if (useHud) {
                const XrPosef anchorPose = hudAnchor ? *hudAnchor : rendered.head;
                hud0 = {hudOverlay->blackResource, hudOverlay->grayResource,
                        hudOverlay->blackState, hudOverlay->grayState,
                        anchorPose, rendered.views, 0u};
                hud1 = {hudOverlay->blackResource, hudOverlay->grayResource,
                        hudOverlay->blackState, hudOverlay->grayState,
                        anchorPose, rendered.views, 1u};
            }
            const bool useDepth = ValidateStereoDepthSources(depthSources);
            DepthDrawArgs depth0{};
            DepthDrawArgs depth1{};
            if (useDepth) {
                depth0 = {(*depthSources)[0].resource, (*depthSources)[0].sourceState,
                          ComposeDepthUvRect((*depthSources)[0].activeUvRect, uv0),
                          (*depthSources)[0].nearZ, (*depthSources)[0].farZ};
                depth1 = {(*depthSources)[1].resource, (*depthSources)[1].sourceState,
                          ComposeDepthUvRect((*depthSources)[1].activeUvRect, uv1),
                          (*depthSources)[1].nearZ, (*depthSources)[1].farZ};
            }
            const auto copyEye = [&](std::size_t i, const XrBlitUvRect& uv,
                                     const HudDrawArgs& hud, const DepthDrawArgs& depth, bool& hasDepth) {
                auto& slot = *commands[i];
                // Pin before executing the list, even if a later signal or
                // the second eye fails. GetReadyCopies retires each slot.
                slot.leases[0] = sources[i].lease;
                if (useDepth) slot.leases[1] = (*depthSources)[i].lease;
                if (useHud) {
                    slot.leases[2] = hudOverlay->leases[0];
                    slot.leases[3] = hudOverlay->leases[1];
                }
                return CopyEye(slot, pair.eyes[i], useDepth ? &pair.depthEyes[i] : nullptr,
                               sources[i].resource, sources[i].sourceState, uv,
                               useHud ? &hud : nullptr, useDepth ? &depth : nullptr, &hasDepth);
            };
            copied = commands[1] && copyEye(0, uv0, hud0, depth0, depthCopied0) &&
                     copyEye(1, uv1, hud1, depth1, depthCopied1);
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
    pair.hasDepth = depthCopied0 && depthCopied1 && depthSources != nullptr;
    if (pair.hasDepth) {
        pair.depthNearZ = {(*depthSources)[0].nearZ, (*depthSources)[1].nearZ};
        pair.depthFarZ = {(*depthSources)[0].farZ, (*depthSources)[1].farZ};
    }
    pair.displayTime = pendingStereo->predictedDisplayTime;
    if (!FinishFrame(&pair)) {
        return false;
    }
    displayedPair = writePair;
    return true;
}

bool XrSession::Impl::EndMenuFrame(const StereoFrame& frame, ID3D12Resource* presentedMenu,
                                   const XrPosef* menuAnchor) {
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
                copied = commands && CopySwapchainImage(*commands, menuSwapchain, nullptr, presentedMenu,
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
    // The back buffer already contains the composited game image. Anchor fixed
    // straight ahead in localSpace so turning the head never drags menus around.
    menu.layerFlags = 0;
    menu.space = localSpace;
    menu.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
    menu.subImage.swapchain = menuSwapchain.handle;
    menu.subImage.imageRect.extent = menuSwapchain.extent;
    // Anchor menu yaw to the reference anchor while keeping vertical/lateral
    // origin at the player's current eye height so the quad stays strictly upright
    // at eye level without tilting downward when sitting or adjusting posture.
    const XrPosef menuRef{menuAnchor ? menuAnchor->orientation : frame.head.orientation, frame.head.position};
    menu.pose = ComputeFixedUiQuadPose(menuRef, kMenuDistanceMeters);
    menu.size = {std::min(kMenuMaxWidthMeters, kMenuMaxHeightMeters * aspect),
                 std::min(kMenuMaxHeightMeters, kMenuMaxWidthMeters / aspect)};
    return FinishFrame(nullptr, &menu);
}

}  // namespace dwvr
