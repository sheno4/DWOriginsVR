#pragma once

#include <Windows.h>

namespace dwvr {

// Call immediately before the original view builder for a scene identified
// by the renderer, using the live job's resource context and manager.
// The module must already have passed the supported game build check.
bool EnsureKatanaRightSlot(HMODULE game, void* scene, void* resourceThread, void* manager) noexcept;
bool EnsureKatanaRightEffectsSlot(HMODULE game, void* scene, void* resourceThread, void* manager) noexcept;

}  // namespace dwvr
