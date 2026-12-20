#pragma once

#include <Windows.h>
#include <d3d12.h>

#include <array>
#include <cstdint>

namespace dwvr {

struct KatanaNativeViewPair;

struct KatanaDepthCaptureInfo {
    float nearZ{};
    float farZ{};
    std::array<float, 4> activeUvRect{0.0f, 0.0f, 1.0f, 1.0f};
};

namespace capture_detail {

// GPU completion of an individual copy is independent of the frame's
// lifetime. Do not retire a completed left copy while decoding the right.
struct CaptureLifetime {
    std::uint32_t markedHudMask{};
    bool hudFailed{};
    bool published{};
    bool abandoned{};

    bool CanRetire(bool active, std::uint64_t serial, std::uint64_t newest) noexcept {
        if (!published && !active && newest > serial && newest - serial > 3) abandoned = true;
        return published || abandoned;
    }

    bool CanPublish(bool left, bool right, bool black, bool gray) const noexcept {
        return !abandoned && !published && left && right &&
               (markedHudMask == 0u || hudFailed || (black && gray));
    }
};

}  // namespace capture_detail

bool InstallKatanaEyeCapture(HMODULE game) noexcept;

// Bind the exact pair to the DIRECT queue of its current XR frame.
bool BeginKatanaEyeCapture(const KatanaNativeViewPair& pair) noexcept;

// Mark each eye on the owning writer thread after its final color writes.
// The decoder must still have the same native color surface bound.
bool MarkKatanaEyeCapture(const KatanaNativeViewPair& pair, std::uint32_t eye, void* writer,
                          const void* surface) noexcept;

// Optionally mark each eye's 3D scene depth surface right before EndScene pops
// the main world color+depth scope. Depth capture is best-effort and never
// stalls or abandons color publication on failure.
bool MarkKatanaEyeDepthCapture(const KatanaNativeViewPair& pair, std::uint32_t eye, void* writer,
                               const void* depthSurface, const KatanaDepthCaptureInfo& info) noexcept;

// Mark a dual-background native 2D #334 StaticScreenLayout HUD pass on the
// owning writer thread (pass 0 = opaque black 0xFF000000, pass 1 = opaque
// mid-gray 0xFF808080) so the decoder copies both surfaces for exact
// difference matting without overriding any Katana PSO or RT0.A mask.
bool MarkKatanaHudCapturePass(const KatanaNativeViewPair& pair, std::uint32_t passIndex,
                              void* writer, const void* surface) noexcept;

// Marks the current frame's dual-background HUD capture as failed when pass 0
// was recorded but pass 1 could not be emitted, so stereo eyes publish without stalling.
void FailKatanaHudCapture(const KatanaNativeViewPair& pair) noexcept;

// Called after Katana executes this exact DIRECT list and signals its fence.
void ConfirmKatanaEyeCapture(ID3D12CommandQueue* queue, ID3D12CommandList* list) noexcept;

// Cancel publication for the indicated XR frame, or for the active frame
// when serial is zero. Recorded copies retain their resources until GPU completion.
void ResetKatanaEyeCapture(std::uint64_t frameSerial = 0) noexcept;

}  // namespace dwvr
