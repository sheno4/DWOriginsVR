#include "mod.hpp"

#include "camera_probe.hpp"
#include "dxgi_hooks.hpp"
#include "game_build.hpp"
#include "log.hpp"
#include "xr_session.hpp"

#ifdef DWORIGINSVR_KATANA_PRESENT_SOURCE
#include "katana_present_source.hpp"
#endif
#ifdef DWORIGINSVR_NATIVE_STEREO_DEVELOPMENT
#include "katana_dlss_stereo.hpp"
#include "katana_eye_capture.hpp"
#include "katana_native_views.hpp"
#include "katana_stock_stereo.hpp"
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

#ifdef DWORIGINSVR_NATIVE_STEREO_DEVELOPMENT
std::uintptr_t GetTopKatanaStateVtable(HMODULE game) noexcept {
    // Build 21711288: C8E790 uses the last entry of the application's
    // active state stack to report its name. Read that identity without
    // invoking a virtual method on a state that can change on another thread.
    const auto base = reinterpret_cast<std::uintptr_t>(game);
    __try {
        const auto app = *reinterpret_cast<const std::uintptr_t*>(base + 0x3C16290);
        if (!app) {
            return 0;
        }
        const auto stack = *reinterpret_cast<const std::uintptr_t*>(app + 0xA0);
        if (!stack) {
            return 0;
        }
        const auto* bounds = reinterpret_cast<const volatile std::uintptr_t*>(stack + 8);
        const auto begin = bounds[0];
        const auto end = bounds[1];
        if (!begin || end <= begin || (end - begin) % sizeof(std::uintptr_t) != 0) {
            return 0;
        }
        const auto top = *reinterpret_cast<const volatile std::uintptr_t*>(end - sizeof(std::uintptr_t));
        const auto vtable = top ? *reinterpret_cast<const volatile std::uintptr_t*>(top) : 0;
        return bounds[0] == begin && bounds[1] == end && vtable >= base ? vtable - base : 0;
    } __except (GetExceptionCode() == EXCEPTION_ACCESS_VIOLATION || GetExceptionCode() == EXCEPTION_IN_PAGE_ERROR
                    ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH) {
        return 0;
    }
}

bool IsKatanaFullScreenMenu(HMODULE game) noexcept {
    switch (GetTopKatanaStateVtable(game)) {
    case 0x33ED768: // Title
    case 0x33ED7E0: // SpecialContents
    case 0x33ED848: // SystemCheck
    case 0x33ED8A8: // SaveLoad
    case 0x33EDA40: // TavernStory
    case 0x33EDAA8: // Tavern HomeMenu
    case 0x33EDB78: // HomeAstrologyOldMoney
    case 0x33EDBE0: // HomeAstrologyCommunication
    case 0x33EDC48: // HomeAstrologyBondList
    case 0x33EDCB0: // HomeCommandAstrology
    case 0x33EDD18: // HomeCommandOption
    case 0x33EDD80: // HomeCommandStory
    case 0x33EDDE8: // HomeCommandGenerationJewel
    case 0x33EDE50: // HomeCommandChangeCostume
    case 0x33EDEB8: // HomeCommandRecord
    case 0x33EDF20: // HomeCommandShopping
    case 0x33EDFB8: // HomeCommandLetter
    case 0x33EE020: // HomeCommandCatalog
    case 0x33EE088: // HomeCommandBattleReady
    case 0x33EE0F0: // HomeCommandWar
    case 0x33EE3B0: // BattleResult
    case 0x33EE410: // BattlePause
    case 0x33EE600: // BattleBriefing
        return true;
    default:
        return false;
    }
}
#endif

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
    explicit GameSession(HMODULE game, bool stereoReady) noexcept : game_(game), stereoReady_(stereoReady) {}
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
        PresentNative(backbuffer.Get());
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
                anchor_ = frame->head;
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
        if (scene != nativeScene_) {
            MaybeLogNativeHealth(Clock::now(), true);
            nativeScene_ = scene;
            CancelNativeCapture();
            nativeFrameDeadline_ = {};
            xr_.DiscardStereoHistory();
            anchor_.reset();
        }
    }

    bool TrySupplyNativeViews(const void* scene) {
        std::lock_guard lock(mutex_);
        if (!stereoReady_ || !stereoActive_ || !configured_ || !scene || scene != nativeScene_ ||
            !anchor_ || IsKatanaFullScreenMenu(game_)) {
            return false;
        }
        if (HasPendingKatanaNativeViews()) {
            return true;
        }
        auto next = xr_.SampleNextStereoViews();
        if (!next) {
            return false;
        }
        if (anchorOrigin_ != next->trackingOrigin) {
            anchor_ = next->head;
            anchorOrigin_ = next->trackingOrigin;
        }
        return IssueNativeRequestLocked(*next);
    }

    std::optional<KatanaNativeViewPair> ClaimNativeViews(const KatanaScenePackage& frame) {
        std::lock_guard lock(mutex_);
        if (!stereoActive_ || !frame.scene || frame.scene != nativeScene_ ||
            !frame.package || frame.sceneEpoch == 0) {
            return std::nullopt;
        }
        auto claimed = TakeKatanaNativeViewsForPackage(frame.package);
        if (!claimed || claimed->scene != frame.scene || claimed->sceneEpoch != frame.sceneEpoch) {
            return std::nullopt;
        }
        const auto issued = FindIssuedRequestLocked(claimed->frameSerial);
        if (!issued) {
            return std::nullopt;
        }
        claimedPairs_[nextClaimedPair_] = ClaimedNativePair{*issued, *claimed};
        nextClaimedPair_ = (nextClaimedPair_ + 1) % claimedPairs_.size();
        if (!loggedNativeClaim_) {
            loggedNativeClaim_ = true;
            Log("Katana render graph claimed a same-frame native eye pair.");
        }
        // Immediately queue the next pipelined stereo request so CPU frame K+1
        // never runs as a wasted mono frame while frame K is decoding/presenting.
        if (!HasPendingKatanaNativeViews()) {
            if (auto next = xr_.SampleNextStereoViews()) {
                if (anchorOrigin_ != next->trackingOrigin) {
                    anchor_ = next->head;
                    anchorOrigin_ = next->trackingOrigin;
                }
                IssueNativeRequestLocked(*next);
            }
        }
        return claimed;
    }

    bool PublishNativeEyes(const KatanaNativeViewPair& pair, const std::array<KatanaEyeOutput, 2>& outputs) {
        std::lock_guard lock(mutex_);
        auto* claimed = FindClaimedPairLocked(pair);
        if (!claimed || !queue_ || outputs[0].queue != queue_ || outputs[1].queue != queue_ ||
            pair.sceneEpoch == 0 || !outputs[0].texture || !outputs[1].texture ||
            outputs[0].texture == outputs[1].texture) {
            return false;
        }
        ReadyNativeOutput ready{};
        ready.frame = claimed->frame;
        ready.pair = claimed->pair;
        for (std::size_t eye = 0; eye < outputs.size(); ++eye) {
            const auto& output = outputs[eye];
            ready.eyes[eye] = {output.texture, output.state, output.subresource};
        }
        for (auto& slot : claimedPairs_) {
            if (slot && slot->pair == pair) {
                slot.reset();
                break;
            }
        }
        PushReadyOutputLocked(std::move(ready));
        if (!loggedNativeOutput_) {
            loggedNativeOutput_ = true;
            Log("Katana submitted both eye color copies on the OpenXR queue.");
        }
        return true;
    }

    std::optional<KatanaEyeTargets> EyeTargets(const KatanaNativeViewPair& pair) {
        std::lock_guard lock(mutex_);
        constexpr auto maxExtent = static_cast<std::uint32_t>(std::numeric_limits<std::int32_t>::max());
        auto* claimed = FindClaimedPairLocked(pair);
        if (!claimed || !queue_ || pair.sceneEpoch == 0 || width_ > maxExtent || height_ > maxExtent) {
            return std::nullopt;
        }
        return KatanaEyeTargets{queue_, claimed->frame.renderExtents,
                                {static_cast<std::int32_t>(width_), static_cast<std::int32_t>(height_)}, format_};
    }
#endif

private:
#ifdef DWORIGINSVR_NATIVE_STEREO_DEVELOPMENT
    struct NativeEye {
        ComPtr<ID3D12Resource> texture;
        D3D12_RESOURCE_STATES state{};
        std::uint32_t subresource{};
    };

    struct ClaimedNativePair {
        StereoFrame frame;
        KatanaNativeViewPair pair;
    };

    struct ReadyNativeOutput {
        StereoFrame frame;
        KatanaNativeViewPair pair;
        std::array<NativeEye, 2> eyes;
    };

    bool IssueNativeRequestLocked(const StereoFrame& frame) noexcept {
        if (!anchor_ || !nativeScene_ || !RequestKatanaNativeViews(frame, *anchor_, nativeScene_)) {
            return false;
        }
        issuedRequests_[nextIssuedRequest_] = frame;
        nextIssuedRequest_ = (nextIssuedRequest_ + 1) % issuedRequests_.size();
        return true;
    }

    std::optional<StereoFrame> FindIssuedRequestLocked(std::uint64_t serial) const noexcept {
        for (const auto& entry : issuedRequests_) {
            if (entry && entry->serial == serial) {
                return entry;
            }
        }
        return std::nullopt;
    }

    ClaimedNativePair* FindClaimedPairLocked(const KatanaNativeViewPair& pair) noexcept {
        for (auto& entry : claimedPairs_) {
            if (entry && entry->pair == pair) {
                return &(*entry);
            }
        }
        return nullptr;
    }

    bool HasAnyClaimedPairLocked() const noexcept {
        for (const auto& entry : claimedPairs_) {
            if (entry) {
                return true;
            }
        }
        return false;
    }

    void PushReadyOutputLocked(ReadyNativeOutput&& ready) noexcept {
        if (!readyOutputs_[0]) {
            readyOutputs_[0] = std::move(ready);
            return;
        }
        if (!readyOutputs_[1]) {
            readyOutputs_[1] = std::move(ready);
            return;
        }
        const std::size_t replaceIndex =
            readyOutputs_[0]->frame.serial <= readyOutputs_[1]->frame.serial ? 0 : 1;
        readyOutputs_[replaceIndex] = std::move(ready);
    }

    std::optional<ReadyNativeOutput> PopNewestReadyOutputLocked() noexcept {
        if (!readyOutputs_[0] && !readyOutputs_[1]) {
            return std::nullopt;
        }
        std::optional<ReadyNativeOutput> newest;
        if (readyOutputs_[0] && readyOutputs_[1]) {
            newest = std::move(readyOutputs_[0]->frame.serial >= readyOutputs_[1]->frame.serial
                                   ? *readyOutputs_[0]
                                   : *readyOutputs_[1]);
        } else if (readyOutputs_[0]) {
            newest = std::move(*readyOutputs_[0]);
        } else {
            newest = std::move(*readyOutputs_[1]);
        }
        readyOutputs_[0].reset();
        readyOutputs_[1].reset();
        return newest;
    }

    void MaybeLogNativeHealth(Clock::time_point now, bool force) noexcept {
        const auto total = nativeSubmitted_ + nativeMissedHandoff_ + nativeMissedColor_;
        if (total == lastHealthTotal_) {
            return;
        }
        if (!force && nextNativeHealthLog_ != Clock::time_point{} && now < nextNativeHealthLog_) {
            return;
        }
        lastHealthTotal_ = total;
        nextNativeHealthLog_ = now + std::chrono::seconds(10);
        const auto viewStats = GetKatanaNativeViewStats();
        const auto dlssStats = GetKatanaDlssStats();
        char message[288]{};
        sprintf_s(message,
                  "Katana stereo health (total): submitted=%llu missedHandoff=%llu missedColor=%llu "
                  "jobsReady=%llu unculled=%llu jobsMissed=%llu monoSkipped=%llu pkgMissing=%llu "
                  "dlss=%llu/%llu dlssgOff=%u.",
                  nativeSubmitted_, nativeMissedHandoff_, nativeMissedColor_, viewStats.pairsReady,
                  viewStats.pairsUnculled, viewStats.pairsMissedHandoff, viewStats.monoSkippedRight,
                  viewStats.packagesMissing, dlssStats.leftEvaluations, dlssStats.rightEvaluations,
                  static_cast<unsigned>(dlssStats.frameGenForcedOff));
        Log(message);
    }

    void PresentNative(ID3D12Resource* backbuffer) {
        const auto now = Clock::now();
        if (!stereoReady_ || !nativeScene_ || IsKatanaFullScreenMenu(game_)) {
            if (nativeFrame_) {
                CancelNativeCapture();
                const auto frame = *nativeFrame_;
                nativeFrame_.reset();
                xr_.EndMenuFrame(frame, backbuffer);
            } else if (const auto frame = xr_.BeginStereoFrame()) {
                xr_.EndMenuFrame(*frame, backbuffer);
            }
            return;
        }
        if (nativeFrame_) {
            auto ready = PopNewestReadyOutputLocked();
            // The next Present can precede the render worker's consumption
            // of a newly built package. Keep its sample open through that
            // handoff, up to a bounded deadline if the game stops producing.
            if (!ready && now < nativeFrameDeadline_) {
                return;
            }
            std::array<EyeRenderSource, 2> sources{};
            if (ready) {
                ++nativeSubmitted_;
                for (std::uint32_t eye = 0; eye < sources.size(); ++eye) {
                    const auto& output = ready->eyes[eye];
                    sources[eye] = {output.texture.Get(), output.state, output.subresource, queue_,
                                    ready->pair.sceneEpoch, ready->frame.serial, eye};
                }
                xr_.EndStereoFrame(*nativeFrame_, ready->frame, sources, nativeScene_ != nullptr);
            } else {
                const bool hadClaimed = HasAnyClaimedPairLocked();
                if (hadClaimed) {
                    ++nativeMissedColor_;
                } else {
                    ++nativeMissedHandoff_;
                }
                if (nativeScene_ && !loggedNativeDeadline_) {
                    loggedNativeDeadline_ = true;
                    Log(hadClaimed ? "Katana eye color submission missed its frame deadline."
                                   : "Katana eye view handoff missed its frame deadline.");
                }
                xr_.EndStereoFrame(*nativeFrame_, *nativeFrame_, {}, nativeScene_ != nullptr);
            }
            nativeFrame_.reset();
            MaybeLogNativeHealth(now, false);
        }
        auto frame = xr_.BeginStereoFrame();
        if (!frame) {
            return;
        }
        if (!anchor_ || anchorOrigin_ != frame->trackingOrigin) {
            anchor_ = frame->head;
            anchorOrigin_ = frame->trackingOrigin;
        }
        if (!xr_.PrepareStereoSubmission()) {
            xr_.EndStereoFrame(*frame, {});
            return;
        }
        stereoActive_ = true;
        if (!IssueNativeRequestLocked(*frame)) {
            xr_.EndStereoFrame(*frame, {});
            return;
        }
        nativeFrame_ = frame;
        // Allow up to 120ms for heavy stereo scenes and scene transitions to
        // complete their view job + GPU color copy handoff before dropping.
        nativeFrameDeadline_ = Clock::now() + std::chrono::milliseconds(120);
    }

    void CancelNativeCapture() noexcept {
        stereoActive_ = false;
        FinishKatanaNativeFrame(true);
        ResetKatanaEyeCapture(0);
        issuedRequests_ = {};
        claimedPairs_ = {};
        readyOutputs_ = {};
    }
#endif

    void InvalidateSourceLocked() {
#ifdef DWORIGINSVR_EXPERIMENTAL_STEREO
        ClearKatanaStereo();
#endif
#ifdef DWORIGINSVR_NATIVE_STEREO_DEVELOPMENT
        CancelNativeCapture();
        nativeFrame_.reset();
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
    HMODULE game_{};
    bool stereoReady_{};
    bool stereoActive_{};
    const void* nativeScene_ = nullptr;
    std::optional<StereoFrame> nativeFrame_;
    Clock::time_point nativeFrameDeadline_{};
    std::array<std::optional<StereoFrame>, 8> issuedRequests_{};
    std::size_t nextIssuedRequest_{};
    std::array<std::optional<ClaimedNativePair>, 8> claimedPairs_{};
    std::size_t nextClaimedPair_{};
    std::array<std::optional<ReadyNativeOutput>, 2> readyOutputs_{};
    bool loggedNativeClaim_{};
    bool loggedNativeOutput_{};
    bool loggedNativeDeadline_{};
    std::uint64_t nativeSubmitted_{};
    std::uint64_t nativeMissedHandoff_{};
    std::uint64_t nativeMissedColor_{};
    std::uint64_t lastHealthTotal_{};
    Clock::time_point nextNativeHealthLog_{};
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

}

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
                             const std::array<KatanaEyeOutput, 2>& outputs) noexcept {
    if (auto* session = gameSession.load(std::memory_order_acquire)) {
        try {
            return session->PublishNativeEyes(pair, outputs);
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

}

extern "C" __declspec(dllexport) void InitializeASI() noexcept {
    static std::once_flag once;
    try {
        std::call_once(once, dwvr::Initialize);
    } catch (...) {
        dwvr::Log("Unexpected error initializing DWOriginsVR.");
    }
}
