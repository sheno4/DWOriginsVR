#pragma once

#include "katana_stereo_state.hpp"

#include <Windows.h>

#include <span>

namespace dwvr::stock_stereo_detail {

bool CopyKatanaUnitDepthProjection(std::uintptr_t returnRva, std::uintptr_t owner,
                                   std::uintptr_t returnSlot,
                                   std::span<std::byte> camera) noexcept;

void ReportKatanaApplyViewport() noexcept;

// Clears thread-local StaticScreenLayout stereo UI pass state after each UI node.
void ClearKatanaStereoUiPass() noexcept;

// Installs the inline hook on Katana's SSL_Dispatch (0x1EEE600) for dual-background
// (black/gray) #334 HUD difference matting without modifying any engine PSOs.
bool InstallKatanaStereoUiInlineHooks(HMODULE game) noexcept;

// Hook sites for pure 5K eye capture before HdrOutput Mode=3, right-eye SSL view
// remapping, and frame-locked 3D world-space overhead unit UI (#328).
std::span<const Site> GetKatanaStereoUiSites() noexcept;
std::span<const Site> GetKatanaStereoUiOverheadSites() noexcept;
std::span<const Site> GetKatanaStereoUiPacketSites() noexcept;
std::span<const Site> GetKatanaStereoUiSslSites() noexcept;

}  // namespace dwvr::stock_stereo_detail
