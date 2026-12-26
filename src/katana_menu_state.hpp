#pragma once

#include <Windows.h>
#include <chrono>
#include <cstdint>

namespace dwvr {

enum class KatanaAppStateKind : std::uint8_t {
    Gameplay3D,
    FullScreenMenu,
    LoadingOrTransition,
    Movie,
};

constexpr std::uintptr_t kKatanaTitleStateVtableRva = 0x33ED768u;
constexpr std::uintptr_t kKatanaResetStateVtableRva = 0x33ED908u;
constexpr std::uintptr_t kKatanaInitializeStateVtableRva = 0x33ED978u;
constexpr std::uintptr_t kKatanaContinentMapStateVtableRva = 0x33EE228u;
constexpr std::uintptr_t kKatanaContinentMapStrategyStateVtableRva = 0x33EE1C0u;
constexpr std::uint32_t kKatanaFullscreenBoundMovieId = 0x2Du;

struct KatanaPresentationState {
    std::uintptr_t topStateVtable{};
    KatanaAppStateKind appStateKind{KatanaAppStateKind::Gameplay3D};
    bool moviePlaying{};
    bool loadingOverlay{};
    bool opaqueFade{};
    bool fadingTransition{};
    std::int32_t fadeMode{-1};

    [[nodiscard]] constexpr bool UseMenuQuad() const noexcept {
        return appStateKind != KatanaAppStateKind::Gameplay3D || moviePlaying || loadingOverlay || opaqueFade;
    }

    [[nodiscard]] constexpr bool IsLoadingOrMovie() const noexcept {
        return appStateKind == KatanaAppStateKind::LoadingOrTransition ||
               appStateKind == KatanaAppStateKind::Movie || loadingOverlay || moviePlaying;
    }
};

struct KatanaSystemOverlaySnapshot {
    bool nowLoadingActive{};
    bool battleLoadingActive{};
    bool fadeWidgetActive{};
    std::uint32_t fadeWidgetFlags{};
    std::int32_t fadeWidgetMode{-1};
    bool movieActive{};
    bool embeddedMovieActive{};
};

// Build 21711288: 0xA3FA70 treats (boundWidget != 0 && movieId != 0x2D) as an
// embedded UI widget preview video (e.g. Squad/Skills demo videos bound via
// 0xA3F5D0), while fullscreen FMVs leave boundWidget null (or use ID 0x2D).
constexpr bool IsKatanaFullscreenMovieActive(bool movieRunning, std::uintptr_t boundWidget,
                                             std::uint32_t movieId) noexcept {
    return movieRunning && (boundWidget == 0u || movieId == kKatanaFullscreenBoundMovieId);
}

constexpr bool IsKatanaBootOrResetState(std::uintptr_t topStateVtableRva) noexcept {
    return topStateVtableRva == 0u || topStateVtableRva == kKatanaInitializeStateVtableRva ||
           topStateVtableRva == kKatanaResetStateVtableRva;
}

constexpr bool IsKatanaContinentMapVtable(std::uintptr_t topStateVtableRva) noexcept {
    return topStateVtableRva == kKatanaContinentMapStateVtableRva ||
           topStateVtableRva == kKatanaContinentMapStrategyStateVtableRva;
}

// Pure anchor recenter policy shared by NativeStereoCoordinator and unit tests.
// Uses one unified leveled yaw anchor for 3D stereo, curved HUD, and 2D menus.
struct AnchorRecenterInput {
    bool hasAnchor{};
    bool trackingOriginChanged{};
    bool pendingBootRecenter{};
    KatanaPresentationState presentation{};
};

constexpr bool ShouldRecenterUnifiedAnchor(const AnchorRecenterInput& input) noexcept {
    if (!input.hasAnchor || input.trackingOriginChanged) {
        return true;
    }
    if (!input.pendingBootRecenter) {
        return false;
    }
    // Recenter once after initial boot/reset when the first interactive screen
    // appears (Title or first 3D gameplay frame), never on in-game menu tab
    // switches, sub-menu NowLoading, or embedded preview video playback.
    if (input.presentation.IsLoadingOrMovie() || input.presentation.opaqueFade) {
        return false;
    }
    return input.presentation.topStateVtable == kKatanaTitleStateVtableRva ||
           !input.presentation.UseMenuQuad();
}

constexpr bool ShouldFallbackStalledStereo(std::uint32_t consecutiveMisses,
                                           std::chrono::milliseconds sinceLastReady) noexcept {
    return consecutiveMisses >= 2u || sinceLastReady >= std::chrono::milliseconds(180);
}

KatanaAppStateKind ClassifyKatanaStateVtable(std::uintptr_t vtableRva) noexcept;
KatanaPresentationState BuildKatanaPresentationState(std::uintptr_t topStateVtableRva,
                                                     const KatanaSystemOverlaySnapshot& overlay) noexcept;
std::uintptr_t GetTopKatanaStateVtable(HMODULE game) noexcept;
KatanaPresentationState InspectKatanaPresentationState(HMODULE game) noexcept;
bool IsKatanaFullScreenMenu(HMODULE game) noexcept;
bool IsKatanaContinentMapActive() noexcept;

}  // namespace dwvr
