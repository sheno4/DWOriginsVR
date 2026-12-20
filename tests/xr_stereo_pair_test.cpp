#include "xr_mock_runtime.hpp"
#include "stereo_perf.hpp"
#include "xr_blit.hpp"

namespace {

using namespace xr_test;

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
    dwvr::XrSession session;
    Require(session.Configure(gpu.device.Get(), gpu.queue.Get(), sourceFormat, sourceWidth, sourceHeight),
            "copy capacity configuration failed");
    std::array<std::weak_ptr<ID3D12Resource>, 6> outstanding{};
    {
        const QueueGate blocked(gpu);
        // Three complete same-frame stereo pairs occupy all six copy slots,
        // leaving zero slots so the next stereo pair is rejected without acquiring.
        for (int pair = 0; pair < 3; ++pair) {
            const auto frame = BeginStereo(session);
            auto incoming = sources.For(frame);
            for (unsigned eye = 0; eye < 2; ++eye) {
                auto& src = incoming[eye];
                src.resource->AddRef();
                src.lease = {src.resource, [](ID3D12Resource* resource) { resource->Release(); }};
                outstanding[2 * pair + eye] = src.lease;
            }
            Require(session.EndStereoFrame(frame, incoming), "available slots did not accept a full pair");
            CheckLayer(frame.views, frame.predictedDisplayTime);
        }
        const auto frame = BeginStereo(session);
        const auto previousEnds = runtime.submissions.size();
        const auto previousAcquisitions = runtime.acquisitions;
        Require(!session.EndStereoFrame(frame, sources.For(frame)), "exhausted copy slots accepted a stereo pair");
        CheckEmptyEnded(previousEnds);
        Require(runtime.acquisitions == previousAcquisitions, "exhausted copy slots acquired an image");
        for (const auto& pin : outstanding)
            Require(!pin.expired(), "a GPU-pending copy lost its pool lease");
    }
    gpu.Wait();
    const auto recovery = BeginStereo(session);
    Require(session.EndStereoFrame(recovery, sources.For(recovery)), "drained copy slots did not accept a new pair");
    for (const auto& pin : outstanding)
        Require(pin.expired(), "a retired copy kept a pool lease");
    CheckLayer(recovery.views, recovery.predictedDisplayTime);
    session.Reset();
    CheckBalanced();
    std::puts("PASS: pair copy capacity and recovery after GPU work drains");
}

void TestStagingReuse(const Gpu& gpu) {
    dwvr::XrBlitStaging slot;
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    desc.Width = 64;
    desc.Height = 32;
    desc.DepthOrArraySize = desc.MipLevels = 1;
    desc.SampleDesc.Count = 1;
    desc.Format = DXGI_FORMAT_D32_FLOAT;
    const auto prepare = [&] {
        return slot.Prepare(gpu.device.Get(), 0, desc, DXGI_FORMAT_R32_TYPELESS,
                            D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL);
    };
    ComPtr<ID3D12Resource> first = prepare();
    Require(first && prepare() == first.Get(), "an identical depth slot was reallocated");
    desc.Width = 128;
    auto* larger = prepare();
    Require(larger && larger != first.Get() && larger->GetDesc().Width == 128 &&
            prepare() == larger, "resized depth slot did not stabilize");
    desc.SampleDesc.Count = 2;
    Require(!prepare(), "invalid MSAA scratch request reused a single-sample slot");
    desc.SampleDesc.Count = 1;
    Require(prepare() == larger, "an invalid request evicted a valid texture");
    std::puts("PASS: lazy staging reuse and resize");
}

void TestScaledBlit(const Gpu& gpu) {
    StartRuntime(gpu, true);
    const Sources sources(gpu);
    dwvr::XrSession session;
    Require(session.Configure(gpu.device.Get(), gpu.queue.Get(), sourceFormat, sourceWidth, sourceHeight),
            "scaled stereo configuration failed");
    const auto frame = BeginStereo(session);
    const auto pair = sources.For(frame);
    const auto staged = dwvr::stereo_perf::stagedSamples.Read();
    Require(session.EndStereoFrame(frame, pair) && runtime.releases == 2, "scaled stereo blit failed");
    Require(dwvr::stereo_perf::stagedSamples.Read() == staged + 2, "typed UNORM must stage for an sRGB view");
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
    const auto direct = dwvr::stereo_perf::directSamples.Read();
    const auto staged = dwvr::stereo_perf::stagedSamples.Read();
    Require(session.EndStereoFrame(typelessFrame, typelessPair) && runtime.releases == 4,
            "typeless offscreen eye source was rejected or failed to blit");
    Require(dwvr::stereo_perf::directSamples.Read() == direct + 2 &&
            dwvr::stereo_perf::stagedSamples.Read() == staged, "pooled eyes took a redundant full-size copy");
    gpu.VerifyRestoredStates(typelessPair);
    CheckLayer(typelessFrame.views, typelessFrame.predictedDisplayTime);
    gpu.Wait();

    // Equal dimensions and an identity crop are not enough for CopyResource.
    // An RGBA swapchain can copy RGBA bytes, but needs a typed draw for BGRA.
    runtime.symmetricFov = true;
    const auto symmetric = BeginStereo(session);
    auto mixed = typelessPair;
    mixed[0] = pair[0];
    for (auto& source : mixed) source.frameSerial = symmetric.serial;
    const auto sampled = dwvr::stereo_perf::directSamples.Read();
    Require(session.EndStereoFrame(symmetric, mixed), "identity crop transfer failed");
    Require(dwvr::stereo_perf::directSamples.Read() == sampled + 1 &&
            dwvr::stereo_perf::stagedSamples.Read() == staged,
            "identity crop did not distinguish raw RGBA copy from typed BGRA sampling");
    CheckLayer(symmetric.views, symmetric.predictedDisplayTime);
    gpu.VerifyRestoredStates(mixed);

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

void ClearDepthTexture(const Gpu& gpu, ID3D12Resource* resource, DXGI_FORMAT dsvFormat, float depthValue,
                       D3D12_RESOURCE_STATES finalState) {
    D3D12_DESCRIPTOR_HEAP_DESC dsvHeapDesc{};
    dsvHeapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_DSV;
    dsvHeapDesc.NumDescriptors = 1;
    ComPtr<ID3D12DescriptorHeap> dsvHeap;
    CheckD3D(gpu.device->CreateDescriptorHeap(&dsvHeapDesc, IID_PPV_ARGS(dsvHeap.GetAddressOf())), "ClearDepth DSV heap");
    D3D12_DEPTH_STENCIL_VIEW_DESC dsvDesc{};
    dsvDesc.Format = dsvFormat;
    dsvDesc.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
    gpu.device->CreateDepthStencilView(resource, &dsvDesc, dsvHeap->GetCPUDescriptorHandleForHeapStart());

    ComPtr<ID3D12CommandAllocator> alloc;
    ComPtr<ID3D12GraphicsCommandList> cmd;
    CheckD3D(gpu.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(alloc.GetAddressOf())),
             "ClearDepth alloc");
    CheckD3D(gpu.device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(), nullptr,
                                           IID_PPV_ARGS(cmd.GetAddressOf())),
             "ClearDepth list");
    cmd->ClearDepthStencilView(dsvHeap->GetCPUDescriptorHandleForHeapStart(), D3D12_CLEAR_FLAG_DEPTH, depthValue, 0, 0,
                               nullptr);
    if (finalState != D3D12_RESOURCE_STATE_DEPTH_WRITE) {
        D3D12_RESOURCE_BARRIER b{};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition = {resource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_DEPTH_WRITE, finalState};
        cmd->ResourceBarrier(1, &b);
    }
    CheckD3D(cmd->Close(), "ClearDepth close");
    ID3D12CommandList* lists[] = {cmd.Get()};
    gpu.queue->ExecuteCommandLists(1, lists);
    gpu.Wait();
}

#ifndef DWORIGINSVR_SKIP_HUD_PIXELS
float ReadBackCenterDepthFloat(const Gpu& gpu, ID3D12Resource* depthSwapchainImage) {
    const auto desc = depthSwapchainImage->GetDesc();
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
    UINT64 bytes{};
    gpu.device->GetCopyableFootprints(&desc, 0, 1, 0, &fp, nullptr, nullptr, &bytes);

    D3D12_HEAP_PROPERTIES rbHeap{};
    rbHeap.Type = D3D12_HEAP_TYPE_READBACK;
    D3D12_RESOURCE_DESC rbDesc{};
    rbDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    rbDesc.Width = bytes;
    rbDesc.Height = 1;
    rbDesc.DepthOrArraySize = 1;
    rbDesc.MipLevels = 1;
    rbDesc.SampleDesc.Count = 1;
    rbDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ComPtr<ID3D12Resource> rbBuf;
    CheckD3D(gpu.device->CreateCommittedResource(&rbHeap, D3D12_HEAP_FLAG_NONE, &rbDesc,
                                                 D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                 IID_PPV_ARGS(rbBuf.GetAddressOf())),
             "ReadBackDepth buffer");

    ComPtr<ID3D12CommandAllocator> alloc;
    ComPtr<ID3D12GraphicsCommandList> cmd;
    CheckD3D(gpu.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(alloc.GetAddressOf())),
             "ReadBackDepth alloc");
    CheckD3D(gpu.device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(), nullptr,
                                           IID_PPV_ARGS(cmd.GetAddressOf())),
             "ReadBackDepth list");
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition = {depthSwapchainImage, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_DEPTH_WRITE,
                    D3D12_RESOURCE_STATE_COPY_SOURCE};
    cmd->ResourceBarrier(1, &b);
    D3D12_TEXTURE_COPY_LOCATION srcLoc{depthSwapchainImage, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {0}};
    D3D12_TEXTURE_COPY_LOCATION dstLoc{rbBuf.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
    dstLoc.PlacedFootprint = fp;
    cmd->CopyTextureRegion(&dstLoc, 0, 0, 0, &srcLoc, nullptr);
    std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
    cmd->ResourceBarrier(1, &b);
    CheckD3D(cmd->Close(), "ReadBackDepth close");
    ID3D12CommandList* lists[] = {cmd.Get()};
    gpu.queue->ExecuteCommandLists(1, lists);
    gpu.Wait();

    const unsigned char* mapped{};
    CheckD3D(rbBuf->Map(0, nullptr, reinterpret_cast<void**>(const_cast<unsigned char**>(&mapped))),
             "Map depth readback");
    const UINT cx = static_cast<UINT>(desc.Width) / 2u;
    const UINT cy = desc.Height / 2u;
    float value{};
    std::memcpy(&value, mapped + fp.Offset + static_cast<std::size_t>(cy) * fp.Footprint.RowPitch +
                        static_cast<std::size_t>(cx) * sizeof(float),
                sizeof(value));
    rbBuf->Unmap(0, nullptr);
    return value;
}
#endif

void TestDepthLayerSubmission(const Gpu& gpu) {
    StartRuntime(gpu);
    runtime.offerDepthExtension = true;
    runtime.offerDepthFormat = true;
    const Sources sources(gpu);

    // Eye 0 mimics Katana's 0xE13DDB4F capture (R32G8X24_TYPELESS, COPY_DEST, reverse-Z 0.25 -> forward-Z 0.75).
    // Eye 1 exercises typed D32_FLOAT staging fallback (DEPTH_WRITE, reverse-Z 0.75 -> forward-Z 0.25).
    const auto depthLeft = MakeDepthTexture(gpu.device.Get(), sourceWidth, sourceHeight,
                                            DXGI_FORMAT_R32G8X24_TYPELESS, D3D12_RESOURCE_STATE_DEPTH_WRITE);
    const auto depthRight = MakeDepthTexture(gpu.device.Get(), sourceWidth / 2, sourceHeight / 2,
                                             DXGI_FORMAT_D32_FLOAT, D3D12_RESOURCE_STATE_DEPTH_WRITE);
    ClearDepthTexture(gpu, depthLeft.Get(), DXGI_FORMAT_D32_FLOAT_S8X24_UINT, 0.25f, D3D12_RESOURCE_STATE_COPY_DEST);
    ClearDepthTexture(gpu, depthRight.Get(), DXGI_FORMAT_D32_FLOAT, 0.75f, D3D12_RESOURCE_STATE_DEPTH_WRITE);

    dwvr::XrSession session;
    Require(session.Configure(gpu.device.Get(), gpu.queue.Get(), sourceFormat, sourceWidth, sourceHeight),
            "depth-enabled stereo configuration failed");
    Require(runtime.depthExtensionEnabled, "XrSession did not negotiate XR_KHR_composition_layer_depth");

    const auto frame = BeginStereo(session);
    const auto colorPair = sources.For(frame);
    const std::array<dwvr::EyeDepthSource, 2> depthPair{{
        {depthLeft.Get(), D3D12_RESOURCE_STATE_COPY_DEST, gpu.queue.Get(), 0.16f, 2500.0f, {0.0f, 0.0f, 1.0f, 1.0f}},
        {depthRight.Get(), D3D12_RESOURCE_STATE_DEPTH_WRITE, gpu.queue.Get(), 0.16f, 2500.0f, {0.0f, 0.0f, 1.0f, 1.0f}},
    }};
    Require(session.EndStereoFrame(frame, frame, colorPair, false, nullptr, nullptr, &depthPair) &&
                runtime.releases == 2 && runtime.depthReleases == 2,
            "stereo submission with depth layer failed");
    CheckLayer(frame.views, frame.predictedDisplayTime);
    const auto& submitted = runtime.submissions.back();
    Require(submitted.depthInfos[0].has_value() && submitted.depthInfos[1].has_value(),
            "xrEndFrame did not attach XrCompositionLayerDepthInfoKHR to both views");
    Require(submitted.depthInfos[0]->subImage.swapchain != submitted.depthInfos[1]->subImage.swapchain,
            "depth views shared a single depth swapchain");
    for (std::size_t eye = 0; eye < 2; ++eye) {
        const auto& d = *submitted.depthInfos[eye];
        Require(d.subImage.swapchain == runtime.lastDepthReleases[eye] &&
                d.minDepth == 0.0f && d.maxDepth == 1.0f &&
                std::fabs(d.nearZ - 0.16f) < 1.0e-5f && std::fabs(d.farZ - 2500.0f) < 1.0e-3f &&
                d.subImage.imageRect.extent.width == static_cast<std::int32_t>(runtime.eyeWidth[eye]) &&
                d.subImage.imageRect.extent.height == static_cast<std::int32_t>(runtime.eyeHeight[eye]),
                "XrCompositionLayerDepthInfoKHR parameters mismatch");
    }

#ifndef DWORIGINSVR_SKIP_HUD_PIXELS
    auto* leftDepthSwapchain = reinterpret_cast<Swapchain*>(runtime.lastDepthReleases[0]);
    auto* rightDepthSwapchain = reinterpret_cast<Swapchain*>(runtime.lastDepthReleases[1]);
    Require(leftDepthSwapchain && leftDepthSwapchain->image && rightDepthSwapchain && rightDepthSwapchain->image,
            "missing depth swapchain images for readback");
    const float leftSample = ReadBackCenterDepthFloat(gpu, leftDepthSwapchain->image.Get());
    const float rightSample = ReadBackCenterDepthFloat(gpu, rightDepthSwapchain->image.Get());
    Require(std::fabs(leftSample - 0.75f) < 1.0e-3f,
            "left eye reverse-Z (R32G8X24_TYPELESS 0.25) did not convert to standard-Z 0.75");
    Require(std::fabs(rightSample - 0.25f) < 1.0e-3f,
            "right eye reverse-Z (D32_FLOAT staging 0.75) did not convert to standard-Z 0.25");
#endif

    // Verify source depth states were cleanly restored (left=COPY_DEST, right=DEPTH_WRITE).
    {
        ComPtr<ID3D12CommandAllocator> alloc;
        ComPtr<ID3D12GraphicsCommandList> cmd;
        CheckD3D(gpu.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(alloc.GetAddressOf())),
                 "depth state probe alloc");
        CheckD3D(gpu.device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(), nullptr,
                                               IID_PPV_ARGS(cmd.GetAddressOf())),
                 "depth state probe list");
        std::array<D3D12_RESOURCE_BARRIER, 2> b{};
        b[0].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b[0].Transition = {depthLeft.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COPY_DEST,
                           D3D12_RESOURCE_STATE_COPY_SOURCE};
        b[1].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b[1].Transition = {depthRight.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_DEPTH_WRITE,
                           D3D12_RESOURCE_STATE_COPY_SOURCE};
        cmd->ResourceBarrier(2, b.data());
        for (auto& barrier : b) {
            std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
        }
        cmd->ResourceBarrier(2, b.data());
        CheckD3D(cmd->Close(), "depth state probe close");
        ID3D12CommandList* lists[] = {cmd.Get()};
        gpu.queue->ExecuteCommandLists(1, lists);
        gpu.Wait();
    }

    // Verify optional omission: next frame without depth submits cleanly color-only.
    const auto colorOnlyFrame = BeginStereo(session);
    Require(session.EndStereoFrame(colorOnlyFrame, colorOnlyFrame, sources.For(colorOnlyFrame)),
            "color-only frame after depth frame failed");
    Require(!runtime.submissions.back().depthInfos[0].has_value() &&
                !runtime.submissions.back().depthInfos[1].has_value(),
            "depth info was unexpectedly attached to a color-only frame");
    gpu.Wait();
    session.Reset();
    CheckBalanced();

    // Verify graceful color-only fallback when runtime advertises depth extension
    // but fails depth swapchain allocation.
    StartRuntime(gpu);
    runtime.offerDepthExtension = true;
    runtime.offerDepthFormat = true;
    runtime.failSwapchainCreate = 5;  // 1..4 are stereo color swapchains; 5 is first depth swapchain.
    dwvr::XrSession fallbackSession;
    Require(fallbackSession.Configure(gpu.device.Get(), gpu.queue.Get(), sourceFormat, sourceWidth, sourceHeight),
            "depth fallback configuration failed");
    const auto fbFrame = BeginStereo(fallbackSession);
    Require(fallbackSession.EndStereoFrame(fbFrame, fbFrame, sources.For(fbFrame), false, nullptr, nullptr, &depthPair),
            "session did not fall back to color-only when depth swapchain creation failed");
    Require(!runtime.submissions.back().depthInfos[0].has_value(),
            "depth info was submitted after depth swapchain allocation failed");
    gpu.Wait();
    fallbackSession.Reset();
    CheckBalanced();
    std::puts("PASS: OpenXR depth layer submission (R32G8X24 + D32) and color-only fallback");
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
        TestStagingReuse(gpu);
        TestScaledBlit(gpu);
        TestMenuSubmission(gpu);
        TestSourceReplacement(gpu);
        TestNativeEyeExtents(gpu);
        TestMissingStereoPair(gpu);
        TestPipelinedStereo(gpu);
        TestDepthLayerSubmission(gpu);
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
