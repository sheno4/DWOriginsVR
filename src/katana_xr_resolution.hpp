#pragma once

#include <windows.h>

#include <cstdint>

namespace dwvr {

struct KatanaXrExtent {
    std::uint32_t width{};
    std::uint32_t height{};
    bool operator==(const KatanaXrExtent&) const noexcept = default;
};

struct KatanaUpscalerSizes {
    KatanaXrExtent output{};
    KatanaXrExtent input{};
};

// An empty result means Configure must run before we can publish a size.
inline KatanaXrExtent KatanaRenderInput(KatanaXrExtent target, std::uint32_t mode,
                                        KatanaUpscalerSizes adapter) noexcept {
    if (!mode) return target;
    if (adapter.output != target || !adapter.input.width || !adapter.input.height ||
        adapter.input.width > 16384u || adapter.input.height > 16384u) return {};
    return adapter.input;
}

inline bool KatanaNeedsResolutionRefresh(KatanaXrExtent expected, KatanaXrExtent context,
                                         KatanaXrExtent globals) noexcept {
    return !expected.width || !expected.height || context != expected || globals != expected;
}

inline bool KatanaRefreshDue(std::uint32_t attempt) noexcept {
    return attempt < 3 || attempt % 120 == 0;
}

// HdrOutput Mode=1 must only push an offscreen OpenXR eye target once the live
// scene depth allocation matches the target extent:
// - Native mode (mode == 0): BeginScene (0x1FD67A3) attaches scene depth sized
//   to [renderCtx+0x778] (context). Forcing a taller/wider XR offscreen RT before
//   OverrideRenderCtxResolution updates context causes ValidateRenderTargetSet
//   (0x2211DC0) to reject BeginScene, so EndScene pops early and HdrOutput Mode=3
//   underflows targetIndex to -1 and crashes at 0x1CAE753.
// - Upscaler modes (mode != 0): BeginScene (0x1FD6765) attaches the upscaler
//   adapter's output depth (adapter.output), so only override once adapter.output
//   matches target.
inline KatanaXrExtent KatanaHdrOutputExtent(KatanaXrExtent target, std::uint32_t mode,
                                            KatanaXrExtent context,
                                            KatanaUpscalerSizes adapter) noexcept {
    if (!target.width || !target.height) {
        return {};
    }
    if (!mode) {
        return context == target ? target : KatanaXrExtent{};
    }
    return adapter.output == target ? target : KatanaXrExtent{};
}

// HdrOutput Mode=1 attaches the inherited desktop depth surface to the offscreen
// XR eye RT whenever depth >= RT on both axes (e.g. 3840x3264 over 3072x3264 when
// upscaling is off). Detach whenever the inherited depth does not exactly match RT.
inline bool KatanaShouldDetachHdrOutputDepth(KatanaXrExtent depth, KatanaXrExtent color) noexcept {
    return color.width != 0u && color.height != 0u && (depth.width != color.width || depth.height != color.height);
}

// Katana allocates default depth at max(desktop, render) per axis. Viewport and
// scissor helpers that prefer slot->depth over slot->color must use the bound color
// target whenever color is present and depth is larger on either axis.
inline bool KatanaShouldClampDepthViewportToColor(KatanaXrExtent depth, KatanaXrExtent color) noexcept {
    return color.width != 0u && color.height != 0u && (depth.width > color.width || depth.height > color.height);
}

std::uint32_t GetKatanaUpscalerMode() noexcept;

void SetKatanaXrRenderExtent(std::uint32_t width, std::uint32_t height) noexcept;
KatanaXrExtent GetKatanaXrRenderExtent() noexcept;
bool InstallKatanaXrResolution(HMODULE game) noexcept;
void SyncKatanaXrResolution(const void* renderContext) noexcept;

}  // namespace dwvr
