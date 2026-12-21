#include "xr_session_internal.hpp"

#include <algorithm>
#include <array>
#include <cstdio>
#include <optional>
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

bool XrSession::Impl::PrepareHudSwapchain(std::uint32_t hudWidth, std::uint32_t hudHeight) {
    if (!cylinderExtensionEnabled || hudSwapchainFailed || submissionFormat == DXGI_FORMAT_UNKNOWN) {
        return false;
    }
    const auto targetExtent = ComputeHudCylinderSwapchainExtent(hudWidth, hudHeight);
    if (targetExtent.width <= 0 || targetExtent.height <= 0) {
        return false;
    }
    if (hudSwapchain.handle != XR_NULL_HANDLE &&
        hudSwapchain.extent.width == targetExtent.width &&
        hudSwapchain.extent.height == targetExtent.height) {
        return true;
    }
    if (hudSwapchain.handle != XR_NULL_HANDLE) {
        DrainCopies();
        for (auto& pair : stereoPairs) {
            pair.hasHudCylinder = false;
        }
        DestroySwapchain(hudSwapchain);
    }
    XrSwapchainCreateInfo info{XR_TYPE_SWAPCHAIN_CREATE_INFO};
    info.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_SAMPLED_BIT;
    info.format = submissionFormat;
    info.sampleCount = 1;
    info.width = static_cast<std::uint32_t>(targetExtent.width);
    info.height = static_cast<std::uint32_t>(targetExtent.height);
    info.faceCount = 1;
    info.arraySize = 1;
    info.mipCount = 1;
    if (!CheckSession(xrCreateSwapchain(session, &info, &hudSwapchain.handle), "xrCreateSwapchain(hud)")) {
        hudSwapchain = {};
        hudSwapchainFailed = true;
        Log("OpenXR native cylinder HUD swapchain creation failed; falling back to shader curved HUD.");
        return false;
    }
    std::uint32_t count{};
    if (!CheckSession(xrEnumerateSwapchainImages(hudSwapchain.handle, 0, &count, nullptr),
                      "xrEnumerateSwapchainImages(hud)") || count == 0) {
        DestroySwapchain(hudSwapchain);
        hudSwapchainFailed = true;
        return false;
    }
    hudSwapchain.images.assign(count, XrSwapchainImageD3D12KHR{XR_TYPE_SWAPCHAIN_IMAGE_D3D12_KHR});
    auto* images = reinterpret_cast<XrSwapchainImageBaseHeader*>(hudSwapchain.images.data());
    if (!CheckSession(xrEnumerateSwapchainImages(hudSwapchain.handle, count, &count, images),
                      "xrEnumerateSwapchainImages(hud)")) {
        DestroySwapchain(hudSwapchain);
        hudSwapchainFailed = true;
        return false;
    }
    for (const auto& image : hudSwapchain.images) {
        const auto desc = image.texture ? image.texture->GetDesc() : D3D12_RESOURCE_DESC{};
        if (!HasCopyDimensions(desc, info.width, info.height) ||
            (desc.Format != submissionFormat && desc.Format != TypelessFormat(submissionFormat)) ||
            (desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) == 0) {
            Log("An OpenXR cylinder HUD swapchain texture is incompatible; falling back to shader curved HUD.");
            DestroySwapchain(hudSwapchain);
            hudSwapchainFailed = true;
            return false;
        }
    }
    hudSwapchain.extent = targetExtent;
    return true;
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
        pair.hasHudCylinder = false;
    }
    DestroySwapchain(hudSwapchain);
    hudSwapchainFailed = false;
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
    loggedCylinderHud = false;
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

}  // namespace dwvr
