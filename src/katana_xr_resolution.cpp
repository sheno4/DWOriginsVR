#include "katana_xr_resolution.hpp"

#include "log.hpp"

#include <safetyhook.hpp>

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <memory>
#include <span>
#include <vector>

namespace dwvr {
namespace {

constexpr std::size_t kRenderWidthRva = 0x3bf32fc;
constexpr std::size_t kRenderHeightRva = 0x3bf3300;
constexpr std::size_t kRenderResDirtyRva = 0x3bf331a;
constexpr std::size_t kUpscalerMgrPtrRva = 0x3bf5630;
constexpr std::size_t kGlobalWriterPtrRva = 0x3bbb838;
constexpr std::size_t kUpscalerModeOffset = 0x4000088;

constexpr std::size_t kRenderCtxResLoopRva = 0xcc337a;
constexpr std::size_t kUpscalerDirtyCheckRva = 0xcc3481;
constexpr std::size_t kUpscalerConfigureTargetRva = 0xcc34e8;
constexpr std::size_t kHdrOutputForcePushRva = 0x1cae071;
constexpr std::size_t kHdrOutputSdrCheckRva = 0x1cae08e;
constexpr std::size_t kHdrOutputPushExtentRva = 0x1cae1ce;
constexpr std::size_t kHdrOutputDepthCheckRva = 0x1cae312;
constexpr std::size_t kSetViewportFromSurfaceRva = 0x1cb8710;
constexpr std::size_t kRestoreViewportFromPtrRva = 0x1c9ff9e;
constexpr std::size_t kSetScissorFromSurfaceRva = 0x1c7d900;
constexpr std::size_t kApplyViewportColorOnlyRva = 0x1c9fe20;

constexpr std::uint32_t kMinXrExtent = 640u;
constexpr std::uint32_t kMaxXrExtent = 8192u;

constexpr std::uint8_t kRenderCtxResLoopBytes[]{
    0x8b, 0x05, 0x7c, 0xff, 0xf2, 0x02, 0x89, 0x81,
    0x78, 0x07, 0x00, 0x00, 0x8b, 0x05, 0x74, 0xff,
};
constexpr std::uint8_t kUpscalerDirtyCheckBytes[]{
    0x44, 0x3b, 0x81, 0xa8, 0x16, 0x00, 0x00, 0x75, 0x1b, 0x8b, 0x81, 0xac, 0x16, 0x00, 0x00,
};
constexpr std::uint8_t kUpscalerConfigureTargetBytes[]{
    0x44, 0x89, 0x7c, 0x24, 0x28, 0x44, 0x89, 0x74,
    0x24, 0x20, 0xe8, 0x59, 0x8a, 0xbd, 0x00, 0x84,
};
constexpr std::uint8_t kHdrOutputForcePushBytes[]{
    0x48, 0x8b, 0xcb, 0x48, 0x8b, 0x03, 0xff, 0x90,
    0x20, 0x02, 0x00, 0x00, 0x48, 0x8b, 0xf8, 0x48,
};
constexpr std::uint8_t kHdrOutputSdrCheckBytes[]{
    0x84, 0xc0, 0x74, 0x0e, 0x48, 0x8b, 0x17, 0x48, 0x8b, 0xcf, 0xff, 0x52, 0x68, 0x83, 0xf8, 0x01,
};
constexpr std::uint8_t kHdrOutputPushExtentBytes[]{
    0x48, 0x89, 0x4d, 0xa8, 0x4d, 0x85, 0xf6, 0x74,
    0x3a, 0x41, 0x0f, 0xb7, 0x46, 0x48, 0x44, 0x3b,
};
constexpr std::uint8_t kHdrOutputDepthCheckBytes[]{
    0x4d, 0x85, 0xf6, 0x0f, 0x84, 0x66, 0x01, 0x00,
    0x00, 0x44, 0x3b, 0xf8, 0x0f, 0x8d, 0x8c, 0x02,
};
constexpr std::uint8_t kSetViewportFromSurfaceBytes[]{
    0x40, 0x56, 0x48, 0x81, 0xec, 0xb0, 0x00, 0x00,
    0x00, 0x48, 0x8b, 0x05, 0x38, 0x53, 0xeb, 0x01,
};
constexpr std::uint8_t kRestoreViewportFromPtrBytes[]{
    0x8b, 0x42, 0x48, 0x45, 0x33, 0xd2, 0x48, 0x8b,
    0x0d, 0x8d, 0xb8, 0xf1, 0x01, 0x89, 0x44, 0x24,
};
constexpr std::uint8_t kSetScissorFromSurfaceBytes[]{
    0x4c, 0x8b, 0xdc, 0x49, 0x89, 0x5b, 0x08, 0x49,
    0x89, 0x6b, 0x10, 0x49, 0x89, 0x73, 0x20, 0x57,
};
constexpr std::uint8_t kApplyViewportColorOnlyBytes[]{
    0x48, 0x83, 0xec, 0x48, 0x48, 0x8b, 0x05, 0x2d,
    0xdc, 0xec, 0x01, 0x48, 0x33, 0xc4, 0x48, 0x89,
};

std::atomic<bool> installed{};
std::atomic<std::byte*> gameBase{};
std::atomic<std::uint32_t> targetWidth{};
std::atomic<std::uint32_t> targetHeight{};
std::atomic<std::uint32_t> upscalerAppliedWidth{};
std::atomic<std::uint32_t> upscalerAppliedHeight{};
std::atomic<std::uint32_t> lastUpscalerMode{UINT32_MAX};
std::atomic<std::uint32_t> syncAttempts{};
std::atomic<bool> loggedAppliedNative{};
std::atomic<bool> loggedAppliedUpscaler{};
std::atomic<bool> loggedOffscreenTarget{};
std::atomic<std::uint64_t> lastLoggedDetachKey{};
std::atomic<std::uint64_t> lastLoggedViewportClampKey{};

template <typename T>
T Read(const void* address, std::size_t offset = 0) noexcept {
    T result{};
    std::memcpy(&result, static_cast<const std::byte*>(address) + offset, sizeof(result));
    return result;
}

template <typename T>
T ReadAt(std::uintptr_t address) noexcept {
    return Read<T>(reinterpret_cast<const void*>(address));
}

std::uint32_t ReadUpscalerMode(const std::byte* base) noexcept {
    if (!base) {
        return 0u;
    }
    const auto* manager = Read<const void*>(base + kUpscalerMgrPtrRva);
    return manager != nullptr ? Read<std::uint32_t>(manager, kUpscalerModeOffset) : 0u;
}

KatanaUpscalerSizes ReadAdapterSizes(const std::byte* base, std::uint32_t mode) noexcept {
    if (!mode) return {};
    const auto* manager = Read<const void*>(base + kUpscalerMgrPtrRva);
    const auto* adapter = manager ? Read<const void*>(manager, 0x4000078) : nullptr;
    if (!adapter) return {};
    return {Read<KatanaXrExtent>(adapter, 0x18), Read<KatanaXrExtent>(adapter, 0x20)};
}

void RequestKatanaRenderResRefresh(std::byte* base) noexcept {
    if (!base) {
        return;
    }
    constexpr std::uint8_t kDirty = 1;
    std::memcpy(base + kRenderResDirtyRva, &kDirty, sizeof(kDirty));
}

bool HasActiveTarget(std::uint32_t& outWidth, std::uint32_t& outHeight) noexcept {
    outWidth = targetWidth.load(std::memory_order_acquire);
    outHeight = targetHeight.load(std::memory_order_acquire);
    return outWidth >= kMinXrExtent && outHeight >= kMinXrExtent &&
           outWidth <= kMaxXrExtent && outHeight <= kMaxXrExtent;
}

void OverrideRenderCtxResolution(SafetyHookContext&) noexcept {
    auto* base = gameBase.load(std::memory_order_acquire);
    std::uint32_t width{};
    std::uint32_t height{};
    if (!base || !HasActiveTarget(width, height)) {
        return;
    }
    // ApplyDisplayChanges seeds the globals with the desktop preset even
    // when UpdateUpscaler skips Configure on a repeated dirty refresh.
    const auto mode = ReadUpscalerMode(base);
    const auto input = KatanaRenderInput({width, height}, mode, ReadAdapterSizes(base, mode));
    if (!input.width) return;
    std::memcpy(base + kRenderWidthRva, &input.width, sizeof(input.width));
    std::memcpy(base + kRenderHeightRva, &input.height, sizeof(input.height));
    if (mode) return;
    if (!loggedAppliedNative.exchange(true, std::memory_order_relaxed)) {
        char message[168]{};
        std::snprintf(message, sizeof(message),
                      "Katana applied OpenXR runtime native eye resolution %ux%u (desktop window unchanged).",
                      width, height);
        Log(message);
    }
}

void TriggerUpscalerXrReconfigure(SafetyHookContext& ctx) noexcept {
    std::uint32_t width{};
    std::uint32_t height{};
    if (!ctx.rcx || !HasActiveTarget(width, height)) {
        return;
    }
    const auto requestedMode = static_cast<std::uint32_t>(ctx.r8);
    if (requestedMode == 0u) {
        return;
    }
    if (upscalerAppliedWidth.load(std::memory_order_acquire) != width ||
        upscalerAppliedHeight.load(std::memory_order_acquire) != height) {
        // Set [settingsMgr+0x16B7] so Katana re-runs UpscalerMgr::Configure
        // immediately after OpenXR supplies its per-eye extent.
        constexpr std::uint8_t kDirty = 1;
        std::memcpy(reinterpret_cast<void*>(ctx.rcx + 0x16b7), &kDirty, sizeof(kDirty));
    }
}

void OverrideUpscalerTargetResolution(SafetyHookContext& ctx) noexcept {
    std::uint32_t width{};
    std::uint32_t height{};
    if (!HasActiveTarget(width, height)) {
        return;
    }
    ctx.r14 = width;
    ctx.r15 = height;
    upscalerAppliedWidth.store(width, std::memory_order_release);
    upscalerAppliedHeight.store(height, std::memory_order_release);
    if (!loggedAppliedUpscaler.exchange(true, std::memory_order_relaxed)) {
        char message[176]{};
        std::snprintf(message, sizeof(message),
                      "Katana configured DLSS/FSR/XeSS output target to OpenXR eye resolution %ux%u.",
                      width, height);
        Log(message);
    }
}

KatanaXrExtent ResolveHdrOutputTargetExtent(std::uintptr_t renderCtx) noexcept {
    const auto* base = gameBase.load(std::memory_order_acquire);
    std::uint32_t width{};
    std::uint32_t height{};
    if (!base || !renderCtx || !HasActiveTarget(width, height)) {
        return {};
    }
    const auto mode = ReadUpscalerMode(base);
    const auto context = ReadAt<KatanaXrExtent>(renderCtx + 0x778);
    const auto adapter = ReadAdapterSizes(base, mode);
    return KatanaHdrOutputExtent({width, height}, mode, context, adapter);
}

void ForceOffscreenHdrOutputForXr(SafetyHookContext& ctx) noexcept {
    const auto desired = ResolveHdrOutputTargetExtent(ctx.rbx);
    if (!desired.width || !desired.height) {
        return;
    }
    // Check whether the currently bound surface already matches the OpenXR eye extent.
    const auto writer = ReadAt<std::uintptr_t>(ctx.rbx + 0x20);
    std::uint32_t boundW{};
    std::uint32_t boundH{};
    if (writer) {
        const auto index = ReadAt<std::int32_t>(writer + 0x299c);
        const auto targets = ReadAt<std::uintptr_t>(writer + 0x2990);
        if (targets && index >= 0 && index < ReadAt<std::int32_t>(writer + 0x2998)) {
            const auto entry = targets + static_cast<std::size_t>(index) * 0x268;
            if (ReadAt<std::uint32_t>(entry) > 0) {
                if (const auto surface = ReadAt<std::uintptr_t>(entry + 0x10)) {
                    boundW = ReadAt<std::uint32_t>(surface + 0x48);
                    boundH = ReadAt<std::uint32_t>(surface + 0x4c);
                }
            }
        }
    }
    if (boundW != desired.width || boundH != desired.height) {
        // Force sil=1 so HdrOutput Mode=1 always allocates the full-resolution
        // offscreen [renderCtx+0xB8] target even when DLSS's smaller internal
        // input size happens to match the desktop window dimensions.
        ctx.rsi = (ctx.rsi & ~std::uintptr_t{0xff}) | 1u;
    }
}

void BypassHdrOutputSdrGateForXr(SafetyHookContext& ctx) noexcept {
    const auto desired = ResolveHdrOutputTargetExtent(ctx.rbx);
    if (!desired.width || !desired.height) {
        return;
    }
    if ((ctx.rsi & 0xffu) != 0u) {
        // Take Katana's direct branch to the SIL gate at 1CAE0A0.
        ctx.rax &= ~std::uintptr_t{0xff};
    }
}

void OverrideOffscreenHdrOutputExtent(SafetyHookContext& ctx) noexcept {
    const auto desired = ResolveHdrOutputTargetExtent(ctx.r15);
    if (!desired.width || !desired.height) {
        return;
    }
    ctx.r12 = desired.width;
    ctx.rcx = desired.height;
    if (!loggedOffscreenTarget.exchange(true, std::memory_order_relaxed)) {
        char message[168]{};
        std::snprintf(message, sizeof(message),
                      "Katana allocated offscreen HdrOutput eye target at OpenXR resolution %ux%u.",
                      desired.width, desired.height);
        Log(message);
    }
}

std::uint64_t PackExtentPairKey(KatanaXrExtent a, KatanaXrExtent b) noexcept {
    return (static_cast<std::uint64_t>(a.width & 0xffffu) << 48) |
           (static_cast<std::uint64_t>(a.height & 0xffffu) << 32) |
           (static_cast<std::uint64_t>(b.width & 0xffffu) << 16) |
           static_cast<std::uint64_t>(b.height & 0xffffu);
}

std::uintptr_t ResolveBoundColorForOversizedDepth(std::uintptr_t writer, std::uintptr_t surface,
                                                  bool allowDefaultDepthMatch) noexcept {
    std::uint32_t targetW{};
    std::uint32_t targetH{};
    if (!writer || !surface || !HasActiveTarget(targetW, targetH)) {
        return surface;
    }
    const auto index = ReadAt<std::int32_t>(writer + 0x299c);
    const auto count = ReadAt<std::int32_t>(writer + 0x2998);
    const auto targets = ReadAt<std::uintptr_t>(writer + 0x2990);
    if (!targets || index < 0 || index >= count) {
        return surface;
    }
    const auto entry = targets + static_cast<std::size_t>(index) * 0x268;
    if (ReadAt<std::int32_t>(entry) <= 0) {
        return surface;
    }
    const auto depth = ReadAt<std::uintptr_t>(entry + 0x08);
    const auto color = ReadAt<std::uintptr_t>(entry + 0x10);
    if (!color) {
        return surface;
    }
    const bool matchesBoundDepth = depth != 0u && surface == depth;
    const bool matchesDefaultDepth =
        allowDefaultDepthMatch && !matchesBoundDepth && surface == ReadAt<std::uintptr_t>(writer + 0x47b0);
    if (!matchesBoundDepth && !matchesDefaultDepth) {
        return surface;
    }
    const auto depthSize = ReadAt<KatanaXrExtent>(surface + 0x48);
    const auto colorSize = ReadAt<KatanaXrExtent>(color + 0x48);
    if (!KatanaShouldClampDepthViewportToColor(depthSize, colorSize)) {
        return surface;
    }
    const auto key = PackExtentPairKey(colorSize, depthSize);
    if (lastLoggedViewportClampKey.exchange(key, std::memory_order_relaxed) != key) {
        char message[176]{};
        std::snprintf(message, sizeof(message),
                      "Katana clamped oversized DS viewport/scissor to bound color target (RT=%ux%u DS=%ux%u).",
                      colorSize.width, colorSize.height, depthSize.width, depthSize.height);
        Log(message);
    }
    return color;
}

void AllowSupersampledHdrOutput(SafetyHookContext& ctx) noexcept {
    std::uint32_t targetW{};
    std::uint32_t targetH{};
    if (!ctx.r14 || !ctx.rbp || !HasActiveTarget(targetW, targetH)) {
        return;
    }
    if (static_cast<std::int32_t>(ctx.r15) >= static_cast<std::int32_t>(ctx.rax)) {
        return;
    }
    const auto newRt = ReadAt<std::uintptr_t>(ctx.rbp - 0x50);
    if (!newRt) {
        return;
    }
    const auto rtSize = ReadAt<KatanaXrExtent>(newRt + 0x48);
    const auto depthSize = ReadAt<KatanaXrExtent>(ctx.r14 + 0x48);
    if (KatanaShouldDetachHdrOutputDepth(depthSize, rtSize)) {
        // Detach any mismatched desktop depth buffer (smaller, such as 3840x2176,
        // or wider/taller, such as 3840x3264 when DLSS is off over a 3072x3264 XR
        // eye target) so HdrOutput Mode=1 takes its native no-depth push path
        // (0x1CAE481) consistently in both upscaled and native modes.
        ctx.r14 = 0;
        const auto key = PackExtentPairKey(rtSize, depthSize);
        if (lastLoggedDetachKey.exchange(key, std::memory_order_relaxed) != key) {
            char message[176]{};
            std::snprintf(message, sizeof(message),
                          "Katana enabled supersampled HdrOutput target (%ux%u over %ux%u desktop depth).",
                          rtSize.width, rtSize.height, depthSize.width, depthSize.height);
            Log(message);
        }
    }
}

void ClampSetViewportSurfaceToColor(SafetyHookContext& ctx) noexcept {
    ctx.r9 = ResolveBoundColorForOversizedDepth(ctx.r8, ctx.r9, false);
}

void ClampRestoreViewportSurfaceToColor(SafetyHookContext& ctx) noexcept {
    const auto* base = gameBase.load(std::memory_order_acquire);
    if (!base) {
        return;
    }
    const auto writer = Read<std::uintptr_t>(base + kGlobalWriterPtrRva);
    ctx.rdx = ResolveBoundColorForOversizedDepth(writer, ctx.rdx, true);
}

void ClampSetScissorSurfaceToColor(SafetyHookContext& ctx) noexcept {
    ctx.r9 = ResolveBoundColorForOversizedDepth(ctx.r8, ctx.r9, false);
}

void ClampApplyViewportPreferColor(SafetyHookContext& ctx) noexcept {
    if (!ctx.rdx || (ctx.r8 & 0xffu) == 0u) {
        return;
    }
    const auto writer = ReadAt<std::uintptr_t>(ctx.rdx + 0x20);
    if (!writer) {
        return;
    }
    const auto index = ReadAt<std::int32_t>(writer + 0x299c);
    const auto count = ReadAt<std::int32_t>(writer + 0x2998);
    const auto targets = ReadAt<std::uintptr_t>(writer + 0x2990);
    if (!targets || index < 0 || index >= count) {
        return;
    }
    const auto entry = targets + static_cast<std::size_t>(index) * 0x268;
    const auto depth = ReadAt<std::uintptr_t>(entry + 0x08);
    if (depth && ResolveBoundColorForOversizedDepth(writer, depth, false) != depth) {
        ctx.r8 &= ~std::uintptr_t{0xffu};
    }
}

struct Site {
    std::size_t rva;
    std::span<const std::uint8_t> bytes;
    void (*callback)(SafetyHookContext&) noexcept;
};

constexpr std::array kSites{
    Site{kRenderCtxResLoopRva, kRenderCtxResLoopBytes, &OverrideRenderCtxResolution},
    Site{kUpscalerDirtyCheckRva, kUpscalerDirtyCheckBytes, &TriggerUpscalerXrReconfigure},
    Site{kUpscalerConfigureTargetRva, kUpscalerConfigureTargetBytes, &OverrideUpscalerTargetResolution},
    Site{kHdrOutputForcePushRva, kHdrOutputForcePushBytes, &ForceOffscreenHdrOutputForXr},
    Site{kHdrOutputSdrCheckRva, kHdrOutputSdrCheckBytes, &BypassHdrOutputSdrGateForXr},
    Site{kHdrOutputPushExtentRva, kHdrOutputPushExtentBytes, &OverrideOffscreenHdrOutputExtent},
    Site{kHdrOutputDepthCheckRva, kHdrOutputDepthCheckBytes, &AllowSupersampledHdrOutput},
    Site{kSetViewportFromSurfaceRva, kSetViewportFromSurfaceBytes, &ClampSetViewportSurfaceToColor},
    Site{kRestoreViewportFromPtrRva, kRestoreViewportFromPtrBytes, &ClampRestoreViewportSurfaceToColor},
    Site{kSetScissorFromSurfaceRva, kSetScissorFromSurfaceBytes, &ClampSetScissorSurfaceToColor},
    Site{kApplyViewportColorOnlyRva, kApplyViewportColorOnlyBytes, &ClampApplyViewportPreferColor},
};

}  // namespace

void SetKatanaXrRenderExtent(std::uint32_t width, std::uint32_t height) noexcept {
    if (width < kMinXrExtent || height < kMinXrExtent || width > kMaxXrExtent || height > kMaxXrExtent) {
        return;
    }
    const auto prevW = targetWidth.exchange(width, std::memory_order_acq_rel);
    const auto prevH = targetHeight.exchange(height, std::memory_order_acq_rel);
    if (prevW != width || prevH != height) {
        syncAttempts.store(0, std::memory_order_release);
        upscalerAppliedWidth.store(0, std::memory_order_release);
        upscalerAppliedHeight.store(0, std::memory_order_release);
        loggedAppliedNative.store(false, std::memory_order_relaxed);
        loggedAppliedUpscaler.store(false, std::memory_order_relaxed);
        loggedOffscreenTarget.store(false, std::memory_order_relaxed);
    }
    if (installed.load(std::memory_order_acquire)) {
        if (auto* base = gameBase.load(std::memory_order_acquire)) {
            RequestKatanaRenderResRefresh(base);
        }
    }
}

std::uint32_t GetKatanaUpscalerMode() noexcept {
    return ReadUpscalerMode(gameBase.load(std::memory_order_acquire));
}

KatanaXrExtent GetKatanaXrRenderExtent() noexcept {
    return {
        targetWidth.load(std::memory_order_acquire),
        targetHeight.load(std::memory_order_acquire),
    };
}

bool InstallKatanaXrResolution(HMODULE game) noexcept {
    if (!game || installed.load(std::memory_order_acquire)) {
        return false;
    }
    auto* base = reinterpret_cast<std::byte*>(game);
    for (const auto& site : kSites) {
        if (std::memcmp(base + site.rva, site.bytes.data(), site.bytes.size()) != 0) {
            char message[144]{};
            std::snprintf(message, sizeof(message),
                          "Katana OpenXR resolution hooks skipped due to different instructions at RVA 0x%zx.",
                          site.rva);
            Log(message);
            return false;
        }
    }
    try {
        auto hooks = std::make_unique<std::vector<SafetyHookMid>>();
        hooks->reserve(kSites.size());
        for (const auto& site : kSites) {
            auto hook = safetyhook::create_mid(base + site.rva, site.callback);
            if (!hook) {
                return false;
            }
            hooks->push_back(std::move(hook));
        }
        gameBase.store(base, std::memory_order_release);
        hooks.release();
        installed.store(true, std::memory_order_release);
        if (targetWidth.load(std::memory_order_acquire) >= kMinXrExtent) {
            RequestKatanaRenderResRefresh(base);
        }
        Log("Katana OpenXR runtime resolution override installed (native + DLSS/FSR/XeSS up to 8192).");
        return true;
    } catch (...) {
        return false;
    }
}

void SyncKatanaXrResolution(const void* renderContext) noexcept {
    if (!renderContext || !installed.load(std::memory_order_acquire)) {
        return;
    }
    auto* base = gameBase.load(std::memory_order_acquire);
    std::uint32_t width{};
    std::uint32_t height{};
    if (!base || !HasActiveTarget(width, height)) {
        return;
    }
    const auto mode = ReadUpscalerMode(base);
    const auto prevMode = lastUpscalerMode.exchange(mode, std::memory_order_acq_rel);
    const auto adapter = ReadAdapterSizes(base, mode);
    const auto expected = KatanaRenderInput({width, height}, mode, adapter);
    const auto current = Read<KatanaXrExtent>(renderContext, 0x778);
    const auto globals = Read<KatanaXrExtent>(base + kRenderWidthRva);
    const bool mismatch = KatanaNeedsResolutionRefresh(expected, current, globals);
    if (prevMode != mode || !mismatch) syncAttempts.store(0, std::memory_order_relaxed);
    if (prevMode != mode || (mismatch && syncAttempts.load(std::memory_order_relaxed) == 0)) {
        char message[224]{};
        std::snprintf(message, sizeof(message),
                      "Katana XR mode=%u target=%ux%u adapter=%ux%u->%ux%u globals=%ux%u ctx=%ux%u mismatch=%u.",
                      mode, width, height, adapter.input.width, adapter.input.height, adapter.output.width,
                      adapter.output.height, globals.width, globals.height, current.width, current.height,
                      static_cast<unsigned>(mismatch));
        Log(message);
    }
    if (!mismatch || !KatanaRefreshDue(syncAttempts.fetch_add(1, std::memory_order_relaxed))) return;
    if (mode && !expected.width) {
        // Invalidate the optimistic stamp from the Configure call site.
        upscalerAppliedWidth.store(0, std::memory_order_release);
        upscalerAppliedHeight.store(0, std::memory_order_release);
    }
    RequestKatanaRenderResRefresh(base);
}

}  // namespace dwvr
