#include "katana_present_source.hpp"

#include "log.hpp"
#include "mod.hpp"

#include <safetyhook.hpp>
#include <wrl/client.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <utility>

namespace dwvr {
namespace {

using Microsoft::WRL::ComPtr;

constexpr std::size_t kPresentFunction = 0x21fcd70;
constexpr std::size_t kTargetRecord = 0x21fd069;
constexpr std::size_t kExecuteQueueLoad = 0x22554da;
constexpr std::size_t kExecuteCall = 0x22554e8;
#ifdef DWORIGINSVR_NATIVE_STEREO_DEVELOPMENT
constexpr std::size_t kPostSignal = 0x225550a;
constexpr std::uint8_t kPostSignalBytes[]{
    0x48, 0x8b, 0x05, 0xef, 0x62, 0x96, 0x01, 0x80, 0x78, 0x12, 0x00,
};
#endif
constexpr std::size_t kGameSubmitCall = 0x21fd147;
constexpr std::size_t kPresentCallSetup = 0x21fd22f;
constexpr std::size_t kPresentCall = 0x21fd235;

constexpr std::size_t kEntryToFrame = 0x138;
constexpr std::size_t kEntryToRbp = 0x38;
constexpr std::size_t kFrameToSubmit = 0x60;
constexpr std::size_t kSavedSubmitReturn = 0x58;
constexpr std::size_t kRendererCommandList = 0x570;
constexpr std::size_t kRendererSubmitContext = 0x578;
constexpr std::size_t kRendererSwapchain = 0x4450;
constexpr std::size_t kRecordResource = 0x10;
constexpr std::size_t kRecordTrackedState = 0x18;

// Public Streamline QueryInterface ID for an AddRef'd native interface.
constexpr GUID kStreamlineNative{0xadec44e2, 0x61f0, 0x45c3, {0xad, 0x9f, 0x1b, 0x37, 0x37, 0x92, 0x84, 0xff}};

constexpr std::uint8_t kEntryBytes[]{
    0x48, 0x8b, 0xc4, 0x55, 0x53, 0x48, 0x8d, 0x68, 0xc8,
    0x48, 0x81, 0xec, 0x28, 0x01, 0x00, 0x00,
    0x48, 0x89, 0x70, 0xe8, 0x48, 0x8b, 0xd9,
};
constexpr std::uint8_t kRecordBytes[]{
    0x48, 0x8b, 0x78, 0x18, 0x8b, 0x0f, 0x85, 0xc9, 0x74, 0x3a,
    0x48, 0x8b, 0x40, 0x10, 0x4c, 0x8d, 0x44, 0x24, 0x40,
};
constexpr std::uint8_t kTransitionListBytes[]{
    0x48, 0x8b, 0x8b, 0x70, 0x05, 0x00, 0x00,
};
constexpr std::uint8_t kGameSubmitBytes[]{0xe8, 0xf4, 0x82, 0x05, 0x00};
constexpr std::uint8_t kExecuteBytes[]{
    0x49, 0x8b, 0x46, 0x08, 0x48, 0x8b, 0x88, 0x48, 0x44, 0x00, 0x00,
    0x48, 0x8b, 0x01, 0xff, 0x50, 0x50, 0x49, 0x8b, 0x46, 0x08,
};
constexpr std::uint8_t kPresentBytes[]{
    0x48, 0x8b, 0x01, 0x44, 0x8b, 0xc6, 0xff, 0x50, 0x40,
    0x4c, 0x8b, 0xb4, 0x24, 0x00, 0x01, 0x00, 0x00,
};

struct PresentScope {
    std::uintptr_t renderer = 0;
    std::uintptr_t entryStack = 0;
    IDXGISwapChain* chain = nullptr;
    ID3D12Resource* source = nullptr;
    ID3D12CommandList* finishingList = nullptr;
    const D3D12_RESOURCE_STATES* sourceState = nullptr;
    ID3D12CommandQueue* queue = nullptr;
    bool conflictingQueue = false;
};

struct SourceHooks {
    SafetyHookMid entry;
    SafetyHookMid record;
    SafetyHookMid execute;
#ifdef DWORIGINSVR_NATIVE_STEREO_DEVELOPMENT
    SafetyHookMid postSignal;
#endif
    SafetyHookMid present;
};

enum class Report : std::uint32_t {
    MissingSource = 1u << 0,
    MissingSubmit = 1u << 1,
    InvalidReceiver = 1u << 2,
    DifferentBuffer = 1u << 3,
    InvalidQueue = 1u << 4,
    Accepted = 1u << 5,
    NativeStreamlineQueue = 1u << 6,
    StreamlineRetentionFailed = 1u << 7,
};

std::atomic<bool> ready{false};
std::atomic<std::uint32_t> reported{0};
std::atomic<std::uint64_t> gamePresents{0};
std::uintptr_t submitReturn = 0;
thread_local PresentScope capture;
std::atomic<bool> streamlineRetained{false};
#ifdef DWORIGINSVR_NATIVE_STEREO_DEVELOPMENT
struct SubmittedList {
    ID3D12CommandQueue* queue{};
    ID3D12CommandList* list{};
    std::uintptr_t submitContext{};
    std::uintptr_t stack{};
};

std::atomic<KatanaSubmissionObserver> submissionObserver{};
thread_local SubmittedList submittedList;
#endif

void ReportOnce(Report reason, const char* message) noexcept {
    const auto bit = static_cast<std::uint32_t>(reason);
    if ((reported.fetch_or(bit, std::memory_order_relaxed) & bit) == 0) {
        Log(message);
    }
}

template <typename T>
T Read(std::uintptr_t address, std::size_t offset = 0) noexcept {
    T value{};
    std::memcpy(&value, reinterpret_cast<const void*>(address + offset), sizeof(value));
    return value;
}

template <std::size_t N>
bool Matches(const std::byte* image, std::size_t rva, const std::uint8_t (&expected)[N]) noexcept {
    return std::memcmp(image + rva, expected, N) == 0;
}

bool SameFrame(const SafetyHookContext& context) noexcept {
    return capture.renderer != 0 && context.rbx == capture.renderer &&
           context.rbp + kEntryToRbp == capture.entryStack &&
           context.rsp + kEntryToFrame == capture.entryStack;
}

void BeginPresentScope(SafetyHookContext& context) noexcept {
    if (ready.load(std::memory_order_acquire)) {
        capture = {};
        capture.renderer = context.rcx;
        capture.entryStack = context.rsp;
    }
}

void CaptureTargetRecord(SafetyHookContext& context) noexcept {
    if (!ready.load(std::memory_order_acquire) || !SameFrame(context) || context.rax == 0 ||
        context.r14 == 0) {
        return;
    }

    // Katana has selected the actual render target record before appending the
    // final transition. Record the list now, before the command ring advances.
    capture.source = Read<ID3D12Resource*>(context.rax, kRecordResource);
    capture.sourceState = Read<const D3D12_RESOURCE_STATES*>(context.rax, kRecordTrackedState);
    capture.finishingList = Read<ID3D12CommandList*>(capture.renderer, kRendererCommandList);
    capture.chain = Read<IDXGISwapChain*>(context.r14, 0x08);
    if (capture.chain == nullptr) {
        capture.chain = Read<IDXGISwapChain*>(capture.renderer, kRendererSwapchain);
    }
}

void CaptureExactSubmission(SafetyHookContext& context) noexcept {
    if (!ready.load(std::memory_order_acquire)) {
        return;
    }
#ifdef DWORIGINSVR_NATIVE_STEREO_DEVELOPMENT
    submittedList = {};
    if (submissionObserver.load(std::memory_order_acquire) && context.r14 && context.rcx &&
        context.r8 && static_cast<UINT>(context.rdx) == 1) {
        submittedList = {reinterpret_cast<ID3D12CommandQueue*>(context.rcx),
                         Read<ID3D12CommandList*>(context.r8), context.r14, context.rsp};
    }
#endif
    if (capture.source == nullptr ||
        capture.finishingList == nullptr || context.rcx == 0 || context.r8 == 0 ||
        static_cast<UINT>(context.rdx) != 1 || context.r14 != capture.renderer + kRendererSubmitContext ||
        context.rsp + kFrameToSubmit + kEntryToFrame != capture.entryStack ||
        Read<std::uintptr_t>(context.rsp, kSavedSubmitReturn) != submitReturn ||
        Read<ID3D12CommandList*>(context.r8) != capture.finishingList) {
        return;
    }

    auto* exactQueue = reinterpret_cast<ID3D12CommandQueue*>(context.rcx);
    if (capture.queue != nullptr && exactQueue != capture.queue) {
        capture.conflictingQueue = true;
    }
    capture.queue = exactQueue;
}

bool SameDevice(ID3D12Resource* source, ID3D12CommandQueue* queue) noexcept {
    // Query the resource itself. A proxy swapchain's GetDevice may describe
    // its downstream present chain rather than the game's render buffer.
    ComPtr<IUnknown> sourceDevice;
    ComPtr<IUnknown> queueDevice;
    return SUCCEEDED(source->GetDevice(IID_PPV_ARGS(sourceDevice.GetAddressOf()))) &&
           SUCCEEDED(queue->GetDevice(IID_PPV_ARGS(queueDevice.GetAddressOf()))) &&
           sourceDevice != nullptr && sourceDevice.Get() == queueDevice.Get();
}

bool SameResource(ID3D12Resource* gameResource, ID3D12Resource* swapchainResource) noexcept {
    if (gameResource == swapchainResource) {
        return true;
    }
    ComPtr<IUnknown> gameIdentity;
    ComPtr<IUnknown> swapchainIdentity;
    return SUCCEEDED(gameResource->QueryInterface(IID_PPV_ARGS(gameIdentity.GetAddressOf()))) &&
           SUCCEEDED(swapchainResource->QueryInterface(IID_PPV_ARGS(swapchainIdentity.GetAddressOf()))) &&
           gameIdentity.Get() == swapchainIdentity.Get();
}

ComPtr<ID3D12CommandQueue> ResolveDirectQueue(ID3D12CommandQueue* submitted) noexcept {
    ComPtr<ID3D12CommandQueue> queue(submitted);
    ComPtr<IUnknown> underlying;
    ComPtr<ID3D12CommandQueue> nativeQueue;
    if (SUCCEEDED(queue->QueryInterface(kStreamlineNative, reinterpret_cast<void**>(underlying.GetAddressOf()))) &&
        underlying && SUCCEEDED(underlying.As(&nativeQueue))) {
        if (!streamlineRetained.load(std::memory_order_acquire)) {
            // Katana's submit worker can still call the queue proxy while the
            // engine is unloading Streamline. The proxy's vtable lives in the
            // interposer, so keep the already-loaded module mapped until exit.
            HMODULE interposer{};
            if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_PIN, L"sl.interposer.dll", &interposer)) {
                streamlineRetained.store(true, std::memory_order_release);
            } else {
                ReportOnce(Report::StreamlineRetentionFailed,
                           "Could not retain the Streamline command-queue proxy module.");
            }
        }
        queue = std::move(nativeQueue);
        ReportOnce(Report::NativeStreamlineQueue, "Resolved the submitted Streamline queue to its native D3D12 queue.");
    }
    return queue->GetDesc().Type == D3D12_COMMAND_LIST_TYPE_DIRECT ? queue : nullptr;
}

#ifdef DWORIGINSVR_NATIVE_STEREO_DEVELOPMENT
void ObserveSubmittedList(SafetyHookContext& context) noexcept {
    const auto submission = std::exchange(submittedList, {});
    const auto observer = submissionObserver.load(std::memory_order_acquire);
    if (!observer || !submission.queue || !submission.list ||
        context.rsp != submission.stack || context.r14 != submission.submitContext) {
        return;
    }
    // 0x22554E8 enqueued this list. 0x2255507 then issued the engine's signal.
    // The observer can order its own lifetime fence after the game's commands.
    if (auto queue = ResolveDirectQueue(submission.queue)) {
        observer(queue.Get(), submission.list);
    }
}
#endif

void ObserveGamePresent(SafetyHookContext& context) noexcept {
    if (!ready.load(std::memory_order_acquire) || !SameFrame(context)) {
        return;
    }

    const PresentScope frame = capture;
    capture = {};
    if ((static_cast<UINT>(context.r8) & DXGI_PRESENT_TEST) != 0) {
        return;
    }
    // A frame that fails verification still advances the camera timeline.
    const auto present = gamePresents.fetch_add(1, std::memory_order_relaxed) + 1;
    if (frame.source == nullptr || frame.sourceState == nullptr ||
        *frame.sourceState != D3D12_RESOURCE_STATE_PRESENT) {
        ReportOnce(Report::MissingSource, "Katana game Present did not have a verified render target in PRESENT.");
        return;
    }
    if (frame.queue == nullptr || frame.conflictingQueue) {
        ReportOnce(Report::MissingSubmit, "Katana game Present did not have a matching submitted command list.");
        return;
    }

    auto* receiver = reinterpret_cast<IDXGISwapChain*>(context.rcx);
    ComPtr<IDXGISwapChain3> chain;
    if (receiver == nullptr || receiver != frame.chain ||
        FAILED(receiver->QueryInterface(IID_PPV_ARGS(chain.GetAddressOf()))) || chain == nullptr) {
        ReportOnce(Report::InvalidReceiver, "Katana game Present did not match the selected game-facing swapchain.");
        return;
    }

    ComPtr<ID3D12Resource> source;
    if (FAILED(chain->GetBuffer(chain->GetCurrentBackBufferIndex(),
                                IID_PPV_ARGS(source.GetAddressOf()))) ||
        !source || !SameResource(frame.source, source.Get())) {
        ReportOnce(Report::DifferentBuffer, "Katana's transitioned target did not match the game-facing back buffer.");
        return;
    }
    auto queue = ResolveDirectQueue(frame.queue);
    if (!queue || !SameDevice(source.Get(), queue.Get())) {
        ReportOnce(Report::InvalidQueue, "Katana's submitted queue did not match the render buffer's D3D12 device.");
        return;
    }

    ReportOnce(Report::Accepted, "Verified Katana's game-facing render buffer and exact submitted DIRECT queue.");
    OnKatanaGameFrame(chain.Get(), queue.Get(), source.Get(), present);
}

}

bool InstallKatanaPresentSource(HMODULE game) noexcept {
    if (game == nullptr) {
        return false;
    }
    auto* image = reinterpret_cast<std::byte*>(game);
#ifdef DWORIGINSVR_NATIVE_STEREO_DEVELOPMENT
    if (!Matches(image, kPostSignal, kPostSignalBytes)) {
        Log("Katana command submission observation skipped due to different queue instructions.");
        return false;
    }
#endif
    if (!Matches(image, kPresentFunction, kEntryBytes) ||
        !Matches(image, kTargetRecord, kRecordBytes) ||
        !Matches(image, 0x21fd085, kTransitionListBytes) ||
        !Matches(image, kGameSubmitCall, kGameSubmitBytes) ||
        !Matches(image, kExecuteQueueLoad, kExecuteBytes) ||
        !Matches(image, kPresentCallSetup, kPresentBytes)) {
        Log("Exact Katana game-present source hooks skipped because the renderer bytes differ from build 21711288.");
        return false;
    }

    try {
        auto hooks = std::make_unique<SourceHooks>();
        submitReturn = reinterpret_cast<std::uintptr_t>(image + kGameSubmitCall + sizeof(kGameSubmitBytes));
        hooks->entry = safetyhook::create_mid(image + kPresentFunction, &BeginPresentScope);
        hooks->record = safetyhook::create_mid(image + kTargetRecord, &CaptureTargetRecord);
        hooks->execute = safetyhook::create_mid(image + kExecuteCall, &CaptureExactSubmission);
#ifdef DWORIGINSVR_NATIVE_STEREO_DEVELOPMENT
        hooks->postSignal = safetyhook::create_mid(image + kPostSignal, &ObserveSubmittedList);
        if (!hooks->postSignal) {
            return false;
        }
#endif
        hooks->present = safetyhook::create_mid(image + kPresentCall, &ObserveGamePresent);
        if (!hooks->entry || !hooks->record || !hooks->execute || !hooks->present) {
            Log("Unable to install all exact Katana game-present source hooks.");
            return false;
        }
        // The ASI is pinned, and the installed hooks are process-lifetime.
        hooks.release();
        ready.store(true, std::memory_order_release);
        Log("Installed exact Katana game-facing render source hooks.");
        return true;
    } catch (...) {
        Log("Unable to allocate the exact Katana game-present source hooks.");
        return false;
    }
}

#ifdef DWORIGINSVR_NATIVE_STEREO_DEVELOPMENT
void SetKatanaSubmissionObserver(KatanaSubmissionObserver observer) noexcept {
    submissionObserver.store(observer, std::memory_order_release);
}
#endif

}
