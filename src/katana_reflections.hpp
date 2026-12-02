#pragma once

#include <Windows.h>

namespace dwvr {

bool InstallKatanaReflectionBindings(HMODULE game) noexcept;
void TrackKatanaReflectionGraph(const void* owner) noexcept;
bool CanRenderKatanaRightReflections(const void* owner, void* manager, const void* package) noexcept;

}  // namespace dwvr
