#include "katana_eye_capture.hpp"

#include "color_formats.hpp"
#include "katana_asymmetric_probe.hpp"
#include "katana_capture_pool.hpp"
#include "katana_eye_output.hpp"
#include "katana_present_source.hpp"
#include "log.hpp"
#include "mod.hpp"
#include "stereo_perf.hpp"

#include <array>
#include <atomic>
#include <cmath>
#include <limits>
#include <memory>
#include <new>
#include <optional>
#include <utility>

namespace dwvr {
namespace {

using Microsoft::WRL::ComPtr;

constexpr std::size_t kCaptureSlots = 6;
constexpr std::size_t kMarkerTickets = std::numeric_limits<std::uint8_t>::max();

using Texture = std::shared_ptr<ID3D12Resource>;

struct QueueResources {
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12Device> device;
    ComPtr<IUnknown> deviceIdentity;
    UINT nodeMask{};
    ComPtr<ID3D12Fence> fence;
    capture_detail::CaptureTimeline timeline;
    std::array<capture_detail::CapturePool<ID3D12Resource, kCaptureSlots>, 6> pools;
};

struct EyeCopy {
    ComPtr<IUnknown> listIdentity;
    ComPtr<ID3D12Resource> source;
    Texture destination;
    ComPtr<ID3D12Fence> unexpectedQueueFence;
    ComPtr<ID3D12CommandQueue> submittedQueue;
    std::uint64_t fenceValue{};

    bool Fenced() const noexcept { return fenceValue != 0; }
};

struct Capture : capture_detail::CaptureLifetime {
    KatanaNativeViewPair pair;
    std::shared_ptr<QueueResources> resources;
    DXGI_FORMAT format{};
    XrExtent2Di gameExtent{};
    std::array<XrExtent2Di, 2> renderExtents{};
    std::array<EyeCopy, 2> eyes;
    std::array<EyeCopy, 2> depth;
    std::array<KatanaDepthCaptureInfo, 2> depthInfo{};
    std::array<EyeCopy, 2> hud;
    std::uint32_t markedEyes{};
    std::uint32_t markedDepthMask{};
    std::uint32_t decodedEyes{};
    bool depthFailed{};
};

enum class MarkerKind : std::uint8_t {
    Eye0,
    Eye1,
    Depth0,
    Depth1,
    HudBlack,
    HudGray,
};

struct PendingMarker {
    const void* command{};
    const void* surface{};
    std::uint64_t frameSerial{};
    MarkerKind kind{};
};

struct CaptureState {
    HMODULE game{};
    SRWLOCK lock = SRWLOCK_INIT;
    std::shared_ptr<QueueResources> resources;
    std::array<Capture, kCaptureSlots> captures;
    std::array<PendingMarker, kMarkerTickets + 1> markers;
    Capture* active{};
    std::uint64_t newestSerial{};
    std::uint8_t nextTicket{1};
    std::uint32_t reported{};
};

struct ScopeLock {
    explicit ScopeLock(SRWLOCK& lock) noexcept : lock_(lock) { AcquireSRWLockExclusive(&lock_); }
    ~ScopeLock() { ReleaseSRWLockExclusive(&lock_); }
    ScopeLock(const ScopeLock&) = delete;
    ScopeLock& operator=(const ScopeLock&) = delete;

private:
    SRWLOCK& lock_;
};

struct ReadyEyes {
    KatanaNativeViewPair pair;
    std::array<Texture, 2> textures;
    std::array<Texture, 2> hudTextures;
    std::array<Texture, 2> depthTextures;
    std::array<KatanaDepthCaptureInfo, 2> depthInfo{};
    ComPtr<ID3D12CommandQueue> queue;
};

std::atomic<CaptureState*> captureState{};
SRWLOCK installLock = SRWLOCK_INIT;

enum class Report : std::uint32_t {
    DecodeFailure = 1u << 0,
    NoSlots = 1u << 1,
    SubmissionMismatch = 1u << 2,
    SignalFailure = 1u << 3,
    HudCaptured = 1u << 4,
    HudDecodeFailure = 1u << 5,
    DepthCaptured = 1u << 6,
    DepthDecodeFailure = 1u << 7,
};

void ReportOnce(CaptureState& state, Report report, const char* message) noexcept {
    const auto bit = static_cast<std::uint32_t>(report);
    if ((state.reported & bit) == 0) {
        state.reported |= bit;
        Log(message);
    }
}

bool SameDevice(ID3D12DeviceChild* child, const Capture& capture) noexcept {
    ComPtr<IUnknown> identity;
    return SUCCEEDED(child->GetDevice(IID_PPV_ARGS(identity.GetAddressOf()))) &&
           identity.Get() == capture.resources->deviceIdentity.Get();
}

// Confirm runs once per submitted command list, under CaptureState::lock.
// Markers on that list share one signal. A different queue must never
// advance this queue's timeline, even when a rejected frame needs retiring.
struct Submission {
    std::uint64_t value{};
    bool attempted{};

    bool Signal(CaptureState& state, Capture& capture, EyeCopy& copy) noexcept {
        auto& resources = *capture.resources;
        if (copy.submittedQueue.Get() == resources.queue.Get()) {
            if (!attempted) {
                attempted = true;
                value = resources.timeline.Submit([&](std::uint64_t next) {
                    return SUCCEEDED(resources.queue->Signal(resources.fence.Get(), next));
                });
                if (value) stereo_perf::signals.Add();
            }
            copy.fenceValue = value;
        } else {
            // Only used to retire a submission on an unexpected queue.
            auto& fence = copy.unexpectedQueueFence;
            if (!fence) {
                resources.device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(fence.GetAddressOf()));
            }
            if (fence && SUCCEEDED(copy.submittedQueue->Signal(fence.Get(), 1))) {
                copy.fenceValue = 1;
            }
        }
        if (!copy.Fenced()) {
            ReportOnce(state, Report::SignalFailure, "Katana eye capture could not signal its lifetime fence.");
        }
        return copy.Fenced();
    }
};

Capture* FindCaptureBySerial(CaptureState& state, std::uint64_t frameSerial) noexcept {
    if (frameSerial == 0) {
        return nullptr;
    }
    for (auto& capture : state.captures) {
        if (capture.pair.frameSerial == frameSerial) {
            return &capture;
        }
    }
    return nullptr;
}

void ReclaimCaptures(CaptureState& state, bool retrySignal) noexcept {
    // A single snapshot covers every retiring list on this queue. A retry
    // signalled during this sweep is deliberately checked on the next one.
    ID3D12Fence* lastFence{};
    std::uint64_t completed{};
    for (auto& capture : state.captures) {
        if (capture.pair.frameSerial == 0) {
            continue;
        }
        // A fence only proves the GPU finished this one list. Its destination,
        // queue identity and ordering flag still belong to the pending pair.
        if (!capture.CanRetire(&capture == state.active, capture.pair.frameSerial, state.newestSerial)) continue;
        if (lastFence != capture.resources->fence.Get()) {
            lastFence = capture.resources->fence.Get();
            completed = lastFence->GetCompletedValue();
        }
        Submission retry;
        auto reclaimCopy = [&](EyeCopy& copy) {
            if (!copy.destination) return;
            const auto done = copy.unexpectedQueueFence ? copy.unexpectedQueueFence->GetCompletedValue() : completed;
            if (capture_detail::CaptureTimeline::Complete(copy.fenceValue, done)) {
                copy = {};
            } else if (retrySignal && copy.submittedQueue && !copy.Fenced()) {
                retry.Signal(state, capture, copy);
            }
        };
        for (auto& eye : capture.eyes) {
            reclaimCopy(eye);
        }
        for (auto& eyeDepth : capture.depth) {
            reclaimCopy(eyeDepth);
        }
        for (auto& hudPass : capture.hud) {
            reclaimCopy(hudPass);
        }
        if (!capture.eyes[0].destination && !capture.eyes[1].destination &&
            !capture.depth[0].destination && !capture.depth[1].destination &&
            !capture.hud[0].destination && !capture.hud[1].destination) {
            if (&capture == state.active) {
                state.active = nullptr;
            }
            capture = {};
        }
    }
}

std::uint8_t ReserveTicket(CaptureState& state) noexcept {
    // A canceled frame still owns its pending tickets until the decoder passes
    // them. A wrapped ring address with a new ticket cannot match that frame.
    for (std::size_t index = 0; index < kMarkerTickets; ++index) {
        const auto ticket = state.nextTicket;
        state.nextTicket = ticket == kMarkerTickets ? std::uint8_t{1} : static_cast<std::uint8_t>(ticket + 1);
        if (state.markers[ticket].command == nullptr) {
            return ticket;
        }
    }
    return 0;
}

bool HasPendingCopyOnList(const CaptureState& state, const Capture& current, IUnknown* identity) noexcept {
    for (const auto& capture : state.captures) {
        if (&capture == &current) {
            continue;
        }
        for (const auto& eye : capture.eyes) {
            if (eye.listIdentity.Get() == identity && !eye.submittedQueue) {
                return true;
            }
        }
        for (const auto& eyeDepth : capture.depth) {
            if (eyeDepth.listIdentity.Get() == identity && !eyeDepth.submittedQueue) {
                return true;
            }
        }
        for (const auto& hudPass : capture.hud) {
            if (hudPass.listIdentity.Get() == identity && !hudPass.submittedQueue) {
                return true;
            }
        }
    }
    return false;
}

Texture AcquireTexture(const Capture& capture, MarkerKind kind, D3D12_RESOURCE_DESC desc,
                       DXGI_FORMAT format) noexcept {
    if (format == DXGI_FORMAT_UNKNOWN) return {};
    const bool depth = kind == MarkerKind::Depth0 || kind == MarkerKind::Depth1;
    desc.Alignment = 0;
    desc.Format = format;
    desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    // Depth/stencil planes require ALLOW_DEPTH_STENCIL, but remain SRV-readable.
    desc.Flags = depth ? D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL : D3D12_RESOURCE_FLAG_NONE;
    const capture_detail::TextureKey key{desc.Width, desc.Height, desc.Format, desc.SampleDesc.Quality, desc.Flags};
    auto& pool = capture.resources->pools[static_cast<std::size_t>(kind)];
    auto lease = pool.Acquire(key, [&]() noexcept -> Texture {
        D3D12_HEAP_PROPERTIES heap{};
        heap.Type = D3D12_HEAP_TYPE_DEFAULT;
        heap.CreationNodeMask = capture.resources->nodeMask;
        heap.VisibleNodeMask = heap.CreationNodeMask;
        ComPtr<ID3D12Resource> texture;
        if (FAILED(capture.resources->device->CreateCommittedResource(
                &heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COPY_DEST,
                nullptr, IID_PPV_ARGS(texture.GetAddressOf())))) return {};
        stereo_perf::allocations.Add();
        try {
            return Texture(texture.Detach(), [](ID3D12Resource* res) noexcept { res->Release(); });
        } catch (const std::bad_alloc&) {
            // shared_ptr invokes the deleter if its control block cannot be allocated.
            return {};
        }
    });
    if (lease) stereo_perf::acquisitions.Add();
    return lease;
}

bool CompatibleColorFormat(DXGI_FORMAT candidate, DXGI_FORMAT expected) noexcept {
    if (candidate == expected) {
        return true;
    }
    const auto family = [](DXGI_FORMAT fmt) noexcept -> int {
        switch (fmt) {
        case DXGI_FORMAT_R8G8B8A8_TYPELESS:
        case DXGI_FORMAT_R8G8B8A8_UNORM:
        case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
            return 1;
        case DXGI_FORMAT_B8G8R8A8_TYPELESS:
        case DXGI_FORMAT_B8G8R8A8_UNORM:
        case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
            return 2;
        default:
            return 0;
        }
    };
    const int f = family(candidate);
    return f != 0 && f == family(expected);
}

bool ValidCaptureExtent(const D3D12_RESOURCE_DESC& desc) noexcept {
    return desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D &&
           desc.Width >= 320 && desc.Width <= 8192 && desc.Height >= 240 && desc.Height <= 8192 &&
           desc.DepthOrArraySize == 1 && desc.MipLevels == 1 && desc.SampleDesc.Count == 1;
}

bool RecordEye(CaptureState& state, Capture& capture, std::uint32_t eye, const PendingMarker& marker,
               const void* decoder, ID3D12GraphicsCommandList* list) noexcept {
    EyeCopy copy;
    if (!SameDevice(list, capture) || FAILED(list->QueryInterface(IID_PPV_ARGS(copy.listIdentity.GetAddressOf()))) ||
        !copy.listIdentity || HasPendingCopyOnList(state, capture, copy.listIdentity.Get())) {
        return false;
    }

    auto source = ReadKatanaEyeBoundColorTarget(state.game, decoder, capture.resources->device.Get(), marker.surface);
    if (!source) {
        return false;
    }
    const auto desc = source->resource->GetDesc();
    if (!CompatibleColorFormat(desc.Format, capture.format) || !ValidCaptureExtent(desc)) {
        return false;
    }
    copy.destination = AcquireTexture(capture, marker.kind, desc, EyeColorStorage(desc.Format));
    if (!copy.destination || !RecordKatanaEyeColorCopy(list, *source, copy.destination.get())) {
        return false;
    }
    copy.source = std::move(source->resource);
    capture.eyes[eye] = std::move(copy);
    ++capture.decodedEyes;
    return true;
}

bool RecordEyeDepth(CaptureState& state, Capture& capture, std::uint32_t eye, const PendingMarker& marker,
                    const void* decoder, ID3D12GraphicsCommandList* list) noexcept {
    if (eye >= capture.depth.size()) {
        return false;
    }
    EyeCopy copy;
    if (!SameDevice(list, capture) || FAILED(list->QueryInterface(IID_PPV_ARGS(copy.listIdentity.GetAddressOf()))) ||
        !copy.listIdentity || HasPendingCopyOnList(state, capture, copy.listIdentity.Get())) {
        return false;
    }

    auto source = ReadKatanaEyeBoundDepthTarget(state.game, decoder, capture.resources->device.Get(), marker.surface);
    if (!source) {
        return false;
    }
    const auto desc = source->resource->GetDesc();
    if (!ValidCaptureExtent(desc)) {
        return false;
    }
    copy.destination = AcquireTexture(capture, marker.kind, desc, source->captureFormat);
    if (!copy.destination || !RecordKatanaEyeDepthCopy(list, *source, copy.destination.get())) {
        return false;
    }
    copy.source = std::move(source->resource);
    capture.depth[eye] = std::move(copy);
    if (capture.depth[0].destination && capture.depth[1].destination) {
        ReportOnce(state, Report::DepthCaptured,
                   "Katana captured per-eye 3D scene depth snapshots for OpenXR depth layer submission.");
    }
    return true;
}

bool RecordHudPass(CaptureState& state, Capture& capture, std::uint32_t passIndex, const PendingMarker& marker,
                   const void* decoder, ID3D12GraphicsCommandList* list) noexcept {
    if (passIndex >= capture.hud.size()) {
        return false;
    }
    EyeCopy copy;
    if (!SameDevice(list, capture) || FAILED(list->QueryInterface(IID_PPV_ARGS(copy.listIdentity.GetAddressOf()))) ||
        !copy.listIdentity || HasPendingCopyOnList(state, capture, copy.listIdentity.Get())) {
        return false;
    }

    auto source = ReadKatanaEyeBoundColorTarget(state.game, decoder, capture.resources->device.Get(), marker.surface);
    if (!source) {
        return false;
    }
    const auto desc = source->resource->GetDesc();
    if (!CompatibleColorFormat(desc.Format, capture.format) || !ValidCaptureExtent(desc)) {
        return false;
    }
    copy.destination = AcquireTexture(capture, marker.kind, desc, desc.Format);
    if (!copy.destination || !RecordKatanaEyeColorCopy(list, *source, copy.destination.get())) {
        return false;
    }
    copy.source = std::move(source->resource);
    capture.hud[passIndex] = std::move(copy);
    if (capture.hud[0].destination && capture.hud[1].destination) {
        ReportOnce(state, Report::HudCaptured,
                   "Katana captured dual-background (black/gray) 2D #334 HUD pair for exact difference matting.");
    }
    return true;
}

void OnMarker(const void* command, std::uint8_t ticket, void* decoder,
              ID3D12GraphicsCommandList* list) noexcept {
    auto* installed = captureState.load(std::memory_order_acquire);
    if (installed == nullptr || ticket == 0 || command == nullptr || list == nullptr) {
        return;
    }

    ScopeLock lock(installed->lock);
    auto& entry = installed->markers[ticket];
    if (entry.command != command) {
        return;
    }
    const auto marker = std::exchange(entry, {});
    auto* capture = FindCaptureBySerial(*installed, marker.frameSerial);
    if (capture == nullptr || capture->abandoned || capture->published) {
        return;
    }
    switch (marker.kind) {
    case MarkerKind::Eye0:
    case MarkerKind::Eye1: {
        const std::uint32_t eye = marker.kind == MarkerKind::Eye0 ? 0u : 1u;
        if (eye != capture->decodedEyes || !RecordEye(*installed, *capture, eye, marker, decoder, list)) {
            capture->abandoned = true;
            if (installed->active == capture) {
                installed->active = nullptr;
            }
            ReportOnce(*installed, Report::DecodeFailure, "Katana could not record the expected eye color at its marker.");
        }
        break;
    }
    case MarkerKind::Depth0:
    case MarkerKind::Depth1: {
        const std::uint32_t eye = marker.kind == MarkerKind::Depth0 ? 0u : 1u;
        if (!RecordEyeDepth(*installed, *capture, eye, marker, decoder, list)) {
            capture->depthFailed = true;
            ReportOnce(*installed, Report::DepthDecodeFailure,
                       "Katana could not copy a bound eye depth surface at its marker; continuing color-only.");
        }
        break;
    }
    case MarkerKind::HudBlack:
    case MarkerKind::HudGray: {
        const std::uint32_t passIndex = marker.kind == MarkerKind::HudBlack ? 0u : 1u;
        if (!RecordHudPass(*installed, *capture, passIndex, marker, decoder, list)) {
            capture->hudFailed = true;
            ReportOnce(*installed, Report::HudDecodeFailure,
                       "Katana could not copy a dual-background 2D HUD surface at its marker.");
        }
        break;
    }
    }
}

}  // namespace

bool InstallKatanaEyeCapture(HMODULE game) noexcept {
    if (game == nullptr) {
        return false;
    }
    ScopeLock lock(installLock);
    if (const auto* installed = captureState.load(std::memory_order_acquire)) {
        return installed->game == game;
    }
    std::unique_ptr<CaptureState> installed(new (std::nothrow) CaptureState{});
    if (!installed || !InstallKatanaEyeOutputMarkers(game, &OnMarker)) {
        return false;
    }
    installed->game = game;
    SetKatanaSubmissionObserver(&ConfirmKatanaEyeCapture);
    // The pinned plugin and its decoder and submission hooks live until exit.
    captureState.store(installed.release(), std::memory_order_release);
    return true;
}

bool BeginKatanaEyeCapture(const KatanaNativeViewPair& pair) noexcept {
    auto* installed = captureState.load(std::memory_order_acquire);
    if (installed == nullptr) {
        return false;
    }
    // Look up the claim under the capture lock. Cancellation invalidates
    // claims before resetting captures, without holding both locks. A Begin
    // racing teardown is either rejected here or included in that reset.
    ScopeLock lock(installed->lock);
    if (pair.frameSerial <= installed->newestSerial) return false;
    auto targets = GetKatanaEyeTargets(pair);
    if (!targets || !targets->queue) return false;
    if (!installed->resources || installed->resources->queue.Get() != targets->queue.Get()) {
        const auto desc = targets->queue->GetDesc();
        if (desc.Type != D3D12_COMMAND_LIST_TYPE_DIRECT) return false;
        std::shared_ptr<QueueResources> next;
        try {
            next = std::make_shared<QueueResources>();
        } catch (const std::bad_alloc&) {
            return false;
        }
        next->queue = std::move(targets->queue);
        next->nodeMask = desc.NodeMask == 0 ? 1 : desc.NodeMask;
        if (FAILED(next->queue->GetDevice(IID_PPV_ARGS(next->device.GetAddressOf()))) || !next->device ||
            FAILED(next->device.As(&next->deviceIdentity)) || !next->deviceIdentity ||
            FAILED(next->device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(next->fence.GetAddressOf())))) {
            return false;
        }
        installed->resources = std::move(next);
    }
    if (installed->active != nullptr) {
        if (installed->active->markedEyes < 2) {
            installed->active->abandoned = true;
        }
        installed->active = nullptr;
    }
    ReclaimCaptures(*installed, true);
    for (auto& capture : installed->captures) {
        if (capture.pair.frameSerial == 0) {
            capture.pair = pair;
            capture.resources = installed->resources;
            capture.format = targets->sourceFormat;
            capture.gameExtent = targets->gameExtent;
            capture.renderExtents = targets->renderExtents;
            installed->active = &capture;
            installed->newestSerial = pair.frameSerial;
            return true;
        }
    }
    ReportOnce(*installed, Report::NoSlots, "Katana eye capture is waiting for earlier command lists to retire.");
    return false;
}

bool MarkKatanaEyeCapture(const KatanaNativeViewPair& pair, std::uint32_t eye, void* writer,
                          const void* surface) noexcept {
    auto* installed = captureState.load(std::memory_order_acquire);
    if (installed == nullptr) {
        return false;
    }
    ScopeLock lock(installed->lock);
    auto* capture = installed->active;
    if (capture == nullptr || capture->pair != pair) {
        return false;
    }
    if (eye >= capture->eyes.size() || eye != capture->markedEyes || writer == nullptr || surface == nullptr) {
        capture->abandoned = true;
        installed->active = nullptr;
        return false;
    }
    const auto ticket = ReserveTicket(*installed);
    const auto* command = AppendKatanaEyeOutputMarker(writer, ticket);
    if (command == nullptr) {
        capture->abandoned = true;
        installed->active = nullptr;
        return false;
    }
    installed->markers[ticket] = {command, surface, pair.frameSerial,
                                  eye == 0u ? MarkerKind::Eye0 : MarkerKind::Eye1};
    ++capture->markedEyes;
    return true;
}

bool MarkKatanaEyeDepthCapture(const KatanaNativeViewPair& pair, std::uint32_t eye, void* writer,
                               const void* depthSurface, const KatanaDepthCaptureInfo& info) noexcept {
    auto* installed = captureState.load(std::memory_order_acquire);
    if (installed == nullptr || eye >= 2u || writer == nullptr || depthSurface == nullptr ||
        !std::isfinite(info.nearZ) || !std::isfinite(info.farZ) ||
        info.nearZ <= 0.0f || info.farZ <= info.nearZ) {
        return false;
    }
    ScopeLock lock(installed->lock);
    auto* capture = FindCaptureBySerial(*installed, pair.frameSerial);
    const std::uint32_t eyeBit = 1u << eye;
    if (capture == nullptr || capture->abandoned || capture->published ||
        (capture->markedDepthMask & eyeBit) != 0u) {
        return false;
    }
    const auto ticket = ReserveTicket(*installed);
    const auto* command = AppendKatanaEyeOutputMarker(writer, ticket);
    if (command == nullptr) {
        return false;
    }
    installed->markers[ticket] = {
        command, depthSurface, pair.frameSerial,
        eye == 0u ? MarkerKind::Depth0 : MarkerKind::Depth1,
    };
    capture->depthInfo[eye] = info;
    capture->markedDepthMask |= eyeBit;
    return true;
}

bool MarkKatanaHudCapturePass(const KatanaNativeViewPair& pair, std::uint32_t passIndex,
                              void* writer, const void* surface) noexcept {
    auto* installed = captureState.load(std::memory_order_acquire);
    if (installed == nullptr || passIndex >= 2u || writer == nullptr || surface == nullptr) {
        return false;
    }
    ScopeLock lock(installed->lock);
    auto* capture = FindCaptureBySerial(*installed, pair.frameSerial);
    const std::uint32_t passBit = 1u << passIndex;
    if (capture == nullptr || capture->abandoned || capture->published ||
        (capture->markedHudMask & passBit) != 0u) {
        return false;
    }
    const auto ticket = ReserveTicket(*installed);
    const auto* command = AppendKatanaEyeOutputMarker(writer, ticket);
    if (command == nullptr) {
        return false;
    }
    installed->markers[ticket] = {
        command, surface, pair.frameSerial,
        passIndex == 0u ? MarkerKind::HudBlack : MarkerKind::HudGray,
    };
    capture->markedHudMask |= passBit;
    return true;
}

void FailKatanaHudCapture(const KatanaNativeViewPair& pair) noexcept {
    auto* installed = captureState.load(std::memory_order_acquire);
    if (installed == nullptr) {
        return;
    }
    ScopeLock lock(installed->lock);
    auto* capture = FindCaptureBySerial(*installed, pair.frameSerial);
    if (capture != nullptr && !capture->abandoned && !capture->published) {
        capture->hudFailed = true;
    }
}

void ConfirmKatanaEyeCapture(ID3D12CommandQueue* queue, ID3D12CommandList* list) noexcept {
    ConfirmKatanaAsymmetricProbe(queue, list);
    auto* installed = captureState.load(std::memory_order_acquire);
    if (installed == nullptr || queue == nullptr || list == nullptr) {
        return;
    }

    // Most submissions have no pair to publish. Construct the payload
    // (including its six strong texture references) only on a match.
    std::array<std::optional<ReadyEyes>, kCaptureSlots> readyList;
    std::size_t readyCount{};
    {
        ScopeLock lock(installed->lock);
        ComPtr<IUnknown> identity;
        for (auto& capture : installed->captures) {
            if (capture.pair.frameSerial == 0) {
                continue;
            }
            Submission submission;
            auto* expected = capture.resources->queue.Get();
            for (auto& eyeDepth : capture.depth) {
                if (eyeDepth.listIdentity && !eyeDepth.submittedQueue) {
                    if (!identity && FAILED(list->QueryInterface(IID_PPV_ARGS(identity.GetAddressOf())))) {
                        return;
                    }
                    if (eyeDepth.listIdentity.Get() == identity.Get()) {
                        if (queue != expected && !SameDevice(queue, capture)) {
                            capture.depthFailed = true;
                            continue;
                        }
                        eyeDepth.submittedQueue = queue;
                        if (!submission.Signal(*installed, capture, eyeDepth) || expected != queue) {
                            capture.depthFailed = true;
                        }
                    }
                }
            }
            for (auto& hudPass : capture.hud) {
                if (hudPass.listIdentity && !hudPass.submittedQueue) {
                    if (!identity && FAILED(list->QueryInterface(IID_PPV_ARGS(identity.GetAddressOf())))) {
                        return;
                    }
                    if (hudPass.listIdentity.Get() == identity.Get()) {
                        if (queue != expected && !SameDevice(queue, capture)) {
                            capture.hudFailed = true;
                            continue;
                        }
                        hudPass.submittedQueue = queue;
                        if (!submission.Signal(*installed, capture, hudPass) || expected != queue) {
                            capture.hudFailed = true;
                        }
                    }
                }
            }
            for (std::size_t index = 0; index < capture.eyes.size(); ++index) {
                auto& eye = capture.eyes[index];
                if (!eye.listIdentity || eye.submittedQueue) {
                    continue;
                }
                if (!identity && FAILED(list->QueryInterface(IID_PPV_ARGS(identity.GetAddressOf())))) {
                    return;
                }
                if (eye.listIdentity.Get() != identity.Get()) {
                    continue;
                }
                const bool sameDevice = queue == expected || SameDevice(queue, capture);
                bool fenced = false;
                if (sameDevice) {
                    eye.submittedQueue = queue;
                    fenced = submission.Signal(*installed, capture, eye);
                }
                const bool ordered = expected == queue && (index == 0 || capture.eyes[0].Fenced());
                if (!capture.abandoned && !capture.published && (!fenced || !ordered)) {
                    capture.abandoned = true;
                    if (&capture == installed->active) {
                        installed->active = nullptr;
                    }
                    if (!sameDevice || !ordered) {
                        ReportOnce(*installed, Report::SubmissionMismatch,
                                   "Katana eye copies did not submit in order on the OpenXR queue.");
                    }
                }
            }
            if (capture.CanPublish(capture.eyes[0].Fenced(), capture.eyes[1].Fenced(),
                                   capture.hud[0].Fenced(), capture.hud[1].Fenced())) {
                capture.published = true;
                if (&capture == installed->active) {
                    installed->active = nullptr;
                }
                std::array<Texture, 2> hudTextures{};
                if (capture.hud[0].Fenced() && capture.hud[1].Fenced() &&
                    capture.hud[0].submittedQueue.Get() == expected &&
                    capture.hud[1].submittedQueue.Get() == expected) {
                    hudTextures = {capture.hud[0].destination, capture.hud[1].destination};
                }
                std::array<Texture, 2> depthTextures{};
                if (!capture.depthFailed && capture.depth[0].Fenced() && capture.depth[1].Fenced() &&
                    capture.depth[0].submittedQueue.Get() == expected &&
                    capture.depth[1].submittedQueue.Get() == expected) {
                    depthTextures = {capture.depth[0].destination, capture.depth[1].destination};
                }
                readyList[readyCount++] = ReadyEyes{
                    capture.pair,
                    {capture.eyes[0].destination, capture.eyes[1].destination},
                    std::move(hudTextures),
                    std::move(depthTextures),
                    capture.depthInfo,
                    capture.resources->queue,
                };
            }
        }
        ReclaimCaptures(*installed, false);
    }

    for (std::size_t index = 0; index < readyCount; ++index) {
        const auto& ready = *readyList[index];
        const std::array<KatanaEyeOutput, 2> outputs{{
            {ready.textures[0], D3D12_RESOURCE_STATE_COPY_DEST, 0, ready.queue.Get()},
            {ready.textures[1], D3D12_RESOURCE_STATE_COPY_DEST, 0, ready.queue.Get()},
        }};
        const bool hasDualHud = ready.hudTextures[0] && ready.hudTextures[1];
        const std::array<KatanaEyeOutput, 2> hudOutputs{{
            {hasDualHud ? ready.hudTextures[0] : nullptr, D3D12_RESOURCE_STATE_COPY_DEST, 0,
             hasDualHud ? ready.queue.Get() : nullptr},
            {hasDualHud ? ready.hudTextures[1] : nullptr, D3D12_RESOURCE_STATE_COPY_DEST, 0,
             hasDualHud ? ready.queue.Get() : nullptr},
        }};
        const bool hasDepth = ready.depthTextures[0] && ready.depthTextures[1];
        const std::array<KatanaEyeDepthOutput, 2> depthOutputs{{
            {hasDepth ? ready.depthTextures[0] : nullptr, D3D12_RESOURCE_STATE_COPY_DEST,
             hasDepth ? ready.queue.Get() : nullptr, ready.depthInfo[0].nearZ, ready.depthInfo[0].farZ,
             ready.depthInfo[0].activeUvRect},
            {hasDepth ? ready.depthTextures[1] : nullptr, D3D12_RESOURCE_STATE_COPY_DEST,
             hasDepth ? ready.queue.Get() : nullptr, ready.depthInfo[1].nearZ, ready.depthInfo[1].farZ,
             ready.depthInfo[1].activeUvRect},
        }};
        // The session rechecks the exact frame and retains both outputs (plus optional dual HUD
        // and per-eye depth) for the XR transfer. Publication runs outside the capture lock.
        PublishKatanaStereoEyes(ready.pair, outputs, hudOutputs, depthOutputs);
    }
}

void ResetKatanaEyeCapture(std::uint64_t frameSerial) noexcept {
    auto* installed = captureState.load(std::memory_order_acquire);
    if (installed == nullptr) {
        return;
    }
    ScopeLock lock(installed->lock);
    if (frameSerial == 0) {
        // Drop idle storage on session teardown or a scene change. In-flight
        // captures and XR command slots still own their individual leases.
        installed->resources.reset();
        for (auto& capture : installed->captures) {
            if (capture.pair.frameSerial != 0 && !capture.published) {
                capture.abandoned = true;
            }
        }
        installed->active = nullptr;
    } else if (auto* capture = FindCaptureBySerial(*installed, frameSerial)) {
        if (!capture->published) {
            capture->abandoned = true;
        }
        if (installed->active == capture) {
            installed->active = nullptr;
        }
    }
    // Close this serial even if Present raced with a Begin whose session
    // validation completed before this reset acquired the capture lock.
    if (frameSerial > installed->newestSerial) {
        installed->newestSerial = frameSerial;
    }
    ReclaimCaptures(*installed, true);
}

}  // namespace dwvr
