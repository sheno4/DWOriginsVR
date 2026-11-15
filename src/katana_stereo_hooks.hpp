#pragma once

#include "xr_session.hpp"

#include <Windows.h>
#include <cstddef>

namespace dwvr {

bool InstallKatanaStereo(HMODULE game) noexcept;
void ArmKatanaStereo(const EyeFrame& frame, const XrPosef& anchor, std::uint64_t present) noexcept;
bool FinishKatanaStereo(std::uint64_t present) noexcept;
void ClearKatanaStereo() noexcept;
void ObserveStereoRegistration(const void* collection, std::uint32_t index,
                               const std::byte* view) noexcept;
void ObserveStereoConsumption(const void* collection, std::uint32_t index, const std::byte* source,
                              const std::byte* view) noexcept;
void ObserveStereoDirectCopy(const std::byte* source, const std::byte* view) noexcept;

}
