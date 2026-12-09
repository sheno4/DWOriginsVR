#pragma once

#include <windows.h>

#include <cstdint>

namespace dwvr {

struct KatanaXrExtent {
    std::uint32_t width{};
    std::uint32_t height{};
};

void SetKatanaXrRenderExtent(std::uint32_t width, std::uint32_t height) noexcept;
KatanaXrExtent GetKatanaXrRenderExtent() noexcept;
bool InstallKatanaXrResolution(HMODULE game) noexcept;
void SyncKatanaXrResolution(const void* renderContext) noexcept;

}  // namespace dwvr
