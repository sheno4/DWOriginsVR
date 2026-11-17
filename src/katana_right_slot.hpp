#pragma once

#include <Windows.h>

namespace dwvr {

// Call from the native view job with its live scene, resource context and
// manager, immediately before the original view builder. The module must
// already have passed the supported game build check.
bool EnsureKatanaRightSlot(HMODULE game, void* scene, void* resourceThread, void* manager) noexcept;

}  // namespace dwvr
