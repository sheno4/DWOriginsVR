#pragma once

#include <Windows.h>

namespace dwvr {

bool InstallKatanaEyeBindings(HMODULE game) noexcept;
void TrackKatanaRightGraph(const void* owner) noexcept;
bool HasKatanaRightReflectionBindings(const void* owner, const void* instance, bool producer) noexcept;

}  // namespace dwvr
