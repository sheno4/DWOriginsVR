#pragma once

#include <cstddef>
#include <span>

#include <openxr/openxr.h>

namespace dwvr {

// Applies one eye to an unpublished camera for the verified Katana layout.
// The camera is untouched if its matrices or the tracking data are unsuitable.
bool ApplyKatanaEye(std::span<std::byte> camera, const XrPosef& anchor,
                    const XrView& eye, float unitsPerMeter) noexcept;

}  // namespace dwvr
