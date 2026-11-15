#pragma once

#include <windows.h>

namespace dwvr {

bool InstallDxgiHooks() noexcept;

// game is the image approved by GetSupportedGame's executable hash check.
bool InstallKatanaQueueHandoff(HMODULE game) noexcept;

// True only within the callback of a native game Present with a verified queue.
bool IsKatanaGamePresent() noexcept;

} // namespace dwvr
