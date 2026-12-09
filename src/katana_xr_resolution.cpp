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
constexpr std::size_t kHdrOutputDepthCheckRva = 0x1cae312;

constexpr std::uint8_t kRenderCtxResLoopBytes[]{
    0x8b, 0x05, 0x7c, 0xff, 0xf2, 0x02, 0x89, 0x81,
    0x78, 0x07, 0x00, 0x00, 0x8b, 0x05, 0x74, 0xff,
};
constexpr std::uint8_t kHdrOutputDepthCheckBytes[]{
    0x4d, 0x85, 0xf6, 0x0f, 0x84, 0x66, 0x01, 0x00,
    0x00, 0x44, 0x3b, 0xf8, 0x0f, 0x8d, 0x8c, 0x02,
};

std::atomic<bool> installed{};
std::atomic<std::byte*> gameBase{};
std::atomic<std::uint32_t> targetWidth{};
std::atomic<std::uint32_t> targetHeight{};
std::atomic<std::uint32_t> syncAttempts{};
std::atomic<bool> loggedApplied{};
std::atomic<bool> loggedUpscalerDeferred{};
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

bool IsUpscalerActive(const std::byte* base) noexcept {
    if (!base) {
        return false;
    }
    const auto* manager = Read<const void*>(base + kUpscalerMgrPtrRva);
    return manager != nullptr && Read<std::uint32_t>(manager, kUpscalerModeOffset) != 0u;
}

void RequestKatanaRenderResRefresh(std::byte* base) noexcept {
    if (!base) {
        return;
    }
    constexpr std::uint8_t kDirty = 1;
    std::memcpy(base + kRenderResDirtyRva, &kDirty, sizeof(kDirty));
}

void OverrideRenderCtxResolution(SafetyHookContext&) noexcept {
    auto* base = gameBase.load(std::memory_order_acquire);
    const auto width = targetWidth.load(std::memory_order_acquire);
    const auto height = targetHeight.load(std::memory_order_acquire);
    if (!base || width < 640u || height < 640u) {
        return;
    }
    if (IsUpscalerActive(base)) {
        if (!loggedUpscalerDeferred.exchange(true, std::memory_order_relaxed)) {
            Log("Katana upscaler (DLSS/FSR/XeSS) is active; keeping upscaler-managed render resolution.");
        }
        return;
    }
    std::memcpy(base + kRenderWidthRva, &width, sizeof(width));
    std::memcpy(base + kRenderHeightRva, &height, sizeof(height));
    if (!loggedApplied.exchange(true, std::memory_order_relaxed)) {
        char message[160]{};
        std::snprintf(message, sizeof(message),
                      "Katana applied OpenXR runtime eye render resolution %ux%u (desktop window unchanged).",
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
    Site{kHdrOutputDepthCheckRva, kHdrOutputDepthCheckBytes, &AllowSupersampledHdrOutput},
};

}  // namespace

void SetKatanaXrRenderExtent(std::uint32_t width, std::uint32_t height) noexcept {
    if (width < 640u || height < 640u || width > 4096u || height > 4096u) {
        return;
    }
    const auto prevW = targetWidth.exchange(width, std::memory_order_acq_rel);
    const auto prevH = targetHeight.exchange(height, std::memory_order_acq_rel);
    if (prevW != width || prevH != height) {
        syncAttempts.store(0, std::memory_order_release);
        loggedApplied.store(false, std::memory_order_relaxed);
    }
    if (installed.load(std::memory_order_acquire)) {
        auto* base = gameBase.load(std::memory_order_acquire);
        if (base && !IsUpscalerActive(base)) {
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
        if (targetWidth.load(std::memory_order_acquire) >= 640u && !IsUpscalerActive(base)) {
            RequestKatanaRenderResRefresh(base);
        }
        Log("Katana OpenXR runtime resolution override installed.");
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
    const auto width = targetWidth.load(std::memory_order_acquire);
    const auto height = targetHeight.load(std::memory_order_acquire);
    if (!base || width < 640u || height < 640u) {
        return;
    }
    if (IsUpscalerActive(base)) {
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
