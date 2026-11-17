#pragma once

#include <Windows.h>

namespace dwvr {

// Capture the game's authored two-view graph when it is active. A development
// launch can select that graph using DWORIGINSVR_STOCK_STEREO=1.
bool InstallKatanaStockStereoGraph(HMODULE game) noexcept;

}
