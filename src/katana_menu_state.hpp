#pragma once

#include <Windows.h>
#include <cstdint>

namespace dwvr {

std::uintptr_t GetTopKatanaStateVtable(HMODULE game) noexcept;
bool IsKatanaFullScreenMenu(HMODULE game) noexcept;

}  // namespace dwvr
