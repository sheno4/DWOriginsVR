#pragma once

#include <Windows.h>
#include <d3d12.h>
#include <wrl/client.h>

#include <cstdint>
#include <optional>

namespace dwvr {

struct KatanaEyeColorTexture {
    Microsoft::WRL::ComPtr<ID3D12Resource> resource;
    D3D12_RESOURCE_STATES recordedState{};
};

// Read a live build-21711288 render-target texture on the owning renderer
// thread. The state describes the translated command list at this point.
// The caller establishes submission order and keeps the backing memory live.
std::optional<KatanaEyeColorTexture> ReadKatanaEyeColorTexture(
    HMODULE game, const void* texture, ID3D12Device* device) noexcept;

// Read the concrete surface record used by the decoder's color-copy handler.
std::optional<KatanaEyeColorTexture> ReadKatanaEyeColorSurface(
    HMODULE game, const void* surface, ID3D12Device* device) noexcept;

// Read the first color attachment currently bound by the decoder at a marker.
std::optional<KatanaEyeColorTexture> ReadKatanaEyeBoundColorTarget(
    HMODULE game, const void* decoder, ID3D12Device* device, const void* expectedSurface) noexcept;

// Follow an initialized native Plane to its current render-target texture.
// This reads the existing binding without invoking the resizing getter.
std::optional<KatanaEyeColorTexture> ReadKatanaEyeColorPlane(
    HMODULE game, const void* plane, ID3D12Device* device) noexcept;

// The callback runs on the command decoder after its native draw flush. The
// command address and ticket together identify the producer's pending marker.
// The decoder owns the open command list for the duration of the callback.
using KatanaEyeOutputMarkerCallback = void (*)(const void* commandAddress, std::uint8_t ticket,
                                               void* decoder, ID3D12GraphicsCommandList* list) noexcept;

bool InstallKatanaEyeOutputMarkers(HMODULE game, KatanaEyeOutputMarkerCallback callback) noexcept;

// Enable or disable transparent HUD RT0 alpha-coverage PSO remapping for
// draws targeting `surface` on `decoder`. Must be called on the decoder thread.
void BeginKatanaHudCoverageCapture(void* decoder, const void* surface) noexcept;
void EndKatanaHudCoverageCapture(void* decoder) noexcept;

// Append from the owning writer thread at the graph boundary for this eye.
// The caller pairs the returned address with the ticket before handing the
// packet to the decoder. A null result leaves the command stream untouched.
const void* AppendKatanaEyeOutputMarker(void* writer, std::uint8_t ticket) noexcept;

// Record into the decoder's current DIRECT list. The caller provides a separate
// texture in COPY_DEST and keeps both resources live through GPU completion.
// This restores the source's tracked state and leaves the destination COPY_DEST.
bool RecordKatanaEyeColorCopy(ID3D12GraphicsCommandList* list, const KatanaEyeColorTexture& source,
                              ID3D12Resource* destination) noexcept;

}  // namespace dwvr
