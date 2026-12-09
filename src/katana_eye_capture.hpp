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

// Mark a dual-background native 2D #334 StaticScreenLayout HUD pass on the
// owning writer thread (pass 0 = opaque black 0xFF000000, pass 1 = opaque
// mid-gray 0xFF808080) so the decoder copies both surfaces for exact
// difference matting without overriding any Katana PSO or RT0.A mask.
bool MarkKatanaHudCapturePass(const KatanaNativeViewPair& pair, std::uint32_t passIndex,
                              void* writer, const void* surface) noexcept;

// Called after Katana executes this exact DIRECT list and signals its fence.
void ConfirmKatanaEyeCapture(ID3D12CommandQueue* queue, ID3D12CommandList* list) noexcept;

// Cancel publication for the indicated XR frame, or for the active frame
// when serial is zero. Recorded copies retain their resources until GPU completion.
void ResetKatanaEyeCapture(std::uint64_t frameSerial = 0) noexcept;

}  // namespace dwvr
