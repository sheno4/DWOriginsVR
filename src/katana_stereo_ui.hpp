#pragma once

#include "katana_stereo_state.hpp"

#include <span>

namespace dwvr::stock_stereo_detail {

// Clears thread-local StaticScreenLayout stereo UI pass state after each UI node.
void ClearKatanaStereoUiPass() noexcept;

// Hook sites for pure 5K eye capture before HdrOutput Mode=3, native 2D
// transparent #334 HUD capture (Left Eye) / desktop mirror (Right Eye),
// and frame-locked 3D world-space overhead unit UI (#328).
std::span<const Site> GetKatanaStereoUiSites() noexcept;

}  // namespace dwvr::stock_stereo_detail
