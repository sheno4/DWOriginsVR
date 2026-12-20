#pragma once

#include <array>
#include <cstdint>

namespace dwvr::stock_stereo_detail {

struct WriterViewportScissorState {
    std::array<std::int32_t, 4> viewport{};  // {x, y, w, h}
    std::array<std::int32_t, 4> scissor{};   // {x, y, w, h}
    std::uint32_t minZBits{};
    std::uint32_t maxZBits{};
    std::uint8_t scissorEnable{};
    bool valid{};

    bool operator==(const WriterViewportScissorState& other) const noexcept {
        return valid == other.valid && viewport == other.viewport && scissor == other.scissor &&
               minZBits == other.minZBits && maxZBits == other.maxZBits &&
               scissorEnable == other.scissorEnable;
    }
};

// #328 draws on the eye target. #334 draws on the desktop target.
inline WriterViewportScissorState FullSslState(WriterViewportScissorState saved,
                                               std::uint32_t width, std::uint32_t height) noexcept {
    if (!saved.valid || !width || !height || width > 16384 || height > 16384) {
        saved.valid = false;
        return saved;
    }
    saved.viewport = {0, 0, static_cast<int>(width), static_cast<int>(height)};
    saved.scissor = saved.viewport;
    saved.scissorEnable = 0;
    return saved;
}

}  // namespace dwvr::stock_stereo_detail
