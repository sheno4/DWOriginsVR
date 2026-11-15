#pragma once

#include <Windows.h>

#include <cstdint>

namespace dwvr {

bool InstallCameraProbe(HMODULE game) noexcept;
void ObserveCameraPresent(std::uint64_t width, std::uint32_t height) noexcept;

}
