#pragma once

#include <array>
#include <cstddef>
#include <span>

#include <openxr/openxr.h>

namespace dwvr {

// The first 0x150 bytes contain the native view and optical fields. The
// remaining engine metadata must stay with the camera actually being rendered.
using KatanaCameraBasis = std::array<std::byte, 0x150>;

// Applies one eye to an unpublished camera for the verified Katana layout.
// The camera is untouched if its matrices or the tracking data are unsuitable.
bool ApplyKatanaEye(std::span<std::byte> camera, const XrPosef& anchor,
                    const XrView& eye, float unitsPerMeter,
                    const KatanaCameraBasis* sharedBasis = nullptr) noexcept;

}  // namespace dwvr
