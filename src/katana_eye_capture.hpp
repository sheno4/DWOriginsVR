#pragma once

#include <Windows.h>
#include <d3d12.h>

#include <cstdint>

namespace dwvr {

struct KatanaNativeViewPair;

bool InstallKatanaEyeCapture(HMODULE game) noexcept;

// Bind the exact pair to the DIRECT queue of its current XR frame.
bool BeginKatanaEyeCapture(const KatanaNativeViewPair& pair) noexcept;

// Mark each eye on the owning writer thread after its final color writes.
// The decoder must still have the same native color surface bound.
bool MarkKatanaEyeCapture(const KatanaNativeViewPair& pair, std::uint32_t eye, void* writer,
                          const void* surface) noexcept;

// Bracket the native 2D #334 StaticScreenLayout pass on the transparent-cleared
// HUD surface so the decoder remaps RT0 alpha coverage and copies the final HUD.
bool MarkKatanaHudCaptureBegin(const KatanaNativeViewPair& pair, void* writer,
                               const void* surface) noexcept;
bool MarkKatanaHudCaptureEnd(const KatanaNativeViewPair& pair, void* writer,
                             const void* surface) noexcept;

// Called after Katana executes this exact DIRECT list and signals its fence.
void ConfirmKatanaEyeCapture(ID3D12CommandQueue* queue, ID3D12CommandList* list) noexcept;

// Cancel publication for the indicated XR frame, or for the active frame
// when serial is zero. Recorded copies retain their resources until GPU completion.
void ResetKatanaEyeCapture(std::uint64_t frameSerial = 0) noexcept;

}  // namespace dwvr
