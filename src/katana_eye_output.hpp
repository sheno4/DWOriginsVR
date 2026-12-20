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

struct KatanaEyeDepthTexture {
    Microsoft::WRL::ComPtr<ID3D12Resource> resource;
    D3D12_RESOURCE_STATES recordedState{};
    DXGI_FORMAT captureFormat{DXGI_FORMAT_UNKNOWN};
};

// Map a native D3D12 depth/stencil resource format to the matching typeless
// storage format suitable for a COPY_DEST + SRV capture copy.
DXGI_FORMAT KatanaDepthCaptureFormat(DXGI_FORMAT format) noexcept;

// Read a live build-21711288 render-target texture on the owning renderer
// thread. The state describes the translated command list at this point.
// The caller establishes submission order and keeps the backing memory live.
std::optional<KatanaEyeColorTexture> ReadKatanaEyeColorTexture(
    HMODULE game, const void* texture, ID3D12Device* device) noexcept;

// Read the concrete surface record used by the decoder's color-copy handler.
std::optional<KatanaEyeColorTexture> ReadKatanaEyeColorSurface(
    HMODULE game, const void* surface, ID3D12Device* device) noexcept;

// Read a concrete depth-stencil surface record from the decoder's target stack.
std::optional<KatanaEyeDepthTexture> ReadKatanaEyeDepthSurface(
    HMODULE game, const void* surface, ID3D12Device* device) noexcept;

// Read the first color attachment currently bound by the decoder at a marker.
std::optional<KatanaEyeColorTexture> ReadKatanaEyeBoundColorTarget(
    HMODULE game, const void* decoder, ID3D12Device* device, const void* expectedSurface) noexcept;

// Read the depth-stencil attachment currently bound by the decoder at a marker.
std::optional<KatanaEyeDepthTexture> ReadKatanaEyeBoundDepthTarget(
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

// Append from the owning writer thread at the graph boundary for this eye.
// The caller pairs the returned address with the ticket before handing the
// packet to the decoder. A null result leaves the command stream untouched.
const void* AppendKatanaEyeOutputMarker(void* writer, std::uint8_t ticket) noexcept;

// Independent diagnostic probe marker channel (0xD8<ticket>0071) and
// read-only resource/state inspection helpers that never touch 0xD7 capture.
struct KatanaProbeResource {
    Microsoft::WRL::ComPtr<ID3D12Resource> resource;
    D3D12_RESOURCE_STATES recordedState{};
    bool hasState{};
    bool isAlias{};
};

void SetKatanaProbeMarkerCallback(KatanaEyeOutputMarkerCallback callback) noexcept;
const void* AppendKatanaProbeMarker(void* writer, std::uint8_t ticket) noexcept;
std::optional<KatanaProbeResource> ReadKatanaProbeTexture(
    HMODULE game, const void* texture, ID3D12Device* device) noexcept;
std::optional<KatanaProbeResource> ReadKatanaProbeBoundColorTarget(
    HMODULE game, const void* decoder, ID3D12Device* device,
    const void* expectedSurface, const void** outActualSurface = nullptr) noexcept;

// Record into the decoder's current DIRECT list. The caller provides a separate
// texture in COPY_DEST and keeps both resources live through GPU completion.
// This restores the source's tracked state and leaves the destination COPY_DEST.
bool RecordKatanaEyeColorCopy(ID3D12GraphicsCommandList* list, const KatanaEyeColorTexture& source,
                              ID3D12Resource* destination) noexcept;

// Record a depth-buffer snapshot copy into a separate COPY_DEST texture of
// matching typeless depth family, restoring the source's tracked depth state.
bool RecordKatanaEyeDepthCopy(ID3D12GraphicsCommandList* list, const KatanaEyeDepthTexture& source,
                              ID3D12Resource* destination) noexcept;

}  // namespace dwvr
