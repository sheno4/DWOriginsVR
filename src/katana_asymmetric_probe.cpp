#include "katana_asymmetric_probe.hpp"

#include "katana_eye_output.hpp"
#include "katana_native_views_internal.hpp"
#include "katana_stereo_state.hpp"
#include "log.hpp"

#include <safetyhook.hpp>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <limits>
#include <memory>
#include <numbers>
#include <unordered_map>
#include <utility>
#include <vector>

namespace dwvr {
namespace {

using Microsoft::WRL::ComPtr;
using namespace asym_probe;

constexpr std::size_t kBeforeWorldNodeRva = 0x1c54a51;
constexpr std::size_t kCameraUpdateRva = 0x23bf030;
constexpr std::size_t kBuildProjectionRva = 0x23bfcf0;
constexpr std::size_t kMatrixPerspectiveFovRhRva = 0x197b160;
constexpr std::size_t kChildStackOffset = 0xd0;
constexpr std::size_t kDrsRectOffset = 0x1e88;
constexpr std::uint32_t kApplyFileIndex = 319u;

constexpr std::uint64_t kReadbackBufferBytes = 64ull * 1024ull * 1024ull;  // 64 MB temporary system RAM per mode
constexpr std::uint32_t kMaxMarkersPerEye = 110u;
constexpr std::size_t kMarkerTickets = 255u;
constexpr std::size_t kMaxCpuCallers = 128u;
constexpr std::uint64_t kGpuWaitTimeoutMs = 4000u;

constexpr std::uint8_t kBeforeWorldNodeBytes[]{
    0x49, 0x8b, 0x8f, 0xf0, 0x00, 0x00, 0x00, 0x48, 0x8b, 0x01, 0xff, 0x90, 0xd8, 0x00, 0x00, 0x00,
};
constexpr std::uint8_t kCameraUpdateBytes[]{
    0x48, 0x89, 0x5c, 0x24, 0x08, 0x57, 0x48, 0x83, 0xec, 0x20, 0x32, 0xc0, 0x41, 0x0f, 0xb6, 0xf8,
};
constexpr std::uint8_t kBuildProjectionBytes[]{
    0x40, 0x53, 0x48, 0x83, 0xec, 0x50, 0xf6, 0x81, 0x58, 0x01, 0x00, 0x00, 0x01, 0x48, 0x8b, 0xd9,
};
constexpr std::uint8_t kMatrixPerspectiveFovRhBytes[]{
    0xf6, 0x44, 0x24, 0x30, 0x02, 0xf3, 0x0f, 0x10, 0x25, 0xbb, 0x6c, 0xc3, 0x01, 0xf3, 0x0f, 0x10,
};

struct ScopeLock {
    explicit ScopeLock(SRWLOCK& lock) noexcept : lock_(lock) { AcquireSRWLockExclusive(&lock_); }
    ~ScopeLock() { ReleaseSRWLockExclusive(&lock_); }
    ScopeLock(const ScopeLock&) = delete;
    ScopeLock& operator=(const ScopeLock&) = delete;
private:
    SRWLOCK& lock_;
};

struct HookCounters {
    std::atomic<std::uint64_t> reached{};
    std::atomic<std::uint64_t> applied{};
    std::atomic<std::uint64_t> rejected{};
};

struct CsmDiagSample {
    std::atomic<bool> captured{};
    float p31{}, p32{}, p34{}, tanX{}, tanY{}, maxTanX{}, maxTanY{};
    bool validMaxTan{};
};

struct HorizonDiagSample {
    std::atomic<bool> captured{};
    float copiedVfov{}, eyeVfov{}, copiedAspect{}, eyeAspect{}, p32{}, p34{};
};

enum class CpuSiteKind : std::uint8_t {
    BuildProjection = 0,
    CameraUpdateProj = 1,
    PerspectiveFovRH = 2,
};

struct CpuCallerEntry {
    CpuSiteKind kind{};
    std::uint32_t callerRva{};
    std::uint32_t parentRva{};
    std::uint32_t nodeFileIdx{};
    std::uint32_t nodeClass{};
    bool inViewJob{};
    bool hadAsym{};
    bool matchesEyeLens{};
    float nearZ{};
    float farZ{};
    float sampleP31{};
    float sampleP32{};
    std::uint64_t countLeft{};
    std::uint64_t countRight{};
    std::uint64_t countOther{};
};

struct PendingProbeMarker {
    const void* command{};
    const void* surface{};
    std::uint64_t burstId{};
    CaptureRole role{CaptureRole::None};
    std::uint32_t eye{};
    std::uint32_t fileIdx{};
    std::uint32_t nodeId{};
    std::uint32_t classId{};
    XrBlitUvRect sampleRect{};
    bool executed{};
};

struct CapturedPass {
    ComPtr<ID3D12Resource> source;
    ComPtr<IUnknown> listIdentity;
    std::uintptr_t resourceKey{};
    const void* surface{};
    std::uint32_t eye{};
    std::uint32_t fileIdx{};
    std::uint32_t nodeId{};
    std::uint32_t classId{};
    bool executed{};
    std::uint32_t width{};
    std::uint32_t height{};
    DXGI_FORMAT origFormat{DXGI_FORMAT_UNKNOWN};
    DXGI_FORMAT copyFormat{DXGI_FORMAT_UNKNOWN};
    std::uint32_t bytesPerPixel{};
    XrBlitUvRect sampleRect{};
    std::uint64_t readbackOffset{};
    std::uint32_t alignedRowStride{};
    std::uint64_t fenceValue{};
    bool confirmed{};
};

struct ModeCaptureBuffer {
    ComPtr<ID3D12Resource> readback;
    std::uint64_t cursor{};
    std::vector<CapturedPass> passes;
    std::array<std::uint32_t, 2> markerCounts{};
    std::array<XrBlitUvRect, 2> drsRects{};
    std::uint32_t droppedTickets{};
    std::uint32_t droppedReadbackFull{};
    std::uint32_t droppedUnsupported{};

    void ReleaseGpuOnly() noexcept {
        for (auto& p : passes) {
            p.source.Reset();
            p.listIdentity.Reset();
        }
        readback.Reset();
    }

    void ClearAll() noexcept {
        ReleaseGpuOnly();
        passes.clear();
        cursor = 0;
        markerCounts = {};
        drsRects = {};
        droppedTickets = 0;
        droppedReadbackFull = 0;
        droppedUnsupported = 0;
    }
};

struct DecodedPass {
    std::uintptr_t resourceKey{};
    std::uint32_t eye{};
    std::uint32_t fileIdx{};
    std::uint32_t nodeId{};
    std::uint32_t classId{};
    bool executed{};
    std::uint32_t width{};
    std::uint32_t height{};
    DXGI_FORMAT origFormat{DXGI_FORMAT_UNKNOWN};
    ProbeGrid grid;
};

struct AnalysisJob {
    std::uint32_t sceneReportIndex{};
    const void* scene{};
    std::array<XrFovf, 2> fovs{};
    std::array<XrBlitUvRect, 2> symUvRects{};
    std::array<XrBlitUvRect, 2> symDrsRects{};
    std::array<XrBlitUvRect, 2> asymDrsRects{};
    std::uint32_t symDroppedTickets{};
    std::uint32_t symDroppedFull{};
    std::uint32_t symDroppedUnsupported{};
    std::uint32_t asymDroppedTickets{};
    std::uint32_t asymDroppedFull{};
    std::uint32_t asymDroppedUnsupported{};
    std::vector<DecodedPass> symPasses;
    std::vector<DecodedPass> asymPasses;
    std::vector<CpuCallerEntry> cpuCallers;
    std::size_t cpuCallerOverflow{};
};

struct ProbeRuntime {
    HMODULE game{};
    std::uintptr_t imageBase{};
    SRWLOCK stateLock = SRWLOCK_INIT;
    SRWLOCK cpuLock = SRWLOCK_INIT;

    BurstStateMachine machine;
    std::uint64_t burstId{};
    std::uint32_t sceneReportIndex{};
    std::uint64_t waitingStartMs{};

    const void* burstScene{};
    std::array<XrFovf, 2> burstFovs{};
    std::array<XrBlitUvRect, 2> burstSymUvRects{};

    ComPtr<ID3D12Device> device;
    ComPtr<IUnknown> deviceIdentity;
    ComPtr<ID3D12Fence> fence;
    std::uint64_t nextFenceValue{};

    ModeCaptureBuffer symBuf;
    ModeCaptureBuffer asymBuf;
    std::array<PendingProbeMarker, kMarkerTickets + 1> markers{};
    std::uint8_t nextTicket{1};
    bool abortCleanupOnly{};

    std::array<CpuCallerEntry, kMaxCpuCallers> cpuCallers{};
    std::size_t cpuCallerCount{};
    std::size_t cpuCallerOverflow{};
};

std::atomic<ProbeRuntime*> g_probe{};
std::atomic<std::uint32_t> g_pendingConfirmCount{};
std::atomic<bool> g_waitingGpu{};
std::array<HookCounters, static_cast<std::size_t>(AsymHookId::Count)> g_hookCounters{};
CsmDiagSample g_csmDiag{};
HorizonDiagSample g_horizonDiag{};

thread_local std::uint32_t tlCameraUpdateCallerRva{};
thread_local std::uintptr_t tlCameraUpdateCamera{};
thread_local std::uintptr_t tlCameraUpdateRsp{};

bool CanCopyFromProbeState(D3D12_RESOURCE_STATES state) noexcept {
    constexpr auto kReadStates = D3D12_RESOURCE_STATE_COPY_SOURCE |
                                 D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE |
                                 D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    return state == D3D12_RESOURCE_STATE_RENDER_TARGET ||
           state == D3D12_RESOURCE_STATE_UNORDERED_ACCESS ||
           state == D3D12_RESOURCE_STATE_COPY_DEST ||
           (state & ~kReadStates) == 0;
}

bool SameDeviceIdentity(ID3D12DeviceChild* child, IUnknown* expectedDeviceIdentity) noexcept {
    if (!child || !expectedDeviceIdentity) return false;
    ComPtr<ID3D12Device> dev;
    ComPtr<IUnknown> id;
    return SUCCEEDED(child->GetDevice(IID_PPV_ARGS(dev.GetAddressOf()))) && dev &&
           SUCCEEDED(dev.As(&id)) && id.Get() == expectedDeviceIdentity;
}

XrBlitUvRect ReadEyeDrsRect(const std::byte* view) noexcept {
    if (!view) return {};
    std::array<float, 4> drs{};
    std::memcpy(drs.data(), view + kDrsRectOffset, sizeof(drs));
    if (std::isfinite(drs[0]) && std::isfinite(drs[1]) && std::isfinite(drs[2]) && std::isfinite(drs[3]) &&
        drs[0] >= 0.0f && drs[1] >= 0.0f && drs[2] > 0.1f && drs[3] > 0.1f &&
        drs[0] + drs[2] <= 1.001f && drs[1] + drs[3] <= 1.001f) {
        return XrBlitUvRect{drs[0], drs[1], drs[2], drs[3]};
    }
    return {};
}

std::uint32_t AddressToRva(std::uintptr_t addr, std::uintptr_t base) noexcept {
    if (addr < base || addr - base > 0x10000000ull) {
        return 0u;
    }
    return static_cast<std::uint32_t>(addr - base);
}

void RecordCpuCaller(ProbeRuntime& rt, CpuSiteKind kind, std::uint32_t callerRva, std::uint32_t parentRva,
                     std::uintptr_t cameraAddr) noexcept {
    const auto& rec = stock_stereo_detail::recording;
    const bool inRender = rec.pair.has_value();
    const bool inViewJob = !inRender && native_views_detail::job.stack != 0 && native_views_detail::job.captureRequested;
    if (!inRender && !inViewJob) {
        return;
    }

    const std::uint32_t nodeFileIdx = inRender ? rec.probeNodeFileIdx : 0u;
    const std::uint32_t nodeClass = inRender ? rec.probeNodeClass : 0u;
    int eyeIndex = -1;
    if (inRender) {
        eyeIndex = (rec.slot == kKatanaStereoRightSlot) ? 1 : (rec.slot == 0u ? 0 : -1);
    }

    bool hadAsym = false;
    bool matchesEyeLens = false;
    float nearZ = 0.0f, farZ = 0.0f, p31 = 0.0f, p32 = 0.0f;
    if (cameraAddr != 0u) {
        std::memcpy(&p31, reinterpret_cast<const void*>(cameraAddr + 0xe0), sizeof(p31));
        std::memcpy(&p32, reinterpret_cast<const void*>(cameraAddr + 0xe4), sizeof(p32));
        std::memcpy(&nearZ, reinterpret_cast<const void*>(cameraAddr + 0x140), sizeof(nearZ));
        std::memcpy(&farZ, reinterpret_cast<const void*>(cameraAddr + 0x144), sizeof(farZ));
        float vfov = 0.0f, aspect = 0.0f;
        std::memcpy(&vfov, reinterpret_cast<const void*>(cameraAddr + 0x148), sizeof(vfov));
        std::memcpy(&aspect, reinterpret_cast<const void*>(cameraAddr + 0x14c), sizeof(aspect));
        hadAsym = (std::isfinite(p31) && std::fabs(p31) > 1.0e-3f) ||
                  (std::isfinite(p32) && std::fabs(p32) > 1.0e-3f);
        if (inRender && eyeIndex >= 0 && rec.pair->views[eyeIndex]) {
            float eyeVfov = 0.0f, eyeAspect = 0.0f;
            std::memcpy(&eyeVfov, rec.pair->views[eyeIndex] + 0x148, sizeof(eyeVfov));
            std::memcpy(&eyeAspect, rec.pair->views[eyeIndex] + 0x14c, sizeof(eyeAspect));
            matchesEyeLens = std::isfinite(vfov) && std::isfinite(aspect) &&
                             std::fabs(vfov - eyeVfov) < 1.0e-3f &&
                             std::fabs(aspect - eyeAspect) < 1.0e-3f;
        }
    }

    ScopeLock lock(rt.cpuLock);
    for (std::size_t i = 0; i < rt.cpuCallerCount; ++i) {
        auto& e = rt.cpuCallers[i];
        if (e.kind == kind && e.callerRva == callerRva && e.parentRva == parentRva &&
            e.nodeFileIdx == nodeFileIdx && e.nodeClass == nodeClass && e.inViewJob == inViewJob) {
            e.hadAsym |= hadAsym;
            e.matchesEyeLens |= matchesEyeLens;
            if (hadAsym && e.sampleP31 == 0.0f && e.sampleP32 == 0.0f) {
                e.sampleP31 = p31;
                e.sampleP32 = p32;
            }
            if (eyeIndex == 0) ++e.countLeft;
            else if (eyeIndex == 1) ++e.countRight;
            else ++e.countOther;
            return;
        }
    }
    if (rt.cpuCallerCount >= rt.cpuCallers.size()) {
        ++rt.cpuCallerOverflow;
        return;
    }
    auto& e = rt.cpuCallers[rt.cpuCallerCount++];
    e = {};
    e.kind = kind;
    e.callerRva = callerRva;
    e.parentRva = parentRva;
    e.nodeFileIdx = nodeFileIdx;
    e.nodeClass = nodeClass;
    e.inViewJob = inViewJob;
    e.hadAsym = hadAsym;
    e.matchesEyeLens = matchesEyeLens;
    e.nearZ = nearZ;
    e.farZ = farZ;
    e.sampleP31 = p31;
    e.sampleP32 = p32;
    if (eyeIndex == 0) e.countLeft = 1;
    else if (eyeIndex == 1) e.countRight = 1;
    else e.countOther = 1;
}

void BeforeWorldNodeHook(SafetyHookContext& ctx) noexcept {
    auto& work = stock_stereo_detail::recording;
    if (!work.stack || ctx.rsp + kChildStackOffset != work.stack || !ctx.r15 || !ctx.rbx) {
        return;
    }
    if (stock_stereo_detail::ReadAt<const void*>(ctx.r15 + 0xf0) != work.context) {
        return;
    }
    const auto* record = reinterpret_cast<const void*>(ctx.rbx);
    const auto* headerRef = stock_stereo_detail::Read<const void*>(record, 0x20);
    const auto* header = headerRef ? stock_stereo_detail::Read<const void*>(headerRef, 0) : nullptr;
    if (headerRef && header) {
        work.probeNodeFileIdx = stock_stereo_detail::Read<std::uint32_t>(headerRef, 8);
        work.probeNodeId = stock_stereo_detail::Read<std::uint32_t>(header, 0x0c);
        work.probeNodeClass = stock_stereo_detail::Read<std::uint32_t>(header, 0x10);
    } else {
        work.probeNodeFileIdx = 0;
        work.probeNodeId = 0;
        work.probeNodeClass = 0;
    }
}

void ObserveCameraUpdateHook(SafetyHookContext& ctx) noexcept {
    auto* rt = g_probe.load(std::memory_order_acquire);
    if (!rt || !ctx.rcx || !ctx.rsp) return;
    const auto retAddr = stock_stereo_detail::ReadAt<std::uintptr_t>(ctx.rsp);
    const auto callerRva = AddressToRva(retAddr, rt->imageBase);
    tlCameraUpdateCallerRva = callerRva;
    tlCameraUpdateCamera = ctx.rcx;
    tlCameraUpdateRsp = ctx.rsp;

    const bool forceProj = (ctx.r8 & 0xffu) != 0u;
    const bool dirtyProj = stock_stereo_detail::ReadAt<std::uint8_t>(ctx.rcx + 0x161) != 0u;
    if (forceProj || dirtyProj) {
        RecordCpuCaller(*rt, CpuSiteKind::CameraUpdateProj, callerRva, 0u, ctx.rcx);
    }
}

void ObserveBuildProjectionHook(SafetyHookContext& ctx) noexcept {
    auto* rt = g_probe.load(std::memory_order_acquire);
    if (!rt || !ctx.rcx || !ctx.rsp) return;
    const auto retAddr = stock_stereo_detail::ReadAt<std::uintptr_t>(ctx.rsp);
    const auto callerRva = AddressToRva(retAddr, rt->imageBase);
    std::uint32_t parentRva = 0u;
    if (callerRva >= kCameraUpdateRva && callerRva < kCameraUpdateRva + 0x100u &&
        tlCameraUpdateCamera == ctx.rcx && ctx.rsp < tlCameraUpdateRsp) {
        parentRva = tlCameraUpdateCallerRva;
    }
    RecordCpuCaller(*rt, CpuSiteKind::BuildProjection, callerRva, parentRva, ctx.rcx);
}

void ObservePerspectiveFovRhHook(SafetyHookContext& ctx) noexcept {
    auto* rt = g_probe.load(std::memory_order_acquire);
    if (!rt || !ctx.rsp) return;
    const auto retAddr = stock_stereo_detail::ReadAt<std::uintptr_t>(ctx.rsp);
    const auto callerRva = AddressToRva(retAddr, rt->imageBase);
    // Skip calls from inside Camera::BuildProjection itself (already recorded above).
    if (callerRva >= kBuildProjectionRva && callerRva < kBuildProjectionRva + 0x180u) {
        return;
    }
    RecordCpuCaller(*rt, CpuSiteKind::PerspectiveFovRH, callerRva, 0u, 0u);
}

std::uint8_t ReserveProbeTicketLocked(ProbeRuntime& rt) noexcept {
    for (std::size_t i = 0; i < kMarkerTickets; ++i) {
        const auto ticket = rt.nextTicket;
        rt.nextTicket = (ticket == kMarkerTickets) ? std::uint8_t{1} : static_cast<std::uint8_t>(ticket + 1);
        if (rt.markers[ticket].command == nullptr) {
            return ticket;
        }
    }
    return 0;
}

bool EnsureReadbackBufferLocked(ModeCaptureBuffer& buf, ID3D12Device* dev) noexcept {
    if (buf.readback) return true;
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_READBACK;
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Width = kReadbackBufferBytes;
    desc.Height = 1;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.Format = DXGI_FORMAT_UNKNOWN;
    desc.SampleDesc.Count = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    return SUCCEEDED(dev->CreateCommittedResource(
        &heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COPY_DEST,
        nullptr, IID_PPV_ARGS(buf.readback.GetAddressOf())));
}

void OnProbeMarkerCallback(const void* command, std::uint8_t ticket, void* decoder,
                           ID3D12GraphicsCommandList* list) noexcept {
    auto* rt = g_probe.load(std::memory_order_acquire);
    if (!rt || ticket == 0 || !command || !decoder || !list) {
        return;
    }
    ScopeLock lock(rt->stateLock);
    auto& slot = rt->markers[ticket];
    if (slot.command != command) {
        return;
    }
    const auto marker = std::exchange(slot, {});
    if (marker.burstId != rt->burstId ||
        (marker.role != CaptureRole::SymCapture && marker.role != CaptureRole::AsymCapture)) {
        return;
    }
    auto& buf = (marker.role == CaptureRole::SymCapture) ? rt->symBuf : rt->asymBuf;

    ComPtr<ID3D12Device> dev;
    if (FAILED(list->GetDevice(IID_PPV_ARGS(dev.GetAddressOf()))) || !dev) {
        ++buf.droppedUnsupported;
        return;
    }
    if (!rt->device) {
        ComPtr<IUnknown> id;
        if (FAILED(dev.As(&id)) || !id) {
            ++buf.droppedUnsupported;
            return;
        }
        rt->device = dev;
        rt->deviceIdentity = std::move(id);
    } else if (!SameDeviceIdentity(list, rt->deviceIdentity.Get())) {
        ++buf.droppedUnsupported;
        return;
    }

    auto target = ReadKatanaProbeBoundColorTarget(rt->game, decoder, dev.Get(), marker.surface);
    if (!target || !target->resource || !target->hasState || !CanCopyFromProbeState(target->recordedState)) {
        ++buf.droppedUnsupported;
        return;
    }
    const auto desc = target->resource->GetDesc();
    if (desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || desc.SampleDesc.Count != 1 ||
        desc.Width < 128u || desc.Width > 8192u || desc.Height < 128u || desc.Height > 8192u) {
        ++buf.droppedUnsupported;
        return;
    }
    const auto fmt = DescribeProbeFormat(desc.Format);
    if (fmt.copyFormat == DXGI_FORMAT_UNKNOWN || fmt.bytesPerPixel == 0) {
        ++buf.droppedUnsupported;
        return;
    }
    if (!EnsureReadbackBufferLocked(buf, dev.Get())) {
        ++buf.droppedReadbackFull;
        return;
    }

    const auto width = static_cast<std::uint32_t>(desc.Width);
    const auto height = desc.Height;
    const std::uint32_t rowPitch = (width * fmt.bytesPerPixel + 255u) & ~255u;
    const std::uint32_t alignedRowStride = (rowPitch + 511u) & ~511u;
    const std::uint64_t totalBytes = static_cast<std::uint64_t>(kProbeRows) * alignedRowStride;
    const std::uint64_t baseOffset = (buf.cursor + 511u) & ~511ull;
    if (baseOffset + totalBytes > kReadbackBufferBytes) {
        ++buf.droppedReadbackFull;
        return;
    }

    ComPtr<IUnknown> listIdentity;
    if (FAILED(list->QueryInterface(IID_PPV_ARGS(listIdentity.GetAddressOf()))) || !listIdentity) {
        ++buf.droppedUnsupported;
        return;
    }

    const UINT subresource =
        (desc.MipLevels == 1 && desc.DepthOrArraySize == 1) ? D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES : 0u;
    const bool needBarrier = (target->recordedState & D3D12_RESOURCE_STATE_COPY_SOURCE) == 0;
    if (needBarrier) {
        D3D12_RESOURCE_BARRIER barrier{};
        barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barrier.Transition = {target->resource.Get(), subresource, target->recordedState,
                              D3D12_RESOURCE_STATE_COPY_SOURCE};
        list->ResourceBarrier(1, &barrier);
    }

    for (std::uint32_t r = 0; r < kProbeRows; ++r) {
        const std::uint32_t y = ComputeProbeSampleRowY(r, height, marker.sampleRect);
        D3D12_TEXTURE_COPY_LOCATION dst{};
        dst.pResource = buf.readback.Get();
        dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        dst.PlacedFootprint.Offset = baseOffset + static_cast<std::uint64_t>(r) * alignedRowStride;
        dst.PlacedFootprint.Footprint.Format = fmt.copyFormat;
        dst.PlacedFootprint.Footprint.Width = width;
        dst.PlacedFootprint.Footprint.Height = 1;
        dst.PlacedFootprint.Footprint.Depth = 1;
        dst.PlacedFootprint.Footprint.RowPitch = rowPitch;

        D3D12_TEXTURE_COPY_LOCATION src{};
        src.pResource = target->resource.Get();
        src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        src.SubresourceIndex = 0;

        D3D12_BOX box{0, y, 0, width, y + 1, 1};
        list->CopyTextureRegion(&dst, 0, 0, 0, &src, &box);
    }

    if (needBarrier) {
        D3D12_RESOURCE_BARRIER barrier{};
        barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barrier.Transition = {target->resource.Get(), subresource, D3D12_RESOURCE_STATE_COPY_SOURCE,
                              target->recordedState};
        list->ResourceBarrier(1, &barrier);
    }

    buf.cursor = baseOffset + totalBytes;
    try {
        CapturedPass pass{};
        pass.source = std::move(target->resource);
        pass.listIdentity = std::move(listIdentity);
        pass.resourceKey = reinterpret_cast<std::uintptr_t>(pass.source.Get());
        pass.surface = marker.surface;
        pass.eye = marker.eye;
        pass.fileIdx = marker.fileIdx;
        pass.nodeId = marker.nodeId;
        pass.classId = marker.classId;
        pass.executed = marker.executed;
        pass.width = width;
        pass.height = height;
        pass.origFormat = desc.Format;
        pass.copyFormat = fmt.copyFormat;
        pass.bytesPerPixel = fmt.bytesPerPixel;
        pass.sampleRect = marker.sampleRect;
        pass.readbackOffset = baseOffset;
        pass.alignedRowStride = alignedRowStride;
        buf.passes.push_back(std::move(pass));
        g_pendingConfirmCount.fetch_add(1u, std::memory_order_release);
    } catch (...) {
        ++buf.droppedReadbackFull;
    }
}

std::vector<DecodedPass> DecodeModeReadback(ModeCaptureBuffer& buf) {
    std::vector<DecodedPass> decoded;
    if (!buf.readback || buf.passes.empty() || buf.cursor == 0) {
        return decoded;
    }
    const D3D12_RANGE readRange{0, static_cast<SIZE_T>(buf.cursor)};
    void* mapped = nullptr;
    if (FAILED(buf.readback->Map(0, &readRange, &mapped)) || !mapped) {
        return decoded;
    }
    const auto* base = static_cast<const std::byte*>(mapped);
    decoded.reserve(buf.passes.size());
    for (const auto& p : buf.passes) {
        if (!p.confirmed) continue;
        DecodedPass out{};
        out.resourceKey = p.resourceKey;
        out.eye = p.eye;
        out.fileIdx = p.fileIdx;
        out.nodeId = p.nodeId;
        out.classId = p.classId;
        out.executed = p.executed;
        out.width = p.width;
        out.height = p.height;
        out.origFormat = p.origFormat;
        out.grid = BuildProbeGridFromRows(base + p.readbackOffset, p.alignedRowStride,
                                          p.width, p.copyFormat, p.bytesPerPixel, p.sampleRect);
        decoded.push_back(std::move(out));
    }
    const D3D12_RANGE emptyWrite{0, 0};
    buf.readback->Unmap(0, &emptyWrite);
    return decoded;
}

void RunAnalysisAndLog(const AnalysisJob& job) noexcept {
    constexpr float kRadToDeg = 180.0f / std::numbers::pi_v<float>;
    char line[512]{};

    std::snprintf(line, sizeof(line),
                  "[ASYM-PROBE] === SCENE #%u REPORT (scene=%p, symPasses=%zu, asymPasses=%zu) ===",
                  job.sceneReportIndex, job.scene, job.symPasses.size(), job.asymPasses.size());
    Log(line);

    for (std::size_t e = 0; e < 2; ++e) {
        const auto& f = job.fovs[e];
        const auto& u = job.symUvRects[e];
        std::snprintf(line, sizeof(line),
                      "[ASYM-PROBE] Eye%zu FOV(deg)=[L=%+.1f R=%+.1f D=%+.1f U=%+.1f] symUv=[%.4f,%.4f %.4fx%.4f] "
                      "drsSym=[%.3f,%.3f] drsAsym=[%.3f,%.3f]",
                      e, f.angleLeft * kRadToDeg, f.angleRight * kRadToDeg,
                      f.angleDown * kRadToDeg, f.angleUp * kRadToDeg,
                      u.uOffset, u.vOffset, u.uScale, u.vScale,
                      job.symDrsRects[e].uScale, job.symDrsRects[e].vScale,
                      job.asymDrsRects[e].uScale, job.asymDrsRects[e].vScale);
        Log(line);
    }

    if (job.symDroppedTickets || job.symDroppedFull || job.symDroppedUnsupported ||
        job.asymDroppedTickets || job.asymDroppedFull || job.asymDroppedUnsupported) {
        std::snprintf(line, sizeof(line),
                      "[ASYM-PROBE] Drops: sym(tkt=%u full=%u unsup=%u) asym(tkt=%u full=%u unsup=%u)",
                      job.symDroppedTickets, job.symDroppedFull, job.symDroppedUnsupported,
                      job.asymDroppedTickets, job.asymDroppedFull, job.asymDroppedUnsupported);
        Log(line);
    }

    // 1. Asymmetric hooks summary + CSM / HorizonClip diagnostics.
    Log("[ASYM-PROBE] --- ASYMMETRIC HOOKS ---");
    for (std::size_t i = 0; i < static_cast<std::size_t>(AsymHookId::Count); ++i) {
        const auto id = static_cast<AsymHookId>(i);
        const auto r = g_hookCounters[i].reached.load(std::memory_order_relaxed);
        const auto a = g_hookCounters[i].applied.load(std::memory_order_relaxed);
        const auto j = g_hookCounters[i].rejected.load(std::memory_order_relaxed);
        std::snprintf(line, sizeof(line), "[ASYM-PROBE]   %-30s reached=%llu applied=%llu rejected=%llu",
                      AsymHookName(id), r, a, j);
        Log(line);
    }
    if (g_csmDiag.captured.load(std::memory_order_acquire)) {
        std::snprintf(line, sizeof(line),
                      "[ASYM-PROBE]   CsmDiag: p31=%.4f p32=%.4f p34=%.2f tan=(%.3f,%.3f) maxTan=(%.3f,%.3f) valid=%u",
                      g_csmDiag.p31, g_csmDiag.p32, g_csmDiag.p34, g_csmDiag.tanX, g_csmDiag.tanY,
                      g_csmDiag.maxTanX, g_csmDiag.maxTanY, static_cast<unsigned>(g_csmDiag.validMaxTan));
        Log(line);
    }
    if (g_horizonDiag.captured.load(std::memory_order_acquire)) {
        std::snprintf(line, sizeof(line),
                      "[ASYM-PROBE]   HorizonDiag: copiedVfov=%.4f eyeVfov=%.4f copiedAsp=%.4f eyeAsp=%.4f p32=%.4f p34=%.2f",
                      g_horizonDiag.copiedVfov, g_horizonDiag.eyeVfov, g_horizonDiag.copiedAspect,
                      g_horizonDiag.eyeAspect, g_horizonDiag.p32, g_horizonDiag.p34);
        Log(line);
    }

    // 2. Deduplicated CPU projection rebuild callers.
    std::snprintf(line, sizeof(line), "[ASYM-PROBE] --- CPU PROJECTION CALLERS (%zu unique, overflow=%zu) ---",
                  job.cpuCallers.size(), job.cpuCallerOverflow);
    Log(line);
    auto sortedCallers = job.cpuCallers;
    std::sort(sortedCallers.begin(), sortedCallers.end(), [](const CpuCallerEntry& a, const CpuCallerEntry& b) {
        if (a.hadAsym != b.hadAsym) return a.hadAsym > b.hadAsym;
        if (a.matchesEyeLens != b.matchesEyeLens) return a.matchesEyeLens > b.matchesEyeLens;
        if (a.nodeFileIdx != b.nodeFileIdx) return a.nodeFileIdx < b.nodeFileIdx;
        return a.callerRva < b.callerRva;
    });
    for (const auto& c : sortedCallers) {
        const char* kindStr = c.kind == CpuSiteKind::BuildProjection ? "BuildProj"
                              : (c.kind == CpuSiteKind::CameraUpdateProj ? "CamUpdate" : "PerspFov ");
        std::snprintf(line, sizeof(line),
                      "[ASYM-PROBE]   %s caller=0x%07x parent=0x%07x #%03u %-24s %s asym=%u eyeLens=%u "
                      "p31=%+.3f p32=%+.3f nf=(%.1f,%.0f) cnt(L/R/O)=%llu/%llu/%llu",
                      kindStr, c.callerRva, c.parentRva, c.nodeFileIdx,
                      c.inViewJob ? "<ViewJob>" : KatanaGraphClassName(c.nodeClass),
                      c.hadAsym ? "[CLOBBER!]" : (c.matchesEyeLens ? "[EYELENS!]" : "          "),
                      static_cast<unsigned>(c.hadAsym), static_cast<unsigned>(c.matchesEyeLens),
                      c.sampleP31, c.sampleP32, c.nearZ, c.farZ,
                      c.countLeft, c.countRight, c.countOther);
        Log(line);
    }

    // 3. GPU Pass-by-Pass A/B Diff Table (Eye 0 & Eye 1).
    struct PassMatchKey {
        std::uint32_t eye{};
        std::uint32_t fileIdx{};
        std::uint32_t nodeId{};
        std::uint32_t classId{};
        std::uint32_t occurrence{};
        bool operator==(const PassMatchKey&) const noexcept = default;
    };
    struct KeyHash {
        std::size_t operator()(const PassMatchKey& k) const noexcept {
            std::size_t h = k.eye;
            h = h * 1315423911u ^ k.fileIdx;
            h = h * 1315423911u ^ k.nodeId;
            h = h * 1315423911u ^ k.classId;
            h = h * 1315423911u ^ k.occurrence;
            return h;
        }
    };

    std::unordered_map<PassMatchKey, const DecodedPass*, KeyHash> symIndex;
    {
        std::unordered_map<std::uint64_t, std::uint32_t> occ;
        for (const auto& sp : job.symPasses) {
            const std::uint64_t baseKey = (static_cast<std::uint64_t>(sp.eye) << 48) |
                                          (static_cast<std::uint64_t>(sp.fileIdx) << 32) | sp.nodeId;
            const auto o = occ[baseKey]++;
            symIndex[{sp.eye, sp.fileIdx, sp.nodeId, sp.classId, o}] = &sp;
        }
    }

    struct FlaggedPass {
        std::uint32_t eye{};
        std::uint32_t fileIdx{};
        std::uint32_t classId{};
        float meanDiff{};
        float deltaDiff{};
        float dxPx{};
        float dyPx{};
        float shiftedMean{};
        const char* tag{};
    };
    std::vector<FlaggedPass> flagged;

    Log("[ASYM-PROBE] --- GPU PASS-BY-PASS A/B DIFF (Sym vs Native Asym, ray-matched) ---");
    for (std::uint32_t eye = 0; eye < 2; ++eye) {
        std::snprintf(line, sizeof(line), "[ASYM-PROBE] >> EYE %u <<", eye);
        Log(line);
        std::unordered_map<std::uint64_t, std::uint32_t> occ;
        std::unordered_map<std::uintptr_t, float> prevRtDiff;
        for (const auto& ap : job.asymPasses) {
            if (ap.eye != eye) continue;
            const std::uint64_t baseKey = (static_cast<std::uint64_t>(ap.eye) << 48) |
                                          (static_cast<std::uint64_t>(ap.fileIdx) << 32) | ap.nodeId;
            const auto o = occ[baseKey]++;
            const auto it = symIndex.find({ap.eye, ap.fileIdx, ap.nodeId, ap.classId, o});
            const auto fmtName = DescribeProbeFormat(ap.origFormat).shortName;
            if (it == symIndex.end()) {
                std::snprintf(line, sizeof(line),
                              "[ASYM-PROBE]   E%u #%03u %-28s %8s %4ux%-4u exec=%u [UNMATCHED_IN_SYM]",
                              eye, ap.fileIdx, KatanaGraphClassName(ap.classId), fmtName,
                              ap.width, ap.height, static_cast<unsigned>(ap.executed));
                Log(line);
                continue;
            }
            const auto& sp = *it->second;
            const auto cmp = CompareProbeGrids(sp.grid, ap.grid, ap.width, ap.height);
            const float prevDiff = prevRtDiff.count(ap.resourceKey) ? prevRtDiff[ap.resourceKey] : 0.0f;
            const float delta = cmp.meanDiff - prevDiff;
            prevRtDiff[ap.resourceKey] = cmp.meanDiff;

            const bool isShift = (std::fabs(cmp.bestDxPct) >= 2.0f || std::fabs(cmp.bestDyPct) >= 3.0f) &&
                                 cmp.meanDiff >= 0.012f && cmp.shiftedMeanDiff < cmp.meanDiff * 0.65f;
            const bool isEdge = cmp.meanDiff >= 0.008f &&
                                (std::max({cmp.leftEdgeDiff, cmp.rightEdgeDiff, cmp.topEdgeDiff, cmp.bottomEdgeDiff}) >
                                 cmp.centerDiff * 2.2f + 0.012f);
            const bool isDiff = cmp.meanDiff >= 0.015f || std::fabs(delta) >= 0.010f;
            const char* tag = isShift ? "[SHIFT!]" : (isEdge ? "[EDGE!]" : (isDiff ? "[DIFF!]" : "       "));

            if (isShift || isEdge || isDiff) {
                flagged.push_back({eye, ap.fileIdx, ap.classId, cmp.meanDiff, delta,
                                   cmp.bestDxPx, cmp.bestDyPx, cmp.shiftedMeanDiff, tag});
            }

            std::snprintf(line, sizeof(line),
                          "[ASYM-PROBE]   E%u #%03u %-28s %8s %4ux%-4u E=%.3f mean=%.4f p95=%.4f d=%+.4f "
                          "L/C/R=%.3f/%.3f/%.3f T/B=%.3f/%.3f dx=%+5.0fpx(%+4.1f%%) dy=%+5.0fpx sh=%.4f %s",
                          eye, ap.fileIdx, KatanaGraphClassName(ap.classId), fmtName,
                          ap.width, ap.height, ap.grid.meanEnergy, cmp.meanDiff, cmp.p95Diff, delta,
                          cmp.leftEdgeDiff, cmp.centerDiff, cmp.rightEdgeDiff,
                          cmp.topEdgeDiff, cmp.bottomEdgeDiff,
                          cmp.bestDxPx, cmp.bestDxPct, cmp.bestDyPx, cmp.shiftedMeanDiff, tag);
            Log(line);
        }
    }

    std::sort(flagged.begin(), flagged.end(), [](const FlaggedPass& a, const FlaggedPass& b) {
        return std::fabs(a.deltaDiff) > std::fabs(b.deltaDiff);
    });
    std::snprintf(line, sizeof(line), "[ASYM-PROBE] --- TOP ANOMALIES (%zu flagged passes) ---", flagged.size());
    Log(line);
    const std::size_t topN = std::min<std::size_t>(flagged.size(), 16u);
    for (std::size_t i = 0; i < topN; ++i) {
        const auto& f = flagged[i];
        std::snprintf(line, sizeof(line),
                      "[ASYM-PROBE]   #%zu E%u #%03u %-28s %s mean=%.4f delta=%+.4f shift=(%+.0f,%+.0f)px->%.4f",
                      i + 1, f.eye, f.fileIdx, KatanaGraphClassName(f.classId), f.tag,
                      f.meanDiff, f.deltaDiff, f.dxPx, f.dyPx, f.shiftedMean);
        Log(line);
    }
    Log("[ASYM-PROBE] === END REPORT ===");
}

constexpr std::array kProbeSites{
    stock_stereo_detail::Site{kBeforeWorldNodeRva, kBeforeWorldNodeBytes, &BeforeWorldNodeHook},
    stock_stereo_detail::Site{kCameraUpdateRva, kCameraUpdateBytes, &ObserveCameraUpdateHook},
    stock_stereo_detail::Site{kBuildProjectionRva, kBuildProjectionBytes, &ObserveBuildProjectionHook},
    stock_stereo_detail::Site{kMatrixPerspectiveFovRhRva, kMatrixPerspectiveFovRhBytes, &ObservePerspectiveFovRhHook},
};

bool IsAsymmetricProbeEnabledByEnv() noexcept {
    const auto matchesTruthy = [](const char* name) noexcept {
        char buf[32]{};
        const DWORD len = GetEnvironmentVariableA(name, buf, static_cast<DWORD>(sizeof(buf)));
        if (len == 0 || len >= sizeof(buf)) {
            return false;
        }
        return _stricmp(buf, "1") == 0 || _stricmp(buf, "true") == 0 || _stricmp(buf, "on") == 0;
    };
    return matchesTruthy("DWORIGINS_VR_ASYM_PROBE") || matchesTruthy("DWORIGINSVR_ASYM_PROBE");
}

}  // namespace

bool InstallKatanaAsymmetricProbe(HMODULE game) noexcept {
    if (!game) return false;
    if (!IsAsymmetricProbeEnabledByEnv()) {
        return false;
    }
    if (g_probe.load(std::memory_order_acquire) != nullptr) return true;

    auto* image = reinterpret_cast<std::byte*>(game);
    for (const auto& site : kProbeSites) {
        if (std::memcmp(image + site.rva, site.expected.data(), site.expected.size()) != 0) {
            char msg[144]{};
            std::snprintf(msg, sizeof(msg),
                          "[ASYM-PROBE] Skipped installation due to byte mismatch at RVA 0x%zx.", site.rva);
            Log(msg);
            return false;
        }
    }

    try {
        auto rt = std::make_unique<ProbeRuntime>();
        rt->game = game;
        rt->imageBase = reinterpret_cast<std::uintptr_t>(image);

        auto hooks = std::make_unique<std::vector<SafetyHookMid>>();
        hooks->reserve(kProbeSites.size());
        for (const auto& site : kProbeSites) {
            auto hook = safetyhook::create_mid(image + site.rva, site.callback);
            if (!hook) {
                Log("[ASYM-PROBE] Failed to attach diagnostic mid-hooks.");
                return false;
            }
            hooks->push_back(std::move(hook));
        }

        g_probe.store(rt.release(), std::memory_order_release);
        hooks.release();
        SetKatanaProbeMarkerCallback(&OnProbeMarkerCallback);
        Log("[ASYM-PROBE] Installed automated Sym-vs-Asym diagnostic probe (auto-triggers after 120 stable frames).");
        return true;
    } catch (...) {
        return false;
    }
}

void ApplyKatanaAsymmetricProbeToRequest(StereoFrame& frame, XrPosef& anchor, const void* scene) noexcept {
    auto* rt = g_probe.load(std::memory_order_acquire);
    if (!rt) {
        frame.symmetricProjection = false;
        return;
    }
    ScopeLock lock(rt->stateLock);
    const auto prevPhase = rt->machine.Phase();
    const bool locked = rt->machine.ApplyToIssuedFrame(frame, anchor, scene, GetTickCount64());
    if (locked && prevPhase == BurstPhase::Idle && rt->machine.Phase() == BurstPhase::SymWarmup) {
        ++rt->burstId;
        rt->burstScene = scene;
        for (std::size_t e = 0; e < 2; ++e) {
            rt->burstFovs[e] = frame.views[e].fov;
            rt->burstSymUvRects[e] = ComputeSymmetricFovUvRect(frame.views[e].fov);
        }
        rt->symBuf.ClearAll();
        rt->asymBuf.ClearAll();
        rt->markers = {};
        rt->abortCleanupOnly = false;
        g_pendingConfirmCount.store(0u, std::memory_order_release);
        char msg[160]{};
        std::snprintf(msg, sizeof(msg),
                      "[ASYM-PROBE] Triggered automatic %u-frame locked-pose A/B capture burst #%llu for scene=%p.",
                      static_cast<unsigned>(2u * (kWarmupFramesPerMode + 1u)), rt->burstId, scene);
        Log(msg);
    }
}

void NotifyKatanaAsymmetricProbeSceneReset() noexcept {
    auto* rt = g_probe.load(std::memory_order_acquire);
    if (!rt) return;
    ScopeLock lock(rt->stateLock);
    rt->machine.ResetStableCounter();
}

CaptureRole OnKatanaAsymmetricProbeEnterFrame(const KatanaNativeViewPair& pair) noexcept {
    auto* rt = g_probe.load(std::memory_order_acquire);
    if (!rt || !pair.scene || pair.frameSerial == 0) {
        return CaptureRole::None;
    }
    ScopeLock lock(rt->stateLock);
    const auto role = rt->machine.OnEnterWorldFrame(
        pair.scene, pair.frameSerial, pair.symmetricProjection, GetTickCount64());
    if (role == CaptureRole::SymCapture || role == CaptureRole::AsymCapture) {
        auto& buf = (role == CaptureRole::SymCapture) ? rt->symBuf : rt->asymBuf;
        buf.drsRects[0] = ReadEyeDrsRect(pair.views[0]);
        buf.drsRects[1] = ReadEyeDrsRect(pair.views[1]);
    }
    return role;
}

void OnKatanaAsymmetricProbeAfterNode(CaptureRole role, const KatanaNativeViewPair& pair,
                                      std::uint32_t eye, void* writer, const void* surface,
                                      std::uint32_t fileIdx, std::uint32_t nodeId,
                                      std::uint32_t classId, bool executed) noexcept {
    if (role == CaptureRole::None || eye >= 2u || !writer || !surface) {
        return;
    }
    if (IsStructuralOrComputeOnlyProbeSkipClass(classId)) {
        return;
    }
    auto* rt = g_probe.load(std::memory_order_acquire);
    if (!rt) return;

    // Quick surface dimension pre-filter on writer thread to skip tiny LUTs.
    const auto surfW = stock_stereo_detail::Read<std::uint32_t>(surface, 0x48);
    const auto surfH = stock_stereo_detail::Read<std::uint32_t>(surface, 0x4c);
    if (surfW < 128u || surfW > 8192u || surfH < 128u || surfH > 8192u) {
        return;
    }

    ScopeLock lock(rt->stateLock);
    auto& buf = (role == CaptureRole::SymCapture) ? rt->symBuf : rt->asymBuf;
    if (buf.markerCounts[eye] >= kMaxMarkersPerEye) {
        return;
    }
    const auto ticket = ReserveProbeTicketLocked(*rt);
    if (ticket == 0) {
        ++buf.droppedTickets;
        return;
    }
    const auto* cmd = AppendKatanaProbeMarker(writer, ticket);
    if (!cmd) {
        ++buf.droppedTickets;
        return;
    }

    const XrBlitUvRect activeRect = (fileIdx < kApplyFileIndex) ? buf.drsRects[eye] : XrBlitUvRect{};
    const XrBlitUvRect modeUv = (role == CaptureRole::SymCapture) ? rt->burstSymUvRects[eye] : XrBlitUvRect{};
    const XrBlitUvRect sampleRect = ComposeProbeUvRect(activeRect, modeUv);

    rt->markers[ticket] = PendingProbeMarker{
        cmd, surface, rt->burstId, role, eye, fileIdx, nodeId, classId, sampleRect, executed,
    };
    ++buf.markerCounts[eye];
    (void)pair;
}

void OnKatanaAsymmetricProbeLeaveFrame(CaptureRole role, const KatanaNativeViewPair& pair,
                                       bool completedBothEyes) noexcept {
    if (role == CaptureRole::None) return;
    auto* rt = g_probe.load(std::memory_order_acquire);
    if (!rt) return;
    ScopeLock lock(rt->stateLock);
    const bool transitioned = rt->machine.OnLeaveWorldFrame(role, pair.frameSerial, completedBothEyes);
    if (transitioned && rt->machine.Phase() == BurstPhase::WaitingGpu) {
        rt->abortCleanupOnly = false;
        rt->waitingStartMs = GetTickCount64();
        g_waitingGpu.store(true, std::memory_order_release);
    } else if (!completedBothEyes) {
        if (rt->symBuf.passes.empty() && rt->asymBuf.passes.empty()) {
            rt->symBuf.ClearAll();
            rt->asymBuf.ClearAll();
            g_pendingConfirmCount.store(0u, std::memory_order_release);
        } else {
            // Defer buffer release until all submitted GPU copies reach the fence.
            rt->abortCleanupOnly = true;
            rt->waitingStartMs = GetTickCount64();
            g_waitingGpu.store(true, std::memory_order_release);
        }
    }
}

void ConfirmKatanaAsymmetricProbe(ID3D12CommandQueue* queue, ID3D12CommandList* list) noexcept {
    if (g_pendingConfirmCount.load(std::memory_order_acquire) == 0u || !queue || !list) {
        return;
    }
    auto* rt = g_probe.load(std::memory_order_acquire);
    if (!rt) return;

    ComPtr<IUnknown> listIdentity;
    if (FAILED(list->QueryInterface(IID_PPV_ARGS(listIdentity.GetAddressOf()))) || !listIdentity) {
        return;
    }

    ScopeLock lock(rt->stateLock);
    if (!rt->device || !rt->deviceIdentity || !SameDeviceIdentity(queue, rt->deviceIdentity.Get())) {
        return;
    }

    std::uint64_t signalVal = 0;
    auto matchBuffer = [&](ModeCaptureBuffer& buf) {
        for (auto& p : buf.passes) {
            if (p.confirmed || p.listIdentity.Get() != listIdentity.Get()) {
                continue;
            }
            if (signalVal == 0) {
                if (!rt->fence) {
                    if (FAILED(rt->device->CreateFence(0, D3D12_FENCE_FLAG_NONE,
                                                       IID_PPV_ARGS(rt->fence.GetAddressOf()))) ||
                        !rt->fence) {
                        return;
                    }
                }
                const auto next = rt->nextFenceValue + 1;
                if (FAILED(queue->Signal(rt->fence.Get(), next))) {
                    return;
                }
                rt->nextFenceValue = next;
                signalVal = next;
            }
            p.fenceValue = signalVal;
            p.confirmed = true;
            p.listIdentity.Reset();
            const auto prev = g_pendingConfirmCount.load(std::memory_order_relaxed);
            if (prev > 0) {
                g_pendingConfirmCount.fetch_sub(1u, std::memory_order_release);
            }
        }
    };
    matchBuffer(rt->symBuf);
    matchBuffer(rt->asymBuf);
}

void PollKatanaAsymmetricProbe() noexcept {
    if (!g_waitingGpu.load(std::memory_order_acquire)) {
        return;
    }
    auto* rt = g_probe.load(std::memory_order_acquire);
    if (!rt) {
        g_waitingGpu.store(false, std::memory_order_release);
        return;
    }

    AnalysisJob job{};
    bool readyToAnalyze = false;
    {
        ScopeLock lock(rt->stateLock);
        const bool isCleanupOnly = rt->abortCleanupOnly;
        if (!isCleanupOnly && rt->machine.Phase() != BurstPhase::WaitingGpu) {
            g_waitingGpu.store(false, std::memory_order_release);
            return;
        }
        std::uint64_t maxFence = 0;
        std::size_t unconfirmed = 0;
        auto scan = [&](const ModeCaptureBuffer& buf) {
            for (const auto& p : buf.passes) {
                if (!p.confirmed) {
                    ++unconfirmed;
                } else if (p.fenceValue > maxFence) {
                    maxFence = p.fenceValue;
                }
            }
        };
        scan(rt->symBuf);
        scan(rt->asymBuf);

        const auto nowMs = GetTickCount64();
        const auto completed = rt->fence ? rt->fence->GetCompletedValue() : 0ull;
        const bool deviceRemoved = rt->fence && completed == std::numeric_limits<std::uint64_t>::max();
        const bool fenceDone = (maxFence == 0) || deviceRemoved || (completed >= maxFence);
        const bool timedOut = (nowMs >= rt->waitingStartMs) && (nowMs - rt->waitingStartMs > kGpuWaitTimeoutMs);

        // Never release GPU readback buffers before their fence completes (unless device removed).
        if (!fenceDone) {
            return;
        }
        if (unconfirmed > 0 && !timedOut) {
            return;
        }

        if (isCleanupOnly || deviceRemoved) {
            rt->symBuf.ClearAll();
            rt->asymBuf.ClearAll();
            rt->abortCleanupOnly = false;
            g_pendingConfirmCount.store(0u, std::memory_order_release);
            rt->machine.CompleteWaitingGpu(false);
            g_waitingGpu.store(false, std::memory_order_release);
            return;
        }

        job.sceneReportIndex = ++rt->sceneReportIndex;
        job.scene = rt->burstScene;
        job.fovs = rt->burstFovs;
        job.symUvRects = rt->burstSymUvRects;
        job.symDrsRects = rt->symBuf.drsRects;
        job.asymDrsRects = rt->asymBuf.drsRects;
        job.symDroppedTickets = rt->symBuf.droppedTickets;
        job.symDroppedFull = rt->symBuf.droppedReadbackFull;
        job.symDroppedUnsupported = rt->symBuf.droppedUnsupported;
        job.asymDroppedTickets = rt->asymBuf.droppedTickets;
        job.asymDroppedFull = rt->asymBuf.droppedReadbackFull;
        job.asymDroppedUnsupported = rt->asymBuf.droppedUnsupported;

        try {
            job.symPasses = DecodeModeReadback(rt->symBuf);
            job.asymPasses = DecodeModeReadback(rt->asymBuf);
            readyToAnalyze = true;
        } catch (...) {
            readyToAnalyze = false;
        }

        // Release ALL temporary readback memory and texture ComPtrs immediately!
        rt->symBuf.ClearAll();
        rt->asymBuf.ClearAll();
        g_pendingConfirmCount.store(0u, std::memory_order_release);
        rt->machine.CompleteWaitingGpu(readyToAnalyze);
        g_waitingGpu.store(false, std::memory_order_release);
    }

    if (readyToAnalyze) {
        {
            ScopeLock cpuLock(rt->cpuLock);
            job.cpuCallers.assign(rt->cpuCallers.begin(), rt->cpuCallers.begin() + rt->cpuCallerCount);
            job.cpuCallerOverflow = rt->cpuCallerOverflow;
        }
        try {
            RunAnalysisAndLog(job);
        } catch (...) {
            Log("[ASYM-PROBE] Analysis aborted due to an unexpected exception.");
        }
    }
}

void RecordKatanaAsymHookEvent(AsymHookId id, bool applied, bool rejected) noexcept {
    const auto idx = static_cast<std::size_t>(id);
    if (idx >= g_hookCounters.size()) return;
    g_hookCounters[idx].reached.fetch_add(1u, std::memory_order_relaxed);
    if (applied) {
        g_hookCounters[idx].applied.fetch_add(1u, std::memory_order_relaxed);
    } else if (rejected) {
        g_hookCounters[idx].rejected.fetch_add(1u, std::memory_order_relaxed);
    }
}

void RecordKatanaAsymCsmDiagnostic(float p31, float p32, float p34, float tanX, float tanY,
                                   float maxTanX, float maxTanY, bool validMaxTan) noexcept {
    if (!g_csmDiag.captured.exchange(true, std::memory_order_acq_rel)) {
        g_csmDiag.p31 = p31;
        g_csmDiag.p32 = p32;
        g_csmDiag.p34 = p34;
        g_csmDiag.tanX = tanX;
        g_csmDiag.tanY = tanY;
        g_csmDiag.maxTanX = maxTanX;
        g_csmDiag.maxTanY = maxTanY;
        g_csmDiag.validMaxTan = validMaxTan;
    }
}

void RecordKatanaAsymHorizonDiagnostic(float copiedVfov, float eyeVfov, float copiedAspect,
                                       float eyeAspect, float p32, float p34) noexcept {
    if (!g_horizonDiag.captured.exchange(true, std::memory_order_acq_rel)) {
        g_horizonDiag.copiedVfov = copiedVfov;
        g_horizonDiag.eyeVfov = eyeVfov;
        g_horizonDiag.copiedAspect = copiedAspect;
        g_horizonDiag.eyeAspect = eyeAspect;
        g_horizonDiag.p32 = p32;
        g_horizonDiag.p34 = p34;
    }
}

}  // namespace dwvr
