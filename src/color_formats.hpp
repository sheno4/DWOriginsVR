#pragma once

#include <d3d12.h>

namespace dwvr {

constexpr DXGI_FORMAT TypelessFormat(DXGI_FORMAT format) noexcept {
    switch (format) {
    case DXGI_FORMAT_R8G8B8A8_TYPELESS:
    case DXGI_FORMAT_R8G8B8A8_UNORM:
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
        return DXGI_FORMAT_R8G8B8A8_TYPELESS;
    case DXGI_FORMAT_B8G8R8A8_TYPELESS:
    case DXGI_FORMAT_B8G8R8A8_UNORM:
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
        return DXGI_FORMAT_B8G8R8A8_TYPELESS;
    case DXGI_FORMAT_R10G10B10A2_TYPELESS:
    case DXGI_FORMAT_R10G10B10A2_UNORM:
        return DXGI_FORMAT_R10G10B10A2_TYPELESS;
    case DXGI_FORMAT_R16G16B16A16_TYPELESS:
    case DXGI_FORMAT_R16G16B16A16_FLOAT:
        return DXGI_FORMAT_R16G16B16A16_TYPELESS;
    default:
        return DXGI_FORMAT_UNKNOWN;
    }
}

// Keep the game's SDR bytes unchanged. A typeless capture permits a typed
// sRGB SRV even when the engine wrote them into an ordinary UNORM target.
constexpr DXGI_FORMAT EyeColorStorage(DXGI_FORMAT format) noexcept {
    const auto family = TypelessFormat(format);
    return family == DXGI_FORMAT_B8G8R8A8_TYPELESS || family == DXGI_FORMAT_R8G8B8A8_TYPELESS
        ? family : format;
}

constexpr DXGI_FORMAT ColorSampleFormat(DXGI_FORMAT format, DXGI_FORMAT fallback) noexcept {
    switch (TypelessFormat(format)) {
    case DXGI_FORMAT_R8G8B8A8_TYPELESS: return DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
    case DXGI_FORMAT_B8G8R8A8_TYPELESS: return DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
    default: return fallback != DXGI_FORMAT_UNKNOWN ? fallback : format;
    }
}

constexpr bool CanSampleColorDirectly(const D3D12_RESOURCE_DESC& desc, DXGI_FORMAT view) noexcept {
    return desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D && desc.DepthOrArraySize == 1 &&
           desc.MipLevels == 1 && desc.SampleDesc.Count == 1 &&
           !(desc.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) &&
           TypelessFormat(view) != DXGI_FORMAT_UNKNOWN && TypelessFormat(view) != view &&
           (desc.Format == view || desc.Format == TypelessFormat(view));
}

}  // namespace dwvr
