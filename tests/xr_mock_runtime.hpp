#pragma once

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

namespace xr_test {

using Microsoft::WRL::ComPtr;

inline constexpr UINT sourceWidth = 32;
inline constexpr UINT sourceHeight = 24;
inline constexpr auto sourceFormat = DXGI_FORMAT_R8G8B8A8_UNORM;
inline constexpr auto targetFormat = DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;

inline void Require(bool condition, const char* message,
             std::source_location location = std::source_location::current()) {
    if (!condition) {
        throw std::runtime_error(std::to_string(location.line()) + ": " + message);
    }
}

inline void CheckD3D(HRESULT result, const char* operation) {
    if (FAILED(result)) {
        char message[160]{};
        std::snprintf(message, sizeof(message), "%s returned 0x%08lX", operation,
                      static_cast<unsigned long>(result));
        throw std::runtime_error(message);
    }
}

inline ComPtr<ID3D12Resource> MakeTexture(ID3D12Device* device, UINT width, UINT height, DXGI_FORMAT format,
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

inline ComPtr<ID3D12Resource> MakeDepthTexture(ID3D12Device* device, UINT width, UINT height, DXGI_FORMAT format,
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
    desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;

    ComPtr<ID3D12Resource> texture;
    CheckD3D(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, state, nullptr,
                                             IID_PPV_ARGS(texture.GetAddressOf())),
             "CreateCommittedResource(depth)");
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
            const auto probe = source.sourceState == D3D12_RESOURCE_STATE_COPY_DEST
                ? D3D12_RESOURCE_STATE_COPY_SOURCE : D3D12_RESOURCE_STATE_COPY_DEST;
            barrier.Transition = {source.resource, source.subresource, source.sourceState, probe};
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
    bool isDepth{};
    bool isHud{};
    bool acquired{};
    bool waited{};
};

struct Submission {
    XrTime displayTime{};
    std::uint32_t layerCount{};
    XrSpace space{};
    std::uint32_t viewCount{};
    std::array<XrCompositionLayerProjectionView, 2> views{};
    std::array<std::optional<XrCompositionLayerDepthInfoKHR>, 2> depthInfos{};
    std::optional<XrCompositionLayerCylinderKHR> cylinder;
    std::optional<XrCompositionLayerQuad> quad;
};

struct Runtime {
    ID3D12Device* device{};
    ID3D12CommandQueue* queue{};
    std::array<Swapchain, 12> swapchains{};
    int swapchainCreates{};
    int swapchainDestroys{};
    int failSwapchainCreate{};
    bool offerDepthExtension{false};
    bool offerDepthFormat{true};
    bool depthExtensionEnabled{};
    bool offerCylinderExtension{false};
    bool cylinderExtensionEnabled{};
    std::string runtimeName{"stereo test fixture"};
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
    bool symmetricFov{};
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
    int depthReleases{};
    int hudReleases{};
    std::array<XrSwapchain, 2> lastReleases{};
    std::array<XrSwapchain, 2> lastDepthReleases{};
    XrSwapchain lastHudRelease{XR_NULL_HANDLE};
    std::vector<Submission> submissions;
};

extern Runtime runtime;

XrPosef PoseFor(XrTime time, float offset);
XrFovf FovFor(XrTime time, std::size_t eye);
bool Equal(const XrPosef& first, const XrPosef& second);
bool Equal(const XrFovf& first, const XrFovf& second);
void StartRuntime(const Gpu& gpu, bool scaled = false);
dwvr::StereoFrame BeginStereo(dwvr::XrSession& session);
void CheckLayer(const std::array<XrView, 2>& sourceViews, XrTime displayTime);
void CheckEmptyEnded(std::size_t previousEnds);
void CheckBalanced();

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


}  // namespace xr_test
