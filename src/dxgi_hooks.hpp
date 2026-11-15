#pragma once

#include <windows.h>

namespace dwvr {

bool InstallDxgiHooks() noexcept;

// game is the image approved by GetSupportedGame's executable hash check.
bool InstallKatanaQueueHandoff(HMODULE game) noexcept;

// True only within a verified game-facing Present callback.
bool IsKatanaGamePresent() noexcept;

} // namespace dwvr
