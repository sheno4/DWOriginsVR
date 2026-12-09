#pragma once

#include "katana_stereo_state.hpp"

#include <span>

namespace dwvr::stock_stereo_detail {

// Clears thread-local StaticScreenLayout stereo UI pass state after each UI node.
void ClearKatanaStereoUiPass() noexcept;

// Executes a deferred HdrOutput Mode=3 pop/blit after #334 UI capture.
void FlushDeferredHdrOutput(Recording& work) noexcept;

// Hook sites for native 5K stereo StaticScreenLayout rendering, deferred
// HdrOutput Mode=3, in-3D-scene HUD projection, and 3D world-space overhead UI.
std::span<const Site> GetKatanaStereoUiSites() noexcept;

}  // namespace dwvr::stock_stereo_detail
