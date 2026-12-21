#include "katana_stereo_ui_internal.hpp"

#include "katana_eye_capture.hpp"
#include "katana_ui_viewport.hpp"
#include "katana_xr_resolution.hpp"
#include "log.hpp"

#include <safetyhook.hpp>

#include <array>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <memory>
#include <span>

namespace dwvr::stock_stereo_detail {

namespace ui_detail {

SRWLOCK markerLock = SRWLOCK_INIT;
std::array<OverheadMarker, kMaxOverheadMarkers> sharedMarkers{};
std::size_t markerLimit{};
UiOwnership<kMaxOverheadMarkers> uiOwnership{};

SRWLOCK packetLock = SRWLOCK_INIT;
KatanaUiPacketMap sharedPackets{};

thread_local StereoUiPass uiPass{};
thread_local HudDiagPass hudDiag{};
thread_local std::uint64_t sslDispatchGenerationCounter{};
thread_local std::array<OverheadMarker, kMaxOverheadMarkers> tlFrameSnapshotMarkers{};
thread_local std::array<UnitLayouts, kMaxOverheadMarkers> tlFrameSnapshotLayouts{};
thread_local std::array<KatanaOverheadAnchor, kMaxOverheadMarkers> tlAnchors{};
thread_local std::unique_ptr<LayoutAnchorTable> tlLayoutTable;
thread_local std::unique_ptr<PacketAnchorFrameCache<KatanaOverheadAnchor>> tlPacketAnchorCache;
thread_local std::size_t tlFrameSnapshotCount{};
thread_local DepthCalibration calibration{};
thread_local alignas(16) std::array<std::byte, 64> tlEyeViewProj{};
thread_local alignas(16) std::array<std::byte, 64> tlWorldElemMat{};

bool EnsureWriterRingSpace(void* writer, std::size_t neededBytes) noexcept {
    if (!writer || !gameImage) {
        return false;
    }
    const auto hasSpace = [&]() noexcept {
        const auto begin = Read<std::uintptr_t>(writer, kWriterRingBeginOffset);
        const auto end = Read<std::uintptr_t>(writer, kWriterRingEndOffset);
        const auto cursor = Read<std::uintptr_t>(writer, kWriterCursorOffset);
        return begin != 0u && cursor >= begin && end >= cursor &&
               (cursor % alignof(std::uint32_t)) == 0u && (end - cursor) >= neededBytes;
    };
    if (hasSpace()) {
        return true;
    }
    using RingFlushFn = void (*)(void*, std::uint8_t);
    reinterpret_cast<RingFlushFn>(const_cast<std::byte*>(gameImage) + kWriterRingFlush)(writer, 0u);
    return hasSpace();
}


bool IsPlausibleUserPtr(std::uintptr_t ptr) noexcept {
    return ptr >= 0x10000u && ptr < 0x0000800000000000ull && (ptr & 7u) == 0u;
}

bool TryReadPtr(std::uintptr_t address, std::uintptr_t& out) noexcept {
    out = 0;
    if (!IsPlausibleUserPtr(address)) {
        return false;
    }
    __try {
        out = *reinterpret_cast<const std::uintptr_t*>(address);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        out = 0;
        return false;
    }
}

bool TryReadU8(std::uintptr_t address, std::uint8_t& out) noexcept {
    out = 0;
    if (address < 0x10000u || address >= 0x0000800000000000ull) {
        return false;
    }
    __try {
        out = *reinterpret_cast<const std::uint8_t*>(address);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        out = 0;
        return false;
    }
}

bool TryReadI16(std::uintptr_t address, std::int16_t& out) noexcept {
    out = 0;
    if (address < 0x10000u || address >= 0x0000800000000000ull || (address & 1u) != 0u) {
        return false;
    }
    __try {
        out = *reinterpret_cast<const std::int16_t*>(address);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        out = 0;
        return false;
    }
}

bool TryReadU32(std::uintptr_t address, std::uint32_t& out) noexcept {
    out = 0;
    if (address < 0x10000u || address >= 0x0000800000000000ull || (address & 3u) != 0u) {
        return false;
    }
    __try {
        out = *reinterpret_cast<const std::uint32_t*>(address);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        out = 0;
        return false;
    }
}

bool TryWriteU32(std::uintptr_t address, std::uint32_t value) noexcept {
    if (address < 0x10000u || address >= 0x0000800000000000ull || (address & 3u) != 0u) {
        return false;
    }
    __try {
        *reinterpret_cast<std::uint32_t*>(address) = value;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool TryReadFloat(std::uintptr_t address, float& out) noexcept {
    out = 0.0f;
    if (address < 0x10000u || address >= 0x0000800000000000ull || (address & 3u) != 0u) {
        return false;
    }
    __try {
        const float value = *reinterpret_cast<const float*>(address);
        if (!std::isfinite(value)) {
            return false;
        }
        out = value;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        out = 0.0f;
        return false;
    }
}

bool TryWriteFloat(std::uintptr_t address, float value) noexcept {
    if (!std::isfinite(value) || address < 0x10000u || address >= 0x0000800000000000ull ||
        (address & 3u) != 0u) {
        return false;
    }
    __try {
        *reinterpret_cast<float*>(address) = value;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// Katana UI routing switch verified at 0x1e4e431..0x1e4e46a and 0x10f9db2..0x10f9dc4:
// UiWidget -> [+0x60] LayoutHolder -> [+0x60] SslWrap -> [+0x20] SslInstance -> [+0x194] bit 1.
// bit 1 == 0 enqueues into #334 (2D HUD); bit 1 == 1 enqueues into #328 (3D stereo world UI).
bool TryResolveWidgetSslFlagsPtr(std::uintptr_t widget, std::uintptr_t& outFlagsAddr) noexcept {
    outFlagsAddr = 0;
    std::uintptr_t layoutHolder{};
    std::uintptr_t sslWrap{};
    std::uintptr_t sslInstance{};
    if (!TryReadPtr(widget + 0x60, layoutHolder) || !IsPlausibleUserPtr(layoutHolder) ||
        !TryReadPtr(layoutHolder + 0x60, sslWrap) || !IsPlausibleUserPtr(sslWrap) ||
        !TryReadPtr(sslWrap + 0x20, sslInstance) || !IsPlausibleUserPtr(sslInstance)) {
        return false;
    }
    outFlagsAddr = sslInstance + 0x194;
    return true;
}

bool IsWidgetDepthTestedPass(std::uintptr_t widget) noexcept {
    std::uintptr_t flagsAddr{};
    std::uint32_t flags{};
    return TryResolveWidgetSslFlagsPtr(widget, flagsAddr) && TryReadU32(flagsAddr, flags) &&
           (flags & 2u) != 0u;
}

bool EnableWidgetDepthTestedPass(std::uintptr_t widget) noexcept {
    std::uintptr_t flagsAddr{};
    std::uint32_t flags{};
    if (!TryResolveWidgetSslFlagsPtr(widget, flagsAddr) || !TryReadU32(flagsAddr, flags)) {
        return false;
    }
    if ((flags & 2u) != 0u) {
        return false;
    }
    return TryWriteU32(flagsAddr, flags | 2u);
}

bool TryReadFloat3(std::uintptr_t address, std::array<float, 3>& out) noexcept {
    out = {};
    if (address < 0x10000u || address >= 0x0000800000000000ull || (address & 3u) != 0u) {
        return false;
    }
    __try {
        const auto* p = reinterpret_cast<const float*>(address);
        const float x = p[0];
        const float y = p[1];
        const float z = p[2];
        if (!std::isfinite(x) || !std::isfinite(y) || !std::isfinite(z)) {
            return false;
        }
        out = {x, y, z};
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        out = {};
        return false;
    }
}

bool TryReadMatrixRows01(std::uintptr_t address, std::array<float, 6>& out) noexcept {
    out = {};
    if (address < 0x10000u || address >= 0x0000800000000000ull || (address & 3u) != 0u) {
        return false;
    }
    __try {
        const auto* p = reinterpret_cast<const float*>(address);
        const float r0x = p[0], r0y = p[1], r0z = p[2];
        const float r1x = p[4], r1y = p[5], r1z = p[6];
        if (!std::isfinite(r0x) || !std::isfinite(r0y) || !std::isfinite(r0z) ||
            !std::isfinite(r1x) || !std::isfinite(r1y) || !std::isfinite(r1z)) {
            return false;
        }
        out = {r0x, r0y, r0z, r1x, r1y, r1z};
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        out = {};
        return false;
    }
}

bool TryReadMatrix4x3(std::uintptr_t address, std::array<float, 12>& out) noexcept {
    out = {};
    if (address < 0x10000u || address >= 0x0000800000000000ull || (address & 3u) != 0u) {
        return false;
    }
    __try {
        const auto* p = reinterpret_cast<const float*>(address);
        const std::array<float, 12> vals{
            p[0], p[1], p[2],
            p[4], p[5], p[6],
            p[8], p[9], p[10],
            p[12], p[13], p[14],
        };
        for (const float v : vals) {
            if (!std::isfinite(v)) {
                return false;
            }
        }
        out = vals;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        out = {};
        return false;
    }
}


bool SameColorBinding(const ColorBinding& a, const ColorBinding& b) noexcept {
    return a.depth == b.depth && a.surface == b.surface;
}

bool SyncSslGpuViewProj(std::uintptr_t sslCtx, std::span<const std::byte, 64> desiredVp) noexcept {
    if (!sslCtx) {
        return false;
    }
    const auto sslWrap = ReadAt<std::uintptr_t>(sslCtx + 0x20);
    if (!sslWrap) {
        return false;
    }
    const auto renderState = ReadAt<std::uintptr_t>(sslWrap + 0x28);
    if (!renderState) {
        return false;
    }
    const auto vpHolder = ReadAt<std::uintptr_t>(renderState + 0x78);
    if (!vpHolder) {
        return false;
    }
    const auto vpBuf = ReadAt<std::uintptr_t>(vpHolder + 0x190);
    if (!vpBuf) {
        return false;
    }
    auto* dst = reinterpret_cast<void*>(vpBuf);
    if (std::memcmp(dst, desiredVp.data(), desiredVp.size()) != 0) {
        std::memcpy(dst, desiredVp.data(), desiredVp.size());
        const auto flags = ReadAt<std::uint64_t>(vpHolder) | 2ull;
        std::memcpy(reinterpret_cast<void*>(vpHolder), &flags, sizeof(flags));
    }
    return true;
}


}  // namespace ui_detail

namespace {

using namespace ui_detail;

constexpr std::size_t kHdrOutputMode3Rva = 0x1cadd8c;
constexpr std::size_t kSslDispatchRva = 0x1eee600;
constexpr std::size_t kSslDispatchGetSslVtableFnRva = 0x1c518a0;

constexpr std::uint8_t kSslDispatchBytes[]{
    0x48, 0x89, 0x5c, 0x24, 0x10, 0x4c, 0x89, 0x4c,
    0x24, 0x20, 0x55, 0x56, 0x57, 0x41, 0x54, 0x41,
};

constexpr std::uint8_t kHdrOutputMode3Bytes[]{
    0x0f, 0xb6, 0xca, 0x83, 0xe9, 0x01, 0x0f, 0x84,
    0x43, 0x02, 0x00, 0x00, 0x83, 0xf9, 0x02, 0x0f,
};

using SslDispatchFn = int (*)(void*, void*, std::uint32_t, void*, std::uint32_t);
std::atomic<SslDispatchFn> originalSslDispatch{};

bool EmitWriterScissorEnable(void* writer, std::uint8_t enable) noexcept {
    if (!writer) {
        return false;
    }
    if (Read<std::uint8_t>(writer, kWriterScissorEnableOffset) == enable) {
        return true;
    }
    if (!EnsureWriterRingSpace(writer, sizeof(std::uint32_t))) {
        return false;
    }
    const auto cursor = Read<std::uintptr_t>(writer, kWriterCursorOffset);
    std::memcpy(static_cast<std::byte*>(writer) + kWriterScissorEnableOffset, &enable, sizeof(enable));
    const std::uint32_t opcode = (static_cast<std::uint32_t>(enable) << 16) | kDisableScissorOpcode;
    std::memcpy(reinterpret_cast<void*>(cursor), &opcode, sizeof(opcode));
    const auto nextCursor = cursor + sizeof(std::uint32_t);
    std::memcpy(static_cast<std::byte*>(writer) + kWriterCursorOffset, &nextCursor, sizeof(nextCursor));
    return true;
}

WriterViewportScissorState ReadWriterViewportScissor(const void* writer) noexcept {
    WriterViewportScissorState state{};
    if (!writer) {
        return state;
    }
    const auto* targets = Read<const std::byte*>(writer, kWriterTargets);
    const auto index = Read<std::int32_t>(writer, kWriterTargetIndex);
    if (!targets || index < 0 || index >= Read<std::int32_t>(writer, kWriterTargetCount)) {
        return state;
    }
    const auto* slot = targets + static_cast<std::size_t>(index) * kTargetEntrySize;
    const auto* vpPtr = Read<const void*>(slot, 0x60);
    const auto* scPtr = Read<const void*>(slot, 0x58);
    if (!vpPtr || !scPtr) {
        return state;
    }
    state.viewport = Read<std::array<std::int32_t, 4>>(vpPtr);
    state.scissor = Read<std::array<std::int32_t, 4>>(scPtr);
    state.minZBits = Read<std::uint32_t>(writer, kWriterMinZOffset);
    state.maxZBits = Read<std::uint32_t>(writer, kWriterMaxZOffset);
    state.scissorEnable = Read<std::uint8_t>(writer, kWriterScissorEnableOffset);
    state.valid = true;
    return state;
}

void ApplyWriterViewportScissor(void* writer, const WriterViewportScissorState& state) noexcept {
    if (!writer || !gameImage || !state.valid) {
        return;
    }
    using SetViewportFn = void (*)(void*, const std::int32_t*);
    using SetScissorRectFn = void (*)(void*, const std::int32_t*);
    std::array<std::int32_t, 6> vp6{
        state.viewport[2], state.viewport[3], state.viewport[0], state.viewport[1], 0, 0,
    };
    std::memcpy(&vp6[4], &state.minZBits, sizeof(state.minZBits));
    std::memcpy(&vp6[5], &state.maxZBits, sizeof(state.maxZBits));
    reinterpret_cast<SetViewportFn>(const_cast<std::byte*>(gameImage) + kWriterSetViewport)(writer, vp6.data());
    reinterpret_cast<SetScissorRectFn>(const_cast<std::byte*>(gameImage) + kWriterSetScissorRect)(
        writer, state.scissor.data());
    EmitWriterScissorEnable(writer, state.scissorEnable);
}

// 1FE3723 skips the viewport setup at 1FE3A43 on #334. Keep full state
// through both draws. Never restore it onto a nested or replaced surface.
struct SslViewportScope {
    void* writer;
    ColorBinding binding;
    WriterViewportScissorState saved;
    WriterViewportScissorState full;

    bool SameTarget() const noexcept {
        const auto current = GetColorBinding(writer);
        return current && current->depth == binding.depth && current->surface == binding.surface;
    }

    bool Prepare() const noexcept {
        if (!full.valid || !SameTarget() || !EnsureWriterRingSpace(writer, 160)) return false;
        if (ReadWriterViewportScissor(writer) == full) return true;
        ApplyWriterViewportScissor(writer, full);
        return ReadWriterViewportScissor(writer) == full;
    }

    bool Clear(const void* context, std::uint32_t color) const noexcept {
        if (!Prepare()) return false;
        using ClearFn = bool (*)(const void*, std::uint32_t, std::uint32_t, float, std::uint32_t);
        const auto clear = reinterpret_cast<ClearFn>(const_cast<std::byte*>(gameImage) + kClearBindings);
        return clear(context, 0x0fu, color, 1.0f, 0u) && Prepare();
    }

    ~SslViewportScope() {
        if (saved.valid && SameTarget() && !(ReadWriterViewportScissor(writer) == saved) &&
            EnsureWriterRingSpace(writer, 64)) ApplyWriterViewportScissor(writer, saved);
    }
};

enum class ViewportStage { Overhead, Hud, Capture, Apply };

void ReportViewport(ViewportStage stage) noexcept {
    const auto& work = recording;
    if (!work.pair || !work.context) return;
    const auto color = GetColorBinding(work.writer);
    const auto state = ReadWriterViewportScissor(work.writer);
    if (!color || !state.valid) return;
    const auto mode = GetKatanaUpscalerMode();
    const auto eye = work.slot == kKatanaStereoRightSlot ? 1u : 0u;
    const auto rt = Read<KatanaXrExtent>(color->surface, 0x48);
    const auto* targets = Read<const std::byte*>(work.writer, kWriterTargets);
    const auto* slot = targets + static_cast<std::size_t>(color->depth) * kTargetEntrySize;
    const auto* depth = Read<const void*>(slot, 0x08);
    const auto ds = depth ? Read<KatanaXrExtent>(depth, 0x48) : KatanaXrExtent{};
    const auto input = Read<KatanaXrExtent>(work.context, 0x778);
    const auto xr = GetKatanaXrRenderExtent();
    const auto& v = state.viewport;
    const auto& sc = state.scissor;
    const bool full = state == FullSslState(state, rt.width, rt.height);
    constexpr std::array names{"#328 entry", "#334 entry", "pre-HDR3", "post-Apply"};
    const auto index = static_cast<unsigned>(stage);
    // Report both full and clipped entries once per configuration, even if they alternate.
    using Key = std::array<std::uint32_t, 9>;
    static thread_local std::array<std::array<Key, 2>, 8> last{};
    const Key key{mode, input.width, input.height, xr.width, xr.height, rt.width, rt.height, ds.width, ds.height};
    auto& previous = last[index * 2 + eye];
    if (previous[full] == key) return;
    if (previous[!full] != key) previous = {};
    previous[full] = key;
    char msg[320]{};
    std::snprintf(msg, sizeof(msg), "Katana %s eye=%u mode=%u ctx=%ux%u xr=%ux%u RT=%ux%u DS=%ux%u "
                  "vp=(%d,%d %dx%d) sc=%u(%d,%d %dx%d) full=%u.",
                  names[index], eye, mode, input.width, input.height, xr.width, xr.height, rt.width, rt.height,
                  ds.width, ds.height, v[0], v[1], v[2], v[3], static_cast<unsigned>(state.scissorEnable),
                  sc[0], sc[1], sc[2], sc[3], static_cast<unsigned>(full));
    Log(msg);
}


bool ReadSslGlyphFlag(const void* renderMgr) noexcept {
    if (!renderMgr || !gameImage) {
        return false;
    }
    std::uintptr_t r12{};
    std::uintptr_t vt{};
    std::uintptr_t fn{};
    std::uintptr_t ssl{};
    std::uint8_t flag{};
    const auto image = reinterpret_cast<std::uintptr_t>(gameImage);
    return TryReadPtr(reinterpret_cast<std::uintptr_t>(renderMgr) + 0xf0, r12) &&
           TryReadPtr(r12, vt) &&
           TryReadPtr(vt + 0x128, fn) && fn == image + kSslDispatchGetSslVtableFnRva &&
           TryReadPtr(r12 + 0x48, ssl) &&
           TryReadU8(ssl + 0x4a0, flag) && flag != 0u;
}

int HookSslDispatch(void* package, void* renderMgr, std::uint32_t viewId, void* param4,
                    std::uint32_t isDepthTested) noexcept {
    const auto orig = originalSslDispatch.load(std::memory_order_acquire);
    if (!orig) {
        return 0;
    }
    auto& work = recording;
    const bool captureDualHud =
        ready.load(std::memory_order_acquire) && work.pair && work.slot == 0u && work.colorEyes == 1u &&
        !work.hudCaptured && isDepthTested == 0u && package == work.scene.package && work.writer &&
        work.context && gameImage;
    const bool overhead = isDepthTested && uiPass.active && work.pair && work.writer && gameImage &&
                          package == work.scene.package && work.colorEyes == uiPass.eye;
    if (!captureDualHud && !overhead) {
        // Also protect non-stereo (menu/settings/title/cutscene) and secondary #334
        // SSL passes when XR resolution override is active and the writer viewport or
        // scissor disagrees with the bound color target.
        const auto xr = GetKatanaXrRenderExtent();
        if (xr.width != 0u && xr.height != 0u && gameImage) {
            void* writer = work.writer ? work.writer : Read<void*>(gameImage + 0x3bbb838);
            const auto color = GetColorBinding(writer);
            const auto initial = ReadWriterViewportScissor(writer);
            if (color && initial.valid) {
                const auto rt = Read<KatanaXrExtent>(color->surface, 0x48);
                const auto full = FullSslState(initial, rt.width, rt.height);
                if (full.valid && !(initial == full)) {
                    static std::atomic<bool> loggedNonStereoFix{};
                    if (!loggedNonStereoFix.exchange(true, std::memory_order_relaxed)) {
                        char msg[224]{};
                        std::snprintf(msg, sizeof(msg),
                                      "Katana corrected non-stereo SSL viewport/scissor on RT=%ux%u "
                                      "(was vp=(%d,%d %dx%d) sc=%u(%d,%d %dx%d), depthTested=%u).",
                                      rt.width, rt.height, initial.viewport[0], initial.viewport[1],
                                      initial.viewport[2], initial.viewport[3],
                                      static_cast<unsigned>(initial.scissorEnable),
                                      initial.scissor[0], initial.scissor[1], initial.scissor[2],
                                      initial.scissor[3], isDepthTested);
                        Log(msg);
                    }
                    SslViewportScope viewport{writer, *color, initial, full};
                    viewport.Prepare();
                    return orig(package, renderMgr, viewId, param4, isDepthTested);
                }
            }
        }
        return orig(package, renderMgr, viewId, param4, isDepthTested);
    }
    const auto startColor = GetColorBinding(work.writer);
    if (!startColor || (captureDualHud && (startColor->depth != work.base.depth ||
                                           startColor->surface != work.base.surface))) {
        return orig(package, renderMgr, viewId, param4, isDepthTested);
    }
    const auto initial = ReadWriterViewportScissor(work.writer);
    const auto rt = Read<KatanaXrExtent>(startColor->surface, 0x48);
    ReportViewport(overhead ? ViewportStage::Overhead : ViewportStage::Hud);
    if (!initial.valid || (overhead && rt != GetKatanaXrRenderExtent())) {
        return orig(package, renderMgr, viewId, param4, isDepthTested);
    }
    SslViewportScope viewport{work.writer, *startColor, initial, FullSslState(initial, rt.width, rt.height)};
    if (overhead) {
        viewport.Prepare();
        return orig(package, renderMgr, viewId, param4, isDepthTested);
    }

    const bool corrected = !(initial == viewport.full);
    const bool clearedBlack = viewport.Clear(work.context, 0xff000000u);
    if (clearedBlack && corrected) {
        work.hudClearFixes |= 1u;
    }
    if (clearedBlack && ReadSslGlyphFlag(renderMgr)) {
        work.hudGlyphFlagMask |= 1u;
    }
    hudDiag = {};
    hudDiag.active = clearedBlack;
    hudDiag.pass = 0u;
    const int result = orig(package, renderMgr, viewId, param4, isDepthTested);
    hudDiag = {};
    if (!clearedBlack) {
        return result;
    }
    const auto afterBlackColor = GetColorBinding(work.writer);
    if (!afterBlackColor || afterBlackColor->depth != work.base.depth ||
        afterBlackColor->surface != work.base.surface) {
        return result;
    }
    if (!MarkKatanaHudCapturePass(*work.pair, 0u, work.writer, work.base.surface)) {
        return result;
    }

    // Restore the full desktop canvas even if Pass 1 changed it.
    if (viewport.Clear(work.context, 0xff808080u)) {
        if (corrected) {
            work.hudClearFixes |= 2u;
            if (FirstReport(Stage::HudClearClipFixed)) {
                Log("Katana verified the desktop viewport and scissor before both #334 HUD draws.");
            }
        }
        if (ReadSslGlyphFlag(renderMgr)) {
            work.hudGlyphFlagMask |= 2u;
        }
        hudDiag = {};
        hudDiag.active = true;
        hudDiag.pass = 1u;
        orig(package, renderMgr, viewId, param4, isDepthTested);
        hudDiag = {};
        const auto afterGrayColor = GetColorBinding(work.writer);
        if (afterGrayColor && afterGrayColor->depth == work.base.depth &&
            afterGrayColor->surface == work.base.surface) {
            if (MarkKatanaHudCapturePass(*work.pair, 1u, work.writer, work.base.surface)) {
                work.hudCaptured = true;
                if (FirstReport(Stage::TransparentHudCaptureActive)) {
                    Log("Katana enabled lossless dual-background (black/gray) 2D #334 HUD capture for curved 4:3 VR composition.");
                }
            }
            // Clear the Pass-2 0xFF808080 matting canvas back to pure black right after
            // queuing the GPU copy marker so bright gray never reaches DXGI Present or
            // PresentMenuFrame on battle enter warmup, battle exit, or stalled fallback.
            if (viewport.Clear(work.context, 0xff000000u) &&
                FirstReport(Stage::HudMatteClearedAfterCapture)) {
                Log("Katana cleared the Pass-2 gray HUD matting background back to black after queuing capture.");
            }
        }
    }
    if (!work.hudCaptured) {
        FailKatanaHudCapture(*work.pair);
    }
    return result;
}


void CaptureEyeBeforeHdrOutputMode3(SafetyHookContext& ctx) noexcept {
    auto& work = recording;
    if (!ready.load(std::memory_order_acquire) || static_cast<std::uint8_t>(ctx.rdx) != 3u) {
        return;
    }
    if (!IsStereoPass(ctx.rbx, ctx.rbp, work.slot)) {
        return;
    }
    const std::uint32_t eye = work.slot == kKatanaStereoRightSlot ? 1u : 0u;
    ReportViewport(ViewportStage::Capture);
    CaptureKatanaStereoEyeColor(work, eye);
    if (work.colorEyes == eye + 1u && FirstReport(Stage::PureEyeCaptureBeforeHdrOut)) {
        Log("Katana captured pure 5K stereo eye scene (+ #328 3D overhead UI) before HdrOutput Mode=3.");
    }
}


constexpr std::array kStereoUiCoreSites{
    Site{kHdrOutputMode3Rva, kHdrOutputMode3Bytes, &CaptureEyeBeforeHdrOutputMode3},
};

}  // namespace

void ReportKatanaApplyViewport() noexcept {
    ReportViewport(ViewportStage::Apply);
}

void ClearKatanaStereoUiPass() noexcept {
    uiPass = {};
    hudDiag = {};
}

bool InstallKatanaStereoUiInlineHooks(HMODULE game) noexcept {
    if (!game) {
        return false;
    }
    if (originalSslDispatch.load(std::memory_order_acquire) != nullptr) {
        return true;
    }
    auto* image = reinterpret_cast<std::byte*>(game);
    if (std::memcmp(image + kSslDispatchRva, kSslDispatchBytes, sizeof(kSslDispatchBytes)) != 0) {
        Log("Katana dual-background HUD hook skipped due to different instructions at SSL_Dispatch.");
        return false;
    }
    try {
        auto hook = std::make_unique<SafetyHookInline>(safetyhook::create_inline(
            image + kSslDispatchRva, &HookSslDispatch, SafetyHookInline::StartDisabled));
        if (!*hook) {
            return false;
        }
        originalSslDispatch.store(hook->original<SslDispatchFn>(), std::memory_order_release);
        if (!hook->enable()) {
            originalSslDispatch.store(nullptr, std::memory_order_release);
            return false;
        }
        hook.release();
        Log("Installed Katana dual-background (black/gray) 2D #334 HUD matting hook.");
        return true;
    } catch (...) {
        originalSslDispatch.store(nullptr, std::memory_order_release);
        return false;
    }
}


std::span<const Site> GetKatanaStereoUiSites() noexcept {
    return kStereoUiCoreSites;
}

}  // namespace dwvr::stock_stereo_detail
