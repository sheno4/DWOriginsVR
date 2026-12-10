#include "mod.hpp"

#include "camera_probe.hpp"
#include "dxgi_hooks.hpp"
#include "game_build.hpp"
#include "log.hpp"
#include "xr_blit.hpp"
#include "xr_session.hpp"

#ifdef DWORIGINSVR_KATANA_PRESENT_SOURCE
#include "katana_present_source.hpp"
#endif
#ifdef DWORIGINSVR_NATIVE_STEREO_DEVELOPMENT
#include "katana_eye_capture.hpp"
#include "katana_native_views.hpp"
#include "katana_stock_stereo.hpp"
#include "native_stereo_session.hpp"
#endif
#ifdef DWORIGINSVR_EXPERIMENTAL_STEREO
#include "katana_render_trace.hpp"
#include "katana_stereo_hooks.hpp"
#endif

#include <MinHook.h>
#include <wrl/client.h>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <limits>
#include <mutex>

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
    ObserveCameraPresent(desc.Width, desc.Height);
    return true;
}

class GameSession {
public:
#ifdef DWORIGINSVR_NATIVE_STEREO_DEVELOPMENT
    explicit GameSession(HMODULE game, bool stereoReady) noexcept : native_(game, stereoReady) {}
#endif

    void Present(IDXGISwapChain3* swapchain, ID3D12CommandQueue* queue,
                 [[maybe_unused]] std::uint64_t present, ID3D12Resource* renderedBuffer = nullptr) {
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
#ifdef DWORIGINSVR_KATANA_PRESENT_SOURCE
            if (!TrackKatanaSwapchainResize(swapchain)) {
                return;
            }
#endif
            InvalidateSourceLocked();
            if (queue != queue_) {
                loggedTracking_ = false;
#ifdef DWORIGINSVR_KATANA_PRESENT_SOURCE
                anchor_.reset();
#endif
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
            configured_ = xr_.Configure(device.Get(), queue, format_, width_, height_);
            if (!configured_) {
                return;
            }
        }

#ifdef DWORIGINSVR_NATIVE_STEREO_DEVELOPMENT
        native_.Present(backbuffer.Get(), queue_, xr_, anchor_, anchorOrigin_);
#else
#ifdef DWORIGINSVR_EXPERIMENTAL_STEREO
        // Only the eye built and consumed since the previous game Present
        // may label this buffer. Discard a missing or late camera request.
        const bool renderedEye = FinishKatanaStereo(present);
        xr_.EndFrame(renderedEye ? backbuffer.Get() : nullptr, present);
#endif
        const auto frame = xr_.BeginFrame();
        if (frame && !loggedTracking_) {
            loggedTracking_ = true;
            const auto& position = frame->head.position;
            char message[160]{};
            sprintf_s(message, "OpenXR supplied valid stereo poses. Head position (m): %.3f %.3f %.3f.",
                      position.x, position.y, position.z);
            Log(message);
        }
#ifdef DWORIGINSVR_EXPERIMENTAL_STEREO
        if (frame && xr_.PrepareStereoSubmission()) {
            if (!anchor_ || anchorOrigin_ != frame->trackingOrigin) {
                anchor_ = LevelXrAnchorPose(frame->head);
                anchorOrigin_ = frame->trackingOrigin;
            }
            ArmKatanaStereo(*frame, *anchor_, present + 1);
        }
#else
        xr_.EndFrame(nullptr);
#endif
#endif
        configured_ = !xr_.NeedsReconfigure();
#ifdef DWORIGINSVR_KATANA_PRESENT_SOURCE
        if (!configured_) {
            anchor_.reset();
        }
#endif
    }

    void Resize(IDXGISwapChain3* swapchain) {
        std::lock_guard lock(mutex_);
        if (swapchain == swapchain_) {
            InvalidateSourceLocked();
            Log("Released the game's OpenXR source buffers before resizing the swapchain.");
        }
    }

#ifdef DWORIGINSVR_NATIVE_STEREO_DEVELOPMENT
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
        return native_.ClaimViews(frame, xr_, anchor_, anchorOrigin_);
    }

    bool PublishNativeEyes(const KatanaNativeViewPair& pair, const std::array<KatanaEyeOutput, 2>& outputs,
                           const std::array<KatanaEyeOutput, 2>& hud) {
        std::lock_guard lock(mutex_);
        return native_.PublishEyes(pair, outputs, hud, queue_);
    }

    std::optional<KatanaEyeTargets> EyeTargets(const KatanaNativeViewPair& pair) {
        std::lock_guard lock(mutex_);
        return native_.EyeTargets(pair, queue_, width_, height_, format_);
    }
#endif

private:
    void InvalidateSourceLocked() {
#ifdef DWORIGINSVR_EXPERIMENTAL_STEREO
        ClearKatanaStereo();
#endif
#ifdef DWORIGINSVR_NATIVE_STEREO_DEVELOPMENT
        native_.CancelCapture();
        native_.ResetPendingFrame();
#endif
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
    bool loggedTracking_ = false;
#ifdef DWORIGINSVR_KATANA_PRESENT_SOURCE
    std::optional<XrPosef> anchor_;
    std::uint64_t anchorOrigin_ = 0;
#endif
#ifdef DWORIGINSVR_NATIVE_STEREO_DEVELOPMENT
    NativeStereoCoordinator native_;
#endif
};

std::atomic<GameSession*> gameSession{};

void Initialize() {
    HMODULE game = GetSupportedGame();
    if (game == nullptr) {
        return;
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

    [[maybe_unused]] const bool cameraProbe = InstallCameraProbe(game);
    if (cameraProbe) {
        Log("Automatic desktop camera tracing enabled for Steam build 21711288.");
    }
    // The desktop handoff also checks the game's original Present bytes.
    InstallDxgiHooks();
    InstallKatanaQueueHandoff(game);
#ifdef DWORIGINSVR_ENABLE_OPENXR_DIAGNOSTICS
    // The hooks stay loaded until process exit. Avoid calling XR or COM from DLL teardown.
#ifdef DWORIGINSVR_EXPERIMENTAL_STEREO
    InstallKatanaRenderTrace(game);
    if (cameraProbe && InstallKatanaStereo(game) && InstallKatanaPresentSource(game)) {
        gameSession.store(new GameSession, std::memory_order_release);
    }
#elif defined(DWORIGINSVR_NATIVE_STEREO_DEVELOPMENT)
    if (InstallKatanaPresentSource(game)) {
        const bool stereoReady = InstallKatanaNativeViewProducer(game) && InstallKatanaEyeCapture(game) &&
                                 InstallKatanaStockStereoGraph(game);
        if (!stereoReady) {
            Log("Katana native stereo unavailable; the game can still be presented as an OpenXR menu panel.");
        }
        gameSession.store(new GameSession(game, stereoReady), std::memory_order_release);
    }
#else
    gameSession.store(new GameSession, std::memory_order_release);
#endif
#endif
}

}  // namespace

void OnGamePresent(IDXGISwapChain3* swapchain, ID3D12CommandQueue* queue) noexcept {
#ifdef DWORIGINSVR_KATANA_PRESENT_SOURCE
    // Desktop timing can include presents generated by a downstream proxy.
    ObservePresentation(swapchain, queue);
#else
    if (!ObservePresentation(swapchain, queue)) {
        return;
    }
    // An already-created native swapchain can supply timing without exposing
    // the command queue required for OpenXR's graphics binding.
    if (queue == nullptr) {
        return;
    }
    if (auto* session = gameSession.load(std::memory_order_acquire)) {
        try {
            session->Present(swapchain, queue, 0);
        } catch (...) {
            Log("Unexpected error processing the game's present callback.");
        }
    }
#endif
}

#ifdef DWORIGINSVR_KATANA_PRESENT_SOURCE
void OnKatanaGameFrame(IDXGISwapChain3* swapchain, ID3D12CommandQueue* queue,
                       ID3D12Resource* renderedBuffer, std::uint64_t present) noexcept {
    if (auto* session = gameSession.load(std::memory_order_acquire)) {
        try {
            session->Present(swapchain, queue, present, renderedBuffer);
        } catch (...) {
            Log("Unexpected error processing the verified Katana game frame.");
        }
    }
}
#endif

#ifdef DWORIGINSVR_NATIVE_STEREO_DEVELOPMENT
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
                             const std::array<KatanaEyeOutput, 2>& hud) noexcept {
    if (auto* session = gameSession.load(std::memory_order_acquire)) {
        try {
            return session->PublishNativeEyes(pair, outputs, hud);
        } catch (...) {
            Log("Unable to stage the native stereo eye outputs.");
        }
    }
    return false;
}
#endif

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
