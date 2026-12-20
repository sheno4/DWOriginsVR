#pragma once

#include <windows.h>
#include <dxgi1_4.h>

namespace dwvr {

bool InstallDxgiHooks() noexcept;

// game is the image approved by GetSupportedGame's executable hash check.
bool InstallKatanaQueueHandoff(HMODULE game) noexcept;

bool TrackKatanaSwapchainResize(IDXGISwapChain3* chain) noexcept;

} // namespace dwvr
