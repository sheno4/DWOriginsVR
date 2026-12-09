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
constexpr std::size_t kUpscalerModeOffset = 0x4000088;

constexpr std::size_t kRenderCtxResLoopRva = 0xcc337a;
constexpr std::size_t kUpscalerDirtyCheckRva = 0xcc3498;
constexpr std::size_t kUpscalerConfigureTargetRva = 0xcc34e8;
constexpr std::size_t kHdrOutputForcePushRva = 0x1cae071;
constexpr std::size_t kHdrOutputSdrCheckRva = 0x1cae09b;
constexpr std::size_t kHdrOutputPushExtentRva = 0x1cae1ce;
constexpr std::size_t kHdrOutputDepthCheckRva = 0x1cae312;

constexpr std::uint32_t kMinXrExtent = 640u;
constexpr std::uint32_t kMaxXrExtent = 8192u;

constexpr std::uint8_t kRenderCtxResLoopBytes[]{
    0x8b, 0x05, 0x7c, 0xff, 0xf2, 0x02, 0x89, 0x81,
    0x78, 0x07, 0x00, 0x00, 0x8b, 0x05, 0x74, 0xff,
};
constexpr std::uint8_t kUpscalerDirtyCheckBytes[]{
    0x80, 0xb9, 0xb7, 0x16, 0x00, 0x00, 0x00, 0x0f,
    0x84, 0x0f, 0x03, 0x00, 0x00, 0x48, 0x8b, 0x1d,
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
    0x83, 0xf8, 0x01, 0x75, 0x1c, 0x40, 0x84, 0xf6,
    0x74, 0x17, 0x49, 0x8d, 0x56, 0x18, 0x48, 0x89,
};
constexpr std::uint8_t kHdrOutputPushExtentBytes[]{
    0x48, 0x89, 0x4d, 0xa8, 0x4d, 0x85, 0xf6, 0x74,
    0x3a, 0x41, 0x0f, 0xb7, 0x46, 0x48, 0x44, 0x3b,
};
constexpr std::uint8_t kHdrOutputDepthCheckBytes[]{
    0x4d, 0x85, 0xf6, 0x0f, 0x84, 0x66, 0x01, 0x00,
    0x00, 0x44, 0x3b, 0xf8, 0x0f, 0x8d, 0x8c, 0x02,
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
std::atomic<bool> loggedSupersampleDepth{};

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

bool IsUpscalerActive(const std::byte* base) noexcept {
    return ReadUpscalerMode(base) != 0u;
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
    // When DLSS/FSR/XeSS is active, UpscalerMgr::Configure (hooked at 0xCC34E8)
    // computes the upscaler's optimal internal input resolution for our target
    // XR output extent and writes it into kRenderWidthRva/kRenderHeightRva.
    if (IsUpscalerActive(base)) {
        return;
    }
    std::memcpy(base + kRenderWidthRva, &width, sizeof(width));
    std::memcpy(base + kRenderHeightRva, &height, sizeof(height));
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

void ForceOffscreenHdrOutputForXr(SafetyHookContext& ctx) noexcept {
    std::uint32_t width{};
    std::uint32_t height{};
    if (!ctx.rbx || !HasActiveTarget(width, height)) {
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
    if (boundW != width || boundH != height) {
        // Force sil=1 so HdrOutput Mode=1 always allocates the full-resolution
        // offscreen [renderCtx+0xB8] target even when DLSS's smaller internal
        // input size happens to match the desktop window dimensions.
        ctx.rsi = (ctx.rsi & ~std::uintptr_t{0xff}) | 1u;
    }
}

void BypassHdrOutputSdrGateForXr(SafetyHookContext& ctx) noexcept {
    std::uint32_t width{};
    std::uint32_t height{};
    if (!HasActiveTarget(width, height)) {
        return;
    }
    if ((ctx.rsi & 0xffu) != 0u) {
        ctx.rax = 1u;
    }
}

void OverrideOffscreenHdrOutputExtent(SafetyHookContext& ctx) noexcept {
    std::uint32_t width{};
    std::uint32_t height{};
    if (!HasActiveTarget(width, height)) {
        return;
    }
    ctx.r12 = width;
    ctx.rcx = height;
    if (!loggedOffscreenTarget.exchange(true, std::memory_order_relaxed)) {
        char message[168]{};
        std::snprintf(message, sizeof(message),
                      "Katana allocated offscreen HdrOutput eye target at OpenXR resolution %ux%u.",
                      width, height);
        Log(message);
    }
}

void AllowSupersampledHdrOutput(SafetyHookContext& ctx) noexcept {
    if (!ctx.r14 || !ctx.rbp) {
        return;
    }
    if (static_cast<std::int32_t>(ctx.r15) >= static_cast<std::int32_t>(ctx.rax)) {
        return;
    }
    const auto newRt = ReadAt<std::uintptr_t>(ctx.rbp - 0x50);
    if (!newRt) {
        return;
    }
    const auto rtWidth = ReadAt<std::uint32_t>(newRt + 0x48);
    const auto rtHeight = ReadAt<std::uint32_t>(newRt + 0x4c);
    const auto depthWidth = ReadAt<std::uint32_t>(ctx.r14 + 0x48);
    const auto depthHeight = ReadAt<std::uint32_t>(ctx.r14 + 0x4c);
    if (depthWidth < rtWidth || depthHeight < rtHeight) {
        // When OpenXR eye resolution exceeds the desktop backbuffer, detach the
        // smaller desktop depth buffer so HdrOutput Mode=1 takes its native
        // no-depth push path (0x1CAE481) instead of aborting.
        ctx.r14 = 0;
        if (!loggedSupersampleDepth.exchange(true, std::memory_order_relaxed)) {
            char message[160]{};
            std::snprintf(message, sizeof(message),
                          "Katana enabled supersampled HdrOutput target (%ux%u over %ux%u desktop depth).",
                          rtWidth, rtHeight, depthWidth, depthHeight);
            Log(message);
        }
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
    const auto upscalerMode = ReadUpscalerMode(base);
    const auto prevMode = lastUpscalerMode.exchange(upscalerMode, std::memory_order_acq_rel);
    if (prevMode != upscalerMode) {
        syncAttempts.store(0, std::memory_order_release);
        if (upscalerMode != 0u) {
            upscalerAppliedWidth.store(0, std::memory_order_release);
            upscalerAppliedHeight.store(0, std::memory_order_release);
        } else {
            RequestKatanaRenderResRefresh(base);
        }
        return;
    }
    if (upscalerMode != 0u) {
        // Upscaler mode is handled directly by TriggerUpscalerXrReconfigure (0xCC3498)
        // + OverrideUpscalerTargetResolution (0xCC34E8) + OverrideOffscreenHdrOutputExtent (0x1CAE1CE).
        syncAttempts.store(0, std::memory_order_relaxed);
        return;
    }
    const auto currentW = Read<std::uint32_t>(renderContext, 0x778);
    const auto currentH = Read<std::uint32_t>(renderContext, 0x77c);
    if (currentW == width && currentH == height) {
        syncAttempts.store(0, std::memory_order_relaxed);
        return;
    }
    if (syncAttempts.fetch_add(1, std::memory_order_relaxed) < 3u) {
        RequestKatanaRenderResRefresh(base);
    }
}

}  // namespace dwvr
