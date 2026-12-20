#include "katana_flash_probe.hpp"

#include "katana_eye_output.hpp"
#include "katana_native_views.hpp"
#include "log.hpp"
#include "mod.hpp"

#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <memory>
#include <new>
#include <string>
#include <utility>
#include <vector>

namespace dwvr {
namespace {

using Microsoft::WRL::ComPtr;

constexpr std::size_t kReadbackSlotBytes = 512u;
constexpr std::size_t kReadbackRowPitch = 256u;
constexpr std::size_t kTotalReadbackSlots = 2048u;
constexpr std::size_t kMaxInFlightFrames = 32u;
constexpr std::size_t kMaxSamplesPerFrame = 24u;
constexpr std::size_t kProbeTickets = 255u;
constexpr std::uint32_t kWindowLength = 20u;
constexpr std::uint32_t kMaxSessionProbedFrames = 200u;
constexpr ULONGLONG kGapTriggerMs = 250ull;
constexpr ULONGLONG kFrameStaleTimeoutMs = 2000ull;

struct ScopeLock {
    explicit ScopeLock(SRWLOCK& lock) noexcept : lock_(lock) { AcquireSRWLockExclusive(&lock_); }
    ~ScopeLock() { ReleaseSRWLockExclusive(&lock_); }
    ScopeLock(const ScopeLock&) = delete;
    ScopeLock& operator=(const ScopeLock&) = delete;

private:
    SRWLOCK& lock_;
};

const char* StageName(FlashProbeStage stage) noexcept {
    switch (stage) {
        case FlashProbeStage::P0a_PostSky: return "P0a_Sky";
        case FlashProbeStage::P0b_PreEndScene: return "P0b_End";
        case FlashProbeStage::P0_PreDlss: return "P0_PreDlss";
        case FlashProbeStage::P1_DlssOut: return "P1_DlssOut";
        case FlashProbeStage::P2_Ea2Pre: return "P2_Ea2Pre";
        case FlashProbeStage::P3_Ea2Post: return "P3_Ea2Post";
        case FlashProbeStage::P4_PostLensScene: return "P4_LensScn";
        case FlashProbeStage::P5_PostLensRt: return "P5_LensRt";
        case FlashProbeStage::P5b_PostApplyRt: return "P5b_AppRt";
        case FlashProbeStage::P6_PreHdr3Eye: return "P6_Hdr3Eye";
        case FlashProbeStage::P7_HudBlack: return "P7_HudBlk";
        case FlashProbeStage::P7_HudGray: return "P7_HudGry";
        default: return "P?";
    }
}

bool CanProbeCopyFrom(D3D12_RESOURCE_STATES state) noexcept {
    constexpr auto readStates = D3D12_RESOURCE_STATE_COPY_SOURCE |
                                D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE |
                                D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE |
                                D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER |
                                D3D12_RESOURCE_STATE_INDEX_BUFFER |
                                D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT;
    return state == D3D12_RESOURCE_STATE_RENDER_TARGET ||
           state == D3D12_RESOURCE_STATE_UNORDERED_ACCESS ||
           state == D3D12_RESOURCE_STATE_COPY_DEST ||
           state == D3D12_RESOURCE_STATE_PRESENT ||
           (state & ~readStates) == 0;
}

DXGI_FORMAT ResolveCopyFormat(DXGI_FORMAT srcFormat, std::uint32_t& outBpp) noexcept {
    switch (srcFormat) {
        case DXGI_FORMAT_R8G8B8A8_UNORM:
        case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
            outBpp = 4u;
            return srcFormat;
        case DXGI_FORMAT_R8G8B8A8_TYPELESS:
            outBpp = 4u;
            return DXGI_FORMAT_R8G8B8A8_UNORM;
        case DXGI_FORMAT_B8G8R8A8_UNORM:
        case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
            outBpp = 4u;
            return srcFormat;
        case DXGI_FORMAT_B8G8R8A8_TYPELESS:
            outBpp = 4u;
            return DXGI_FORMAT_B8G8R8A8_UNORM;
        case DXGI_FORMAT_R10G10B10A2_UNORM:
            outBpp = 4u;
            return srcFormat;
        case DXGI_FORMAT_R10G10B10A2_TYPELESS:
            outBpp = 4u;
            return DXGI_FORMAT_R10G10B10A2_UNORM;
        case DXGI_FORMAT_R11G11B10_FLOAT:
            outBpp = 4u;
            return srcFormat;
        case DXGI_FORMAT_R16G16B16A16_FLOAT:
            outBpp = 8u;
            return srcFormat;
        case DXGI_FORMAT_R16G16B16A16_TYPELESS:
            outBpp = 8u;
            return DXGI_FORMAT_R16G16B16A16_FLOAT;
        case DXGI_FORMAT_R32G32B32A32_FLOAT:
            outBpp = 16u;
            return srcFormat;
        case DXGI_FORMAT_R32G32B32A32_TYPELESS:
            outBpp = 16u;
            return DXGI_FORMAT_R32G32B32A32_FLOAT;
        case DXGI_FORMAT_R16G16_FLOAT:
            outBpp = 4u;
            return srcFormat;
        case DXGI_FORMAT_R16G16_TYPELESS:
            outBpp = 4u;
            return DXGI_FORMAT_R16G16_FLOAT;
        case DXGI_FORMAT_R32G32_FLOAT:
            outBpp = 8u;
            return srcFormat;
        case DXGI_FORMAT_R32G32_TYPELESS:
            outBpp = 8u;
            return DXGI_FORMAT_R32G32_FLOAT;
        case DXGI_FORMAT_R32_FLOAT:
            outBpp = 4u;
            return srcFormat;
        case DXGI_FORMAT_R32_TYPELESS:
            outBpp = 4u;
            return DXGI_FORMAT_R32_FLOAT;
        case DXGI_FORMAT_R16_FLOAT:
            outBpp = 2u;
            return srcFormat;
        case DXGI_FORMAT_R16_TYPELESS:
            outBpp = 2u;
            return DXGI_FORMAT_R16_FLOAT;
        default:
            outBpp = 0u;
            return DXGI_FORMAT_UNKNOWN;
    }
}

std::string FormatScalar(float v) {
    if (std::isnan(v)) {
        std::uint32_t bits{};
        std::memcpy(&bits, &v, sizeof(bits));
        char buf[24]{};
        std::snprintf(buf, sizeof(buf), "NaN(%08X)", bits);
        return buf;
    }
    if (std::isinf(v)) {
        return v > 0.0f ? "+Inf" : "-Inf";
    }
    char buf[24]{};
    const float av = std::fabs(v);
    if (av == 0.0f) {
        return "0";
    }
    if (av >= 0.001f && av < 100.0f) {
        std::snprintf(buf, sizeof(buf), "%.3f", static_cast<double>(v));
    } else {
        std::snprintf(buf, sizeof(buf), "%.3g", static_cast<double>(v));
    }
    return buf;
}

std::string FormatHalf(std::uint16_t h) {
    const std::uint32_t sign = (h >> 15u) & 1u;
    const std::uint32_t exp = (h >> 10u) & 0x1fu;
    const std::uint32_t mant = h & 0x3ffu;
    if (exp == 31u) {
        if (mant != 0u) {
            char buf[20]{};
            std::snprintf(buf, sizeof(buf), "NaN(%04X)", static_cast<unsigned>(h));
            return buf;
        }
        return sign ? "-Inf" : "+Inf";
    }
    float val = 0.0f;
    if (exp == 0u) {
        val = std::ldexp(static_cast<float>(mant), -24);
    } else {
        val = std::ldexp(static_cast<float>(1024u + mant), static_cast<int>(exp) - 25);
    }
    if (sign) {
        val = -val;
    }
    return FormatScalar(val);
}

std::string FormatFp11(std::uint32_t v) {
    const std::uint32_t exp = (v >> 6u) & 0x1fu;
    const std::uint32_t mant = v & 0x3fu;
    if (exp == 31u) {
        if (mant != 0u) {
            char buf[20]{};
            std::snprintf(buf, sizeof(buf), "NaN(%03X)", static_cast<unsigned>(v));
            return buf;
        }
        return "+Inf";
    }
    float val = 0.0f;
    if (exp == 0u) {
        val = std::ldexp(static_cast<float>(mant), -20);
    } else {
        val = std::ldexp(static_cast<float>(64u + mant), static_cast<int>(exp) - 21);
    }
    return FormatScalar(val);
}

std::string FormatFp10(std::uint32_t v) {
    const std::uint32_t exp = (v >> 5u) & 0x1fu;
    const std::uint32_t mant = v & 0x1fu;
    if (exp == 31u) {
        if (mant != 0u) {
            char buf[20]{};
            std::snprintf(buf, sizeof(buf), "NaN(%03X)", static_cast<unsigned>(v));
            return buf;
        }
        return "+Inf";
    }
    float val = 0.0f;
    if (exp == 0u) {
        val = std::ldexp(static_cast<float>(mant), -19);
    } else {
        val = std::ldexp(static_cast<float>(32u + mant), static_cast<int>(exp) - 20);
    }
    return FormatScalar(val);
}

std::string DecodeSingleTexel(DXGI_FORMAT fmt, const std::byte* data, bool includeAlpha) {
    switch (fmt) {
        case DXGI_FORMAT_R8G8B8A8_UNORM:
        case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
        case DXGI_FORMAT_R8G8B8A8_TYPELESS: {
            std::uint8_t c[4]{};
            std::memcpy(c, data, 4);
            char buf[48]{};
            if (includeAlpha) {
                std::snprintf(buf, sizeof(buf), "%.3f,%.3f,%.3f,%.3f",
                              c[0] / 255.0, c[1] / 255.0, c[2] / 255.0, c[3] / 255.0);
            } else {
                std::snprintf(buf, sizeof(buf), "%.3f,%.3f,%.3f", c[0] / 255.0, c[1] / 255.0, c[2] / 255.0);
            }
            return buf;
        }
        case DXGI_FORMAT_B8G8R8A8_UNORM:
        case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
        case DXGI_FORMAT_B8G8R8A8_TYPELESS: {
            std::uint8_t c[4]{};
            std::memcpy(c, data, 4);
            char buf[48]{};
            if (includeAlpha) {
                std::snprintf(buf, sizeof(buf), "%.3f,%.3f,%.3f,%.3f",
                              c[2] / 255.0, c[1] / 255.0, c[0] / 255.0, c[3] / 255.0);
            } else {
                std::snprintf(buf, sizeof(buf), "%.3f,%.3f,%.3f", c[2] / 255.0, c[1] / 255.0, c[0] / 255.0);
            }
            return buf;
        }
        case DXGI_FORMAT_R10G10B10A2_UNORM:
        case DXGI_FORMAT_R10G10B10A2_TYPELESS: {
            std::uint32_t raw{};
            std::memcpy(&raw, data, 4);
            const double r = (raw & 0x3ffu) / 1023.0;
            const double g = ((raw >> 10u) & 0x3ffu) / 1023.0;
            const double b = ((raw >> 20u) & 0x3ffu) / 1023.0;
            const double a = ((raw >> 30u) & 0x3u) / 3.0;
            char buf[48]{};
            if (includeAlpha) {
                std::snprintf(buf, sizeof(buf), "%.3f,%.3f,%.3f,%.2f", r, g, b, a);
            } else {
                std::snprintf(buf, sizeof(buf), "%.3f,%.3f,%.3f", r, g, b);
            }
            return buf;
        }
        case DXGI_FORMAT_R11G11B10_FLOAT: {
            std::uint32_t raw{};
            std::memcpy(&raw, data, 4);
            return FormatFp11(raw & 0x7ffu) + "," + FormatFp11((raw >> 11u) & 0x7ffu) + "," +
                   FormatFp10((raw >> 22u) & 0x3ffu);
        }
        case DXGI_FORMAT_R16G16B16A16_FLOAT:
        case DXGI_FORMAT_R16G16B16A16_TYPELESS: {
            std::uint16_t h[4]{};
            std::memcpy(h, data, 8);
            std::string s = FormatHalf(h[0]) + "," + FormatHalf(h[1]) + "," + FormatHalf(h[2]);
            if (includeAlpha) {
                s += "," + FormatHalf(h[3]);
            }
            return s;
        }
        case DXGI_FORMAT_R32G32B32A32_FLOAT:
        case DXGI_FORMAT_R32G32B32A32_TYPELESS: {
            float f[4]{};
            std::memcpy(f, data, 16);
            std::string s = FormatScalar(f[0]) + "," + FormatScalar(f[1]) + "," + FormatScalar(f[2]);
            if (includeAlpha) {
                s += "," + FormatScalar(f[3]);
            }
            return s;
        }
        case DXGI_FORMAT_R16G16_FLOAT:
        case DXGI_FORMAT_R16G16_TYPELESS: {
            std::uint16_t h[2]{};
            std::memcpy(h, data, 4);
            return FormatHalf(h[0]) + "," + FormatHalf(h[1]);
        }
        case DXGI_FORMAT_R32G32_FLOAT:
        case DXGI_FORMAT_R32G32_TYPELESS: {
            float f[2]{};
            std::memcpy(f, data, 8);
            return FormatScalar(f[0]) + "," + FormatScalar(f[1]);
        }
        case DXGI_FORMAT_R32_FLOAT:
        case DXGI_FORMAT_R32_TYPELESS: {
            float f{};
            std::memcpy(&f, data, 4);
            return FormatScalar(f);
        }
        case DXGI_FORMAT_R16_FLOAT:
        case DXGI_FORMAT_R16_TYPELESS: {
            std::uint16_t h{};
            std::memcpy(&h, data, 2);
            return FormatHalf(h);
        }
        default:
            return "?";
    }
}

struct ProbeSample {
    FlashProbeStage stage{};
    std::uint32_t eye{};
    bool valid{};
    bool skipped{};
    bool is2x1{};
    char skipReason[32]{};
    DXGI_FORMAT format{DXGI_FORMAT_UNKNOWN};
    std::uint32_t bpp{};
    std::uint32_t width{};
    std::uint32_t height{};
    std::uint16_t mipLevels{};
    std::uint32_t rawState{};
    std::uintptr_t resourceAddr{};
    std::uint32_t slotCount{};
    std::array<std::uint32_t, 3> slots{};
    ComPtr<ID3D12Resource> keepAliveSource;
    ComPtr<IUnknown> listIdentity;
    bool submitted{};
    std::uint64_t fenceValue{};
};

struct ProbeFrame {
    std::uint64_t frameSerial{};
    std::uint32_t windowId{};
    std::uint32_t windowIndex{};
    ULONGLONG createdMs{};
    bool recordingFinished{};
    std::uint32_t expectedP6Mask{};
    std::uint32_t seenP6Mask{};
    std::uint32_t sampleCount{};
    std::array<ProbeSample, kMaxSamplesPerFrame> samples{};
};

struct PendingProbeMarker {
    const void* command{};
    std::uint64_t frameSerial{};
    std::uint32_t eye{};
    FlashProbeStage stage{};
    bool isBoundColor{};
    bool is2x1{};
    const void* targetPtr{};  // expectedSurface (if isBoundColor) or Texture*
    ComPtr<ID3D12Resource> expectedResource;
};

struct DlssEyeDiag {
    std::uint8_t resetNative{};
    std::uint8_t resetFinal{};
    std::uint8_t evalRan{};
    std::uint32_t viewportId{};
    std::uint32_t tagW{};
    std::uint32_t tagH{};
};

struct ProbeState {
    HMODULE game{};
    SRWLOCK lock = SRWLOCK_INIT;
    ComPtr<ID3D12Device> device;
    ComPtr<IUnknown> deviceIdentity;
    ComPtr<ID3D12Resource> readbackBuffer;
    ComPtr<ID3D12Fence> fence;
    std::uint64_t nextFenceValue{1};
    bool deviceRemoved{};

    bool seenAnyPair{};
    const void* lastScene{};
    std::uint64_t lastMonoSkipped{};
    ULONGLONG lastPairTickMs{};
    std::uint32_t windowId{};
    std::uint32_t windowRemaining{};
    std::uint32_t windowIndex{};
    std::uint32_t totalProbedFrames{};
    std::uint64_t activeFrameSerial{};

    std::array<DlssEyeDiag, 2> dlssDiag{};
    std::array<bool, kTotalReadbackSlots> slotUsed{};
    std::array<ProbeFrame, kMaxInFlightFrames> frames{};
    std::array<PendingProbeMarker, kProbeTickets + 1> markers{};
    std::uint8_t nextTicket{1};
};

std::atomic<ProbeState*> gProbeState{};
SRWLOCK gInstallLock = SRWLOCK_INIT;

bool SameDevice(ID3D12DeviceChild* child, const ProbeState& state) noexcept {
    if (!child || !state.deviceIdentity) {
        return false;
    }
    ComPtr<IUnknown> identity;
    return SUCCEEDED(child->GetDevice(IID_PPV_ARGS(identity.GetAddressOf()))) &&
           identity.Get() == state.deviceIdentity.Get();
}

bool SameDeviceDirect(ID3D12Device* dev, const ProbeState& state) noexcept {
    if (!dev || !state.deviceIdentity) {
        return false;
    }
    ComPtr<IUnknown> identity;
    return SUCCEEDED(dev->QueryInterface(IID_PPV_ARGS(identity.GetAddressOf()))) &&
           identity.Get() == state.deviceIdentity.Get();
}

ProbeFrame* FindFrameLocked(ProbeState& state, std::uint64_t frameSerial) noexcept {
    if (frameSerial == 0) {
        return nullptr;
    }
    for (auto& frame : state.frames) {
        if (frame.frameSerial == frameSerial) {
            return &frame;
        }
    }
    return nullptr;
}

std::uint8_t ReserveTicketLocked(ProbeState& state) noexcept {
    for (std::size_t i = 0; i < kProbeTickets; ++i) {
        const auto ticket = state.nextTicket;
        state.nextTicket = ticket == kProbeTickets ? std::uint8_t{1} : static_cast<std::uint8_t>(ticket + 1);
        if (state.markers[ticket].command == nullptr) {
            return ticket;
        }
    }
    return 0;
}

bool AllocateSlotsLocked(ProbeState& state, std::uint32_t count, std::array<std::uint32_t, 3>& outSlots) noexcept {
    std::uint32_t found = 0;
    for (std::uint32_t i = 0; i < kTotalReadbackSlots && found < count; ++i) {
        if (!state.slotUsed[i]) {
            outSlots[found++] = i;
        }
    }
    if (found < count) {
        return false;
    }
    for (std::uint32_t i = 0; i < count; ++i) {
        state.slotUsed[outSlots[i]] = true;
    }
    return true;
}

void ReleaseFrameSlotsLocked(ProbeState& state, ProbeFrame& frame) noexcept {
    for (std::uint32_t i = 0; i < frame.sampleCount; ++i) {
        const auto& sample = frame.samples[i];
        for (std::uint32_t s = 0; s < sample.slotCount; ++s) {
            if (sample.slots[s] < kTotalReadbackSlots) {
                state.slotUsed[sample.slots[s]] = false;
            }
        }
    }
    for (auto& m : state.markers) {
        if (m.command != nullptr && m.frameSerial == frame.frameSerial) {
            m = {};
        }
    }
    frame = {};
}

bool EnsureReadbackPoolLocked(ProbeState& state, ID3D12CommandQueue* queue, ID3D12Device* device) noexcept {
    if (!queue || !device) {
        return false;
    }
    ComPtr<IUnknown> devId;
    if (FAILED(device->QueryInterface(IID_PPV_ARGS(devId.GetAddressOf()))) || !devId) {
        return false;
    }
    if (state.device && state.deviceIdentity.Get() == devId.Get() && state.readbackBuffer && state.fence) {
        return !state.deviceRemoved;
    }
    // Reset pool for new device.
    for (auto& frame : state.frames) {
        ReleaseFrameSlotsLocked(state, frame);
    }
    state.slotUsed.fill(false);
    state.device.Reset();
    state.deviceIdentity.Reset();
    state.readbackBuffer.Reset();
    state.fence.Reset();
    state.deviceRemoved = false;

    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_READBACK;
    const auto node = queue->GetDesc().NodeMask;
    heap.CreationNodeMask = node == 0 ? 1u : node;
    heap.VisibleNodeMask = heap.CreationNodeMask;

    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Width = static_cast<UINT64>(kTotalReadbackSlots) * kReadbackSlotBytes;
    desc.Height = 1;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.Format = DXGI_FORMAT_UNKNOWN;
    desc.SampleDesc.Count = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

    ComPtr<ID3D12Resource> buffer;
    ComPtr<ID3D12Fence> fence;
    if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
                                               D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                               IID_PPV_ARGS(buffer.GetAddressOf()))) ||
        FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(fence.GetAddressOf())))) {
        return false;
    }

    state.device = device;
    state.deviceIdentity = std::move(devId);
    state.readbackBuffer = std::move(buffer);
    state.fence = std::move(fence);
    state.nextFenceValue = 1;
    return true;
}

void RecordSampleCopyLocked(ProbeState& state, ProbeFrame& frame, std::uint32_t eye,
                            FlashProbeStage stage, ID3D12GraphicsCommandList* list,
                            ID3D12Resource* resource, D3D12_RESOURCE_STATES beforeState,
                            bool hasState, bool isAlias, bool is2x1, const char* failReason) noexcept {
    if (frame.sampleCount >= kMaxSamplesPerFrame) {
        return;
    }
    auto& sample = frame.samples[frame.sampleCount++];
    sample = {};
    sample.stage = stage;
    sample.eye = eye;
    sample.valid = true;
    sample.is2x1 = is2x1;
    sample.rawState = static_cast<std::uint32_t>(beforeState);
    sample.resourceAddr = reinterpret_cast<std::uintptr_t>(resource);

    auto markSkip = [&](const char* reason) {
        sample.skipped = true;
        std::snprintf(sample.skipReason, sizeof(sample.skipReason), "%s", reason);
    };

    if (failReason != nullptr) {
        markSkip(failReason);
        return;
    }
    if (state.deviceRemoved || !state.readbackBuffer || !state.fence || !list || !resource) {
        markSkip("noPool");
        return;
    }
    if (list->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT || !SameDevice(list, state) ||
        !SameDevice(resource, state)) {
        markSkip("devMismatch");
        return;
    }

    const auto desc = resource->GetDesc();
    sample.format = desc.Format;
    sample.width = static_cast<std::uint32_t>(std::min<UINT64>(desc.Width, UINT32_MAX));
    sample.height = desc.Height;
    sample.mipLevels = desc.MipLevels;

    if (!hasState) {
        markSkip("noState");
        return;
    }
    if (!CanProbeCopyFrom(beforeState)) {
        char buf[32]{};
        std::snprintf(buf, sizeof(buf), "st(%#x)", static_cast<unsigned>(beforeState));
        markSkip(buf);
        return;
    }
    if (desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || desc.DepthOrArraySize != 1 ||
        desc.SampleDesc.Count != 1 || desc.Width == 0 || desc.Height == 0) {
        char buf[32]{};
        std::snprintf(buf, sizeof(buf), "dim(%u,m%u,s%u)", static_cast<unsigned>(desc.Dimension),
                      static_cast<unsigned>(desc.MipLevels), static_cast<unsigned>(desc.SampleDesc.Count));
        markSkip(buf);
        return;
    }
    if (desc.MipLevels > 1 && isAlias) {
        char buf[32]{};
        std::snprintf(buf, sizeof(buf), "aliasMip(%u)", static_cast<unsigned>(desc.MipLevels));
        markSkip(buf);
        return;
    }

    std::uint32_t bpp{};
    const auto copyFmt = ResolveCopyFormat(desc.Format, bpp);
    if (copyFmt == DXGI_FORMAT_UNKNOWN || bpp == 0u) {
        char buf[32]{};
        std::snprintf(buf, sizeof(buf), "fmt(%u)", static_cast<unsigned>(desc.Format));
        markSkip(buf);
        return;
    }
    sample.bpp = bpp;

    ComPtr<IUnknown> listId;
    if (FAILED(list->QueryInterface(IID_PPV_ARGS(listId.GetAddressOf()))) || !listId) {
        markSkip("noListId");
        return;
    }

    const std::uint32_t copyCount = is2x1 ? 1u : 3u;
    if (!AllocateSlotsLocked(state, copyCount, sample.slots)) {
        markSkip("noSlots");
        return;
    }
    sample.slotCount = copyCount;

    const UINT subresource = (desc.MipLevels == 1 && desc.DepthOrArraySize == 1)
                                 ? D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES
                                 : 0u;
    const bool needTransition = (beforeState & D3D12_RESOURCE_STATE_COPY_SOURCE) == 0;
    if (needTransition) {
        D3D12_RESOURCE_BARRIER barrier{};
        barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barrier.Transition = {resource, subresource, beforeState, D3D12_RESOURCE_STATE_COPY_SOURCE};
        list->ResourceBarrier(1, &barrier);
    }

    D3D12_TEXTURE_COPY_LOCATION srcLoc{};
    srcLoc.pResource = resource;
    srcLoc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    srcLoc.SubresourceIndex = 0;

    if (is2x1) {
        const UINT copyW = static_cast<UINT>(std::min<UINT64>(desc.Width, 2u));
        D3D12_TEXTURE_COPY_LOCATION dstLoc{};
        dstLoc.pResource = state.readbackBuffer.Get();
        dstLoc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        dstLoc.PlacedFootprint.Offset = static_cast<UINT64>(sample.slots[0]) * kReadbackSlotBytes;
        dstLoc.PlacedFootprint.Footprint.Format = copyFmt;
        dstLoc.PlacedFootprint.Footprint.Width = copyW;
        dstLoc.PlacedFootprint.Footprint.Height = 1;
        dstLoc.PlacedFootprint.Footprint.Depth = 1;
        dstLoc.PlacedFootprint.Footprint.RowPitch = static_cast<UINT>(kReadbackRowPitch);
        const D3D12_BOX box{0, 0, 0, copyW, 1, 1};
        list->CopyTextureRegion(&dstLoc, 0, 0, 0, &srcLoc, &box);
    } else {
        const UINT w = static_cast<UINT>(desc.Width);
        const UINT h = desc.Height;
        const std::array<std::pair<UINT, UINT>, 3> coords{{
            {w / 2u, std::min(h - 1u, h / 8u)},
            {w / 2u, h / 2u},
            {std::min(w - 1u, (w * 3u) / 4u), std::min(h - 1u, (h * 3u) / 4u)},
        }};
        for (std::uint32_t i = 0; i < 3u; ++i) {
            D3D12_TEXTURE_COPY_LOCATION dstLoc{};
            dstLoc.pResource = state.readbackBuffer.Get();
            dstLoc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            dstLoc.PlacedFootprint.Offset = static_cast<UINT64>(sample.slots[i]) * kReadbackSlotBytes;
            dstLoc.PlacedFootprint.Footprint.Format = copyFmt;
            dstLoc.PlacedFootprint.Footprint.Width = 1;
            dstLoc.PlacedFootprint.Footprint.Height = 1;
            dstLoc.PlacedFootprint.Footprint.Depth = 1;
            dstLoc.PlacedFootprint.Footprint.RowPitch = static_cast<UINT>(kReadbackRowPitch);
            const D3D12_BOX box{coords[i].first, coords[i].second, 0,
                                coords[i].first + 1u, coords[i].second + 1u, 1};
            list->CopyTextureRegion(&dstLoc, 0, 0, 0, &srcLoc, &box);
        }
    }

    if (needTransition) {
        D3D12_RESOURCE_BARRIER barrier{};
        barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barrier.Transition = {resource, subresource, D3D12_RESOURCE_STATE_COPY_SOURCE, beforeState};
        list->ResourceBarrier(1, &barrier);
    }

    sample.keepAliveSource = resource;
    sample.listIdentity = std::move(listId);
}

void OnProbeMarker(const void* command, std::uint8_t ticket, void* decoder,
                   ID3D12GraphicsCommandList* list) noexcept {
    auto* state = gProbeState.load(std::memory_order_acquire);
    if (state == nullptr || ticket == 0 || command == nullptr || list == nullptr) {
        return;
    }

    ScopeLock lock(state->lock);
    auto& entry = state->markers[ticket];
    if (entry.command != command) {
        return;
    }
    const auto marker = std::exchange(entry, {});
    auto* frame = FindFrameLocked(*state, marker.frameSerial);
    if (frame == nullptr || !state->device) {
        return;
    }

    if (marker.isBoundColor) {
        const void* actualSurface{};
        auto bound = ReadKatanaProbeBoundColorTarget(state->game, decoder, state->device.Get(),
                                                     marker.targetPtr, &actualSurface);
        if (!bound) {
            char reason[32]{};
            std::snprintf(reason, sizeof(reason), "unbound(%p)", actualSurface);
            RecordSampleCopyLocked(*state, *frame, marker.eye, marker.stage, list, nullptr,
                                   D3D12_RESOURCE_STATE_COMMON, false, false, false, reason);
            return;
        }
        RecordSampleCopyLocked(*state, *frame, marker.eye, marker.stage, list, bound->resource.Get(),
                               bound->recordedState, bound->hasState, bound->isAlias, false, nullptr);
    } else {
        auto tex = ReadKatanaProbeTexture(state->game, marker.targetPtr, state->device.Get());
        if (!tex) {
            RecordSampleCopyLocked(*state, *frame, marker.eye, marker.stage, list, nullptr,
                                   D3D12_RESOURCE_STATE_COMMON, false, false, marker.is2x1, "badTex");
            return;
        }
        if (marker.expectedResource && tex->resource.Get() != marker.expectedResource.Get()) {
            RecordSampleCopyLocked(*state, *frame, marker.eye, marker.stage, list, tex->resource.Get(),
                                   tex->recordedState, tex->hasState, tex->isAlias, marker.is2x1, "resChanged");
            return;
        }
        RecordSampleCopyLocked(*state, *frame, marker.eye, marker.stage, list, tex->resource.Get(),
                               tex->recordedState, tex->hasState, tex->isAlias, marker.is2x1, nullptr);
    }
}

std::string DescribeTextureMetaLocked(const ProbeState& state, const void* texture) {
    if (!texture || !state.device) {
        return "null";
    }
    auto res = ReadKatanaProbeTexture(state.game, texture, state.device.Get());
    if (!res || !res->resource) {
        char buf[32]{};
        std::snprintf(buf, sizeof(buf), "%p(bad)", texture);
        return buf;
    }
    const auto d = res->resource->GetDesc();
    char buf[80]{};
    std::snprintf(buf, sizeof(buf), "%p(f%u,%llux%ux%u,st%#x)", texture,
                  static_cast<unsigned>(d.Format), static_cast<unsigned long long>(d.Width),
                  static_cast<unsigned>(d.Height), static_cast<unsigned>(d.DepthOrArraySize),
                  static_cast<unsigned>(res->recordedState));
    return buf;
}

std::string FormatSampleValue(const ProbeSample& s, const std::byte* mappedBase, std::uint64_t completedFence) {
    char hdr[96]{};
    if (s.skipped) {
        std::snprintf(hdr, sizeof(hdr), "%s=SKIP(%s,f%u,%ux%u,st%#x)", StageName(s.stage), s.skipReason,
                      static_cast<unsigned>(s.format), s.width, s.height, s.rawState);
        return hdr;
    }
    if (!s.submitted || completedFence < s.fenceValue || mappedBase == nullptr) {
        std::snprintf(hdr, sizeof(hdr), "%s=UNFIN(sub=%u,f%u,%ux%u,st%#x)", StageName(s.stage),
                      static_cast<unsigned>(s.submitted), static_cast<unsigned>(s.format),
                      s.width, s.height, s.rawState);
        return hdr;
    }
    const bool showAlpha = s.stage == FlashProbeStage::P2_Ea2Pre || s.stage == FlashProbeStage::P3_Ea2Post ||
                           s.stage == FlashProbeStage::P6_PreHdr3Eye || s.stage == FlashProbeStage::P7_HudBlack ||
                           s.stage == FlashProbeStage::P7_HudGray;
    if (s.is2x1) {
        const auto* base = mappedBase + static_cast<std::size_t>(s.slots[0]) * kReadbackSlotBytes;
        const std::string t0 = DecodeSingleTexel(s.format, base, true);
        const std::string t1 = s.width >= 2u ? DecodeSingleTexel(s.format, base + s.bpp, true) : "-";
        std::snprintf(hdr, sizeof(hdr), "%s[f%u,%ux%u,st%#x]=(%s|%s)", StageName(s.stage),
                      static_cast<unsigned>(s.format), s.width, s.height, s.rawState,
                      t0.c_str(), t1.c_str());
        return hdr;
    }
    const auto* p0 = mappedBase + static_cast<std::size_t>(s.slots[0]) * kReadbackSlotBytes;
    const auto* p1 = mappedBase + static_cast<std::size_t>(s.slots[1]) * kReadbackSlotBytes;
    const auto* p2 = mappedBase + static_cast<std::size_t>(s.slots[2]) * kReadbackSlotBytes;
    std::string out;
    std::snprintf(hdr, sizeof(hdr), "%s[f%u,%ux%u,st%#x]=", StageName(s.stage),
                  static_cast<unsigned>(s.format), s.width, s.height, s.rawState);
    out = hdr;
    out += "S(" + DecodeSingleTexel(s.format, p0, showAlpha) + ")";
    out += "M(" + DecodeSingleTexel(s.format, p1, showAlpha) + ")";
    out += "L(" + DecodeSingleTexel(s.format, p2, showAlpha) + ")";
    return out;
}

bool HasPendingMarkersForFrameLocked(const ProbeState& state, std::uint64_t frameSerial) noexcept {
    for (const auto& m : state.markers) {
        if (m.command != nullptr && m.frameSerial == frameSerial) {
            return true;
        }
    }
    return false;
}

void FlushFrameLinesLocked(ProbeState& state, ProbeFrame& frame, std::uint64_t completedFence,
                           std::vector<std::string>& outLines) {
    const std::byte* mappedBase = nullptr;
    bool mapped = false;
    if (state.readbackBuffer && !state.deviceRemoved) {
        const D3D12_RANGE readRange{0, static_cast<SIZE_T>(kTotalReadbackSlots) * kReadbackSlotBytes};
        void* ptr{};
        if (SUCCEEDED(state.readbackBuffer->Map(0, &readRange, &ptr)) && ptr != nullptr) {
            mappedBase = static_cast<const std::byte*>(ptr);
            mapped = true;
        }
    }

    auto emitEyeLines = [&](std::uint32_t eye) {
        std::string g1;
        std::string g2;
        std::string g3;
        for (std::uint32_t i = 0; i < frame.sampleCount; ++i) {
            const auto& s = frame.samples[i];
            if (!s.valid || s.eye != eye || s.stage == FlashProbeStage::P7_HudBlack ||
                s.stage == FlashProbeStage::P7_HudGray) {
                continue;
            }
            const std::string item = FormatSampleValue(s, mappedBase, completedFence);
            const auto sv = static_cast<std::uint8_t>(s.stage);
            auto& target = sv <= static_cast<std::uint8_t>(FlashProbeStage::P1_DlssOut)
                               ? g1
                               : (sv <= static_cast<std::uint8_t>(FlashProbeStage::P4_PostLensScene) ? g2 : g3);
            if (!target.empty()) {
                target += " ";
            }
            target += item;
        }
        char prefix[80]{};
        if (!g1.empty()) {
            std::snprintf(prefix, sizeof(prefix), "[FLASH-PROBE] W%u#%u F=%llu E=%u GPU1 ",
                          frame.windowId, frame.windowIndex,
                          static_cast<unsigned long long>(frame.frameSerial), eye);
            outLines.push_back(std::string(prefix) + g1);
        }
        if (!g2.empty()) {
            std::snprintf(prefix, sizeof(prefix), "[FLASH-PROBE] W%u#%u F=%llu E=%u GPU2 ",
                          frame.windowId, frame.windowIndex,
                          static_cast<unsigned long long>(frame.frameSerial), eye);
            outLines.push_back(std::string(prefix) + g2);
        }
        if (!g3.empty()) {
            std::snprintf(prefix, sizeof(prefix), "[FLASH-PROBE] W%u#%u F=%llu E=%u GPU3 ",
                          frame.windowId, frame.windowIndex,
                          static_cast<unsigned long long>(frame.frameSerial), eye);
            outLines.push_back(std::string(prefix) + g3);
        }
    };

    emitEyeLines(0u);
    emitEyeLines(1u);

    std::string hud;
    for (std::uint32_t i = 0; i < frame.sampleCount; ++i) {
        const auto& s = frame.samples[i];
        if (!s.valid || (s.stage != FlashProbeStage::P7_HudBlack && s.stage != FlashProbeStage::P7_HudGray)) {
            continue;
        }
        if (!hud.empty()) {
            hud += " ";
        }
        hud += FormatSampleValue(s, mappedBase, completedFence);
    }
    if (!hud.empty()) {
        char prefix[80]{};
        std::snprintf(prefix, sizeof(prefix), "[FLASH-PROBE] W%u#%u F=%llu HUD ",
                      frame.windowId, frame.windowIndex,
                      static_cast<unsigned long long>(frame.frameSerial));
        outLines.push_back(std::string(prefix) + hud);
    }

    if (mapped) {
        const D3D12_RANGE emptyWrite{0, 0};
        state.readbackBuffer->Unmap(0, &emptyWrite);
    }
    ReleaseFrameSlotsLocked(state, frame);
}

}  // namespace

bool InstallKatanaFlashProbe(HMODULE game) noexcept {
    if (game == nullptr) {
        return false;
    }
    ScopeLock lock(gInstallLock);
    if (const auto* existing = gProbeState.load(std::memory_order_acquire)) {
        return existing->game == game;
    }
    std::unique_ptr<ProbeState> state(new (std::nothrow) ProbeState{});
    if (!state) {
        return false;
    }
    state->game = game;
    SetKatanaProbeMarkerCallback(&OnProbeMarker);
    gProbeState.store(state.release(), std::memory_order_release);
    Log("[FLASH-PROBE] Installed 12-stage GPU+CPU diagnostic probe (0xD8 channel, zero interference).");
    return true;
}

bool BeginKatanaFlashProbeFrame(const KatanaNativeViewPair& pair, std::uint64_t monoSkipped) noexcept {
    try {
    auto* state = gProbeState.load(std::memory_order_acquire);
    if (state == nullptr || pair.frameSerial == 0) {
        return false;
    }

    DrainKatanaFlashProbe();

    // Fetch queue/device outside probeLock to avoid lock-order inversion with GameSession.
    const auto targets = GetKatanaEyeTargets(pair);
    ComPtr<ID3D12Device> device;
    if (targets && targets->queue) {
        targets->queue->GetDevice(IID_PPV_ARGS(device.GetAddressOf()));
    }

    std::string headerLine;
    bool active = false;
    {
        ScopeLock lock(state->lock);
        const ULONGLONG nowMs = GetTickCount64();
        const ULONGLONG gapMs = state->seenAnyPair && nowMs >= state->lastPairTickMs
                                    ? (nowMs - state->lastPairTickMs)
                                    : 0ull;
        const char* triggerReason = nullptr;
        if (!state->seenAnyPair) {
            triggerReason = "init";
        } else if (pair.scene != state->lastScene) {
            triggerReason = "scene";
        } else if (monoSkipped >= state->lastMonoSkipped + 2ull) {
            triggerReason = "monoSkip";
        } else if (gapMs >= kGapTriggerMs) {
            triggerReason = "gap";
        }

        const auto prevMonoSkipped = state->lastMonoSkipped;
        state->seenAnyPair = true;
        state->lastScene = pair.scene;
        state->lastMonoSkipped = monoSkipped;
        state->lastPairTickMs = nowMs;
        state->activeFrameSerial = 0;
        state->dlssDiag = {};

        if (triggerReason != nullptr && state->totalProbedFrames < kMaxSessionProbedFrames) {
            ++state->windowId;
            state->windowRemaining = kWindowLength;
            state->windowIndex = 0;
            char buf[256]{};
            std::snprintf(buf, sizeof(buf),
                          "[FLASH-PROBE] WINDOW W%u reason=%s F=%llu scene=%p monoSkip=%llu(+%llu) gapMs=%llu",
                          state->windowId, triggerReason, static_cast<unsigned long long>(pair.frameSerial),
                          pair.scene, static_cast<unsigned long long>(monoSkipped),
                          static_cast<unsigned long long>(monoSkipped >= prevMonoSkipped ? monoSkipped - prevMonoSkipped : 0ull),
                          static_cast<unsigned long long>(gapMs));
            headerLine = buf;
        }

        if (state->windowRemaining > 0u && state->totalProbedFrames < kMaxSessionProbedFrames &&
            targets && targets->queue && device &&
            EnsureReadbackPoolLocked(*state, targets->queue.Get(), device.Get())) {
            ProbeFrame* slot = nullptr;
            for (auto& f : state->frames) {
                if (f.frameSerial == 0) {
                    slot = &f;
                    break;
                }
            }
            if (slot != nullptr) {
                --state->windowRemaining;
                ++state->windowIndex;
                ++state->totalProbedFrames;
                *slot = {};
                slot->frameSerial = pair.frameSerial;
                slot->windowId = state->windowId;
                slot->windowIndex = state->windowIndex;
                slot->createdMs = nowMs;
                state->activeFrameSerial = pair.frameSerial;
                active = true;
            }
        }
    }

    if (!headerLine.empty()) {
        Log(headerLine.c_str());
    }
    return active;
    } catch (...) {
        return false;
    }
}

void ExpectKatanaFlashProbeEyeCapture(std::uint64_t frameSerial, std::uint32_t eye) noexcept {
    auto* state = gProbeState.load(std::memory_order_acquire);
    if (state == nullptr || frameSerial == 0 || eye >= 2u) {
        return;
    }
    ScopeLock lock(state->lock);
    if (auto* frame = FindFrameLocked(*state, frameSerial)) {
        frame->expectedP6Mask |= 1u << eye;
    }
}

bool IsKatanaFlashProbeFrameActive(std::uint64_t frameSerial) noexcept {
    auto* state = gProbeState.load(std::memory_order_acquire);
    if (state == nullptr || frameSerial == 0) {
        return false;
    }
    ScopeLock lock(state->lock);
    return FindFrameLocked(*state, frameSerial) != nullptr;
}

void EndKatanaFlashProbeRecording(std::uint64_t frameSerial) noexcept {
    auto* state = gProbeState.load(std::memory_order_acquire);
    if (state == nullptr || frameSerial == 0) {
        return;
    }
    {
        ScopeLock lock(state->lock);
        if (auto* frame = FindFrameLocked(*state, frameSerial)) {
            frame->recordingFinished = true;
        }
        if (state->activeFrameSerial == frameSerial) {
            state->activeFrameSerial = 0;
        }
    }
    DrainKatanaFlashProbe();
}

void MarkKatanaFlashProbeBoundColor(std::uint64_t frameSerial, std::uint32_t eye,
                                    FlashProbeStage stage, void* writer,
                                    const void* expectedSurface) noexcept {
    auto* state = gProbeState.load(std::memory_order_acquire);
    if (state == nullptr || frameSerial == 0 || writer == nullptr) {
        return;
    }
    ScopeLock lock(state->lock);
    if (FindFrameLocked(*state, frameSerial) == nullptr) {
        return;
    }
    const auto ticket = ReserveTicketLocked(*state);
    if (ticket == 0) {
        return;
    }
    const auto* command = AppendKatanaProbeMarker(writer, ticket);
    if (command == nullptr) {
        return;
    }
    state->markers[ticket] = {command, frameSerial, eye, stage, true, false, expectedSurface, {}};
}

void MarkKatanaFlashProbeTexture(std::uint64_t frameSerial, std::uint32_t eye,
                                 FlashProbeStage stage, void* writer,
                                 const void* texture, bool is2x1) noexcept {
    auto* state = gProbeState.load(std::memory_order_acquire);
    if (state == nullptr || frameSerial == 0 || writer == nullptr || texture == nullptr) {
        return;
    }
    ScopeLock lock(state->lock);
    if (FindFrameLocked(*state, frameSerial) == nullptr || !state->device) {
        return;
    }
    // Pin the COM ID3D12Resource* on the writer thread so it cannot be freed before decode.
    auto preview = ReadKatanaProbeTexture(state->game, texture, state->device.Get());
    ComPtr<ID3D12Resource> expectedRes = preview ? preview->resource : nullptr;

    const auto ticket = ReserveTicketLocked(*state);
    if (ticket == 0) {
        return;
    }
    const auto* command = AppendKatanaProbeMarker(writer, ticket);
    if (command == nullptr) {
        return;
    }
    state->markers[ticket] = {command, frameSerial, eye, stage, false, is2x1, texture, std::move(expectedRes)};
}

void RecordKatanaFlashProbeDirectCopy(std::uint64_t frameSerial, std::uint32_t eye,
                                      FlashProbeStage stage, ID3D12GraphicsCommandList* list,
                                      ID3D12Resource* resource, D3D12_RESOURCE_STATES currentState,
                                      ID3D12Device* device) noexcept {
    auto* state = gProbeState.load(std::memory_order_acquire);
    if (state == nullptr || frameSerial == 0 || list == nullptr || resource == nullptr || device == nullptr) {
        return;
    }
    ScopeLock lock(state->lock);
    auto* frame = FindFrameLocked(*state, frameSerial);
    if (frame == nullptr || !SameDeviceDirect(device, *state)) {
        return;
    }
    if (stage == FlashProbeStage::P6_PreHdr3Eye && eye < 2u) {
        frame->seenP6Mask |= 1u << eye;
    }
    RecordSampleCopyLocked(*state, *frame, eye, stage, list, resource, currentState,
                           true, false, false, nullptr);
}

void RecordKatanaFlashProbeDlssReset(std::uint32_t eye, bool nativeReset, bool finalReset) noexcept {
    auto* state = gProbeState.load(std::memory_order_acquire);
    if (state == nullptr || eye >= 2u) {
        return;
    }
    ScopeLock lock(state->lock);
    if (state->activeFrameSerial == 0) {
        return;
    }
    state->dlssDiag[eye].resetNative = nativeReset ? 1u : 0u;
    state->dlssDiag[eye].resetFinal = finalReset ? 1u : 0u;
}

void RecordKatanaFlashProbeDlssEval(std::uint32_t eye, std::uint32_t viewportId,
                                    std::uint32_t tagW, std::uint32_t tagH) noexcept {
    auto* state = gProbeState.load(std::memory_order_acquire);
    if (state == nullptr || eye >= 2u) {
        return;
    }
    ScopeLock lock(state->lock);
    if (state->activeFrameSerial == 0) {
        return;
    }
    state->dlssDiag[eye].evalRan = 1u;
    state->dlssDiag[eye].viewportId = viewportId;
    state->dlssDiag[eye].tagW = tagW;
    state->dlssDiag[eye].tagH = tagH;
}

void CommitKatanaFlashProbeCpu(std::uint64_t frameSerial, const FlashProbeEyeCpu& cpu) noexcept {
    try {
    auto* state = gProbeState.load(std::memory_order_acquire);
    if (state == nullptr || frameSerial == 0 || cpu.eye >= 2u) {
        return;
    }
    std::string line1;
    std::string line2;
    {
        ScopeLock lock(state->lock);
        const auto* frame = FindFrameLocked(*state, frameSerial);
        if (frame == nullptr) {
            return;
        }
        const auto dlss = state->dlssDiag[cpu.eye];
        const std::string hdrLutMeta = DescribeTextureMetaLocked(*state, cpu.hdrLutTex);
        const std::string ldrLutMeta = DescribeTextureMetaLocked(*state, cpu.ldrLutTex);
        const std::string ea2PreMeta = DescribeTextureMetaLocked(*state, cpu.ea2TexPre);
        const std::string ea2PostMeta = DescribeTextureMetaLocked(*state, cpu.ea2TexPost);

        char buf1[640]{};
        std::snprintf(buf1, sizeof(buf1),
                      "[FLASH-PROBE] W%u#%u F=%llu E=%u CPU1 skip780=%d clr=%u docc=%u view=%u app=%u/%u "
                      "lens=%u/%u mode=%u fe=%u/%u/%u f80=%u a0c=%u a4d50=%u ea2Act=%u "
                      "dlss(rst=%u/%u run=%u vp=%u %ux%u) sky=%u cld=%d ent=%u",
                      frame->windowId, frame->windowIndex, static_cast<unsigned long long>(frameSerial), cpu.eye,
                      cpu.checkSkip780, static_cast<unsigned>(cpu.sceneClearState),
                      static_cast<unsigned>(cpu.directOccCleared), static_cast<unsigned>(cpu.viewAccepted),
                      static_cast<unsigned>(cpu.applyEntered), static_cast<unsigned>(cpu.applyExecuted),
                      static_cast<unsigned>(cpu.lensEntered), static_cast<unsigned>(cpu.lensRet),
                      cpu.lensMode, cpu.applyFirstExecParam, static_cast<unsigned>(cpu.nativeFirstExec),
                      static_cast<unsigned>(cpu.forcedFirstExec), static_cast<unsigned>(cpu.applyFlag80),
                      cpu.applyArg0C, static_cast<unsigned>(cpu.apply4D50), static_cast<unsigned>(cpu.ea2Action),
                      static_cast<unsigned>(dlss.resetNative), static_cast<unsigned>(dlss.resetFinal),
                      static_cast<unsigned>(dlss.evalRan), dlss.viewportId, dlss.tagW, dlss.tagH,
                      cpu.skyResult, cpu.cloudPhase, cpu.worldEntries);
        line1 = buf1;

        char buf2[640]{};
        std::snprintf(buf2, sizeof(buf2),
                      "[FLASH-PROBE] W%u#%u F=%llu E=%u CPU2 dt=%.4f lum=%.4g expS=%.4g appExp=%.4g tm=%.4g "
                      "div88=%.4g uExp=%.4g pre=%p dOut=%p surf=%p ea2Pre=%s ea2Post=%s hdrLut=%s ldrLut=%s",
                      frame->windowId, frame->windowIndex, static_cast<unsigned long long>(frameSerial), cpu.eye,
                      static_cast<double>(cpu.applyDeltaTime), static_cast<double>(cpu.primaryLum),
                      static_cast<double>(cpu.primaryExpScale), static_cast<double>(cpu.applyExpMult),
                      static_cast<double>(cpu.toneMapScale), static_cast<double>(cpu.applyExpDiv88),
                      static_cast<double>(cpu.userExpScale), cpu.preDlssTex, cpu.dlssOutTex, cpu.postApplySurface,
                      ea2PreMeta.c_str(), ea2PostMeta.c_str(), hdrLutMeta.c_str(), ldrLutMeta.c_str());
        line2 = buf2;
    }

    if (!line1.empty()) {
        Log(line1.c_str());
    }
    if (!line2.empty()) {
        Log(line2.c_str());
    }
    } catch (...) {
    }
}

void ConfirmKatanaFlashProbe(ID3D12CommandQueue* queue, ID3D12CommandList* list) noexcept {
    auto* state = gProbeState.load(std::memory_order_acquire);
    if (state == nullptr || queue == nullptr || list == nullptr) {
        return;
    }
    ScopeLock lock(state->lock);
    if (!state->fence || state->deviceRemoved || !SameDevice(queue, *state)) {
        return;
    }
    ComPtr<IUnknown> listId;
    bool matched = false;
    std::uint64_t assignedFence = 0;

    for (auto& frame : state->frames) {
        if (frame.frameSerial == 0) {
            continue;
        }
        for (std::uint32_t i = 0; i < frame.sampleCount; ++i) {
            auto& sample = frame.samples[i];
            if (!sample.valid || sample.skipped || sample.submitted || !sample.listIdentity) {
                continue;
            }
            if (!listId && FAILED(list->QueryInterface(IID_PPV_ARGS(listId.GetAddressOf())))) {
                return;
            }
            if (sample.listIdentity.Get() != listId.Get()) {
                continue;
            }
            if (!matched) {
                const auto val = state->nextFenceValue++;
                if (FAILED(queue->Signal(state->fence.Get(), val))) {
                    return;
                }
                assignedFence = val;
                matched = true;
            }
            sample.submitted = true;
            sample.fenceValue = assignedFence;
            sample.listIdentity.Reset();
        }
    }
}

void DrainKatanaFlashProbe() noexcept {
    try {
    auto* state = gProbeState.load(std::memory_order_acquire);
    if (state == nullptr) {
        return;
    }
    std::vector<std::string> lines;
    {
        ScopeLock lock(state->lock);
        if (!state->fence) {
            return;
        }
        const std::uint64_t completed = state->fence->GetCompletedValue();
        if (completed == UINT64_MAX) {
            state->deviceRemoved = true;
        }
        const ULONGLONG nowMs = GetTickCount64();

        for (auto& frame : state->frames) {
            if (frame.frameSerial == 0) {
                continue;
            }
            const bool stale = nowMs >= frame.createdMs && (nowMs - frame.createdMs) >= kFrameStaleTimeoutMs;
            if (!stale) {
                if (!frame.recordingFinished ||
                    (frame.seenP6Mask & frame.expectedP6Mask) != frame.expectedP6Mask ||
                    HasPendingMarkersForFrameLocked(*state, frame.frameSerial)) {
                    continue;
                }
                bool allDone = true;
                for (std::uint32_t i = 0; i < frame.sampleCount; ++i) {
                    const auto& s = frame.samples[i];
                    if (s.valid && !s.skipped && (!s.submitted || completed < s.fenceValue)) {
                        allDone = false;
                        break;
                    }
                }
                if (!allDone) {
                    continue;
                }
            }
            FlushFrameLinesLocked(*state, frame, completed, lines);
        }
    }

    for (const auto& line : lines) {
        Log(line.c_str());
    }
    } catch (...) {
    }
}

}  // namespace dwvr
