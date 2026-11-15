#include "dxgi_hooks.hpp"

#include "log.hpp"
#include "mod.hpp"

#include <windows.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <intrin.h>
#include <MinHook.h>
#include <wrl/client.h>

#ifdef DWORIGINSVR_EXPERIMENTAL_STEREO
#include <safetyhook.hpp>
#include <cwchar>
#include <iterator>
#endif

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>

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
using AdvanceKatanaFrame = void(*)(const void* renderer, std::uint8_t advanceIndex);

// Vtable slots include inherited IUnknown and DXGI methods.
constexpr std::size_t kCreateSwapChainSlot = 10;
constexpr std::size_t kCreateSwapChainForHwndSlot = 15;
constexpr std::size_t kPresentSlot = 8;
constexpr std::size_t kResizeBuffersSlot = 13;
constexpr std::size_t kPresent1Slot = 22;
constexpr std::size_t kResizeBuffers1Slot = 39;

constexpr GUID kPresentQueueKey{0x3e6c1687, 0x7bc2, 0x4a18, {0x97, 0xf9, 0xf8, 0xa7, 0x62, 0xee, 0x32, 0x76}};
constexpr GUID kDesktopChainKey{0x3e330037, 0x92ac, 0x4d68, {0x91, 0xfe, 0xe9, 0xfa, 0x07, 0x77, 0x26, 0xf8}};

// Steam build 21711288. The frame-ending caller passes its renderer in RCX
// and an index-advance flag in DL, then discards the callee's return registers.
constexpr std::size_t kKatanaAdvanceRva = 0x21fd9e0;
constexpr std::size_t kKatanaAdvanceCallSetupRva = 0x21fd253;
constexpr std::size_t kKatanaPresentDispatchRva = 0x21fd21d;
constexpr std::size_t kKatanaRendererQueueOffset = 0x4448;
constexpr std::size_t kKatanaRendererChainOffset = 0x4450;
constexpr std::uint8_t kKatanaAdvanceEntry[]{
    0x40, 0x55, 0x56, 0x57, 0x48, 0x83, 0xec, 0x40,
    0x48, 0x8b, 0x05, 0x69, 0x00, 0x97, 0x01, 0x48,
    0x33, 0xc4, 0x48, 0x89, 0x44, 0x24, 0x38,
};
constexpr std::uint8_t kKatanaAdvanceCallSetup[]{
    0x74, 0x09, 0x4d, 0x85, 0xff, 0x75, 0x04, 0x32, 0xd2, 0xeb, 0x02,
    0xb2, 0x01, 0x48, 0x8b, 0xcb, 0xe8, 0x78, 0x07, 0x00, 0x00,
};
constexpr std::uint8_t kKatanaReadFlag[]{0x48, 0x8b, 0xd9, 0x84, 0xd2, 0x74, 0x12, 0xff, 0xc0};
constexpr std::uint8_t kKatanaAdvanceReturn[]{0x48, 0x83, 0xc4, 0x40, 0x5f, 0x5e, 0x5d, 0xc3};
// The queue is supplied during swapchain creation, then used by the frame
// advance routine as an ID3D12CommandQueue (GetTimestampFrequency, slot 16).
constexpr std::uint8_t kKatanaQueueForCreation[]{0x48, 0x8b, 0x97, 0x48, 0x44, 0x00, 0x00};
constexpr std::uint8_t kKatanaQueueUse[]{
    0x48, 0x8b, 0x8b, 0x48, 0x44, 0x00, 0x00, 0x48, 0x8d, 0x93, 0x10, 0x48, 0x00, 0x00,
    0x48, 0x8b, 0x01, 0xff, 0x90, 0x80, 0x00, 0x00, 0x00,
};
// QueryInterface stores IDXGISwapChain4 at +0x4450, which the native Present
// branch reads immediately before invoking IDXGISwapChain::Present (slot 8).
constexpr std::uint8_t kKatanaChainStorage[]{
    0x4c, 0x8d, 0x87, 0x50, 0x44, 0x00, 0x00, 0x48, 0x8d, 0x15,
    0x7b, 0x31, 0x30, 0x01, 0x48, 0x8b, 0x01, 0xff, 0x10,
};
constexpr std::uint8_t kKatanaChainInterface[]{
    0x5a, 0x5d, 0x58, 0x3d, 0x4a, 0xbd, 0x9e, 0x48, 0xb1, 0xf4, 0x3d, 0xbc, 0xb6, 0x45, 0x2f, 0xfb,
};
constexpr std::uint8_t kKatanaPresentCall[]{
    0x4d, 0x85, 0xff, 0x74, 0x06, 0x49, 0x8b, 0x4e, 0x08, 0xeb, 0x07,
    0x48, 0x8b, 0x8b, 0x50, 0x44, 0x00, 0x00, 0x48, 0x8b, 0x01, 0x44, 0x8b, 0xc6, 0xff, 0x50, 0x40,
};

SRWLOCK g_installLock = SRWLOCK_INIT;
std::atomic<HWND> g_bootstrapWindow{};
std::atomic<HMODULE> g_systemDxgi{};
std::atomic<void*> g_nativePresentAddress{};
std::atomic<const std::byte*> g_katanaPresentReturn{};
std::atomic_flag g_reportedUntagged{};
std::atomic_flag g_reportedKatanaDeviceMismatch{};
std::atomic_flag g_reportedKatanaWrapper{};
std::atomic<ULONGLONG> g_nextKatanaCheck{};
const std::byte* g_katanaAdvanceReturn = nullptr;
thread_local bool g_inPresent = false;
thread_local bool g_inResize = false;
thread_local bool g_nativeGamePresent = false;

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
    void AllowNested() noexcept { if (outermost_) active_ = false; }

private:
    bool& active_;
    const bool outermost_;
};

template <typename Function>
class Hook {
public:
    bool Install(void* target, Function detour) noexcept {
        const InstallLock lock;
        return InstallLocked(target, detour);
    }

    bool MatchesLocked(void* target) const noexcept { return target != nullptr && target == target_; }

    bool InstallLocked(void* target, Function detour) noexcept {
        if (target == nullptr) {
            return false;
        }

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
Hook<AdvanceKatanaFrame> g_advanceKatanaFrame;

struct SwapChainHooks {
    Hook<Present> present;
    Hook<Present1> present1;
    Hook<ResizeBuffers> resizeBuffers;
    Hook<ResizeBuffers1> resizeBuffers1;
};

SwapChainHooks g_nativeHooks;
SwapChainHooks g_factoryHooks;

template <bool Native>
SwapChainHooks& ChainHooks() noexcept {
    if constexpr (Native) {
        return g_nativeHooks;
    } else {
        return g_factoryHooks;
    }
}

void* MethodAddress(void* object, std::size_t slot) noexcept {
    return (*static_cast<void***>(object))[slot];
}

bool IsGameWindow(HWND window) noexcept {
    if (window == nullptr || window == g_bootstrapWindow.load(std::memory_order_relaxed) ||
        GetAncestor(window, GA_ROOT) != window) {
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

bool IsDesktopChain(IDXGISwapChain3* chain) noexcept {
    UINT verified = 0;
    UINT size = sizeof(verified);
    if (SUCCEEDED(chain->GetPrivateData(kDesktopChainKey, &size, &verified)) && verified != 0) {
        return true;
    }

    HWND window = nullptr;
    ComPtr<ID3D12Device> device;
    if (FAILED(chain->GetHwnd(&window)) || !IsGameWindow(window) ||
        FAILED(chain->GetDevice(IID_PPV_ARGS(device.GetAddressOf())))) {
        return false;
    }
    const UINT desktopChain = 1;
    chain->SetPrivateData(kDesktopChainKey, sizeof(desktopChain), &desktopChain);
    return true;
}

bool IsSystemDxgiMethod(const void* method) noexcept {
    HMODULE owner = nullptr;
    return GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                              static_cast<LPCWSTR>(method), &owner) &&
           owner == g_systemDxgi.load(std::memory_order_relaxed);
}

bool IsNativeDxgiReceiver(IDXGISwapChain* chain) noexcept {
    const auto* method = MethodAddress(chain, kPresentSlot);
    return method != nullptr &&
           (method == g_nativePresentAddress.load(std::memory_order_relaxed) || IsSystemDxgiMethod(method));
}

bool NotifyPresent(IDXGISwapChain* chain, bool fromGamePresentCall) noexcept {
    auto queue = GetTrackedQueue(chain);
    ComPtr<IDXGISwapChain3> chain3;
    if (FAILED(chain->QueryInterface(IID_PPV_ARGS(chain3.GetAddressOf()))) ||
        (!queue && !IsDesktopChain(chain3.Get()))) {
        return false;
    }
    if (!queue && !g_reportedUntagged.test_and_set(std::memory_order_relaxed)) {
        Log("Observed an existing game D3D12 swapchain without a verified present queue.");
    }
    g_nativeGamePresent = fromGamePresentCall && queue && IsNativeDxgiReceiver(chain);
    OnGamePresent(chain3.Get(), queue.Get());
    g_nativeGamePresent = false;
    return true;
}

bool NotifyResize(IDXGISwapChain* chain) noexcept {
    ComPtr<IDXGISwapChain3> chain3;
    if (FAILED(chain->QueryInterface(IID_PPV_ARGS(chain3.GetAddressOf()))) ||
        (!GetTrackedQueue(chain) && !IsDesktopChain(chain3.Get()))) {
        return false;
    }
    OnGameResize(chain3.Get());
    return true;
}

template <bool Native>
HRESULT STDMETHODCALLTYPE OnPresent(IDXGISwapChain* chain, UINT interval, UINT flags) noexcept {
    CallbackScope scope(g_inPresent);
    const bool fromGamePresentCall = _ReturnAddress() == g_katanaPresentReturn.load(std::memory_order_acquire);
    if (scope.IsOutermost() && !(flags & DXGI_PRESENT_TEST) && !NotifyPresent(chain, fromGamePresentCall)) {
        scope.AllowNested();
    }
    return ChainHooks<Native>().present.Original()(chain, interval, flags);
}

template <bool Native>
HRESULT STDMETHODCALLTYPE OnPresent1(
    IDXGISwapChain1* chain, UINT interval, UINT flags, const DXGI_PRESENT_PARAMETERS* parameters) noexcept {
    CallbackScope scope(g_inPresent);
    if (scope.IsOutermost() && !(flags & DXGI_PRESENT_TEST) && !NotifyPresent(chain, false)) {
        scope.AllowNested();
    }
    return ChainHooks<Native>().present1.Original()(chain, interval, flags, parameters);
}

template <bool Native>
HRESULT STDMETHODCALLTYPE OnResizeBuffers(
    IDXGISwapChain* chain, UINT count, UINT width, UINT height, DXGI_FORMAT format, UINT flags) noexcept {
    CallbackScope scope(g_inResize);
    if (scope.IsOutermost() && !NotifyResize(chain)) {
        scope.AllowNested();
    }
    return ChainHooks<Native>().resizeBuffers.Original()(chain, count, width, height, format, flags);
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

template <bool Native>
HRESULT STDMETHODCALLTYPE OnResizeBuffers1(
    IDXGISwapChain3* chain, UINT count, UINT width, UINT height, DXGI_FORMAT format, UINT flags,
    const UINT* nodeMasks, IUnknown* const* queues) noexcept {
    CallbackScope scope(g_inResize);
    const bool tracked = scope.IsOutermost() && NotifyResize(chain);
    const bool native = tracked && IsNativeDxgiReceiver(chain);
    if (!native) {
        scope.AllowNested();
    }
    const HRESULT hr = ChainHooks<Native>().resizeBuffers1.Original()(
        chain, count, width, height, format, flags, nodeMasks, queues);
    if (native && SUCCEEDED(hr)) {
        UpdatePresentQueues(chain, count, queues);
    }
    return hr;
}

template <typename Function>
bool InstallChainMethod(Hook<Function>& own, Hook<Function>& other, void* target,
                        Function detour) noexcept {
    const InstallLock lock;
    return other.MatchesLocked(target) || own.InstallLocked(target, detour);
}

template <bool Native>
bool InstallChainHooks(IDXGISwapChain3* chain) noexcept {
    auto& own = ChainHooks<Native>();
    auto& other = ChainHooks<!Native>();
    const bool present = InstallChainMethod(own.present, other.present, MethodAddress(chain, kPresentSlot),
                                            static_cast<Present>(&OnPresent<Native>));
    const bool present1 = InstallChainMethod(own.present1, other.present1, MethodAddress(chain, kPresent1Slot),
                                             static_cast<Present1>(&OnPresent1<Native>));
    const bool resize = InstallChainMethod(own.resizeBuffers, other.resizeBuffers,
                                           MethodAddress(chain, kResizeBuffersSlot),
                                           static_cast<ResizeBuffers>(&OnResizeBuffers<Native>));
    const bool resize1 = InstallChainMethod(own.resizeBuffers1, other.resizeBuffers1,
                                            MethodAddress(chain, kResizeBuffers1Slot),
                                            static_cast<ResizeBuffers1>(&OnResizeBuffers1<Native>));
    if constexpr (Native) {
        return present || present1;
    }
    return present && present1 && resize && resize1;
}

bool TrackSwapChain(IUnknown* device, IDXGISwapChain* chain, HWND window) noexcept {
    if (!IsGameWindow(window) || device == nullptr || chain == nullptr) {
        return false;
    }

    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<IDXGISwapChain3> chain3;
    if (FAILED(device->QueryInterface(IID_PPV_ARGS(queue.GetAddressOf()))) ||
        queue->GetDesc().Type != D3D12_COMMAND_LIST_TYPE_DIRECT ||
        FAILED(chain->QueryInterface(IID_PPV_ARGS(chain3.GetAddressOf()))) ||
        !IsNativeDxgiReceiver(chain3.Get())) {
        return false;
    }

    HWND actualWindow = nullptr;
    if (FAILED(chain3->GetHwnd(&actualWindow)) || actualWindow != window) {
        return false;
    }
    if (GetTrackedQueue(chain3.Get()).Get() == queue.Get()) {
        return true;
    }

    if (!InstallChainHooks<false>(chain3.Get())) {
        Log("Could not attach DXGI present and resize hooks to this swapchain.");
        return false;
    }

    // DXGI holds the queue for exactly the lifetime of this chain. Other chains
    // can share this implementation without being treated as game render targets.
    if (FAILED(chain3->SetPrivateDataInterface(kPresentQueueKey, queue.Get()))) {
        Log("Could not associate the game swapchain with its D3D12 command queue.");
        return false;
    }
    Log("Captured a game D3D12 swapchain and its direct command queue.");
    return true;
}

bool UsesSameDevice(IDXGISwapChain3* chain, ID3D12CommandQueue* queue) noexcept {
    ComPtr<ID3D12Device> swapchainDevice;
    ComPtr<ID3D12Device> queueDevice;
    ComPtr<IUnknown> swapchainIdentity;
    ComPtr<IUnknown> queueIdentity;
    return SUCCEEDED(chain->GetDevice(IID_PPV_ARGS(swapchainDevice.GetAddressOf()))) &&
           SUCCEEDED(queue->GetDevice(IID_PPV_ARGS(queueDevice.GetAddressOf()))) &&
           SUCCEEDED(swapchainDevice.As(&swapchainIdentity)) &&
           SUCCEEDED(queueDevice.As(&queueIdentity)) &&
           swapchainIdentity.Get() == queueIdentity.Get();
}

void ObserveKatanaQueue(const void* renderer) noexcept {
    const ULONGLONG now = GetTickCount64();
    auto next = g_nextKatanaCheck.load(std::memory_order_relaxed);
    if (now < next || !g_nextKatanaCheck.compare_exchange_strong(next, now + 1000, std::memory_order_relaxed)) {
        return;
    }

    const auto* fields = static_cast<const std::byte*>(renderer);
    IUnknown* queueObject = nullptr;
    IUnknown* chainObject = nullptr;
    std::memcpy(&queueObject, fields + kKatanaRendererQueueOffset, sizeof(queueObject));
    std::memcpy(&chainObject, fields + kKatanaRendererChainOffset, sizeof(chainObject));
    if (queueObject == nullptr || chainObject == nullptr) {
        return;
    }

    ComPtr<IDXGISwapChain3> chain;
    ComPtr<ID3D12CommandQueue> queue;
    if (FAILED(chainObject->QueryInterface(IID_PPV_ARGS(chain.GetAddressOf()))) ||
        FAILED(queueObject->QueryInterface(IID_PPV_ARGS(queue.GetAddressOf()))) ||
        queue->GetDesc().Type != D3D12_COMMAND_LIST_TYPE_DIRECT) {
        return;
    }
    if (!IsNativeDxgiReceiver(chain.Get())) {
        if (!g_reportedKatanaWrapper.test_and_set(std::memory_order_relaxed)) {
            Log("Katana is using a wrapped swapchain. Its renderer queue will not be used for native presentation.");
        }
        return;
    }
    if (GetTrackedQueue(chain.Get()).Get() == queue.Get()) {
        return;
    }
    if (!UsesSameDevice(chain.Get(), queue.Get())) {
        if (!g_reportedKatanaDeviceMismatch.test_and_set(std::memory_order_relaxed)) {
            Log("Katana queue handoff could not verify a shared D3D12 device.");
        }
        return;
    }

    HWND window = nullptr;
    if (SUCCEEDED(chain->GetHwnd(&window)) && TrackSwapChain(queue.Get(), chain.Get(), window)) {
        Log("Verified the existing Katana swapchain and its direct queue from the frame-ending renderer.");
    }
}

void OnKatanaFrameAdvance(const void* renderer, std::uint8_t advanceIndex) noexcept {
    if (renderer != nullptr && _ReturnAddress() == g_katanaAdvanceReturn) {
        ObserveKatanaQueue(renderer);
    }
    g_advanceKatanaFrame.Original()(renderer, advanceIndex);
}

template <std::size_t Size>
bool MatchesImage(const std::byte* image, std::size_t rva,
                  const std::uint8_t (&expected)[Size]) noexcept {
    return std::memcmp(image + rva, expected, Size) == 0;
}

#ifdef DWORIGINSVR_EXPERIMENTAL_STEREO
using ReleaseFidelityFx = ULONG(STDMETHODCALLTYPE*)(IUnknown*);

constexpr std::size_t kFidelityFxStoreRva = 0x1897f1c;
constexpr std::size_t kReleaseSlot = 2;
constexpr std::size_t kFidelityFxDescriptorQueueStackOffset = 0x31;
constexpr std::uint8_t kFidelityFxDescriptorType[]{0xc7, 0x45, 0x97, 0x06, 0x00, 0x03, 0x00};
constexpr std::uint8_t kFidelityFxDescriptorQueue[]{
    0x48, 0x8b, 0x83, 0x48, 0x44, 0x00, 0x00, 0x48, 0x89, 0x45, 0xcf,
};
constexpr std::uint8_t kFidelityFxDescriptorOutput[]{
    0x48, 0x8d, 0x45, 0x87, 0x48, 0x89, 0x75, 0x87, 0x48, 0x89, 0x45, 0xa7,
};
constexpr std::uint8_t kFidelityFxCreateContext[]{0xff, 0x15, 0x81, 0x35, 0x32, 0x02};
constexpr std::uint8_t kFidelityFxProxyStorage[]{
    0x48, 0x8b, 0x45, 0x87, 0x48, 0x89, 0x83, 0x50, 0x44, 0x00, 0x00,
};

struct FidelityFxSource {
    IUnknown* proxy = nullptr;
    void* present = nullptr;
    ComPtr<ID3D12CommandQueue> queue;
    std::uint64_t generation = 0;
};

SRWLOCK g_fidelityFxLock = SRWLOCK_INIT;
FidelityFxSource* g_fidelityFxSource = nullptr;
Hook<ReleaseFidelityFx> g_fidelityFxRelease;
Hook<Present> g_fidelityFxPresent;
Hook<ResizeBuffers> g_fidelityFxResizeBuffers;
Hook<ResizeBuffers1> g_fidelityFxResizeBuffers1;
std::atomic_flag g_reportedFidelityFxSource{};
std::atomic_flag g_reportedFidelityFxBufferMismatch{};

HMODULE MethodModule(const void* method) noexcept {
    HMODULE module = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       static_cast<LPCWSTR>(method), &module);
    return module;
}

bool IsGameFidelityFxModule(HMODULE module) noexcept {
    if (module == nullptr) {
        return false;
    }

    wchar_t gamePath[1024]{};
    wchar_t modulePath[1024]{};
    const DWORD gameLength = GetModuleFileNameW(nullptr, gamePath, static_cast<DWORD>(std::size(gamePath)));
    const DWORD moduleLength = GetModuleFileNameW(module, modulePath, static_cast<DWORD>(std::size(modulePath)));
    if (gameLength == 0 || gameLength >= std::size(gamePath) ||
        moduleLength == 0 || moduleLength >= std::size(modulePath)) {
        return false;
    }
    auto* basename = std::wcsrchr(gamePath, L'\\');
    constexpr wchar_t name[] = L"amd_fidelityfx_dx12.dll";
    if (basename == nullptr || static_cast<std::size_t>(gamePath + std::size(gamePath) - (basename + 1)) <
                                   std::size(name)) {
        return false;
    }
    std::wmemcpy(basename + 1, name, std::size(name));
    return _wcsicmp(gamePath, modulePath) == 0;
}

std::uint64_t FidelityFxGeneration(IUnknown* proxy) noexcept {
    AcquireSRWLockShared(&g_fidelityFxLock);
    const auto generation = g_fidelityFxSource->proxy == proxy ? g_fidelityFxSource->generation : 0;
    ReleaseSRWLockShared(&g_fidelityFxLock);
    return generation;
}

ComPtr<ID3D12CommandQueue> FidelityFxQueue(IUnknown* proxy, void* present) noexcept {
    ComPtr<ID3D12CommandQueue> queue;
    AcquireSRWLockShared(&g_fidelityFxLock);
    if (g_fidelityFxSource->proxy == proxy && g_fidelityFxSource->present == present) {
        queue = g_fidelityFxSource->queue;
    }
    ReleaseSRWLockShared(&g_fidelityFxLock);
    return queue;
}

ULONG STDMETHODCALLTYPE OnFidelityFxRelease(IUnknown* proxy) noexcept {
    const auto generation = FidelityFxGeneration(proxy);
    const ULONG refs = g_fidelityFxRelease.Original()(proxy);
    if (refs == 0 && generation != 0) {
        ComPtr<ID3D12CommandQueue> oldQueue;
        AcquireSRWLockExclusive(&g_fidelityFxLock);
        if (g_fidelityFxSource->generation == generation && g_fidelityFxSource->proxy == proxy) {
            g_fidelityFxSource->proxy = nullptr;
            oldQueue.Swap(g_fidelityFxSource->queue);
        }
        ReleaseSRWLockExclusive(&g_fidelityFxLock);
    }
    return refs;
}

bool HasFidelityFxGameBuffer(IDXGISwapChain3* proxy, ID3D12CommandQueue* queue) noexcept {
    ComPtr<ID3D12Resource> frame;
    ComPtr<IUnknown> frameDevice;
    ComPtr<IUnknown> queueDevice;
    return SUCCEEDED(proxy->GetBuffer(proxy->GetCurrentBackBufferIndex(), IID_PPV_ARGS(frame.GetAddressOf()))) &&
           SUCCEEDED(frame->GetDevice(IID_PPV_ARGS(frameDevice.GetAddressOf()))) &&
           SUCCEEDED(queue->GetDevice(IID_PPV_ARGS(queueDevice.GetAddressOf()))) &&
           frameDevice.Get() == queueDevice.Get();
}

HRESULT STDMETHODCALLTYPE OnFidelityFxPresent(IDXGISwapChain* proxy, UINT interval, UINT flags) noexcept {
    CallbackScope scope(g_inPresent);
    const bool gameCall = _ReturnAddress() == g_katanaPresentReturn.load(std::memory_order_acquire);
    bool notified = false;
    if (scope.IsOutermost() && gameCall && !(flags & DXGI_PRESENT_TEST)) {
        auto queue = FidelityFxQueue(proxy, MethodAddress(proxy, kPresentSlot));
        ComPtr<IDXGISwapChain3> chain;
        if (queue && SUCCEEDED(proxy->QueryInterface(IID_PPV_ARGS(chain.GetAddressOf()))) &&
            HasFidelityFxGameBuffer(chain.Get(), queue.Get())) {
            if (!g_reportedFidelityFxSource.test_and_set(std::memory_order_relaxed)) {
                Log("Verified the FidelityFX game-facing back buffer and its declared Katana graphics queue.");
            }
            g_nativeGamePresent = true;
            OnGamePresent(chain.Get(), queue.Get());
            g_nativeGamePresent = false;
            notified = true;
        } else if (queue && !g_reportedFidelityFxBufferMismatch.test_and_set(std::memory_order_relaxed)) {
            Log("The FidelityFX game-facing buffer could not be verified on Katana's graphics device.");
        }
    }
    if (!notified && !(flags & DXGI_PRESENT_TEST)) {
        scope.AllowNested();
    }
    return g_fidelityFxPresent.Original()(proxy, interval, flags);
}

bool NotifyFidelityFxResize(IDXGISwapChain* proxy) noexcept {
    ComPtr<IDXGISwapChain3> chain;
    if (FidelityFxGeneration(proxy) == 0 ||
        FAILED(proxy->QueryInterface(IID_PPV_ARGS(chain.GetAddressOf())))) {
        return false;
    }
    OnGameResize(chain.Get());
    return true;
}

HRESULT STDMETHODCALLTYPE OnFidelityFxResizeBuffers(
    IDXGISwapChain* chain, UINT count, UINT width, UINT height, DXGI_FORMAT format, UINT flags) noexcept {
    CallbackScope scope(g_inResize);
    if (scope.IsOutermost() && !NotifyFidelityFxResize(chain)) {
        scope.AllowNested();
    }
    return g_fidelityFxResizeBuffers.Original()(chain, count, width, height, format, flags);
}

HRESULT STDMETHODCALLTYPE OnFidelityFxResizeBuffers1(
    IDXGISwapChain3* chain, UINT count, UINT width, UINT height, DXGI_FORMAT format, UINT flags,
    const UINT* nodeMasks, IUnknown* const* queues) noexcept {
    CallbackScope scope(g_inResize);
    if (scope.IsOutermost() && !NotifyFidelityFxResize(chain)) {
        scope.AllowNested();
    }
    const HRESULT result = g_fidelityFxResizeBuffers1.Original()(
        chain, count, width, height, format, flags, nodeMasks, queues);
    if (SUCCEEDED(result) && queues != nullptr) {
        // Rebinding per-buffer queues is outside the verified FidelityFX
        // creation contract. Wait for a new observed proxy registration.
        ComPtr<ID3D12CommandQueue> oldQueue;
        AcquireSRWLockExclusive(&g_fidelityFxLock);
        if (g_fidelityFxSource->proxy == chain) {
            g_fidelityFxSource->proxy = nullptr;
            oldQueue.Swap(g_fidelityFxSource->queue);
        }
        ReleaseSRWLockExclusive(&g_fidelityFxLock);
    }
    return result;
}

void ObserveFidelityFxStore(SafetyHookContext& context) noexcept {
    if (context.rax == 0 || context.rbx == 0 || context.rbp < kFidelityFxDescriptorQueueStackOffset) {
        return;
    }

    IUnknown* queueObject = nullptr;
    IUnknown* declaredQueue = nullptr;
    std::memcpy(&queueObject, reinterpret_cast<const void*>(context.rbx + kKatanaRendererQueueOffset),
                sizeof(queueObject));
    std::memcpy(&declaredQueue, reinterpret_cast<const void*>(context.rbp - kFidelityFxDescriptorQueueStackOffset),
                sizeof(declaredQueue));
    if (queueObject == nullptr || queueObject != declaredQueue) {
        return;
    }

    auto* object = reinterpret_cast<IUnknown*>(context.rax);
    const auto owner = MethodModule(MethodAddress(object, kPresentSlot));
    if (!IsGameFidelityFxModule(owner)) {
        return;
    }

    ComPtr<IDXGISwapChain3> chain;
    ComPtr<IUnknown> identity;
    ComPtr<ID3D12CommandQueue> queue;
    HWND window = nullptr;
    if (FAILED(object->QueryInterface(IID_PPV_ARGS(chain.GetAddressOf()))) ||
        FAILED(chain.As(&identity)) || identity.Get() != static_cast<IUnknown*>(chain.Get()) ||
        FAILED(queueObject->QueryInterface(IID_PPV_ARGS(queue.GetAddressOf()))) ||
        queue->GetDesc().Type != D3D12_COMMAND_LIST_TYPE_DIRECT ||
        FAILED(chain->GetHwnd(&window)) || !IsGameWindow(window)) {
        return;
    }

    auto* release = MethodAddress(chain.Get(), kReleaseSlot);
    auto* present = MethodAddress(chain.Get(), kPresentSlot);
    auto* resize = MethodAddress(chain.Get(), kResizeBuffersSlot);
    auto* resize1 = MethodAddress(chain.Get(), kResizeBuffers1Slot);
    HMODULE pinned = nullptr;
    if (MethodModule(release) != owner || MethodModule(present) != owner ||
        MethodModule(resize) != owner || MethodModule(resize1) != owner ||
        !GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
                            static_cast<LPCWSTR>(present), &pinned) || pinned != owner ||
        !g_fidelityFxRelease.Install(release, &OnFidelityFxRelease) ||
        !g_fidelityFxPresent.Install(present, &OnFidelityFxPresent) ||
        !g_fidelityFxResizeBuffers.Install(resize, &OnFidelityFxResizeBuffers) ||
        !g_fidelityFxResizeBuffers1.Install(resize1, &OnFidelityFxResizeBuffers1)) {
        Log("Could not attach verified FidelityFX game-facing swapchain hooks.");
        return;
    }

    AcquireSRWLockExclusive(&g_fidelityFxLock);
    g_fidelityFxSource->proxy = identity.Get();
    g_fidelityFxSource->present = present;
    ++g_fidelityFxSource->generation;
    queue.Swap(g_fidelityFxSource->queue);
    ReleaseSRWLockExclusive(&g_fidelityFxLock);
    Log("Captured the FidelityFX replacement proxy at Katana's verified creation site.");
}

void InstallFidelityFxHandoff(std::byte* image) noexcept {
    if (!MatchesImage(image, 0x1897e10, kFidelityFxDescriptorType) ||
        !MatchesImage(image, 0x1897e8e, kFidelityFxDescriptorQueue) ||
        !MatchesImage(image, 0x1897e9f, kFidelityFxDescriptorOutput) ||
        !MatchesImage(image, 0x1897ed9, kFidelityFxCreateContext) ||
        !MatchesImage(image, 0x1897f18, kFidelityFxProxyStorage)) {
        Log("FidelityFX handoff skipped because the Katana swapchain creation instructions differ.");
        return;
    }

    try {
        // The ASI is pinned. Keep the proxy metadata and hook alive until the
        // process exits so COM releases and edits to code stay out of teardown.
        g_fidelityFxSource = new FidelityFxSource;
        auto* hook = new SafetyHookMid(safetyhook::create_mid(image + kFidelityFxStoreRva, &ObserveFidelityFxStore));
        if (!*hook) {
            delete hook;
            Log("Could not hook the Katana FidelityFX replacement store.");
            return;
        }
        Log("Installed the Katana FidelityFX replacement-store hook.");
    } catch (...) {
        Log("Could not allocate the Katana FidelityFX replacement-store hook.");
    }
}
#endif

HRESULT STDMETHODCALLTYPE OnCreateSwapChain(
    IDXGIFactory* factory, IUnknown* device, DXGI_SWAP_CHAIN_DESC* desc, IDXGISwapChain** chain) noexcept {
    const HRESULT hr = g_createSwapChain.Original()(factory, device, desc, chain);
    if (SUCCEEDED(hr) && desc != nullptr && chain != nullptr) {
        TrackSwapChain(device, *chain, desc->OutputWindow);
    }
    return hr;
}

HRESULT STDMETHODCALLTYPE OnCreateSwapChainForHwnd(
    IDXGIFactory2* factory, IUnknown* device, HWND window, const DXGI_SWAP_CHAIN_DESC1* desc,
    const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* fullscreen, IDXGIOutput* output, IDXGISwapChain1** chain) noexcept {
    const HRESULT hr = g_createSwapChainForHwnd.Original()(factory, device, window, desc, fullscreen, output, chain);
    if (SUCCEEDED(hr) && chain != nullptr) {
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
    const HRESULT hr = g_createFactory.Original()(iid, factory);
    if (SUCCEEDED(hr) && factory != nullptr) {
        HookFactory(static_cast<IUnknown*>(*factory));
    }
    return hr;
}

HRESULT WINAPI OnCreateFactory1(REFIID iid, void** factory) noexcept {
    const HRESULT hr = g_createFactory1.Original()(iid, factory);
    if (SUCCEEDED(hr) && factory != nullptr) {
        HookFactory(static_cast<IUnknown*>(*factory));
    }
    return hr;
}

HRESULT WINAPI OnCreateFactory2(UINT flags, REFIID iid, void** factory) noexcept {
    const HRESULT hr = g_createFactory2.Original()(flags, iid, factory);
    if (SUCCEEDED(hr) && factory != nullptr) {
        HookFactory(static_cast<IUnknown*>(*factory));
    }
    return hr;
}

bool BootstrapNativeChain(CreateFactory createFactory, HWND window) noexcept {
    ComPtr<IDXGIFactory2> factory;
    ComPtr<ID3D12Device> device;
    if (createFactory == nullptr ||
        FAILED(createFactory(IID_PPV_ARGS(factory.GetAddressOf()))) ||
        FAILED(D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(device.GetAddressOf())))) {
        return false;
    }

    D3D12_COMMAND_QUEUE_DESC queueDesc{};
    queueDesc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    ComPtr<ID3D12CommandQueue> queue;
    if (FAILED(device->CreateCommandQueue(&queueDesc, IID_PPV_ARGS(queue.GetAddressOf())))) {
        return false;
    }

    DXGI_SWAP_CHAIN_DESC1 desc{};
    desc.Width = 16;
    desc.Height = 16;
    desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    desc.BufferCount = 2;
    desc.Scaling = DXGI_SCALING_STRETCH;
    desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    desc.AlphaMode = DXGI_ALPHA_MODE_IGNORE;

    ComPtr<IDXGISwapChain1> chain;
    ComPtr<IDXGISwapChain3> chain3;
    if (FAILED(factory->CreateSwapChainForHwnd(queue.Get(), window, &desc, nullptr, nullptr, chain.GetAddressOf())) ||
        FAILED(chain.As(&chain3))) {
        return false;
    }
    auto* present = MethodAddress(chain3.Get(), kPresentSlot);
    if (IsSystemDxgiMethod(present)) {
        g_nativePresentAddress.store(present, std::memory_order_relaxed);
    }
    return InstallChainHooks<true>(chain3.Get());
}

bool AttachNativePresentation(CreateFactory createFactory) noexcept {
    const HWND window = CreateWindowExW(WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW,
                                         L"STATIC", L"", WS_POPUP, 0, 0, 16, 16,
                                         nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
    if (window == nullptr) {
        return false;
    }
    g_bootstrapWindow.store(window, std::memory_order_relaxed);
    const bool installed = BootstrapNativeChain(createFactory, window);
    DestroyWindow(window);
    g_bootstrapWindow.store(nullptr, std::memory_order_relaxed);
    return installed;
}

} // namespace

bool InstallKatanaQueueHandoff(HMODULE game) noexcept {
    if (game == nullptr || game != GetModuleHandleW(nullptr)) {
        return false;
    }

    auto* image = reinterpret_cast<std::byte*>(game);
    if (!MatchesImage(image, kKatanaAdvanceRva, kKatanaAdvanceEntry) ||
        !MatchesImage(image, kKatanaAdvanceCallSetupRva, kKatanaAdvanceCallSetup) ||
        !MatchesImage(image, 0x21fda02, kKatanaReadFlag) ||
        !MatchesImage(image, 0x21fdbf0, kKatanaAdvanceReturn) ||
        !MatchesImage(image, 0x21ec8d8, kKatanaQueueForCreation) ||
        !MatchesImage(image, 0x21fdb05, kKatanaQueueUse) ||
        !MatchesImage(image, 0x21eca17, kKatanaChainStorage) ||
        !MatchesImage(image, 0x34efba0, kKatanaChainInterface) ||
        !MatchesImage(image, kKatanaPresentDispatchRva, kKatanaPresentCall)) {
        Log("Katana queue handoff skipped because the renderer instruction checks differ from build 21711288.");
        return false;
    }

    g_katanaPresentReturn.store(image + kKatanaPresentDispatchRva + sizeof(kKatanaPresentCall),
                                std::memory_order_release);
#ifdef DWORIGINSVR_EXPERIMENTAL_STEREO
    InstallFidelityFxHandoff(image);
#endif
    g_katanaAdvanceReturn = image + kKatanaAdvanceCallSetupRva + sizeof(kKatanaAdvanceCallSetup);
    if (!g_advanceKatanaFrame.Install(image + kKatanaAdvanceRva, &OnKatanaFrameAdvance)) {
        Log("Could not hook the Katana frame advance routine for the exact D3D12 queue.");
        return false;
    }
    Log("Installed the Katana frame advance hook for existing D3D12 swapchains.");
    return true;
}

bool InstallDxgiHooks() noexcept {
    // Keep the system implementation loaded for the lifetime of the hooks.
    HMODULE dxgi = LoadLibraryExW(L"dxgi.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (dxgi == nullptr) {
        Log("Could not load DXGI for swapchain capture.");
        return false;
    }
    g_systemDxgi.store(dxgi, std::memory_order_relaxed);

    const bool factory0 = g_createFactory.Install(reinterpret_cast<void*>(GetProcAddress(dxgi, "CreateDXGIFactory")),
                                                   &OnCreateFactory);
    const auto createFactory1 = reinterpret_cast<CreateFactory>(GetProcAddress(dxgi, "CreateDXGIFactory1"));
    const bool factory1 = g_createFactory1.Install(reinterpret_cast<void*>(createFactory1), &OnCreateFactory1);
    const bool factory2 = g_createFactory2.Install(reinterpret_cast<void*>(GetProcAddress(dxgi, "CreateDXGIFactory2")),
                                                    &OnCreateFactory2);
    const bool factoryInstalled = factory0 || factory1 || factory2;
    if (factoryInstalled) {
        Log("DXGI factory hooks installed for exact D3D12 present queues.");
    } else {
        Log("Could not hook DXGI factory creation.");
    }

    const bool nativeInstalled = AttachNativePresentation(createFactory1);
    if (nativeInstalled) {
        Log("Native DXGI presentation hooks installed for existing swapchains.");
    } else {
        Log("Could not attach native DXGI presentation hooks to existing swapchains.");
    }
    return factoryInstalled || nativeInstalled;
}

bool IsKatanaGamePresent() noexcept {
    return g_nativeGamePresent;
}

} // namespace dwvr
