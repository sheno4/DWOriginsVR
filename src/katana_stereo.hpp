#pragma once

#include <array>
#include <cstddef>
#include <optional>
#include <span>

#include <openxr/openxr.h>

namespace dwvr {

// The first 0x150 bytes contain the native view and optical fields. The
// remaining engine metadata must stay with the camera actually being rendered.
using KatanaCameraBasis = std::array<std::byte, 0x150>;

class KatanaEyeCameras {
public:
    // Both transforms start with the same unpublished native camera. A bad
    // projection or tracking pose discards the pair before any engine write.
    static std::optional<KatanaEyeCameras> Build(std::span<const std::byte> nativeCamera,
                                               const XrPosef& anchor,
                                               const std::array<XrView, 2>& eyes,
                                               float unitsPerMeter) noexcept;

    // Apply only the optical fields to the engine's own camera storage.
    bool Write(std::size_t eye, std::span<std::byte> nativeCamera) const noexcept;
    bool MatchesView(std::size_t eye, std::span<const std::byte> view) const noexcept;

private:
    std::array<KatanaCameraBasis, 2> cameras_{};
};

// Applies one eye to an unpublished camera for the verified Katana layout.
// The camera is untouched if its matrices or the tracking data are unsuitable.
bool ApplyKatanaEye(std::span<std::byte> camera, const XrPosef& anchor,
                    const XrView& eye, float unitsPerMeter,
                    const KatanaCameraBasis* sharedBasis = nullptr) noexcept;

// NatureSky has already moved the eye. Translate its target and matrices by
// the same amount, preserving the existing stereo orientation and projection.
bool PreserveKatanaSkyView(std::span<std::byte> camera, float originalEyeHeight) noexcept;

// Keep the native sky-ray camera's origin and depth range. Its corner rays
// must use the same rotation and off-center lens as the view being rendered.
bool PreserveKatanaSkyRayOptics(std::span<std::byte> rayCamera,
                                std::span<const std::byte> renderedCamera) noexcept;

}  // namespace dwvr
