#pragma once

#include <Windows.h>

namespace dwvr {

// Run the original battle graph in both children of the native stereo wrapper.
// A development launch can select the wrapper with DWORIGINSVR_STOCK_STEREO=1.
bool InstallKatanaStockStereoGraph(HMODULE game) noexcept;

}
