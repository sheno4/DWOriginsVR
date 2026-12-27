#include "xr_session_internal.hpp"
#include "stereo_perf.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <limits>
#include <vector>

namespace dwvr {

using namespace xr_detail;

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

bool XrSession::Impl::RecordEyeList(CopyCommands& commands, ID3D12Resource* destination,
                                    ID3D12Resource* depthDestination, ID3D12Resource* source,
                                    D3D12_RESOURCE_STATES sourceState, const XrBlitUvRect& uvRect,
                                    const HudDrawArgs* hudDraw, bool hudFadeOnly,
                                    ID3D12Resource* hudCylinderDestination,
                                    const DepthDrawArgs* depthDraw, bool* outDepthCopied,
                                    ID3D12Resource** outRetainedDepth,
                                    ID3D12Resource** outRetainedHudBlack,
                                    ID3D12Resource** outRetainedHudGray) {
    if (outDepthCopied) *outDepthCopied = false;
    if (outRetainedDepth) *outRetainedDepth = nullptr;
    if (outRetainedHudBlack) *outRetainedHudBlack = nullptr;
    if (outRetainedHudGray) *outRetainedHudGray = nullptr;

    if (!CheckD3D(commands.allocator->Reset(), "ID3D12CommandAllocator::Reset") ||
        !CheckD3D(commands.list->Reset(commands.allocator.Get(), nullptr), "ID3D12GraphicsCommandList::Reset")) {
        reopen = true;
        return false;
    }

    const auto commandSlot = static_cast<UINT>(&commands - copies.data());
    const auto sourceDesc = source->GetDesc();
    const bool needsCrop = !IsIdentityUvRect(uvRect);
    if (directCopyCompatible && !needsCrop && TypelessFormat(sourceDesc.Format) == TypelessFormat(submissionFormat) &&
        HasCopyDimensions(destination->GetDesc(), static_cast<std::uint32_t>(sourceDesc.Width), sourceDesc.Height)) {
        RecordDirectCopy(commands.list.Get(), destination, source, sourceState);
    } else {
        if (!blit.Record(commands.list.Get(), commandSlot, destination, source, sourceState, uvRect)) {
            commands.list->Close();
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
        if (hudFadeOnly) {
            if (hudCylinderDestination) {
                if (!curvedHud.RecordFullFovFadeAndMatteResolve(commands.list.Get(), commandSlot,
                                                                destination, hudCylinderDestination,
                                                                hudDraw->blackResource, hudDraw->blackState,
                                                                hudDraw->grayResource, hudDraw->grayState)) {
                    commands.list->Close();
                    return false;
                }
                retainedHudBlack = hudDraw->blackResource;
                retainedHudGray = hudDraw->grayResource;
                if (!loggedCylinderHud) {
                    loggedCylinderHud = true;
                    const CurvedHudParams hudParams{};
                    const auto hudSrcDesc = hudDraw->blackResource->GetDesc();
                    const auto hudDstDesc = hudCylinderDestination->GetDesc();
                    char msg[240]{};
                    std::snprintf(msg, sizeof(msg),
                                  "OpenXR submitting native 4:3 cylinder HUD layer (%llux%u -> %llux%u, dist=%.2fm, arc=%.2fx%.2fm, R=%.2fm).",
                                  static_cast<unsigned long long>(hudSrcDesc.Width), hudSrcDesc.Height,
                                  static_cast<unsigned long long>(hudDstDesc.Width), hudDstDesc.Height,
                                  static_cast<double>(hudParams.distanceMeters),
                                  static_cast<double>(hudParams.arcWidthMeters),
                                  static_cast<double>(hudParams.heightMeters),
                                  static_cast<double>(hudParams.cylinderRadiusMeters));
                    Log(msg);
                }
            } else if (curvedHud.RecordFullFovFadeOnly(commands.list.Get(), commandSlot, destination,
                                                       hudDraw->blackResource, hudDraw->blackState,
                                                       hudDraw->grayResource, hudDraw->grayState)) {
                retainedHudBlack = hudDraw->blackResource;
                retainedHudGray = hudDraw->grayResource;
            }
        } else {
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
    }

    if (!CheckD3D(commands.list->Close(), "ID3D12GraphicsCommandList::Close")) {
        reopen = true;
        return false;
    }
    if (outDepthCopied) *outDepthCopied = depthCopied;
    if (outRetainedDepth) *outRetainedDepth = retainedDepth;
    if (outRetainedHudBlack) *outRetainedHudBlack = retainedHudBlack;
    if (outRetainedHudGray) *outRetainedHudGray = retainedHudGray;
    return true;
}

bool XrSession::Impl::CopyStereoPairBatched(std::array<CopyCommands*, 2> commands, StereoPair& pair,
                                            const std::array<EyeRenderSource, 2>& sources,
                                            const std::array<XrBlitUvRect, 2>& uvs,
                                            const std::array<HudDrawArgs, 2>* hudDraws,
                                            bool useCylinderHud,
                                            const std::array<DepthDrawArgs, 2>* depthDraws,
                                            std::array<bool, 2>& outDepthCopied,
                                            bool& outHudCylinderWritten) {
    outDepthCopied = {false, false};
    outHudCylinderWritten = false;
    if (!commands[0] || !commands[1]) {
        return false;
    }
    for (std::size_t i = 0; i < 2; ++i) {
        const auto desc = sources[i].resource->GetDesc();
        if (!HasAcceptedEyeDimensions(desc, pair.eyes[i].extent, width, height) ||
            !CompatibleColorFormat(desc.Format, format)) {
            if (!warnedSource) {
                Log("Skipped an OpenXR frame because its source size or format has no compatible transfer path.");
                warnedSource = true;
            }
            return false;
        }
    }

    XrSwapchainImageWaitInfo wait{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
    wait.timeout = std::clamp(frameState.predictedDisplayPeriod / 2, XrDuration{0}, kMaxImageWait);

    const auto acquireAndWait = [&](Swapchain& sc, const char* acquireOp, const char* waitOp,
                                    stereo_perf::Counter* timeoutCounter) -> bool {
        if (!sc.acquired) {
            XrSwapchainImageAcquireInfo acquire{XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
            std::uint32_t index{};
            if (!CheckSession(xrAcquireSwapchainImage(sc.handle, &acquire, &index), acquireOp)) {
                return false;
            }
            sc.acquired = index;
        }
        const auto waitResult = stereo_perf::Timed(stereo_perf::waitImageNs, [&] {
            return xrWaitSwapchainImage(sc.handle, &wait);
        });
        if (waitResult == XR_TIMEOUT_EXPIRED) {
            if (timeoutCounter) timeoutCounter->Add();
            return false;
        }
        if (!CheckSession(waitResult, waitOp)) {
            reopen = true;
            return false;
        }
        return true;
    };
    const auto releaseSwapchain = [&](Swapchain& sc, const char* op) -> bool {
        XrSwapchainImageReleaseInfo release{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
        const bool ok = CheckSession(xrReleaseSwapchainImage(sc.handle, &release), op);
        sc.acquired.reset();
        return ok;
    };

    std::array<bool, 2> colorWaited{false, false};
    std::array<bool, 2> depthWaited{false, false};
    bool hudWaited = false;
    std::array<ID3D12Resource*, 2> colorTargets{};
    std::array<ID3D12Resource*, 2> depthTargets{};
    ID3D12Resource* hudTarget = nullptr;

    const auto releaseAllWaited = [&](bool releaseCommandSources = false) -> bool {
        if (releaseCommandSources) {
            commands[0]->ReleaseSources();
            commands[1]->ReleaseSources();
        }
        bool ok = true;
        if (hudWaited) {
            ok = releaseSwapchain(hudSwapchain, "xrReleaseSwapchainImage(hud)") && ok;
            hudWaited = false;
        }
        for (std::size_t i = 0; i < 2; ++i) {
            if (depthWaited[i]) {
                if (!releaseSwapchain(pair.depthEyes[i], "xrReleaseSwapchainImage(depth)")) {
                    outDepthCopied[i] = false;
                }
                depthWaited[i] = false;
            }
            if (colorWaited[i]) {
                if (!releaseSwapchain(pair.eyes[i], "xrReleaseSwapchainImage")) {
                    reopen = true;
                    ok = false;
                }
                colorWaited[i] = false;
            }
        }
        return ok;
    };

    // Acquire and wait all required swapchains before recording or submitting GPU work.
    for (std::size_t i = 0; i < 2; ++i) {
        if (!acquireAndWait(pair.eyes[i], "xrAcquireSwapchainImage", "xrWaitSwapchainImage",
                            &stereo_perf::colorTimeouts)) {
            releaseAllWaited(true);
            return false;
        }
        colorWaited[i] = true;
        const auto idx = *pair.eyes[i].acquired;
        if (idx >= pair.eyes[i].images.size()) {
            Log("The OpenXR runtime acquired an unknown swapchain image index.");
            reopen = true;
            releaseAllWaited(true);
            return false;
        }
        colorTargets[i] = pair.eyes[i].images[idx].texture;

        if (depthDraws && pair.depthEyes[i].handle != XR_NULL_HANDLE && (*depthDraws)[i].resource) {
            if (acquireAndWait(pair.depthEyes[i], "xrAcquireSwapchainImage(depth)",
                               "xrWaitSwapchainImage(depth)", &stereo_perf::depthTimeouts)) {
                depthWaited[i] = true;
                const auto dIdx = *pair.depthEyes[i].acquired;
                if (dIdx < pair.depthEyes[i].images.size()) {
                    depthTargets[i] = pair.depthEyes[i].images[dIdx].texture;
                }
            }
        }
    }

    bool cylinderActive = false;
    if (useCylinderHud && hudDraws && hudSwapchain.handle != XR_NULL_HANDLE) {
        if (acquireAndWait(hudSwapchain, "xrAcquireSwapchainImage(hud)", "xrWaitSwapchainImage(hud)", nullptr)) {
            hudWaited = true;
            const auto hIdx = *hudSwapchain.acquired;
            if (hIdx < hudSwapchain.images.size() && hudSwapchain.images[hIdx].texture) {
                hudTarget = hudSwapchain.images[hIdx].texture;
                cylinderActive = true;
            }
        }
    }

    std::array<ID3D12Resource*, 2> retainedDepth{};
    std::array<ID3D12Resource*, 2> retainedHudBlack{};
    std::array<ID3D12Resource*, 2> retainedHudGray{};
    bool recordedOk = true;
    for (std::size_t i = 0; i < 2; ++i) {
        const HudDrawArgs* hudArg = hudDraws ? &(*hudDraws)[i] : nullptr;
        const DepthDrawArgs* depthArg = (depthDraws && depthTargets[i]) ? &(*depthDraws)[i] : nullptr;
        ID3D12Resource* hudCylinderDst = (cylinderActive && i == 0) ? hudTarget : nullptr;
        if (!RecordEyeList(*commands[i], colorTargets[i], depthTargets[i],
                           sources[i].resource, sources[i].sourceState, uvs[i],
                           hudArg, cylinderActive, hudCylinderDst, depthArg,
                           &outDepthCopied[i], &retainedDepth[i], &retainedHudBlack[i], &retainedHudGray[i])) {
            recordedOk = false;
            break;
        }
    }
    if (!recordedOk) {
        releaseAllWaited(true);
        return false;
    }

    for (std::size_t i = 0; i < 2; ++i) {
        commands[i]->Retain(0, sources[i].resource);
        commands[i]->Retain(1, retainedDepth[i]);
        commands[i]->Retain(2, retainedHudBlack[i]);
        commands[i]->Retain(3, retainedHudGray[i]);
    }

    // Submit both eye command lists (including the single-pass HUD matte resolve
    // on eye 0) in ONE ExecuteCommandLists call and ONE GPU fence Signal.
    std::array<ID3D12CommandList*, 2> batch{commands[0]->list.Get(), commands[1]->list.Get()};
    queue->ExecuteCommandLists(static_cast<UINT>(batch.size()), batch.data());
    const auto value = lastFence + 1;
    if (!CheckD3D(queue->Signal(fence.Get(), value), "ID3D12CommandQueue::Signal")) {
        signalFailed = true;
        reopen = true;
        releaseAllWaited();
        return false;
    }
    commands[0]->fenceValue = value;
    commands[1]->fenceValue = value;
    lastFence = value;
    stereo_perf::xrBatchedSubmits.Add();

    outHudCylinderWritten = cylinderActive;
    if (hudDraws) {
        if (cylinderActive) {
            stereo_perf::hudCylinderFrames.Add();
        } else {
            stereo_perf::hudShaderFrames.Add();
        }
    }
    return releaseAllWaited();
}

bool XrSession::Impl::CopyImage(CopyCommands& commands, ID3D12Resource* destination,
                                ID3D12Resource* depthDestination, ID3D12Resource* source,
                                D3D12_RESOURCE_STATES sourceState, CopySourceLifetime lifetime,
                                const XrBlitUvRect& uvRect, const HudDrawArgs* hudDraw,
                                const DepthDrawArgs* depthDraw, bool* outDepthCopied) {
    ID3D12Resource* retainedDepth = nullptr;
    ID3D12Resource* retainedHudBlack = nullptr;
    ID3D12Resource* retainedHudGray = nullptr;
    bool depthCopied = false;
    if (!RecordEyeList(commands, destination, depthDestination, source, sourceState, uvRect,
                       hudDraw, false, nullptr, depthDraw, &depthCopied,
                       &retainedDepth, &retainedHudBlack, &retainedHudGray)) {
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
    std::array<bool, 2> depthCopied{false, false};
    bool hudCylinderWritten = false;
    NativeCylinderHudGeometry cylinderGeom{};
    try {
        const bool validRendered = rendered.serial != 0 &&
                                   rendered.trackingOrigin == pendingStereo->trackingOrigin;
        if (unchanged && validRendered && ValidateStereoSources(rendered, sources) && PrepareStereoSubmission()) {
            const auto commands = GetReadyCopies();
            if (!commands[1]) stereo_perf::slotsBusy.Add();
            const std::array<XrBlitUvRect, 2> uvs{
                rendered.symmetricProjection ? ComputeSymmetricFovUvRect(rendered.views[0].fov) : XrBlitUvRect{},
                rendered.symmetricProjection ? ComputeSymmetricFovUvRect(rendered.views[1].fov) : XrBlitUvRect{},
            };
            const bool useHud = ValidateHudOverlay(hudOverlay);
            std::array<HudDrawArgs, 2> hudDraws{};
            bool useCylinderHud = false;
            if (useHud) {
                const XrPosef anchorPose = hudAnchor ? *hudAnchor : rendered.head;
                hudDraws[0] = {hudOverlay->blackResource, hudOverlay->grayResource,
                               hudOverlay->blackState, hudOverlay->grayState,
                               anchorPose, rendered.views, 0u};
                hudDraws[1] = {hudOverlay->blackResource, hudOverlay->grayResource,
                               hudOverlay->blackState, hudOverlay->grayState,
                               anchorPose, rendered.views, 1u};
                const CurvedHudParams hudParams{};
                const auto hudDesc = hudOverlay->blackResource->GetDesc();
                if (cylinderExtensionEnabled &&
                    BuildNativeCylinderHudGeometry(anchorPose, rendered.views, hudParams, cylinderGeom) &&
                    PrepareHudSwapchain(static_cast<std::uint32_t>(hudDesc.Width), hudDesc.Height)) {
                    useCylinderHud = true;
                }
            }
            const bool useDepth = ValidateStereoDepthSources(depthSources);
            std::array<DepthDrawArgs, 2> depthDraws{};
            if (useDepth) {
                depthDraws[0] = {(*depthSources)[0].resource, (*depthSources)[0].sourceState,
                                 ComposeDepthUvRect((*depthSources)[0].activeUvRect, uvs[0]),
                                 (*depthSources)[0].nearZ, (*depthSources)[0].farZ};
                depthDraws[1] = {(*depthSources)[1].resource, (*depthSources)[1].sourceState,
                                 ComposeDepthUvRect((*depthSources)[1].activeUvRect, uvs[1]),
                                 (*depthSources)[1].nearZ, (*depthSources)[1].farZ};
            }
            if (commands[1]) {
                for (std::size_t i = 0; i < 2; ++i) {
                    auto& slot = *commands[i];
                    slot.leases[0] = sources[i].lease;
                    if (useDepth) slot.leases[1] = (*depthSources)[i].lease;
                    if (useHud) {
                        slot.leases[2] = hudOverlay->leases[0];
                        slot.leases[3] = hudOverlay->leases[1];
                    }
                }
                copied = CopyStereoPairBatched(commands, pair, sources, uvs,
                                               useHud ? &hudDraws : nullptr, useCylinderHud,
                                               useDepth ? &depthDraws : nullptr,
                                               depthCopied, hudCylinderWritten);
            }
            if (copied && !loggedSymmetricCrop) {
                loggedSymmetricCrop = true;
                const auto leftDesc = sources[0].resource->GetDesc();
                const auto rightDesc = sources[1].resource->GetDesc();
                const bool leftDirect = directCopyCompatible &&
                    TypelessFormat(leftDesc.Format) == TypelessFormat(submissionFormat) &&
                    HasEyeDimensions(leftDesc, pair.eyes[0].extent);
                const bool rightDirect = directCopyCompatible &&
                    TypelessFormat(rightDesc.Format) == TypelessFormat(submissionFormat) &&
                    HasEyeDimensions(rightDesc, pair.eyes[1].extent);
                char message[224]{};
                std::snprintf(message, sizeof(message),
                              "OpenXR native asymmetric 1:1 eye transfer active (zero UV crop, directCopy=%u/%u, L=%llux%u R=%llux%u).",
                              leftDirect ? 1u : 0u, rightDirect ? 1u : 0u,
                              static_cast<unsigned long long>(leftDesc.Width), leftDesc.Height,
                              static_cast<unsigned long long>(rightDesc.Width), rightDesc.Height);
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
    pair.hasDepth = depthCopied[0] && depthCopied[1] && depthSources != nullptr;
    if (pair.hasDepth) {
        pair.depthNearZ = {(*depthSources)[0].nearZ, (*depthSources)[1].nearZ};
        pair.depthFarZ = {(*depthSources)[0].farZ, (*depthSources)[1].farZ};
    }
    pair.hasHudCylinder = hudCylinderWritten && hudSwapchain.handle != XR_NULL_HANDLE;
    if (pair.hasHudCylinder) {
        pair.hudCylinder = XrCompositionLayerCylinderKHR{XR_TYPE_COMPOSITION_LAYER_CYLINDER_KHR};
        pair.hudCylinder.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
        pair.hudCylinder.space = localSpace;
        pair.hudCylinder.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
        pair.hudCylinder.subImage.swapchain = hudSwapchain.handle;
        pair.hudCylinder.subImage.imageRect.offset = {0, 0};
        pair.hudCylinder.subImage.imageRect.extent = hudSwapchain.extent;
        pair.hudCylinder.subImage.imageArrayIndex = 0;
        pair.hudCylinder.pose = cylinderGeom.pose;
        pair.hudCylinder.radius = cylinderGeom.radius;
        pair.hudCylinder.centralAngle = cylinderGeom.centralAngle;
        pair.hudCylinder.aspectRatio = cylinderGeom.aspectRatio;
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
