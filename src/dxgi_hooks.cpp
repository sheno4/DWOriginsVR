#include "dxgi_hooks.hpp"

#include "log.hpp"
#include "mod.hpp"

#include <windows.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <intrin.h>
#include <MinHook.h>
#include <wrl/client.h>

#include <atomic>
#include <cstddef>

namespace dwvr {
namespace {

using Microsoft::WRL::ComPtr;

using CreateFactory = HRESULT(WINAPI*)(REFIID, void**);
using CreateFactory2 = HRESULT(WINAPI*)(UINT, REFIID, void**);
using CreateSwapChain = HRESULT(STDMETHODCALLTYPE*)(
    IDXGIFactory*, IUnknown*, DXGI_SWAP_CHAIN_DESC*, IDXGISwapChain**);
using CreateSwapChainForHwnd = HRESULT(STDMETHODCALLTYPE*)(
    IDXGIFactory2*, IUnknown*, HWND, const DXGI_SWAP_CHAIN_DESC1*,
    const DXGI_SWAP_CHAIN_FULLSCREEN_DESC*, IDXGIOutput*, IDXGISwapChain1**);
using Present = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT);
using Present1 = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain1*, UINT, UINT, const DXGI_PRESENT_PARAMETERS*);
using ResizeBuffers = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT, UINT, DXGI_FORMAT, UINT);
using ResizeBuffers1 = HRESULT(STDMETHODCALLTYPE*)(
    IDXGISwapChain3*, UINT, UINT, UINT, DXGI_FORMAT, UINT, const UINT*, IUnknown* const*);

// Vtable slots include inherited IUnknown and DXGI methods.
constexpr std::size_t kCreateSwapChainSlot = 10;
constexpr std::size_t kCreateSwapChainForHwndSlot = 15;
constexpr std::size_t kPresentSlot = 8;
constexpr std::size_t kResizeBuffersSlot = 13;
constexpr std::size_t kPresent1Slot = 22;
constexpr std::size_t kResizeBuffers1Slot = 39;

constexpr GUID kPresentQueueKey{0x3e6c1687, 0x7bc2, 0x4a18, {0x97, 0xf9, 0xf8, 0xa7, 0x62, 0xee, 0x32, 0x76}};

SRWLOCK g_installLock = SRWLOCK_INIT;
thread_local bool g_inPresent = false;
thread_local bool g_inResize = false;

class InstallLock {
public:
    InstallLock() noexcept { AcquireSRWLockExclusive(&g_installLock); }
    ~InstallLock() { ReleaseSRWLockExclusive(&g_installLock); }

    InstallLock(const InstallLock&) = delete;
    InstallLock& operator=(const InstallLock&) = delete;
};

class CallbackScope {
public:
    explicit CallbackScope(bool& active) noexcept : active_(active), outermost_(!active) { active_ = true; }
    ~CallbackScope() { if (outermost_) active_ = false; }

    CallbackScope(const CallbackScope&) = delete;
    CallbackScope& operator=(const CallbackScope&) = delete;

    bool IsOutermost() const noexcept { return outermost_; }

private:
    bool& active_;
    const bool outermost_;
};

template <typename Function>
class Hook {
public:
    bool Install(void* target, Function detour) noexcept {
        if (target == nullptr) {
            return false;
        }

        const InstallLock lock;
        if (target_ != nullptr) {
            // An alternate implementation cannot use this entry's trampoline.
            return target == target_;
        }

        void* trampoline = nullptr;
        if (MH_CreateHook(target, reinterpret_cast<void*>(detour), &trampoline) != MH_OK) {
            return false;
        }
        original_.store(reinterpret_cast<Function>(trampoline), std::memory_order_release);
        if (MH_EnableHook(target) != MH_OK) {
            MH_RemoveHook(target);
            original_.store(nullptr, std::memory_order_release);
            return false;
        }

        target_ = target;
        return true;
    }

    Function Original() const noexcept { return original_.load(std::memory_order_acquire); }

private:
    void* target_ = nullptr;
    std::atomic<Function> original_{nullptr};
};

Hook<CreateFactory> g_createFactory;
Hook<CreateFactory> g_createFactory1;
Hook<CreateFactory2> g_createFactory2;
Hook<CreateSwapChain> g_createSwapChain;
Hook<CreateSwapChainForHwnd> g_createSwapChainForHwnd;
Hook<Present> g_present;
Hook<Present1> g_present1;
Hook<ResizeBuffers> g_resizeBuffers;
Hook<ResizeBuffers1> g_resizeBuffers1;

void* MethodAddress(void* object, std::size_t slot) noexcept {
    return (*static_cast<void***>(object))[slot];
}

bool IsGameCaller(void* caller) noexcept {
    HMODULE callerModule = nullptr;
    return GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                              static_cast<LPCWSTR>(caller), &callerModule) &&
           callerModule == GetModuleHandleW(nullptr);
}

bool IsGameWindow(HWND window) noexcept {
    if (window == nullptr || GetAncestor(window, GA_ROOT) != window || GetWindow(window, GW_OWNER) != nullptr) {
        return false;
    }
    DWORD owner = 0;
    GetWindowThreadProcessId(window, &owner);
    return owner == GetCurrentProcessId();
}

ComPtr<ID3D12CommandQueue> GetTrackedQueue(IDXGISwapChain* chain) noexcept {
    ComPtr<IUnknown> data;
    UINT size = sizeof(IUnknown*);
    ComPtr<ID3D12CommandQueue> queue;
    if (SUCCEEDED(chain->GetPrivateData(kPresentQueueKey, &size, data.GetAddressOf())) && data) {
        data.As(&queue);
    }
    return queue;
}

void NotifyPresent(IDXGISwapChain* chain) noexcept {
    auto queue = GetTrackedQueue(chain);
    ComPtr<IDXGISwapChain3> chain3;
    if (queue && SUCCEEDED(chain->QueryInterface(IID_PPV_ARGS(chain3.GetAddressOf())))) {
        OnGamePresent(chain3.Get(), queue.Get());
    }
}

bool NotifyResize(IDXGISwapChain* chain) noexcept {
    ComPtr<IDXGISwapChain3> chain3;
    if (!GetTrackedQueue(chain) || FAILED(chain->QueryInterface(IID_PPV_ARGS(chain3.GetAddressOf())))) {
        return false;
    }
    OnGameResize(chain3.Get());
    return true;
}

HRESULT STDMETHODCALLTYPE OnPresent(IDXGISwapChain* chain, UINT interval, UINT flags) noexcept {
    const CallbackScope scope(g_inPresent);
    if (scope.IsOutermost() && !(flags & DXGI_PRESENT_TEST)) {
        NotifyPresent(chain);
    }
    return g_present.Original()(chain, interval, flags);
}

HRESULT STDMETHODCALLTYPE OnPresent1(
    IDXGISwapChain1* chain, UINT interval, UINT flags, const DXGI_PRESENT_PARAMETERS* parameters) noexcept {
    const CallbackScope scope(g_inPresent);
    if (scope.IsOutermost() && !(flags & DXGI_PRESENT_TEST)) {
        NotifyPresent(chain);
    }
    return g_present1.Original()(chain, interval, flags, parameters);
}

HRESULT STDMETHODCALLTYPE OnResizeBuffers(
    IDXGISwapChain* chain, UINT count, UINT width, UINT height, DXGI_FORMAT format, UINT flags) noexcept {
    const CallbackScope scope(g_inResize);
    if (scope.IsOutermost()) {
        NotifyResize(chain);
    }
    return g_resizeBuffers.Original()(chain, count, width, height, format, flags);
}

void UpdatePresentQueues(IDXGISwapChain3* chain, UINT count, IUnknown* const* queues) noexcept {
    if (queues == nullptr) {
        return;
    }
    ComPtr<ID3D12CommandQueue> queue;
    if (count != 0 && queues[0] != nullptr &&
        SUCCEEDED(queues[0]->QueryInterface(IID_PPV_ARGS(queue.GetAddressOf()))) &&
        queue->GetDesc().Type == D3D12_COMMAND_LIST_TYPE_DIRECT) {
        for (UINT index = 1; index < count; ++index) {
            ComPtr<ID3D12CommandQueue> other;
            if (queues[index] == nullptr ||
                FAILED(queues[index]->QueryInterface(IID_PPV_ARGS(other.GetAddressOf()))) ||
                other.Get() != queue.Get()) {
                queue.Reset();
                break;
            }
        }
    } else {
        queue.Reset();
    }

    if (FAILED(chain->SetPrivateDataInterface(kPresentQueueKey, queue.Get()))) {
        chain->SetPrivateDataInterface(kPresentQueueKey, nullptr);
        Log("Could not update DXGI present queue after resize.");
    } else if (!queue) {
        Log("Swapchain now uses unsupported per-buffer D3D12 present queues.");
    }
}

HRESULT STDMETHODCALLTYPE OnResizeBuffers1(
    IDXGISwapChain3* chain, UINT count, UINT width, UINT height, DXGI_FORMAT format, UINT flags,
    const UINT* nodeMasks, IUnknown* const* queues) noexcept {
    const CallbackScope scope(g_inResize);
    const bool tracked = scope.IsOutermost() && NotifyResize(chain);
    const HRESULT hr = g_resizeBuffers1.Original()(chain, count, width, height, format, flags, nodeMasks, queues);
    if (tracked && SUCCEEDED(hr)) {
        UpdatePresentQueues(chain, count, queues);
    }
    return hr;
}

void TrackSwapChain(IUnknown* device, IDXGISwapChain* chain, HWND window) noexcept {
    if (!IsGameWindow(window) || device == nullptr || chain == nullptr) {
        return;
    }

    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<IDXGISwapChain3> chain3;
    if (FAILED(device->QueryInterface(IID_PPV_ARGS(queue.GetAddressOf()))) ||
        queue->GetDesc().Type != D3D12_COMMAND_LIST_TYPE_DIRECT ||
        FAILED(chain->QueryInterface(IID_PPV_ARGS(chain3.GetAddressOf())))) {
        return;
    }

    HWND actualWindow = nullptr;
    if (FAILED(chain3->GetHwnd(&actualWindow)) || actualWindow != window) {
        return;
    }

    if (!g_present.Install(MethodAddress(chain3.Get(), kPresentSlot), &OnPresent) ||
        !g_resizeBuffers.Install(MethodAddress(chain3.Get(), kResizeBuffersSlot), &OnResizeBuffers) ||
        !g_present1.Install(MethodAddress(chain3.Get(), kPresent1Slot), &OnPresent1) ||
        !g_resizeBuffers1.Install(MethodAddress(chain3.Get(), kResizeBuffers1Slot), &OnResizeBuffers1)) {
        Log("Could not attach DXGI present and resize hooks to this swapchain.");
        return;
    }

    // DXGI holds the queue for exactly the lifetime of this chain. Other chains
    // can share this implementation without being treated as game render targets.
    if (FAILED(chain3->SetPrivateDataInterface(kPresentQueueKey, queue.Get()))) {
        Log("Could not associate the game swapchain with its D3D12 command queue.");
        return;
    }
    Log("Captured a game D3D12 swapchain and its direct command queue.");
}

HRESULT STDMETHODCALLTYPE OnCreateSwapChain(
    IDXGIFactory* factory, IUnknown* device, DXGI_SWAP_CHAIN_DESC* desc, IDXGISwapChain** chain) noexcept {
    const bool game = IsGameCaller(_ReturnAddress());
    const HRESULT hr = g_createSwapChain.Original()(factory, device, desc, chain);
    if (game && SUCCEEDED(hr) && desc != nullptr && chain != nullptr) {
        TrackSwapChain(device, *chain, desc->OutputWindow);
    }
    return hr;
}

HRESULT STDMETHODCALLTYPE OnCreateSwapChainForHwnd(
    IDXGIFactory2* factory, IUnknown* device, HWND window, const DXGI_SWAP_CHAIN_DESC1* desc,
    const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* fullscreen, IDXGIOutput* output, IDXGISwapChain1** chain) noexcept {
    const bool game = IsGameCaller(_ReturnAddress());
    const HRESULT hr = g_createSwapChainForHwnd.Original()(factory, device, window, desc, fullscreen, output, chain);
    if (game && SUCCEEDED(hr) && chain != nullptr) {
        TrackSwapChain(device, *chain, window);
    }
    return hr;
}

void HookFactory(IUnknown* factory) noexcept {
    if (factory == nullptr) {
        return;
    }

    ComPtr<IDXGIFactory> base;
    if (SUCCEEDED(factory->QueryInterface(IID_PPV_ARGS(base.GetAddressOf()))) &&
        !g_createSwapChain.Install(MethodAddress(base.Get(), kCreateSwapChainSlot), &OnCreateSwapChain)) {
        Log("Could not attach IDXGIFactory::CreateSwapChain hook.");
    }

    ComPtr<IDXGIFactory2> windowed;
    if (SUCCEEDED(factory->QueryInterface(IID_PPV_ARGS(windowed.GetAddressOf()))) &&
        !g_createSwapChainForHwnd.Install(MethodAddress(windowed.Get(), kCreateSwapChainForHwndSlot),
                                         &OnCreateSwapChainForHwnd)) {
        Log("Could not attach IDXGIFactory2::CreateSwapChainForHwnd hook.");
    }
}

HRESULT WINAPI OnCreateFactory(REFIID iid, void** factory) noexcept {
    const bool game = IsGameCaller(_ReturnAddress());
    const HRESULT hr = g_createFactory.Original()(iid, factory);
    if (game && SUCCEEDED(hr) && factory != nullptr) {
        HookFactory(static_cast<IUnknown*>(*factory));
    }
    return hr;
}

HRESULT WINAPI OnCreateFactory1(REFIID iid, void** factory) noexcept {
    const bool game = IsGameCaller(_ReturnAddress());
    const HRESULT hr = g_createFactory1.Original()(iid, factory);
    if (game && SUCCEEDED(hr) && factory != nullptr) {
        HookFactory(static_cast<IUnknown*>(*factory));
    }
    return hr;
}

HRESULT WINAPI OnCreateFactory2(UINT flags, REFIID iid, void** factory) noexcept {
    const bool game = IsGameCaller(_ReturnAddress());
    const HRESULT hr = g_createFactory2.Original()(flags, iid, factory);
    if (game && SUCCEEDED(hr) && factory != nullptr) {
        HookFactory(static_cast<IUnknown*>(*factory));
    }
    return hr;
}

} // namespace

bool InstallDxgiHooks() noexcept {
    HMODULE dxgi = GetModuleHandleW(L"dxgi.dll");
    if (dxgi == nullptr) {
        // Keep the implementation loaded for the lifetime of the installed hooks.
        dxgi = LoadLibraryExW(L"dxgi.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    }
    if (dxgi == nullptr) {
        Log("Could not load DXGI for swapchain capture.");
        return false;
    }

    const bool factory0 = g_createFactory.Install(reinterpret_cast<void*>(GetProcAddress(dxgi, "CreateDXGIFactory")),
                                                   &OnCreateFactory);
    const bool factory1 = g_createFactory1.Install(reinterpret_cast<void*>(GetProcAddress(dxgi, "CreateDXGIFactory1")),
                                                    &OnCreateFactory1);
    const bool factory2 = g_createFactory2.Install(reinterpret_cast<void*>(GetProcAddress(dxgi, "CreateDXGIFactory2")),
                                                    &OnCreateFactory2);
    if (!(factory0 || factory1 || factory2)) {
        Log("Could not hook DXGI factory creation.");
        return false;
    }
    Log("DXGI factory hooks installed. Waiting for the game's D3D12 swapchain.");
    return true;
}

} // namespace dwvr
