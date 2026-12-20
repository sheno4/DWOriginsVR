#pragma once

#include <Windows.h>

namespace dwvr {

// Run the original battle graph in both children of the native stereo wrapper.
bool InstallKatanaStockStereoGraph(HMODULE game) noexcept;

}
