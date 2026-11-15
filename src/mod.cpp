#include "mod.hpp"

#include "camera_probe.hpp"
#include "dxgi_hooks.hpp"
#include "game_build.hpp"
#include "log.hpp"
#include "xr_session.hpp"

#include <MinHook.h>
#include <wrl/client.h>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <limits>
#include <mutex>

namespace dwvr {
namespace {

using Microsoft::WRL::ComPtr;
using Clock = std::chrono::steady_clock;

class GameSession {
public:
    void Present(IDXGISwapChain3* swapchain, ID3D12CommandQueue* queue) {
        std::lock_guard lock(mutex_);
        const auto now = Clock::now();

        ComPtr<ID3D12Resource> backbuffer;
        if (FAILED(swapchain->GetBuffer(swapchain->GetCurrentBackBufferIndex(),
                                        IID_PPV_ARGS(&backbuffer)))) {
            return;
        }
        const auto desc = backbuffer->GetDesc();
        if (desc.Width == 0 || desc.Width > std::numeric_limits<uint32_t>::max() ||
            desc.Height == 0 || desc.SampleDesc.Count != 1) {
            return;
        }

        const auto width = static_cast<uint32_t>(desc.Width);
        if (swapchain_ != nullptr && swapchain != swapchain_ &&
            now - lastPresent_ < std::chrono::seconds(2) &&
            desc.Width * desc.Height <= static_cast<uint64_t>(width_) * height_) {
            return;
        }
        lastPresent_ = now;
        if (swapchain != swapchain_ || queue != queue_ || width != width_ ||
            desc.Height != height_ || desc.Format != format_) {
            ResetLocked();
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

        const auto frame = xr_.BeginFrame();
        if (frame && !loggedTracking_) {
            loggedTracking_ = true;
            const auto& position = frame->head.position;
            char message[160]{};
            sprintf_s(message, "OpenXR supplied valid stereo poses. Head position (m): %.3f %.3f %.3f.",
                      position.x, position.y, position.z);
            Log(message);
        }
        xr_.EndFrame(nullptr);
        configured_ = !xr_.NeedsReconfigure();
    }

    void Resize(IDXGISwapChain3* swapchain) {
        std::lock_guard lock(mutex_);
        if (swapchain == swapchain_) {
            ResetLocked();
        }
    }

private:
    void ResetLocked() {
        xr_.Reset();
        swapchain_ = nullptr;
        queue_ = nullptr;
        configured_ = false;
        loggedTracking_ = false;
        nextConfigure_ = {};
    }

    std::mutex mutex_;
    XrSession xr_;
    IDXGISwapChain3* swapchain_ = nullptr;
    ID3D12CommandQueue* queue_ = nullptr;
    Clock::time_point lastPresent_{};
    Clock::time_point nextConfigure_{};
    DXGI_FORMAT format_ = DXGI_FORMAT_UNKNOWN;
    uint32_t width_ = 0;
    uint32_t height_ = 0;
    bool configured_ = false;
    bool loggedTracking_ = false;
};

std::atomic<GameSession*> gameSession{};

DWORD WINAPI CaptureKeys(void*) noexcept {
    struct Binding {
        int key;
        CaptureScene scene;
    };
    constexpr std::array bindings{
        Binding{VK_F6, CaptureScene::Menu},
        Binding{VK_F7, CaptureScene::World},
        Binding{VK_F8, CaptureScene::Battle},
    };
    std::array<bool, bindings.size()> wasDown{};
    for (size_t i = 0; i < bindings.size(); ++i) {
        wasDown[i] = GetAsyncKeyState(bindings[i].key) < 0;
    }

    const DWORD gameProcess = GetCurrentProcessId();
    for (;;) {
        DWORD foregroundProcess = 0;
        if (const HWND foreground = GetForegroundWindow()) {
            GetWindowThreadProcessId(foreground, &foregroundProcess);
        }
        for (size_t i = 0; i < bindings.size(); ++i) {
            const bool down = GetAsyncKeyState(bindings[i].key) < 0;
            if (foregroundProcess == gameProcess && down && !wasDown[i]) {
                StartCameraCapture(bindings[i].scene);
            }
            wasDown[i] = down;
        }
        PollCameraCapture();
        Sleep(25);
    }
}

void EnableCameraCapture() noexcept {
    // The ASI is pinned and this worker runs until the game process exits.
    const HANDLE thread = CreateThread(nullptr, 0, &CaptureKeys, nullptr, 0, nullptr);
    if (thread == nullptr) {
        Log("Unable to start the desktop camera capture key reader.");
        return;
    }
    CloseHandle(thread);
    Log("Camera capture ready. F6 = menu, F7 = world, F8 = battle.");
}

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

    if (InstallCameraProbe(game)) {
        EnableCameraCapture();
    }
#ifdef DWORIGINSVR_ENABLE_OPENXR_DIAGNOSTICS
    // The hooks stay loaded until process exit. Avoid calling XR or COM from DLL teardown.
    gameSession.store(new GameSession, std::memory_order_release);
    if (InstallDxgiHooks()) {
        Log("OpenXR diagnostics enabled for Steam build 21711288.");
    }
#endif
}

}

void OnGamePresent(IDXGISwapChain3* swapchain, ID3D12CommandQueue* queue) noexcept {
    if (auto* session = gameSession.load(std::memory_order_acquire)) {
        try {
            session->Present(swapchain, queue);
        } catch (...) {
            Log("Unexpected error processing the game's present callback.");
        }
    }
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

}

extern "C" __declspec(dllexport) void InitializeASI() noexcept {
    static std::once_flag once;
    try {
        std::call_once(once, dwvr::Initialize);
    } catch (...) {
        dwvr::Log("Unexpected error initializing DWOriginsVR.");
    }
}
