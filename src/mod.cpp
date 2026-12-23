#include "mod.hpp"

#include "dxgi_hooks.hpp"
#include "game_build.hpp"
#include "katana_eye_capture.hpp"
#include "katana_native_views.hpp"
#include "katana_present_source.hpp"
#include "katana_stock_stereo.hpp"
#include "log.hpp"
#include "native_stereo_session.hpp"
#include "vr_launch_mode.hpp"
#include "xr_blit.hpp"
#include "xr_session.hpp"

#include <MinHook.h>
#include <wrl/client.h>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <limits>
#include <mutex>
#include <utility>

namespace dwvr {
namespace {

using Microsoft::WRL::ComPtr;
using Clock = std::chrono::steady_clock;

bool ObservePresentation(IDXGISwapChain3* swapchain, ID3D12CommandQueue* queue) noexcept {
    DXGI_SWAP_CHAIN_DESC1 desc{};
    if (FAILED(swapchain->GetDesc1(&desc)) || desc.Width == 0 || desc.Height == 0) {
        return false;
    }

    // DXGI has already filtered to this process's top-level D3D12 windows.
    // Prefer the largest active chain as the frame timeline for the trace.
    static SRWLOCK selection = SRWLOCK_INIT;
    static IDXGISwapChain3* selected = nullptr;
    static ULONGLONG lastPresent = 0;
    static uint32_t width = 0;
    static uint32_t height = 0;

    AcquireSRWLockExclusive(&selection);
    const auto now = GetTickCount64();
    if (selected != nullptr && swapchain != selected && now - lastPresent < 2000 &&
        static_cast<uint64_t>(desc.Width) * desc.Height <= static_cast<uint64_t>(width) * height) {
        ReleaseSRWLockExclusive(&selection);
        return false;
    }
    const bool changed = swapchain != selected || desc.Width != width || desc.Height != height;
    selected = swapchain;
    width = desc.Width;
    height = desc.Height;
    lastPresent = now;
    ReleaseSRWLockExclusive(&selection);

    if (changed) {
        HWND window{};
        swapchain->GetHwnd(&window);
        char message[180]{};
        sprintf_s(message, "Presentation candidate chain=%p window=%p queue=%p size=%ux%u format=%u.",
                  static_cast<void*>(swapchain), static_cast<void*>(window), static_cast<void*>(queue),
                  desc.Width, desc.Height, static_cast<unsigned>(desc.Format));
        Log(message);
    }
    return true;
}

class GameSession {
public:
    explicit GameSession(HMODULE game, bool stereoReady) noexcept : native_(game, stereoReady) {}

    void Present(IDXGISwapChain3* swapchain, ID3D12CommandQueue* queue,
                 ID3D12Resource* renderedBuffer = nullptr) {
        std::lock_guard lock(mutex_);
        const auto now = Clock::now();

        ComPtr<ID3D12Resource> backbuffer = renderedBuffer;
        if (!backbuffer &&
            FAILED(swapchain->GetBuffer(swapchain->GetCurrentBackBufferIndex(), IID_PPV_ARGS(&backbuffer)))) {
            return;
        }
        const auto desc = backbuffer->GetDesc();
        if (desc.Width == 0 || desc.Width > std::numeric_limits<uint32_t>::max() ||
            desc.Height == 0 || desc.SampleDesc.Count != 1) {
            return;
        }

        const auto width = static_cast<uint32_t>(desc.Width);
        if (swapchain != swapchain_ || queue != queue_ || width != width_ ||
            desc.Height != height_ || desc.Format != format_) {
            if (!TrackKatanaSwapchainResize(swapchain)) {
                return;
            }
            InvalidateSourceLocked();
            if (queue != queue_) {
                anchor_.reset();
            }
            configured_ = false;
            nextConfigure_ = {};
            swapchain_ = swapchain;
            queue_ = queue;
            width_ = width;
            height_ = desc.Height;
            format_ = desc.Format;

            char message[160]{};
            sprintf_s(message, "Game DX12 direct queue and swap chain detected: %u x %u, DXGI %u.",
                      width_, height_, static_cast<unsigned>(format_));
            Log(message);
        }

        if (!configured_) {
            if (now < nextConfigure_) {
                return;
            }
            nextConfigure_ = now + std::chrono::seconds(3);
            ComPtr<ID3D12Device> device;
            if (FAILED(queue->GetDevice(IID_PPV_ARGS(&device)))) {
                Log("The game queue did not return its D3D12 device.");
                return;
            }
            const auto& opts = ActiveVrRuntimeOptions();
            const XrSessionOptions xrOpts{
                opts.depthEnabled,
                opts.hudLayerMode != VrHudLayerMode::Shader,
                opts.hudLayerMode == VrHudLayerMode::Cylinder,
            };
            configured_ = xr_.Configure(device.Get(), queue, format_, width_, height_, xrOpts);
            if (!configured_) {
                return;
            }
        }

        native_.Present(backbuffer.Get(), queue_, xr_, anchor_, anchorOrigin_);
        configured_ = !xr_.NeedsReconfigure();
        if (!configured_) {
            anchor_.reset();
        }
    }

    void Resize(IDXGISwapChain3* swapchain) {
        std::lock_guard lock(mutex_);
        if (swapchain == swapchain_) {
            InvalidateSourceLocked();
            Log("Released the game's OpenXR source buffers before resizing the swapchain.");
        }
    }

    void SelectNativeScene(const void* scene) {
        std::lock_guard lock(mutex_);
        native_.SelectScene(scene, xr_, anchor_);
    }

    bool TrySupplyNativeViews(const void* scene) {
        std::lock_guard lock(mutex_);
        return native_.TrySupplyViews(scene, configured_, xr_, anchor_, anchorOrigin_);
    }

    std::optional<KatanaNativeViewPair> ClaimNativeViews(const KatanaScenePackage& frame) {
        std::lock_guard lock(mutex_);
        constexpr auto maxExtent = static_cast<std::uint32_t>(std::numeric_limits<std::int32_t>::max());
        if (!queue_ || width_ > maxExtent || height_ > maxExtent) return std::nullopt;
        KatanaEyeTargets targets{queue_, {},
                                 {static_cast<std::int32_t>(width_), static_cast<std::int32_t>(height_)}, format_};
        return native_.ClaimViews(frame, xr_, anchor_, anchorOrigin_, std::move(targets));
    }

    bool PublishNativeEyes(const KatanaNativeViewPair& pair, const std::array<KatanaEyeOutput, 2>& outputs,
                           const std::array<KatanaEyeOutput, 2>& hud,
                           const std::array<KatanaEyeDepthOutput, 2>& depth) {
        return native_.PublishEyes(pair, outputs, hud, depth);
    }

    std::optional<KatanaEyeTargets> EyeTargets(const KatanaNativeViewPair& pair) {
        return native_.EyeTargets(pair);
    }

private:
    void InvalidateSourceLocked() {
        native_.CancelCapture();
        native_.ResetPendingFrame();
        xr_.InvalidateSource();
    }

    std::mutex mutex_;
    XrSession xr_;
    IDXGISwapChain3* swapchain_ = nullptr;
    ID3D12CommandQueue* queue_ = nullptr;
    Clock::time_point nextConfigure_{};
    DXGI_FORMAT format_ = DXGI_FORMAT_UNKNOWN;
    uint32_t width_ = 0;
    uint32_t height_ = 0;
    bool configured_ = false;
    std::optional<XrPosef> anchor_;
    std::uint64_t anchorOrigin_ = 0;
    NativeStereoCoordinator native_;
};

std::atomic<GameSession*> gameSession{};

void Initialize() {
    HMODULE game = GetSupportedGame();
    if (game == nullptr) {
        return;
    }
    const auto launch = EvaluateVrLaunchOnStartup();
    Log(launch.message.c_str());
    if (!launch.activate) {
        return;
    }
    const auto runtimeOptions = EvaluateVrRuntimeOptions();
    SetActiveVrRuntimeOptions(runtimeOptions);
    {
        const char* hudModeName = runtimeOptions.hudLayerMode == VrHudLayerMode::Shader
                                      ? "shader"
                                      : (runtimeOptions.hudLayerMode == VrHudLayerMode::Cylinder ? "cylinder" : "auto");
        char optMsg[160]{};
        std::snprintf(optMsg, sizeof(optMsg),
                      "DWOriginsVR runtime options: depth=%s hudLayer=%s sharedShadows=%s.",
                      runtimeOptions.depthEnabled ? "on" : "off", hudModeName,
                      runtimeOptions.sharedShadowsEnabled ? "on" : "off");
        Log(optMsg);
    }
    HMODULE self{};
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
                            reinterpret_cast<LPCWSTR>(&Initialize), &self)) {
        Log("Unable to keep the plugin loaded for the lifetime of the render hooks.");
        return;
    }
    if (MH_Initialize() != MH_OK) {
        Log("MinHook initialization failed.");
        return;
    }

    // The desktop handoff also checks the game's original Present bytes.
    InstallDxgiHooks();
    InstallKatanaQueueHandoff(game);
    // The hooks stay loaded until process exit. Avoid calling XR or COM from DLL teardown.
    if (InstallKatanaPresentSource(game)) {
        const bool stereoReady = InstallKatanaNativeViewProducer(game) && InstallKatanaEyeCapture(game) &&
                                 InstallKatanaStockStereoGraph(game);
        if (!stereoReady) {
            Log("Katana native stereo unavailable; the game can still be presented as an OpenXR menu panel.");
        }
        gameSession.store(new GameSession(game, stereoReady), std::memory_order_release);
    }
}

}  // namespace

void OnGamePresent(IDXGISwapChain3* swapchain, ID3D12CommandQueue* queue) noexcept {
    // Desktop timing can include presents generated by a downstream proxy.
    ObservePresentation(swapchain, queue);
}

void OnKatanaGameFrame(IDXGISwapChain3* swapchain, ID3D12CommandQueue* queue,
                       ID3D12Resource* renderedBuffer) noexcept {
    if (auto* session = gameSession.load(std::memory_order_acquire)) {
        try {
            session->Present(swapchain, queue, renderedBuffer);
        } catch (...) {
            Log("Unexpected error processing the verified Katana game frame.");
        }
    }
}

void SetKatanaStereoScene(const void* scene) noexcept {
    if (auto* session = gameSession.load(std::memory_order_acquire)) {
        try {
            session->SelectNativeScene(scene);
        } catch (...) {
            Log("Unable to switch the native stereo scene.");
        }
    }
}

bool TrySupplyKatanaNativeViews(const void* scene) noexcept {
    if (auto* session = gameSession.load(std::memory_order_acquire)) {
        try {
            return session->TrySupplyNativeViews(scene);
        } catch (...) {
            Log("Unable to sample the next pipelined stereo view frame.");
        }
    }
    return false;
}

std::optional<KatanaNativeViewPair> ClaimKatanaStereoViews(const KatanaScenePackage& frame) noexcept {
    if (auto* session = gameSession.load(std::memory_order_acquire)) {
        try {
            return session->ClaimNativeViews(frame);
        } catch (...) {
            Log("Unable to match the native stereo views to the render package.");
        }
    }
    return std::nullopt;
}

std::optional<KatanaEyeTargets> GetKatanaEyeTargets(const KatanaNativeViewPair& pair) noexcept {
    if (auto* session = gameSession.load(std::memory_order_acquire)) {
        try {
            return session->EyeTargets(pair);
        } catch (...) {
            Log("Unable to retrieve the native stereo target properties.");
        }
    }
    return std::nullopt;
}

bool PublishKatanaStereoEyes(const KatanaNativeViewPair& pair,
                             const std::array<KatanaEyeOutput, 2>& outputs,
                             const std::array<KatanaEyeOutput, 2>& hud,
                             const std::array<KatanaEyeDepthOutput, 2>& depth) noexcept {
    if (auto* session = gameSession.load(std::memory_order_acquire)) {
        try {
            return session->PublishNativeEyes(pair, outputs, hud, depth);
        } catch (...) {
            Log("Unable to stage the native stereo eye outputs.");
        }
    }
    return false;
}

void OnGameResize(IDXGISwapChain3* swapchain) noexcept {
    if (auto* session = gameSession.load(std::memory_order_acquire)) {
        try {
            session->Resize(swapchain);
        } catch (...) {
            Log("Unexpected error processing the game's resize callback.");
        }
    }
}

}  // namespace dwvr

extern "C" __declspec(dllexport) void InitializeASI() noexcept {
    static std::once_flag once;
    try {
        std::call_once(once, dwvr::Initialize);
    } catch (...) {
        dwvr::Log("Unexpected error initializing DWOriginsVR.");
    }
}
