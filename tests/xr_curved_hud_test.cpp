#include "xr_mock_runtime.hpp"
#include "xr_curved_hud.hpp"

namespace {

using namespace xr_test;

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
#ifndef DWORIGINSVR_SKIP_HUD_PIXELS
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
#else
    std::puts("SKIP: HUD pixel readback disabled");
#endif
    session.Reset();
    CheckBalanced();
    std::puts("PASS: curved HUD stereo submissions and resource state verification");
}

void TestCurvedHudFullscreenFade(const Gpu& gpu) {
    StartRuntime(gpu);
    const Sources sources(gpu);

    // Fill BOTH eye sources with solid bright orange-red (200, 100, 40) so we
    // can prove the full-FOV fade darkens pixels OUTSIDE the 4:3 HUD cylinder
    // uniformly with pixels INSIDE the cylinder (zero dark HUD box seam).
    const auto fillSolid = [&](ID3D12Resource* tex, D3D12_RESOURCE_STATES state,
                               std::array<unsigned char, 4> rgba) {
        const auto desc = tex->GetDesc();
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
        UINT64 bytes{};
        gpu.device->GetCopyableFootprints(&desc, 0, 1, 0, &fp, nullptr, nullptr, &bytes);
        D3D12_HEAP_PROPERTIES upHeap{};
        upHeap.Type = D3D12_HEAP_TYPE_UPLOAD;
        D3D12_RESOURCE_DESC bDesc{};
        bDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        bDesc.Width = bytes;
        bDesc.Height = 1;
        bDesc.DepthOrArraySize = 1;
        bDesc.MipLevels = 1;
        bDesc.SampleDesc.Count = 1;
        bDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        ComPtr<ID3D12Resource> upBuf;
        CheckD3D(gpu.device->CreateCommittedResource(&upHeap, D3D12_HEAP_FLAG_NONE, &bDesc,
                                                     D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                                     IID_PPV_ARGS(upBuf.GetAddressOf())),
                 "CreateCommittedResource(fade eye upload)");
        unsigned char* mapped{};
        CheckD3D(upBuf->Map(0, nullptr, reinterpret_cast<void**>(&mapped)), "Map fade eye upload");
        for (UINT y = 0; y < desc.Height; ++y) {
            auto* row = mapped + fp.Offset + static_cast<std::size_t>(y) * fp.Footprint.RowPitch;
            for (UINT x = 0; x < desc.Width; ++x) {
                row[x * 4 + 0] = rgba[0];
                row[x * 4 + 1] = rgba[1];
                row[x * 4 + 2] = rgba[2];
                row[x * 4 + 3] = rgba[3];
            }
        }
        upBuf->Unmap(0, nullptr);
        ComPtr<ID3D12CommandAllocator> alloc;
        ComPtr<ID3D12GraphicsCommandList> cmd;
        CheckD3D(gpu.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(alloc.GetAddressOf())),
                 "fade upload alloc");
        CheckD3D(gpu.device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(), nullptr,
                                               IID_PPV_ARGS(cmd.GetAddressOf())),
                 "fade upload list");
        if (state != D3D12_RESOURCE_STATE_COPY_DEST) {
            D3D12_RESOURCE_BARRIER b{};
            b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            b.Transition = {tex, 0, state, D3D12_RESOURCE_STATE_COPY_DEST};
            cmd->ResourceBarrier(1, &b);
        }
        D3D12_TEXTURE_COPY_LOCATION src{upBuf.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
        src.PlacedFootprint = fp;
        D3D12_TEXTURE_COPY_LOCATION dst{tex, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {0}};
        cmd->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
        if (state != D3D12_RESOURCE_STATE_COPY_DEST) {
            D3D12_RESOURCE_BARRIER b{};
            b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            b.Transition = {tex, 0, D3D12_RESOURCE_STATE_COPY_DEST, state};
            cmd->ResourceBarrier(1, &b);
        }
        CheckD3D(cmd->Close(), "fade upload close");
        ID3D12CommandList* lists[] = {cmd.Get()};
        gpu.queue->ExecuteCommandLists(1, lists);
        gpu.Wait();
    };

    const auto eyeTex0 = MakeTexture(gpu.device.Get(), sourceWidth, sourceHeight, sourceFormat,
                                     D3D12_RESOURCE_STATE_RENDER_TARGET);
    const auto eyeTex1 = MakeTexture(gpu.device.Get(), sourceWidth, sourceHeight, sourceFormat,
                                     D3D12_RESOURCE_STATE_RENDER_TARGET);
    fillSolid(eyeTex0.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, {200, 100, 40, 255});
    fillSolid(eyeTex1.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, {200, 100, 40, 255});

    // Build dual-background #334 HUD containing a 50% fullscreen black fade
    // (black=0, gray=64) plus a small opaque green center icon (0, 255, 0).
    const auto hudBlackTex = MakeTexture(gpu.device.Get(), sourceWidth, sourceHeight, sourceFormat,
                                         D3D12_RESOURCE_STATE_COPY_DEST);
    const auto hudGrayTex = MakeTexture(gpu.device.Get(), sourceWidth, sourceHeight, sourceFormat,
                                        D3D12_RESOURCE_STATE_COPY_DEST);
    const auto uploadHudFade = [&](ID3D12Resource* tex, unsigned char bgVal) {
        const auto desc = tex->GetDesc();
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
        UINT64 bytes{};
        gpu.device->GetCopyableFootprints(&desc, 0, 1, 0, &fp, nullptr, nullptr, &bytes);
        D3D12_HEAP_PROPERTIES upHeap{};
        upHeap.Type = D3D12_HEAP_TYPE_UPLOAD;
        D3D12_RESOURCE_DESC bDesc{};
        bDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        bDesc.Width = bytes;
        bDesc.Height = 1;
        bDesc.DepthOrArraySize = 1;
        bDesc.MipLevels = 1;
        bDesc.SampleDesc.Count = 1;
        bDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        ComPtr<ID3D12Resource> upBuf;
        CheckD3D(gpu.device->CreateCommittedResource(&upHeap, D3D12_HEAP_FLAG_NONE, &bDesc,
                                                     D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                                     IID_PPV_ARGS(upBuf.GetAddressOf())),
                 "CreateCommittedResource(HUD fade upload)");
        unsigned char* mapped{};
        CheckD3D(upBuf->Map(0, nullptr, reinterpret_cast<void**>(&mapped)), "Map HUD fade upload");
        for (UINT y = 0; y < desc.Height; ++y) {
            auto* row = mapped + fp.Offset + static_cast<std::size_t>(y) * fp.Footprint.RowPitch;
            for (UINT x = 0; x < desc.Width; ++x) {
                const bool inIcon = x >= (desc.Width * 7) / 16 && x < (desc.Width * 9) / 16 &&
                                    y >= (desc.Height * 7) / 16 && y < (desc.Height * 9) / 16;
                row[x * 4 + 0] = inIcon ? 0 : bgVal;
                row[x * 4 + 1] = inIcon ? 255 : bgVal;
                row[x * 4 + 2] = inIcon ? 0 : bgVal;
                row[x * 4 + 3] = 255;
            }
        }
        upBuf->Unmap(0, nullptr);
        ComPtr<ID3D12CommandAllocator> alloc;
        ComPtr<ID3D12GraphicsCommandList> cmd;
        CheckD3D(gpu.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(alloc.GetAddressOf())),
                 "HUD fade upload alloc");
        CheckD3D(gpu.device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(), nullptr,
                                               IID_PPV_ARGS(cmd.GetAddressOf())),
                 "HUD fade upload list");
        D3D12_TEXTURE_COPY_LOCATION src{upBuf.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
        src.PlacedFootprint = fp;
        D3D12_TEXTURE_COPY_LOCATION dst{tex, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {0}};
        cmd->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
        CheckD3D(cmd->Close(), "HUD fade upload close");
        ID3D12CommandList* lists[] = {cmd.Get()};
        gpu.queue->ExecuteCommandLists(1, lists);
        gpu.Wait();
    };
    uploadHudFade(hudBlackTex.Get(), 0);
    uploadHudFade(hudGrayTex.Get(), 64);

    dwvr::XrSession session;
    Require(session.Configure(gpu.device.Get(), gpu.queue.Get(), sourceFormat, sourceWidth, sourceHeight),
            "HUD fade session configure failed");
    const auto frame = BeginStereo(session);
    const std::array<dwvr::EyeRenderSource, 2> pair{{
        {eyeTex0.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, 0, gpu.queue.Get(), 1, frame.serial, 0},
        {eyeTex1.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, 0, gpu.queue.Get(), 1, frame.serial, 1},
    }};
    const dwvr::HudOverlaySource hud{hudBlackTex.Get(), hudGrayTex.Get(), D3D12_RESOURCE_STATE_COPY_DEST,
                                     D3D12_RESOURCE_STATE_COPY_DEST, gpu.queue.Get()};
    Require(session.EndStereoFrame(frame, frame, pair, false, &hud, &frame.head) && runtime.releases == 2,
            "fullscreen fade HUD stereo submission failed");
    gpu.VerifyRestoredStates(pair);
#ifndef DWORIGINSVR_SKIP_HUD_PIXELS
    {
        auto* leftSwapchain = reinterpret_cast<Swapchain*>(runtime.lastReleases[0]);
        Require(leftSwapchain && leftSwapchain->image, "missing left swapchain image for fade readback");
        const auto dstDesc = leftSwapchain->image->GetDesc();
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT readFp{};
        UINT64 readBytes{};
        gpu.device->GetCopyableFootprints(&dstDesc, 0, 1, 0, &readFp, nullptr, nullptr, &readBytes);
        D3D12_HEAP_PROPERTIES rbHeap{};
        rbHeap.Type = D3D12_HEAP_TYPE_READBACK;
        D3D12_RESOURCE_DESC rbDesc{};
        rbDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        rbDesc.Width = readBytes;
        rbDesc.Height = 1;
        rbDesc.DepthOrArraySize = 1;
        rbDesc.MipLevels = 1;
        rbDesc.SampleDesc.Count = 1;
        rbDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        ComPtr<ID3D12Resource> rbBuf;
        CheckD3D(gpu.device->CreateCommittedResource(&rbHeap, D3D12_HEAP_FLAG_NONE, &rbDesc,
                                                     D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                     IID_PPV_ARGS(rbBuf.GetAddressOf())),
                 "CreateCommittedResource(fade readback)");
        ComPtr<ID3D12CommandAllocator> alloc;
        ComPtr<ID3D12GraphicsCommandList> cmd;
        CheckD3D(gpu.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(alloc.GetAddressOf())),
                 "fade readback alloc");
        CheckD3D(gpu.device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(), nullptr,
                                               IID_PPV_ARGS(cmd.GetAddressOf())),
                 "fade readback list");
        D3D12_RESOURCE_BARRIER b{};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition = {leftSwapchain->image.Get(), 0, D3D12_RESOURCE_STATE_RENDER_TARGET,
                        D3D12_RESOURCE_STATE_COPY_SOURCE};
        cmd->ResourceBarrier(1, &b);
        D3D12_TEXTURE_COPY_LOCATION srcLoc{leftSwapchain->image.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {0}};
        D3D12_TEXTURE_COPY_LOCATION dstLoc{rbBuf.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
        dstLoc.PlacedFootprint = readFp;
        cmd->CopyTextureRegion(&dstLoc, 0, 0, 0, &srcLoc, nullptr);
        std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
        cmd->ResourceBarrier(1, &b);
        CheckD3D(cmd->Close(), "fade readback close");
        ID3D12CommandList* lists[] = {cmd.Get()};
        gpu.queue->ExecuteCommandLists(1, lists);
        gpu.Wait();

        const unsigned char* px{};
        CheckD3D(rbBuf->Map(0, nullptr, reinterpret_cast<void**>(const_cast<unsigned char**>(&px))),
                 "Map fade readback");
        const auto sample = [&](UINT x, UINT y) {
            const auto* p = px + readFp.Offset + static_cast<std::size_t>(y) * readFp.Footprint.RowPitch +
                            static_cast<std::size_t>(x) * 4;
            return std::array<unsigned char, 4>{p[0], p[1], p[2], p[3]};
        };
        const auto outer = sample(0, 0);
        const auto insideCylinder = sample(sourceWidth / 4, sourceHeight / 3);
        bool sawGreenIcon = false;
        for (UINT y = (sourceHeight * 3) / 8; y < (sourceHeight * 5) / 8; ++y) {
            for (UINT x = (sourceWidth * 3) / 8; x < (sourceWidth * 5) / 8; ++x) {
                const auto c = sample(x, y);
                if (c[1] > 200 && c[0] < 32 && c[2] < 32) {
                    sawGreenIcon = true;
                    break;
                }
            }
        }
        rbBuf->Unmap(0, nullptr);
        // sRGB 200 linear * 0.5 -> sRGB ~147 (strictly darker than 200, non-zero).
        Require(outer[0] >= 125 && outer[0] <= 170,
                "full-FOV fade did not darken peripheral eye pixels outside the curved HUD");
        // Empty curved HUD interior MUST match outer peripheral pixel within 2 LSB (no dark HUD box!).
        Require(std::abs(static_cast<int>(outer[0]) - static_cast<int>(insideCylinder[0])) <= 2 &&
                std::abs(static_cast<int>(outer[1]) - static_cast<int>(insideCylinder[1])) <= 2 &&
                std::abs(static_cast<int>(outer[2]) - static_cast<int>(insideCylinder[2])) <= 2,
                "curved HUD created a visible dark rectangle seam over the full-FOV fade");
        Require(sawGreenIcon, "foreground HUD icon was lost during fullscreen fade");
    }
#endif
    session.Reset();
    CheckBalanced();
    std::puts("PASS: full-FOV #334 fade submission");
}

void ClearDepthForHudTest(const Gpu& gpu, ID3D12Resource* resource, DXGI_FORMAT dsvFormat, float depthValue) {
    D3D12_DESCRIPTOR_HEAP_DESC dsvHeapDesc{};
    dsvHeapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_DSV;
    dsvHeapDesc.NumDescriptors = 1;
    ComPtr<ID3D12DescriptorHeap> dsvHeap;
    CheckD3D(gpu.device->CreateDescriptorHeap(&dsvHeapDesc, IID_PPV_ARGS(dsvHeap.GetAddressOf())), "HudDepth DSV heap");
    D3D12_DEPTH_STENCIL_VIEW_DESC dsvDesc{};
    dsvDesc.Format = dsvFormat;
    dsvDesc.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
    gpu.device->CreateDepthStencilView(resource, &dsvDesc, dsvHeap->GetCPUDescriptorHandleForHeapStart());

    ComPtr<ID3D12CommandAllocator> alloc;
    ComPtr<ID3D12GraphicsCommandList> cmd;
    CheckD3D(gpu.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(alloc.GetAddressOf())),
             "HudDepth clear alloc");
    CheckD3D(gpu.device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(), nullptr,
                                           IID_PPV_ARGS(cmd.GetAddressOf())),
             "HudDepth clear list");
    cmd->ClearDepthStencilView(dsvHeap->GetCPUDescriptorHandleForHeapStart(), D3D12_CLEAR_FLAG_DEPTH, depthValue, 0, 0,
                               nullptr);
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition = {resource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_DEPTH_WRITE,
                    D3D12_RESOURCE_STATE_COPY_DEST};
    cmd->ResourceBarrier(1, &b);
    CheckD3D(cmd->Close(), "HudDepth clear close");
    ID3D12CommandList* lists[] = {cmd.Get()};
    gpu.queue->ExecuteCommandLists(1, lists);
    gpu.Wait();
}

void TestCurvedHudDepthStamping(const Gpu& gpu) {
    StartRuntime(gpu);
    runtime.offerDepthExtension = true;
    runtime.offerDepthFormat = true;
    const Sources sources(gpu);

    const auto depthLeft = MakeDepthTexture(gpu.device.Get(), sourceWidth, sourceHeight,
                                            DXGI_FORMAT_R32G8X24_TYPELESS, D3D12_RESOURCE_STATE_DEPTH_WRITE);
    const auto depthRight = MakeDepthTexture(gpu.device.Get(), sourceWidth, sourceHeight,
                                             DXGI_FORMAT_R32G8X24_TYPELESS, D3D12_RESOURCE_STATE_DEPTH_WRITE);
    // Distant world reverse-Z 0.05 -> standard-Z 0.95 (well behind the 2.0m curved HUD cylinder).
    ClearDepthForHudTest(gpu, depthLeft.Get(), DXGI_FORMAT_D32_FLOAT_S8X24_UINT, 0.05f);
    ClearDepthForHudTest(gpu, depthRight.Get(), DXGI_FORMAT_D32_FLOAT_S8X24_UINT, 0.05f);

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
             "HudDepth black tex");
    CheckD3D(gpu.device->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &hudDesc,
                                                 D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                 IID_PPV_ARGS(hudGrayTex.GetAddressOf())),
             "HudDepth gray tex");

    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
    UINT64 bytes{};
    gpu.device->GetCopyableFootprints(&hudDesc, 0, 1, 0, &fp, nullptr, nullptr, &bytes);
    D3D12_HEAP_PROPERTIES uploadHeap{};
    uploadHeap.Type = D3D12_HEAP_TYPE_UPLOAD;
    D3D12_RESOURCE_DESC bufDesc{};
    bufDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bufDesc.Width = bytes;
    bufDesc.Height = 1;
    bufDesc.DepthOrArraySize = 1;
    bufDesc.MipLevels = 1;
    bufDesc.SampleDesc.Count = 1;
    bufDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ComPtr<ID3D12Resource> upBlack;
    ComPtr<ID3D12Resource> upGray;
    CheckD3D(gpu.device->CreateCommittedResource(&uploadHeap, D3D12_HEAP_FLAG_NONE, &bufDesc,
                                                 D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                                 IID_PPV_ARGS(upBlack.GetAddressOf())),
             "HudDepth upload black");
    CheckD3D(gpu.device->CreateCommittedResource(&uploadHeap, D3D12_HEAP_FLAG_NONE, &bufDesc,
                                                 D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                                 IID_PPV_ARGS(upGray.GetAddressOf())),
             "HudDepth upload gray");

    auto uploadHud = [&](bool fullFadeOnly) {
        auto fill = [&](ID3D12Resource* buf, unsigned char bgVal) {
            unsigned char* mapped{};
            CheckD3D(buf->Map(0, nullptr, reinterpret_cast<void**>(&mapped)), "Map HudDepth upload");
            for (UINT y = 0; y < sourceHeight; ++y) {
                auto* row = mapped + fp.Offset + static_cast<std::size_t>(y) * fp.Footprint.RowPitch;
                for (UINT x = 0; x < sourceWidth; ++x) {
                    if (fullFadeOnly) {
                        // Uniform 50% black fullscreen fade across 100% of #334 canvas, zero HUD icons.
                        const unsigned char v = static_cast<unsigned char>(bgVal / 2u);
                        row[x * 4 + 0] = v;
                        row[x * 4 + 1] = v;
                        row[x * 4 + 2] = v;
                        row[x * 4 + 3] = 255;
                    } else {
                        const bool inCenter = x >= sourceWidth / 4 && x < (sourceWidth * 3) / 4 &&
                                              y >= sourceHeight / 4 && y < (sourceHeight * 3) / 4;
                        row[x * 4 + 0] = inCenter ? 0 : bgVal;
                        row[x * 4 + 1] = inCenter ? 255 : bgVal;
                        row[x * 4 + 2] = inCenter ? 0 : bgVal;
                        row[x * 4 + 3] = 255;
                    }
                }
            }
            buf->Unmap(0, nullptr);
        };
        fill(upBlack.Get(), 0);
        fill(upGray.Get(), 128);
        ComPtr<ID3D12CommandAllocator> alloc;
        ComPtr<ID3D12GraphicsCommandList> cmd;
        CheckD3D(gpu.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(alloc.GetAddressOf())),
                 "HudDepth upload alloc");
        CheckD3D(gpu.device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(), nullptr,
                                               IID_PPV_ARGS(cmd.GetAddressOf())),
                 "HudDepth upload list");
        D3D12_TEXTURE_COPY_LOCATION sb{upBlack.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
        sb.PlacedFootprint = fp;
        D3D12_TEXTURE_COPY_LOCATION db{hudBlackTex.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {0}};
        cmd->CopyTextureRegion(&db, 0, 0, 0, &sb, nullptr);
        D3D12_TEXTURE_COPY_LOCATION sg{upGray.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
        sg.PlacedFootprint = fp;
        D3D12_TEXTURE_COPY_LOCATION dg{hudGrayTex.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {0}};
        cmd->CopyTextureRegion(&dg, 0, 0, 0, &sg, nullptr);
        CheckD3D(cmd->Close(), "HudDepth upload close");
        ID3D12CommandList* lists[] = {cmd.Get()};
        gpu.queue->ExecuteCommandLists(1, lists);
        gpu.Wait();
    };

#ifndef DWORIGINSVR_SKIP_HUD_PIXELS
    auto readDepthGrid = [&](ID3D12Resource* depthImg) {
        const auto desc = depthImg->GetDesc();
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT rfp{};
        UINT64 rbytes{};
        gpu.device->GetCopyableFootprints(&desc, 0, 1, 0, &rfp, nullptr, nullptr, &rbytes);
        D3D12_HEAP_PROPERTIES rbHeap{};
        rbHeap.Type = D3D12_HEAP_TYPE_READBACK;
        D3D12_RESOURCE_DESC rbDesc{};
        rbDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        rbDesc.Width = rbytes;
        rbDesc.Height = 1;
        rbDesc.DepthOrArraySize = 1;
        rbDesc.MipLevels = 1;
        rbDesc.SampleDesc.Count = 1;
        rbDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        ComPtr<ID3D12Resource> rbBuf;
        CheckD3D(gpu.device->CreateCommittedResource(&rbHeap, D3D12_HEAP_FLAG_NONE, &rbDesc,
                                                     D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                     IID_PPV_ARGS(rbBuf.GetAddressOf())),
                 "HudDepth rbBuf");
        ComPtr<ID3D12CommandAllocator> alloc;
        ComPtr<ID3D12GraphicsCommandList> cmd;
        CheckD3D(gpu.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(alloc.GetAddressOf())),
                 "HudDepth rb alloc");
        CheckD3D(gpu.device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(), nullptr,
                                               IID_PPV_ARGS(cmd.GetAddressOf())),
                 "HudDepth rb list");
        D3D12_RESOURCE_BARRIER b{};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition = {depthImg, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_DEPTH_WRITE,
                        D3D12_RESOURCE_STATE_COPY_SOURCE};
        cmd->ResourceBarrier(1, &b);
        D3D12_TEXTURE_COPY_LOCATION srcLoc{depthImg, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {0}};
        D3D12_TEXTURE_COPY_LOCATION dstLoc{rbBuf.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
        dstLoc.PlacedFootprint = rfp;
        cmd->CopyTextureRegion(&dstLoc, 0, 0, 0, &srcLoc, nullptr);
        std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
        cmd->ResourceBarrier(1, &b);
        CheckD3D(cmd->Close(), "HudDepth rb close");
        ID3D12CommandList* lists[] = {cmd.Get()};
        gpu.queue->ExecuteCommandLists(1, lists);
        gpu.Wait();

        std::vector<float> values(sourceWidth * sourceHeight);
        const unsigned char* mapped{};
        CheckD3D(rbBuf->Map(0, nullptr, reinterpret_cast<void**>(const_cast<unsigned char**>(&mapped))),
                 "Map HudDepth rb");
        for (UINT y = 0; y < sourceHeight; ++y) {
            const auto* row = mapped + rfp.Offset + static_cast<std::size_t>(y) * rfp.Footprint.RowPitch;
            std::memcpy(&values[y * sourceWidth], row, sourceWidth * sizeof(float));
        }
        rbBuf->Unmap(0, nullptr);
        return values;
    };
#endif

    dwvr::XrSession session;
    Require(session.Configure(gpu.device.Get(), gpu.queue.Get(), sourceFormat, sourceWidth, sourceHeight),
            "curved HUD depth configuration failed");
    constexpr float kNearZ = 0.16f;
    constexpr float kFarZ = 2500.0f;
    const std::array<dwvr::EyeDepthSource, 2> depthPair{{
        {depthLeft.Get(), D3D12_RESOURCE_STATE_COPY_DEST, gpu.queue.Get(), kNearZ, kFarZ, {0.0f, 0.0f, 1.0f, 1.0f}},
        {depthRight.Get(), D3D12_RESOURCE_STATE_COPY_DEST, gpu.queue.Get(), kNearZ, kFarZ, {0.0f, 0.0f, 1.0f, 1.0f}},
    }};
    const dwvr::HudOverlaySource hud{hudBlackTex.Get(), hudGrayTex.Get(), D3D12_RESOURCE_STATE_COPY_DEST,
                                     D3D12_RESOURCE_STATE_COPY_DEST, gpu.queue.Get()};

    // Case 1: opaque HUD center stamps cylinder depth (~0.920) while transparent border preserves scene depth (0.950).
    uploadHud(false);
    const auto frame1 = BeginStereo(session);
    Require(session.EndStereoFrame(frame1, frame1, sources.For(frame1), false, &hud, &frame1.head, &depthPair),
            "curved HUD depth stamping frame failed");
#ifndef DWORIGINSVR_SKIP_HUD_PIXELS
    {
        auto* leftDepthSwapchain = reinterpret_cast<Swapchain*>(runtime.lastDepthReleases[0]);
        const auto grid = readDepthGrid(leftDepthSwapchain->image.Get());
        dwvr::CurvedHudConstants expected{};
        const dwvr::CurvedHudParams params{};
        Require(dwvr::BuildCurvedHudConstants(frame1.head, frame1.views, 0u, params, true, true, expected,
                                              kNearZ, kFarZ),
                "BuildCurvedHudConstants with eye near/far failed");
        std::array<float, 3> worldCenter{};
        std::array<float, 3> ndcCenter{};
        Require(dwvr::EvaluateCurvedHudPoint(expected, 0.5f, 0.5f, worldCenter, ndcCenter),
                "EvaluateCurvedHudPoint failed");
        const float cornerDepth = grid[0];
        Require(std::fabs(cornerDepth - 0.95f) < 1.0e-3f,
                "transparent HUD outer corner did not preserve 3D scene depth 0.95");
        bool sawStampedHudDepth = false;
        for (UINT y = sourceHeight / 3; y < (sourceHeight * 2) / 3; ++y) {
            for (UINT x = sourceWidth / 3; x < (sourceWidth * 2) / 3; ++x) {
                if (std::fabs(grid[y * sourceWidth + x] - ndcCenter[2]) < 2.0e-3f) {
                    sawStampedHudDepth = true;
                    break;
                }
            }
        }
        Require(sawStampedHudDepth, "opaque curved HUD center did not stamp exact cylinder depth onto depth swapchain");
    }
#endif

    // Case 2: uniform fullscreen fade with no HUD icons must NEVER overwrite scene depth.
    uploadHud(true);
    const auto frame2 = BeginStereo(session);
    Require(session.EndStereoFrame(frame2, frame2, sources.For(frame2), false, &hud, &frame2.head, &depthPair),
            "full-FOV fade with depth submission failed");
#ifndef DWORIGINSVR_SKIP_HUD_PIXELS
    {
        auto* leftDepthSwapchain = reinterpret_cast<Swapchain*>(runtime.lastDepthReleases[0]);
        const auto grid = readDepthGrid(leftDepthSwapchain->image.Get());
        for (float z : grid) {
            Require(std::fabs(z - 0.95f) < 1.0e-3f,
                    "full-FOV fade unexpectedly overwrote scene depth");
        }
    }
#endif

    session.Reset();
    CheckBalanced();
    std::puts("PASS: curved HUD depth stamping and transparent fade submissions");
}

void TestNativeCylinderGeometryMatchesShaderMesh() {
    // Verify BuildNativeCylinderHudGeometry matches BuildCurvedHudConstants
    // point-for-point on the 3D cylinder surface across yawed/pitched anchors.
    const float yaw = 0.55f;
    const float pitch = 0.30f;
    const float cy = std::cos(yaw * 0.5f), sy = std::sin(yaw * 0.5f);
    const float cp = std::cos(pitch * 0.5f), sp = std::sin(pitch * 0.5f);
    // q = qYaw * qPitch
    XrPosef anchor{};
    anchor.orientation = {cy * sp, sy * cp, -sy * sp, cy * cp};
    anchor.position = {1.2f, 1.65f, -0.4f};

    std::array<XrView, 2> views{};
    views.fill(XrView{XR_TYPE_VIEW});
    views[0].pose = {anchor.orientation, {1.17f, 1.65f, -0.4f}};
    views[1].pose = {anchor.orientation, {1.23f, 1.65f, -0.4f}};
    views[0].fov = {-0.8f, 0.7f, 0.7f, -0.7f};
    views[1].fov = {-0.7f, 0.8f, 0.7f, -0.7f};

    const dwvr::CurvedHudParams params{};
    dwvr::CurvedHudConstants shaderConst{};
    dwvr::NativeCylinderHudGeometry nativeGeom{};
    Require(dwvr::BuildCurvedHudConstants(anchor, views, 0u, params, true, true, shaderConst),
            "BuildCurvedHudConstants failed");
    Require(dwvr::BuildNativeCylinderHudGeometry(anchor, views, params, nativeGeom),
            "BuildNativeCylinderHudGeometry failed");

    // Extract OpenXR cylinder local basis from nativeGeom.pose.orientation.
    const float qx = nativeGeom.pose.orientation.x;
    const float qy = nativeGeom.pose.orientation.y;
    const float qz = nativeGeom.pose.orientation.z;
    const float qw = nativeGeom.pose.orientation.w;
    const std::array<float, 3> right{
        1.0f - 2.0f * (qy * qy + qz * qz),
        2.0f * (qx * qy + qw * qz),
        2.0f * (qx * qz - qw * qy),
    };
    const std::array<float, 3> up{
        2.0f * (qx * qy - qw * qz),
        1.0f - 2.0f * (qx * qx + qz * qz),
        2.0f * (qy * qz + qw * qx),
    };
    const std::array<float, 3> back{
        2.0f * (qx * qz + qw * qy),
        2.0f * (qy * qz - qw * qx),
        1.0f - 2.0f * (qx * qx + qy * qy),
    };
    const float height = (nativeGeom.radius * nativeGeom.centralAngle) / nativeGeom.aspectRatio;
    for (float u : {0.0f, 0.25f, 0.5f, 0.75f, 1.0f}) {
        for (float v : {0.0f, 0.5f, 1.0f}) {
            std::array<float, 3> shaderWorld{}, ndc{};
            Require(dwvr::EvaluateCurvedHudPoint(shaderConst, u, v, shaderWorld, ndc),
                    "EvaluateCurvedHudPoint failed");
            // OpenXR XR_KHR_composition_layer_cylinder surface in local coords:
            //   x = +R * sin(phi), y = (0.5 - v) * H, z = -R * cos(phi)
            const float phi = (u - 0.5f) * nativeGeom.centralAngle;
            const float lx = nativeGeom.radius * std::sin(phi);
            const float ly = (0.5f - v) * height;
            const float lz = -nativeGeom.radius * std::cos(phi);
            const std::array<float, 3> xrWorld{
                nativeGeom.pose.position.x + right[0] * lx + up[0] * ly + back[0] * lz,
                nativeGeom.pose.position.y + right[1] * lx + up[1] * ly + back[1] * lz,
                nativeGeom.pose.position.z + right[2] * lx + up[2] * ly + back[2] * lz,
            };
            for (std::size_t c = 0; c < 3; ++c) {
                Require(std::fabs(shaderWorld[c] - xrWorld[c]) < 1.0e-4f,
                        "native OpenXR cylinder geometry diverged from shader curved HUD mesh");
            }
        }
    }

    // Verify swapchain extent capping preserves aspect ratio and keeps <=2560 1:1.
    const auto fhd = dwvr::ComputeHudCylinderSwapchainExtent(1920, 1080);
    Require(fhd.width == 1920 && fhd.height == 1080, "1080p HUD extent should stay 1:1");
    const auto uhd = dwvr::ComputeHudCylinderSwapchainExtent(3840, 2160);
    Require(uhd.width == 2560 && uhd.height == 1440, "4K HUD extent should scale cleanly to 2560x1440");
    std::puts("PASS: native OpenXR cylinder HUD geometry matches shader mesh point-for-point");
}

void TestNativeCylinderHudLayerAndFade(const Gpu& gpu) {
    StartRuntime(gpu);
    runtime.offerDepthExtension = true;
    runtime.offerCylinderExtension = true;
    const Sources sources(gpu);

    const auto fillSolid = [&](ID3D12Resource* tex, D3D12_RESOURCE_STATES state,
                               std::array<unsigned char, 4> rgba) {
        const auto desc = tex->GetDesc();
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
        UINT64 bytes{};
        gpu.device->GetCopyableFootprints(&desc, 0, 1, 0, &fp, nullptr, nullptr, &bytes);
        D3D12_HEAP_PROPERTIES upHeap{};
        upHeap.Type = D3D12_HEAP_TYPE_UPLOAD;
        D3D12_RESOURCE_DESC bDesc{};
        bDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        bDesc.Width = bytes;
        bDesc.Height = 1;
        bDesc.DepthOrArraySize = 1;
        bDesc.MipLevels = 1;
        bDesc.SampleDesc.Count = 1;
        bDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        ComPtr<ID3D12Resource> upBuf;
        CheckD3D(gpu.device->CreateCommittedResource(&upHeap, D3D12_HEAP_FLAG_NONE, &bDesc,
                                                     D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                                     IID_PPV_ARGS(upBuf.GetAddressOf())),
                 "cylinder eye upload");
        unsigned char* mapped{};
        CheckD3D(upBuf->Map(0, nullptr, reinterpret_cast<void**>(&mapped)), "map eye upload");
        for (UINT y = 0; y < desc.Height; ++y) {
            auto* row = mapped + fp.Offset + static_cast<std::size_t>(y) * fp.Footprint.RowPitch;
            for (UINT x = 0; x < desc.Width; ++x) {
                row[x * 4 + 0] = rgba[0];
                row[x * 4 + 1] = rgba[1];
                row[x * 4 + 2] = rgba[2];
                row[x * 4 + 3] = rgba[3];
            }
        }
        upBuf->Unmap(0, nullptr);
        ComPtr<ID3D12CommandAllocator> alloc;
        ComPtr<ID3D12GraphicsCommandList> cmd;
        CheckD3D(gpu.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(alloc.GetAddressOf())),
                 "alloc");
        CheckD3D(gpu.device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(), nullptr,
                                               IID_PPV_ARGS(cmd.GetAddressOf())),
                 "list");
        if (state != D3D12_RESOURCE_STATE_COPY_DEST) {
            D3D12_RESOURCE_BARRIER b{};
            b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            b.Transition = {tex, 0, state, D3D12_RESOURCE_STATE_COPY_DEST};
            cmd->ResourceBarrier(1, &b);
        }
        D3D12_TEXTURE_COPY_LOCATION srcLoc{upBuf.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
        srcLoc.PlacedFootprint = fp;
        D3D12_TEXTURE_COPY_LOCATION dstLoc{tex, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {0}};
        cmd->CopyTextureRegion(&dstLoc, 0, 0, 0, &srcLoc, nullptr);
        if (state != D3D12_RESOURCE_STATE_COPY_DEST) {
            D3D12_RESOURCE_BARRIER b{};
            b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            b.Transition = {tex, 0, D3D12_RESOURCE_STATE_COPY_DEST, state};
            cmd->ResourceBarrier(1, &b);
        }
        CheckD3D(cmd->Close(), "close");
        ID3D12CommandList* lists[] = {cmd.Get()};
        gpu.queue->ExecuteCommandLists(1, lists);
        gpu.Wait();
    };
    fillSolid(sources.left.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, {200, 100, 40, 255});
    fillSolid(sources.right.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, {200, 100, 40, 255});

    auto hudBlackTex = MakeTexture(gpu.device.Get(), sourceWidth, sourceHeight, sourceFormat, D3D12_RESOURCE_STATE_COPY_DEST);
    auto hudGrayTex = MakeTexture(gpu.device.Get(), sourceWidth, sourceHeight, sourceFormat, D3D12_RESOURCE_STATE_COPY_DEST);
    const auto uploadHud = [&](bool withFade) {
        const auto desc = hudBlackTex->GetDesc();
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
        UINT64 bytes{};
        gpu.device->GetCopyableFootprints(&desc, 0, 1, 0, &fp, nullptr, nullptr, &bytes);
        D3D12_HEAP_PROPERTIES upHeap{};
        upHeap.Type = D3D12_HEAP_TYPE_UPLOAD;
        D3D12_RESOURCE_DESC bDesc{};
        bDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        bDesc.Width = bytes;
        bDesc.Height = 1;
        bDesc.DepthOrArraySize = 1;
        bDesc.MipLevels = 1;
        bDesc.SampleDesc.Count = 1;
        bDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        ComPtr<ID3D12Resource> upB, upG;
        CheckD3D(gpu.device->CreateCommittedResource(&upHeap, D3D12_HEAP_FLAG_NONE, &bDesc,
                                                     D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                                     IID_PPV_ARGS(upB.GetAddressOf())),
                 "hudB up");
        CheckD3D(gpu.device->CreateCommittedResource(&upHeap, D3D12_HEAP_FLAG_NONE, &bDesc,
                                                     D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                                     IID_PPV_ARGS(upG.GetAddressOf())),
                 "hudG up");
        const auto fill = [&](ID3D12Resource* buf, unsigned char bgVal) {
            unsigned char* mapped{};
            CheckD3D(buf->Map(0, nullptr, reinterpret_cast<void**>(&mapped)), "map hud");
            for (UINT y = 0; y < sourceHeight; ++y) {
                auto* row = mapped + fp.Offset + static_cast<std::size_t>(y) * fp.Footprint.RowPitch;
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
        // Normal: bgBlack=0, bgGray=128 (transmittance=1.0 -> fadeAlpha=0).
        // 50% dark fade: bgBlack=0, bgGray=64 (transmittance=0.5 -> fadeAlpha=0.5).
        fill(upB.Get(), 0);
        fill(upG.Get(), withFade ? 64 : 128);
        ComPtr<ID3D12CommandAllocator> alloc;
        ComPtr<ID3D12GraphicsCommandList> cmd;
        CheckD3D(gpu.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(alloc.GetAddressOf())),
                 "alloc");
        CheckD3D(gpu.device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(), nullptr,
                                               IID_PPV_ARGS(cmd.GetAddressOf())),
                 "list");
        D3D12_TEXTURE_COPY_LOCATION sB{upB.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
        sB.PlacedFootprint = fp;
        D3D12_TEXTURE_COPY_LOCATION dB{hudBlackTex.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {0}};
        cmd->CopyTextureRegion(&dB, 0, 0, 0, &sB, nullptr);
        D3D12_TEXTURE_COPY_LOCATION sG{upG.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
        sG.PlacedFootprint = fp;
        D3D12_TEXTURE_COPY_LOCATION dG{hudGrayTex.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {0}};
        cmd->CopyTextureRegion(&dG, 0, 0, 0, &sG, nullptr);
        CheckD3D(cmd->Close(), "close");
        ID3D12CommandList* lists[] = {cmd.Get()};
        gpu.queue->ExecuteCommandLists(1, lists);
        gpu.Wait();
    };

    const auto readPixel = [&](ID3D12Resource* tex, UINT sx, UINT sy) -> std::array<unsigned char, 4> {
        const auto dstDesc = tex->GetDesc();
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT rfp{};
        UINT64 rBytes{};
        gpu.device->GetCopyableFootprints(&dstDesc, 0, 1, 0, &rfp, nullptr, nullptr, &rBytes);
        D3D12_HEAP_PROPERTIES rbHeap{};
        rbHeap.Type = D3D12_HEAP_TYPE_READBACK;
        D3D12_RESOURCE_DESC rbDesc{};
        rbDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        rbDesc.Width = rBytes;
        rbDesc.Height = 1;
        rbDesc.DepthOrArraySize = 1;
        rbDesc.MipLevels = 1;
        rbDesc.SampleDesc.Count = 1;
        rbDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        ComPtr<ID3D12Resource> rbBuf;
        CheckD3D(gpu.device->CreateCommittedResource(&rbHeap, D3D12_HEAP_FLAG_NONE, &rbDesc,
                                                     D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                     IID_PPV_ARGS(rbBuf.GetAddressOf())),
                 "rb");
        ComPtr<ID3D12CommandAllocator> alloc;
        ComPtr<ID3D12GraphicsCommandList> cmd;
        CheckD3D(gpu.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(alloc.GetAddressOf())),
                 "alloc");
        CheckD3D(gpu.device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(), nullptr,
                                               IID_PPV_ARGS(cmd.GetAddressOf())),
                 "list");
        D3D12_RESOURCE_BARRIER b{};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition = {tex, 0, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE};
        cmd->ResourceBarrier(1, &b);
        D3D12_TEXTURE_COPY_LOCATION srcLoc{tex, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {0}};
        D3D12_TEXTURE_COPY_LOCATION dstLoc{rbBuf.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
        dstLoc.PlacedFootprint = rfp;
        cmd->CopyTextureRegion(&dstLoc, 0, 0, 0, &srcLoc, nullptr);
        std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
        cmd->ResourceBarrier(1, &b);
        CheckD3D(cmd->Close(), "close");
        ID3D12CommandList* lists[] = {cmd.Get()};
        gpu.queue->ExecuteCommandLists(1, lists);
        gpu.Wait();
        const unsigned char* px{};
        CheckD3D(rbBuf->Map(0, nullptr, reinterpret_cast<void**>(const_cast<unsigned char**>(&px))), "map rb");
        const auto* p = px + rfp.Offset + static_cast<std::size_t>(sy) * rfp.Footprint.RowPitch +
                        static_cast<std::size_t>(sx) * 4;
        const std::array<unsigned char, 4> out{p[0], p[1], p[2], p[3]};
        rbBuf->Unmap(0, nullptr);
        return out;
    };

    dwvr::XrSession session;
    Require(session.Configure(gpu.device.Get(), gpu.queue.Get(), sourceFormat, sourceWidth, sourceHeight),
            "cylinder HUD session configure failed");
    Require(runtime.cylinderExtensionEnabled && runtime.depthExtensionEnabled,
            "cylinder and depth extensions must both be enabled");

    const dwvr::HudOverlaySource hud{hudBlackTex.Get(), hudGrayTex.Get(), D3D12_RESOURCE_STATE_COPY_DEST,
                                     D3D12_RESOURCE_STATE_COPY_DEST, gpu.queue.Get()};

    // Case 1: Normal gameplay HUD (no fade -> fade vertex shader clips all eye pixels,
    // HUD rendered ONCE into native OpenXR cylinder swapchain, NOT baked onto eye color).
    uploadHud(false);
    const auto frame1 = BeginStereo(session);
    const auto pair1 = sources.For(frame1);
    Require(session.EndStereoFrame(frame1, frame1, pair1, false, &hud, &frame1.head) &&
                runtime.releases == 2 && runtime.hudReleases == 1,
            "native cylinder HUD stereo submission failed");
    const auto& sub1 = runtime.submissions.back();
    Require(sub1.layerCount == 2 && sub1.cylinder.has_value(),
            "xrEndFrame did not submit projection + native cylinder HUD layer");
    Require(sub1.cylinder->layerFlags == XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT &&
                sub1.cylinder->subImage.swapchain == runtime.lastHudRelease &&
                sub1.cylinder->eyeVisibility == XR_EYE_VISIBILITY_BOTH &&
                std::fabs(sub1.cylinder->aspectRatio - (4.0f / 3.0f)) < 1.0e-4f,
            "native cylinder HUD layer parameters incorrect");
    gpu.VerifyRestoredStates(pair1);
#ifndef DWORIGINSVR_SKIP_HUD_PIXELS
    {
        auto* leftEye = reinterpret_cast<Swapchain*>(runtime.lastReleases[0]);
        auto* hudSc = reinterpret_cast<Swapchain*>(runtime.lastHudRelease);
        // Eye center must remain original orange-red (200,100,40), NOT green HUD.
        const auto eyeCenter = readPixel(leftEye->image.Get(), sourceWidth / 2, sourceHeight / 2);
        Require(eyeCenter[0] > 180 && eyeCenter[1] < 120 && eyeCenter[2] < 60,
                "native cylinder mode unexpectedly baked HUD onto eye swapchain or altered eye color");
        // Cylinder HUD swapchain: outer corner transparent (0,0,0,0), center opaque green (0,255,0,255).
        const auto hudCorner = readPixel(hudSc->image.Get(), 0, 0);
        const auto hudCenter = readPixel(hudSc->image.Get(), sourceWidth / 2, sourceHeight / 2);
        Require(hudCorner[0] == 0 && hudCorner[1] == 0 && hudCorner[2] == 0 && hudCorner[3] == 0,
                "native cylinder HUD border was not transparent");
        Require(hudCenter[0] < 16 && hudCenter[1] > 240 && hudCenter[2] < 16 && hudCenter[3] > 240,
                "native cylinder HUD center was not opaque green");
    }
#endif

    // Case 2: 50% dark fullscreen fade -> eye swapchain is darkened across 100% of FOV,
    // while cylinder HUD swapchain factors out the fade so border stays transparent alpha=0.
    uploadHud(true);
    const auto frame2 = BeginStereo(session);
    Require(session.EndStereoFrame(frame2, frame2, sources.For(frame2), false, &hud, &frame2.head) &&
                runtime.hudReleases == 2,
            "native cylinder HUD with fullscreen fade failed");
#ifndef DWORIGINSVR_SKIP_HUD_PIXELS
    {
        auto* leftEye = reinterpret_cast<Swapchain*>(runtime.lastReleases[0]);
        auto* hudSc = reinterpret_cast<Swapchain*>(runtime.lastHudRelease);
        const auto eyeCorner = readPixel(leftEye->image.Get(), 0, 0);
        const auto eyeCenter = readPixel(leftEye->image.Get(), sourceWidth / 2, sourceHeight / 2);
        // 50% linear darkening of sRGB 200 (~0.58 lin -> ~0.29 lin -> ~146 sRGB).
        Require(eyeCorner[0] > 110 && eyeCorner[0] < 170 &&
                    std::abs(static_cast<int>(eyeCorner[0]) - static_cast<int>(eyeCenter[0])) <= 4,
                "full-FOV fade did not darken eye swapchain uniformly under native cylinder HUD mode");
        const auto hudCorner = readPixel(hudSc->image.Get(), 0, 0);
        const auto hudCenter = readPixel(hudSc->image.Get(), sourceWidth / 2, sourceHeight / 2);
        Require(hudCorner[3] == 0, "fullscreen fade leaked alpha into cylinder HUD border");
        Require(hudCenter[1] > 240 && hudCenter[3] > 240, "cylinder HUD center lost green icon during fade");
    }
#endif

    session.Reset();
    CheckBalanced();

    // Case 3: Verify user option overrides disable depth and cylinder HUD cleanly.
    StartRuntime(gpu);
    runtime.offerDepthExtension = true;
    runtime.offerCylinderExtension = true;
    const dwvr::XrSessionOptions optOff{false, false};
    Require(session.Configure(gpu.device.Get(), gpu.queue.Get(), sourceFormat, sourceWidth, sourceHeight, optOff),
            "reconfigure with depth=off hud=shader failed");
    Require(!runtime.depthExtensionEnabled && !runtime.cylinderExtensionEnabled,
            "XrSessionOptions failed to disable depth and cylinder HUD extensions");
    session.Reset();
    CheckBalanced();

    // Case 4: On SteamVR/OpenXR, Auto mode must bypass the native cylinder HUD
    // layer and composite via the exact shader curved HUD path (full alpha parity),
    // while explicit forceCylinderHud=true still honors user opt-in.
    StartRuntime(gpu);
    runtime.runtimeName = "SteamVR/OpenXR";
    runtime.offerDepthExtension = true;
    runtime.offerCylinderExtension = true;
    Require(session.Configure(gpu.device.Get(), gpu.queue.Get(), sourceFormat, sourceWidth, sourceHeight,
                              dwvr::XrSessionOptions{true, true, false}),
            "SteamVR Auto configure failed");
    const auto frameSteam = BeginStereo(session);
    Require(session.EndStereoFrame(frameSteam, frameSteam, sources.For(frameSteam), false, &hud, &frameSteam.head) &&
                runtime.releases == 2 && runtime.hudReleases == 0,
            "SteamVR Auto should composite HUD via shader path instead of cylinder swapchain");
    const auto& subSteam = runtime.submissions.back();
    Require(subSteam.layerCount == 1 && !subSteam.cylinder.has_value(),
            "SteamVR Auto unexpectedly submitted a cylinder composition layer");
    session.Reset();
    CheckBalanced();

    StartRuntime(gpu);
    runtime.runtimeName = "SteamVR/OpenXR";
    runtime.offerDepthExtension = true;
    runtime.offerCylinderExtension = true;
    Require(session.Configure(gpu.device.Get(), gpu.queue.Get(), sourceFormat, sourceWidth, sourceHeight,
                              dwvr::XrSessionOptions{true, true, true}),
            "SteamVR explicit cylinder configure failed");
    const auto frameSteamForced = BeginStereo(session);
    Require(session.EndStereoFrame(frameSteamForced, frameSteamForced, sources.For(frameSteamForced), false, &hud,
                                   &frameSteamForced.head) &&
                runtime.releases == 2 && runtime.hudReleases == 1,
            "SteamVR explicit cylinder opt-in did not submit cylinder HUD swapchain");
    Require(runtime.submissions.back().cylinder.has_value(),
            "SteamVR explicit cylinder opt-in did not submit cylinder composition layer");
    session.Reset();
    CheckBalanced();
    std::puts("PASS: native OpenXR cylinder HUD layer, full-FOV fade separation, SteamVR auto-shader fallback, and option overrides");
}

}  // namespace

int main() {
    try {
        TestNativeCylinderGeometryMatchesShaderMesh();
        const Gpu gpu;
        TestCurvedHudOverlay(gpu);
        TestCurvedHudFullscreenFade(gpu);
        TestCurvedHudDepthStamping(gpu);
        TestNativeCylinderHudLayerAndFade(gpu);
        if (gpu.CheckDebugMessages()) {
            std::puts("PASS: D3D12 debug validation of curved HUD overlay and full-FOV fade");
        } else {
            std::puts("SKIP: the Windows D3D12 debug layer is unavailable");
        }
    } catch (const std::exception& error) {
        std::fprintf(stderr, "FAIL: %s\n", error.what());
        return 1;
    }
    return 0;
}
