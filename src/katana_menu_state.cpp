#include "katana_menu_state.hpp"

namespace dwvr {

std::uintptr_t GetTopKatanaStateVtable(HMODULE game) noexcept {
    // Build 21711288: C8E790 uses the last entry of the application's
    // active state stack to report its name. Read that identity without
    // invoking a virtual method on a state that can change on another thread.
    const auto base = reinterpret_cast<std::uintptr_t>(game);
    __try {
        const auto app = *reinterpret_cast<const std::uintptr_t*>(base + 0x3C16290);
        if (!app) {
            return 0;
        }
        const auto stack = *reinterpret_cast<const std::uintptr_t*>(app + 0xA0);
        if (!stack) {
            return 0;
        }
        const auto* bounds = reinterpret_cast<const volatile std::uintptr_t*>(stack + 8);
        const auto begin = bounds[0];
        const auto end = bounds[1];
        if (!begin || end <= begin || (end - begin) % sizeof(std::uintptr_t) != 0) {
            return 0;
        }
        const auto top = *reinterpret_cast<const volatile std::uintptr_t*>(end - sizeof(std::uintptr_t));
        const auto vtable = top ? *reinterpret_cast<const volatile std::uintptr_t*>(top) : 0;
        return bounds[0] == begin && bounds[1] == end && vtable >= base ? vtable - base : 0;
    } __except (GetExceptionCode() == EXCEPTION_ACCESS_VIOLATION || GetExceptionCode() == EXCEPTION_IN_PAGE_ERROR
                    ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH) {
        return 0;
    }
}

bool IsKatanaFullScreenMenu(HMODULE game) noexcept {
    switch (GetTopKatanaStateVtable(game)) {
    case 0x33ED768: // Title
    case 0x33ED7E0: // SpecialContents
    case 0x33ED848: // SystemCheck
    case 0x33ED8A8: // SaveLoad
    case 0x33EDA40: // TavernStory
    case 0x33EDAA8: // Tavern HomeMenu
    case 0x33EDB78: // HomeAstrologyOldMoney
    case 0x33EDBE0: // HomeAstrologyCommunication
    case 0x33EDC48: // HomeAstrologyBondList
    case 0x33EDCB0: // HomeCommandAstrology
    case 0x33EDD18: // HomeCommandOption
    case 0x33EDD80: // HomeCommandStory
    case 0x33EDDE8: // HomeCommandGenerationJewel
    case 0x33EDE50: // HomeCommandChangeCostume
    case 0x33EDEB8: // HomeCommandRecord
    case 0x33EDF20: // HomeCommandShopping
    case 0x33EDFB8: // HomeCommandLetter
    case 0x33EE020: // HomeCommandCatalog
    case 0x33EE088: // HomeCommandBattleReady
    case 0x33EE0F0: // HomeCommandWar
    case 0x33EE3B0: // BattleResult
    case 0x33EE410: // BattlePause
    case 0x33EE600: // BattleBriefing
        return true;
    default:
        return false;
    }
}

}  // namespace dwvr
