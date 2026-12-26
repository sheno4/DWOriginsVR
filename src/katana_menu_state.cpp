#include "katana_menu_state.hpp"

#include <atomic>

namespace dwvr {
namespace {

std::atomic<bool> cachedContinentMapActive{false};

constexpr std::uintptr_t kAppGlobalRva = 0x3C16290u;
constexpr std::uintptr_t kEventManagerGlobalRva = 0x3C162A8u;
constexpr std::uintptr_t kSystemTransitionMgrGlobalRva = 0x3C16370u;
constexpr std::uintptr_t kFadeWidgetVtableRva = 0x340EA68u;

constexpr std::uint32_t kWidgetClosedMask = 0x22u;   // bit 1 (closed) | bit 5 (idle/uninit)
constexpr std::uint32_t kWidgetActiveMask = 0x1Cu;   // bit 2 (opening) | bit 3 (staying) | bit 4 (closing)
constexpr std::uint32_t kWidgetStayingBit = 0x08u;   // bit 3 (stay_fade_* / fully opaque)
constexpr std::uint32_t kWidgetRampingMask = 0x14u;  // bit 2 (open_fade_*) | bit 4 (close_fade_*)

bool IsPlausiblePointer(std::uintptr_t ptr) noexcept {
    return ptr >= 0x10000u && ptr < 0x0000800000000000ull && (ptr & 7u) == 0u;
}

bool IsWidgetActiveLocked(std::uintptr_t widget, std::uint32_t* outFlags = nullptr) noexcept {
    if (!IsPlausiblePointer(widget)) {
        return false;
    }
    const auto flags = *reinterpret_cast<const volatile std::uint32_t*>(widget + 0x18u);
    if (outFlags) {
        *outFlags = flags;
    }
    return (flags & kWidgetClosedMask) == 0u && (flags & kWidgetActiveMask) != 0u;
}

KatanaSystemOverlaySnapshot ReadSystemOverlays(HMODULE game) noexcept {
    KatanaSystemOverlaySnapshot snapshot{};
    if (!game) {
        return snapshot;
    }
    const auto base = reinterpret_cast<std::uintptr_t>(game);
    __try {
        // Build 21711288: EventManager ([base+0x3C162A8]) + 0x20 is MoviePlayer.
        // Verified at 0xC5EE48 (BattleEvent), 0xA3EB69 (MoviePlayer::Update),
        // 0xA3F5D0 (BindOutputWidget -> +0xA8), and 0xA3FA70 (IsEmbeddedWidgetMovie):
        //   [movie+0xF8] != movie+0x08 when playback is active;
        //   [movie+0xA8] holds the bound UI widget for embedded menu previews
        //   (Squad/Skills/Tutorial demos), except movieId 0x2D at [movie+0x100].
        const auto eventMgr = *reinterpret_cast<const volatile std::uintptr_t*>(base + kEventManagerGlobalRva);
        if (IsPlausiblePointer(eventMgr)) {
            const auto movie = *reinterpret_cast<const volatile std::uintptr_t*>(eventMgr + 0x20u);
            if (IsPlausiblePointer(movie)) {
                const auto statePtr = *reinterpret_cast<const volatile std::uintptr_t*>(movie + 0xF8u);
                const auto boundWidget = *reinterpret_cast<const volatile std::uintptr_t*>(movie + 0xA8u);
                const auto movieId = *reinterpret_cast<const volatile std::uint32_t*>(movie + 0x100u);
                const bool movieRunning = statePtr != 0u && statePtr != movie + 0x08u;
                snapshot.movieActive = IsKatanaFullscreenMovieActive(movieRunning, boundWidget, movieId);
                snapshot.embeddedMovieActive = movieRunning && !snapshot.movieActive;
            }
        }

        // Build 21711288: SystemTransitionMgr ([base+0x3C16370], size 0x70).
        // Verified at 0xF3C790 (IsAllClear) & 0xF3D7D0 (FadeWidget::SetMode):
        //   +0x48 = active FadeWidget (vtable 0x340EA68, mode at +0x210: 0..2 blur, 3 white, 4 black, 5 blur+black)
        //   +0x50 = active NowLoading / Shader init screen (Layout 0x1B)
        //   +0x58 = active BattleLoading / Tips progress screen
        //   (+0x60 is Layout 0x1A corner AutoSave spinner — intentionally excluded.)
        const auto sysUi = *reinterpret_cast<const volatile std::uintptr_t*>(base + kSystemTransitionMgrGlobalRva);
        if (IsPlausiblePointer(sysUi)) {
            const auto nowLoading = *reinterpret_cast<const volatile std::uintptr_t*>(sysUi + 0x50u);
            snapshot.nowLoadingActive = IsWidgetActiveLocked(nowLoading);

            const auto battleLoading = *reinterpret_cast<const volatile std::uintptr_t*>(sysUi + 0x58u);
            snapshot.battleLoadingActive = IsWidgetActiveLocked(battleLoading);

            const auto fade = *reinterpret_cast<const volatile std::uintptr_t*>(sysUi + 0x48u);
            if (IsPlausiblePointer(fade)) {
                const auto fadeVtable = *reinterpret_cast<const volatile std::uintptr_t*>(fade);
                if (fadeVtable == base + kFadeWidgetVtableRva) {
                    std::uint32_t fadeFlags{};
                    if (IsWidgetActiveLocked(fade, &fadeFlags)) {
                        snapshot.fadeWidgetActive = true;
                        snapshot.fadeWidgetFlags = fadeFlags;
                        snapshot.fadeWidgetMode = *reinterpret_cast<const volatile std::int32_t*>(fade + 0x210u);
                    }
                }
            }
        }
    } __except (GetExceptionCode() == EXCEPTION_ACCESS_VIOLATION || GetExceptionCode() == EXCEPTION_IN_PAGE_ERROR
                    ? EXCEPTION_EXECUTE_HANDLER
                    : EXCEPTION_CONTINUE_SEARCH) {
        return {};
    }
    return snapshot;
}

}  // namespace

KatanaAppStateKind ClassifyKatanaStateVtable(std::uintptr_t vtableRva) noexcept {
    switch (vtableRva) {
    // Loading, initialization, reset, parent container, and battle open/close transition states.
    case 0x33ED508u:  // DlcResidentResource
    case 0x33ED6F8u:  // MainLoop (parent container exposed briefly between scene transitions)
    case 0x33ED908u:  // Reset
    case 0x33ED978u:  // Initialize
    case 0x33EE480u:  // BattleOpen
    case 0x33EE540u:  // BattleClose
    case 0x33EE5A0u:  // BattleBriefingOpen
    case 0x33EE690u:  // Battle (parent container exposed between BattleBriefing/Open/Main/Result/Close)
        return KatanaAppStateKind::LoadingOrTransition;

    // Pre-rendered fullscreen FMV movie playback state.
    case 0x33ED698u:  // Movie
        return KatanaAppStateKind::Movie;

    // Fullscreen 2D menus, endings, briefings, results, pause, continue, tutorial.
    case 0x33ED3B0u:  // Select DlcInfluence
    case 0x33ED480u:  // DlcEnding
    case 0x33ED568u:  // ChapterEnding
    case 0x33ED5D0u:  // Ending
    case 0x33ED768u:  // Title
    case 0x33ED7E0u:  // SpecialContents
    case 0x33ED848u:  // SystemCheck
    case 0x33ED8A8u:  // SaveLoad
    case 0x33EDA40u:  // TavernStory
    case 0x33EDAA8u:  // Tavern HomeMenu
    case 0x33EDB78u:  // HomeAstrologyOldMoney
    case 0x33EDBE0u:  // HomeAstrologyCommunication
    case 0x33EDC48u:  // HomeAstrologyBondList
    case 0x33EDCB0u:  // HomeCommandAstrology
    case 0x33EDD18u:  // HomeCommandOption
    case 0x33EDD80u:  // HomeCommandStory
    case 0x33EDDE8u:  // HomeCommandGenerationJewel
    case 0x33EDE50u:  // HomeCommandChangeCostume
    case 0x33EDEB8u:  // HomeCommandRecord
    case 0x33EDF20u:  // HomeCommandShopping
    case 0x33EDFB8u:  // HomeCommandLetter
    case 0x33EE020u:  // HomeCommandCatalog
    case 0x33EE088u:  // HomeCommandBattleReady
    case 0x33EE0F0u:  // HomeCommandWar
    case 0x33EE2F0u:  // BattleContinue
    case 0x33EE350u:  // BattleTutorial
    case 0x33EE3B0u:  // BattleResult
    case 0x33EE410u:  // BattlePause
    case 0x33EE600u:  // BattleBriefing
        return KatanaAppStateKind::FullScreenMenu;

    // 3D playable / real-time cutscene states: BattleMain (0x33EE4E0), ContinentMap,
    // ContinentMapStrategy, Home, Tavern, Tavern Training, BattlePhotoMode, Event, BattleEvent.
    default:
        return KatanaAppStateKind::Gameplay3D;
    }
}

KatanaPresentationState BuildKatanaPresentationState(std::uintptr_t topStateVtableRva,
                                                     const KatanaSystemOverlaySnapshot& overlay) noexcept {
    KatanaPresentationState state{};
    state.topStateVtable = topStateVtableRva;
    state.appStateKind = ClassifyKatanaStateVtable(topStateVtableRva);
    state.moviePlaying = overlay.movieActive;
    state.loadingOverlay = overlay.nowLoadingActive || overlay.battleLoadingActive;
    if (overlay.fadeWidgetActive) {
        state.fadeMode = overlay.fadeWidgetMode;
        // Fade modes 3 (white fade), 4 (black fade), and 5 (blur + black) cover the
        // entire screen. Modes 0..2 are translucent background blurs for overlays.
        const bool isScreenFade =
            overlay.fadeWidgetMode == 3 || overlay.fadeWidgetMode == 4 || overlay.fadeWidgetMode == 5;
        if (isScreenFade) {
            state.opaqueFade = (overlay.fadeWidgetFlags & kWidgetStayingBit) != 0u;
            state.fadingTransition = (overlay.fadeWidgetFlags & kWidgetRampingMask) != 0u;
        }
    }
    return state;
}

std::uintptr_t GetTopKatanaStateVtable(HMODULE game) noexcept {
    // Build 21711288: C8E790 uses the last entry of the application's
    // active state stack to report its name. Read that identity without
    // invoking a virtual method on a state that can change on another thread.
    if (!game) {
        return 0;
    }
    const auto base = reinterpret_cast<std::uintptr_t>(game);
    __try {
        const auto app = *reinterpret_cast<const volatile std::uintptr_t*>(base + kAppGlobalRva);
        if (!IsPlausiblePointer(app)) {
            return 0;
        }
        const auto stack = *reinterpret_cast<const volatile std::uintptr_t*>(app + 0xA0u);
        if (!IsPlausiblePointer(stack)) {
            return 0;
        }
        const auto* bounds = reinterpret_cast<const volatile std::uintptr_t*>(stack + 8u);
        const auto begin = bounds[0];
        const auto end = bounds[1];
        if (!begin || end <= begin || (end - begin) % sizeof(std::uintptr_t) != 0) {
            return 0;
        }
        const auto top = *reinterpret_cast<const volatile std::uintptr_t*>(end - sizeof(std::uintptr_t));
        const auto vtable = IsPlausiblePointer(top) ? *reinterpret_cast<const volatile std::uintptr_t*>(top) : 0;
        return bounds[0] == begin && bounds[1] == end && vtable >= base ? vtable - base : 0;
    } __except (GetExceptionCode() == EXCEPTION_ACCESS_VIOLATION || GetExceptionCode() == EXCEPTION_IN_PAGE_ERROR
                    ? EXCEPTION_EXECUTE_HANDLER
                    : EXCEPTION_CONTINUE_SEARCH) {
        return 0;
    }
}

KatanaPresentationState InspectKatanaPresentationState(HMODULE game) noexcept {
    const auto topStateVtable = GetTopKatanaStateVtable(game);
    cachedContinentMapActive.store(IsKatanaContinentMapVtable(topStateVtable), std::memory_order_release);
    return BuildKatanaPresentationState(topStateVtable, ReadSystemOverlays(game));
}

bool IsKatanaFullScreenMenu(HMODULE game) noexcept {
    return InspectKatanaPresentationState(game).UseMenuQuad();
}

bool IsKatanaContinentMapActive() noexcept {
    return cachedContinentMapActive.load(std::memory_order_acquire);
}

}  // namespace dwvr
