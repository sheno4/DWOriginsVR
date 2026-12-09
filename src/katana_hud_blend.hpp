#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>

namespace dwvr {

// Katana's D3D12 PSO key layout inside the 0x90-byte psoEntry passed to
// GetOrCreateGfxPSO (0x221E990), where key = psoEntry + 0x08:
//   psoEntry + 0x4C (key + 0x44): RT0 RenderTargetWriteMask in bits 0..3 (alpha = 0x8)
//   psoEntry + 0x50 (key + 0x48): BlendEnable bitmask (bit 0 = RT0)
//   psoEntry + 0x5C (key + 0x54): RT0 BlendMode 32-bit nibbles:
//     bits  0..3 : BlendOp RGB       (0:ADD, 1:SUB, 2:REV_SUB, 3:MIN, 4:MAX)
//     bits  4..7 : BlendOp Alpha
//     bits  8..11: SrcBlend RGB      (0:ZERO, 1:ONE, 4:SRC_ALPHA, 5:INV_SRC_ALPHA, ...)
//     bits 12..15: SrcBlend Alpha    (0:ZERO, 1:ONE, 2/4:SRC_ALPHA, 3/5:INV_SRC_ALPHA, ...)
//     bits 16..19: DestBlend RGB
//     bits 20..23: DestBlend Alpha
inline constexpr std::size_t kKatanaPsoEntrySize = 0x90;
inline constexpr std::size_t kKatanaPsoRt0WriteMaskOffset = 0x4c;
inline constexpr std::size_t kKatanaPsoBlendEnableOffset = 0x50;
inline constexpr std::size_t kKatanaPsoRt0BlendModeOffset = 0x5c;

// Remaps RT0's alpha blend nibbles so a transparent-cleared HUD target
// accumulates exact linear premultiplied-OVER coverage (a + A*(1-a)) for
// standard alpha/premultiplied draws, preserves coverage for additive glows,
// and writes source coverage on opaque replaces.
constexpr std::uint32_t RemapKatanaHudCoverageBlendMode(std::uint32_t blendMode) noexcept {
    constexpr std::uint32_t kOpAdd = 0u;
    constexpr std::uint32_t kBlendZero = 0u;
    constexpr std::uint32_t kBlendOne = 1u;
    constexpr std::uint32_t kBlendInvSrcAlpha = 5u;

    const std::uint32_t rgbOp = blendMode & 0xFu;
    const std::uint32_t rgbDst = (blendMode >> 16) & 0xFu;

    std::uint32_t alphaOp = kOpAdd;
    std::uint32_t alphaSrc = kBlendZero;
    std::uint32_t alphaDst = kBlendOne;

    if (rgbOp == kOpAdd && rgbDst == kBlendInvSrcAlpha) {
        // Both straight-alpha (SRC_ALPHA, INV_SRC_ALPHA) and premultiplied
        // (ONE, INV_SRC_ALPHA) produce exact linear coverage a + A * (1 - a).
        alphaSrc = kBlendOne;
        alphaDst = kBlendInvSrcAlpha;
    } else if (rgbOp == kOpAdd && rgbDst == kBlendOne) {
        // Additive glow/highlight adds color without darkening background coverage.
        alphaSrc = kBlendZero;
        alphaDst = kBlendOne;
    } else if (rgbOp == kOpAdd && rgbDst == kBlendZero) {
        // Opaque replace writes source coverage directly.
        alphaSrc = kBlendOne;
        alphaDst = kBlendZero;
    } else {
        // Multiplicative / subtractive / exotic blends preserve existing coverage.
        alphaSrc = kBlendZero;
        alphaDst = kBlendOne;
    }

    constexpr std::uint32_t kAlphaNibblesMask = 0x00F0F0F0u;
    return (blendMode & ~kAlphaNibblesMask) |
           ((alphaOp & 0xFu) << 4) |
           ((alphaSrc & 0xFu) << 12) |
           ((alphaDst & 0xFu) << 20);
}

// Patches a 0x90-byte copy of Katana's PSO cache entry in place for RT0
// transparent HUD coverage capture. Returns true if the entry was modified.
inline bool PatchKatanaHudCoveragePsoEntry(std::byte* psoEntry) noexcept {
    if (psoEntry == nullptr) {
        return false;
    }
    auto writeMask = static_cast<std::uint8_t>(psoEntry[kKatanaPsoRt0WriteMaskOffset]);
    // Leave alpha-only / depth-only mask draws completely untouched.
    if ((writeMask & 0x07u) == 0u) {
        return false;
    }
    bool changed = false;
    if ((writeMask & 0x08u) == 0u) {
        writeMask |= 0x08u;
        psoEntry[kKatanaPsoRt0WriteMaskOffset] = static_cast<std::byte>(writeMask);
        changed = true;
    }
    const auto blendEnable = static_cast<std::uint8_t>(psoEntry[kKatanaPsoBlendEnableOffset]);
    if ((blendEnable & 0x01u) != 0u) {
        std::uint32_t blendMode{};
        std::memcpy(&blendMode, psoEntry + kKatanaPsoRt0BlendModeOffset, sizeof(blendMode));
        const std::uint32_t remapped = RemapKatanaHudCoverageBlendMode(blendMode);
        if (remapped != blendMode) {
            std::memcpy(psoEntry + kKatanaPsoRt0BlendModeOffset, &remapped, sizeof(remapped));
            changed = true;
        }
    }
    return changed;
}

}  // namespace dwvr
