#include "katana_eye_output.hpp"

#include "color_formats.hpp"
#include "log.hpp"

#include <safetyhook.hpp>

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>

namespace dwvr {
namespace {

using Microsoft::WRL::ComPtr;

constexpr std::size_t kTextureVtable = 0x35629d8;
constexpr std::size_t kSurfaceVtable = 0x355eb78;
constexpr std::size_t kPlaneVtable = 0x351c370;
constexpr std::size_t kDerivedPlaneVtable = 0x351c1f0;

constexpr std::size_t kTextureResource = 0x10;
constexpr std::size_t kTextureInlineState = 0x18;
constexpr std::size_t kTextureState = 0x20;
constexpr std::size_t kTextureParent = 0x78;
constexpr std::size_t kSurfaceResource = 0x10;
constexpr std::size_t kSurfaceState = 0x18;
constexpr std::size_t kSurfaceWidth = 0x48;
constexpr std::size_t kSurfaceHeight = 0x4c;

constexpr std::size_t kPlaneTexture = 0xb8;
constexpr std::size_t kPlaneForwarder = 0xc8;
constexpr std::size_t kHolderObject = 0x20;

constexpr std::size_t kWriterRingBegin = 0x4070;
constexpr std::size_t kWriterRingEnd = 0x4078;
constexpr std::size_t kWriterCursor = 0x4080;
constexpr std::size_t kDecoderTargets = 0x20;
constexpr std::size_t kDecoderTargetIndex = 0x2c;
constexpr std::size_t kDecoderList = 0x560;
constexpr std::size_t kTargetSetStride = 0x268;
constexpr std::size_t kDepthSurface = 0x08;
constexpr std::size_t kFirstColorSurface = 0x10;
constexpr std::size_t kDrawFlush = 0x22509a0;
constexpr std::size_t kDecoderTable = 0x3563020;
constexpr std::uint32_t kDrawFlushOpcode = 0x71;
constexpr std::uint32_t kMarkerMask = 0xff00ffff;
constexpr std::uint32_t kMarkerBits = 0xd7000071;
constexpr std::uint32_t kProbeMarkerBits = 0xd8000071;

using DrawFlush = void (*)(void*, const std::byte**);
std::atomic<DrawFlush> originalDrawFlush{};
std::atomic<KatanaEyeOutputMarkerCallback> markerCallback{};
std::atomic<KatanaEyeOutputMarkerCallback> probeMarkerCallback{};

template <typename T>
T Read(const void* object, std::size_t offset = 0) noexcept {
    T value{};
    std::memcpy(&value, static_cast<const std::byte*>(object) + offset, sizeof(value));
    return value;
}

template <typename T>
void Write(void* object, std::size_t offset, const T& value) noexcept {
    std::memcpy(static_cast<std::byte*>(object) + offset, &value, sizeof(value));
}

template <std::size_t N>
bool Matches(const std::byte* image, std::size_t rva, const std::uint8_t (&expected)[N]) noexcept {
    return std::memcmp(image + rva, expected, N) == 0;
}

bool HasTextureLayout(const std::byte* image) noexcept {
    // The factory installs the concrete render-target vtable and passes
    // texture+0x10 to the D3D12 resource and state initializer.
    constexpr std::uint8_t textureConstructor[]{
        0x48, 0x8d, 0x05, 0xa8, 0xf2, 0x34, 0x01, 0x33, 0xed, 0x48, 0x89, 0x01,
    };
    constexpr std::uint8_t initializeResource[]{0x48, 0x89, 0x11, 0x48, 0x8b, 0xf1, 0x48, 0x8b, 0x02};
    constexpr std::uint8_t initializeState[]{
        0x48, 0x8d, 0x46, 0x08, 0x89, 0x18, 0x45, 0x33, 0xc9, 0x48, 0x89, 0x46, 0x10,
    };
    return Matches(image, 0x2213729, textureConstructor) &&
           Matches(image, 0x221281f, initializeResource) &&
           Matches(image, 0x2212839, initializeState);
}

bool HasMarkerLayout(const std::byte* image) noexcept {
    // Both dispatch loops select the opcode from the low word. The draw flush
    // consumes the dword and does not inspect the remaining bits.
    constexpr std::uint8_t workerDispatch[]{0x0f, 0xb7, 0x01, 0x48, 0x8d, 0x55, 0xe7,
                                            0x48, 0x8b, 0xcb, 0x41, 0xff, 0x54, 0xc5, 0x00};
    constexpr std::uint8_t directDispatch[]{0x0f, 0xb7, 0x01, 0x48, 0x8d, 0x54, 0x24,
                                            0x20, 0x48, 0x8b, 0xcb, 0xff, 0x14, 0xc6};
    constexpr std::uint8_t drawFlush[]{0x48, 0x83, 0x02, 0x04, 0x83, 0xb9, 0x98, 0x28, 0x00,
                                       0x00, 0x00, 0x0f, 0x85, 0x6f, 0xf7, 0xfc, 0xff, 0xc3};
    constexpr std::uint8_t writeFlush[]{0xc7, 0x00, 0x71, 0x00, 0x00, 0x00,
                                         0x48, 0x83, 0x81, 0x80, 0x40, 0x00, 0x00, 0x04};
    constexpr std::uint8_t initWriterCursor[]{0x48, 0x89, 0x8f, 0x70, 0x40, 0x00, 0x00,
                                              0x8b, 0x85, 0x54, 0x01, 0x00, 0x00,
                                              0x48, 0x89, 0x8f, 0x80, 0x40, 0x00, 0x00};
    constexpr std::uint8_t initWriterEnd[]{0x48, 0x89, 0x87, 0x78, 0x40, 0x00, 0x00};
    constexpr std::uint8_t copyList[]{0x48, 0x8b, 0x8f, 0x60, 0x05, 0x00, 0x00};
    return Matches(image, 0x220eb30, workerDispatch) && Matches(image, 0x220ed51, directDispatch) &&
           Matches(image, 0x220c5f9, writeFlush) && Matches(image, 0x220ce46, initWriterCursor) &&
           Matches(image, 0x220ce70, initWriterEnd) && Matches(image, 0x22215b8, copyList) &&
           Matches(image, kDrawFlush, drawFlush) &&
           Read<const void*>(image, kDecoderTable + kDrawFlushOpcode * sizeof(void*)) == image + kDrawFlush;
}

void DecodeDrawFlush(void* decoder, const std::byte** cursor) noexcept {
    const auto* command = *cursor;
    const auto code = Read<std::uint32_t>(command);
    originalDrawFlush.load(std::memory_order_acquire)(decoder, cursor);

    if ((code & kMarkerMask) == kMarkerBits) {
        const auto callback = markerCallback.load(std::memory_order_acquire);
        auto* list = Read<ID3D12GraphicsCommandList*>(decoder, kDecoderList);
        if (callback != nullptr && list != nullptr && list->GetType() == D3D12_COMMAND_LIST_TYPE_DIRECT) {
            callback(command, static_cast<std::uint8_t>(code >> 16), decoder, list);
        }
        return;
    }
    if ((code & kMarkerMask) == kProbeMarkerBits) {
        const auto callback = probeMarkerCallback.load(std::memory_order_acquire);
        auto* list = Read<ID3D12GraphicsCommandList*>(decoder, kDecoderList);
        if (callback != nullptr && list != nullptr && list->GetType() == D3D12_COMMAND_LIST_TYPE_DIRECT) {
            callback(command, static_cast<std::uint8_t>(code >> 16), decoder, list);
        }
    }
}

bool SameDevice(ID3D12Resource* resource, ID3D12Device* device) noexcept {
    ComPtr<IUnknown> resourceDevice;
    ComPtr<IUnknown> expectedDevice;
    return SUCCEEDED(resource->GetDevice(IID_PPV_ARGS(resourceDevice.GetAddressOf()))) &&
           SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(expectedDevice.GetAddressOf()))) &&
           resourceDevice && resourceDevice.Get() == expectedDevice.Get();
}

std::optional<KatanaEyeColorTexture> ReadResource(
    ID3D12Resource* resource, const D3D12_RESOURCE_STATES* state, ID3D12Device* device) noexcept {
    if (resource == nullptr || state == nullptr || !SameDevice(resource, device)) {
        return std::nullopt;
    }

    const auto desc = resource->GetDesc();
    D3D12_FEATURE_DATA_FORMAT_INFO format{desc.Format, 0};
    if (desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || desc.DepthOrArraySize != 1 ||
        desc.MipLevels != 1 || desc.SampleDesc.Count != 1 || desc.Width == 0 || desc.Height == 0 ||
        (desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) == 0 ||
        FAILED(device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_INFO, &format, sizeof(format))) ||
        format.PlaneCount != 1) {
        return std::nullopt;
    }

    return KatanaEyeColorTexture{ComPtr<ID3D12Resource>(resource), *state};
}

std::optional<KatanaEyeColorTexture> ReadTexture(
    const std::byte* image, const void* texture, ID3D12Device* device) noexcept {
    if (texture == nullptr || Read<const void*>(texture) != image + kTextureVtable ||
        Read<const void*>(texture, kTextureParent) != nullptr) {
        return std::nullopt;
    }

    // Single-subresource textures own one inline state. Texture aliases can
    // point at another texture's state and storage.
    const auto* state = Read<const D3D12_RESOURCE_STATES*>(texture, kTextureState);
    if (state != reinterpret_cast<const D3D12_RESOURCE_STATES*>(
                     static_cast<const std::byte*>(texture) + kTextureInlineState)) {
        return std::nullopt;
    }
    return ReadResource(Read<ID3D12Resource*>(texture, kTextureResource), state, device);
}

bool CanCopyFrom(D3D12_RESOURCE_STATES state) noexcept {
    constexpr auto readStates = D3D12_RESOURCE_STATE_COPY_SOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE |
                                D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    return state == D3D12_RESOURCE_STATE_RENDER_TARGET || state == D3D12_RESOURCE_STATE_UNORDERED_ACCESS ||
           state == D3D12_RESOURCE_STATE_COPY_DEST || (state & ~readStates) == 0;
}

bool CanCopyFromDepth(D3D12_RESOURCE_STATES state) noexcept {
    constexpr auto readStates = D3D12_RESOURCE_STATE_DEPTH_READ | D3D12_RESOURCE_STATE_COPY_SOURCE |
                                D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE |
                                D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    return state == D3D12_RESOURCE_STATE_DEPTH_WRITE || state == D3D12_RESOURCE_STATE_COPY_DEST ||
           (state & ~readStates) == 0;
}

std::optional<KatanaEyeDepthTexture> ReadDepthResource(
    ID3D12Resource* resource, const D3D12_RESOURCE_STATES* state, ID3D12Device* device) noexcept {
    if (resource == nullptr || state == nullptr || !SameDevice(resource, device)) {
        return std::nullopt;
    }

    const auto desc = resource->GetDesc();
    const auto captureFormat = KatanaDepthCaptureFormat(desc.Format);
    if (captureFormat == DXGI_FORMAT_UNKNOWN || desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D ||
        desc.DepthOrArraySize != 1 || desc.MipLevels != 1 || desc.SampleDesc.Count != 1 ||
        desc.Width == 0 || desc.Height == 0 ||
        (desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) == 0) {
        return std::nullopt;
    }

    return KatanaEyeDepthTexture{ComPtr<ID3D12Resource>(resource), *state, captureFormat};
}

D3D12_RESOURCE_BARRIER Transition(ID3D12Resource* resource, D3D12_RESOURCE_STATES before,
                                   D3D12_RESOURCE_STATES after) noexcept {
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition = {resource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, before, after};
    return barrier;
}

}  // namespace

DXGI_FORMAT KatanaDepthCaptureFormat(DXGI_FORMAT format) noexcept {
    switch (format) {
    case DXGI_FORMAT_R32_TYPELESS:
    case DXGI_FORMAT_D32_FLOAT:
    case DXGI_FORMAT_R32_FLOAT:
        return DXGI_FORMAT_R32_TYPELESS;
    case DXGI_FORMAT_R32G8X24_TYPELESS:
    case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
    case DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS:
        return DXGI_FORMAT_R32G8X24_TYPELESS;
    case DXGI_FORMAT_R24G8_TYPELESS:
    case DXGI_FORMAT_D24_UNORM_S8_UINT:
    case DXGI_FORMAT_R24_UNORM_X8_TYPELESS:
        return DXGI_FORMAT_R24G8_TYPELESS;
    case DXGI_FORMAT_R16_TYPELESS:
    case DXGI_FORMAT_D16_UNORM:
    case DXGI_FORMAT_R16_UNORM:
        return DXGI_FORMAT_R16_TYPELESS;
    default:
        return DXGI_FORMAT_UNKNOWN;
    }
}

std::optional<KatanaEyeColorTexture> ReadKatanaEyeColorTexture(
    HMODULE game, const void* texture, ID3D12Device* device) noexcept {
    const auto* image = reinterpret_cast<const std::byte*>(game);
    if (image == nullptr || device == nullptr || !HasTextureLayout(image)) {
        return std::nullopt;
    }
    return ReadTexture(image, texture, device);
}

std::optional<KatanaEyeColorTexture> ReadKatanaEyeColorSurface(
    HMODULE game, const void* surface, ID3D12Device* device) noexcept {
    const auto* image = reinterpret_cast<const std::byte*>(game);
    // The surface constructor retains the D3D12 resource and saves its tracked
    // state address. The native copy then reads them to record its barrier.
    constexpr std::uint8_t surfaceConstructor[]{
        0x48, 0x8d, 0x05, 0x7b, 0xb6, 0x34, 0x01, 0x48, 0x89, 0x01, 0x48, 0x8b, 0xf9,
        0x48, 0x89, 0x51, 0x10,
    };
    constexpr std::uint8_t surfaceState[]{0x48, 0x89, 0x5f, 0x18};
    constexpr std::uint8_t copySurface[]{0x4c, 0x8b, 0x43, 0x18, 0x48, 0x8b, 0x53, 0x10};
    if (image == nullptr || surface == nullptr || device == nullptr ||
        !Matches(image, 0x22134f6, surfaceConstructor) || !Matches(image, 0x2213516, surfaceState) ||
        !Matches(image, 0x2221585, copySurface) || Read<const void*>(surface) != image + kSurfaceVtable) {
        return std::nullopt;
    }
    auto texture = ReadResource(Read<ID3D12Resource*>(surface, kSurfaceResource),
                                Read<const D3D12_RESOURCE_STATES*>(surface, kSurfaceState), device);
    if (texture) {
        const auto desc = texture->resource->GetDesc();
        if (desc.Width != Read<std::uint32_t>(surface, kSurfaceWidth) ||
            desc.Height != Read<std::uint32_t>(surface, kSurfaceHeight)) {
            texture.reset();
        }
    }
    return texture;
}

std::optional<KatanaEyeColorTexture> ReadKatanaEyeBoundColorTarget(
    HMODULE game, const void* decoder, ID3D12Device* device, const void* expectedSurface) noexcept {
    const auto* image = reinterpret_cast<const std::byte*>(game);
    constexpr std::uint8_t targetIndex[]{0x48, 0x63, 0x41, 0x2c};
    constexpr std::uint8_t targetLookup[]{
        0x48, 0x69, 0xc8, 0x68, 0x02, 0x00, 0x00, 0x48, 0x03, 0x4f, 0x20, 0x74, 0x0e, 0x3b, 0x11,
        0x7d, 0x0a, 0x48, 0x63, 0xc2, 0x4c, 0x8b, 0x7c, 0xc1, 0x10,
    };
    if (image == nullptr || decoder == nullptr || device == nullptr || !Matches(image, 0x222141d, targetIndex) ||
        !Matches(image, 0x2221441, targetLookup)) {
        return std::nullopt;
    }

    const auto index = Read<std::int32_t>(decoder, kDecoderTargetIndex);
    const auto* targets = Read<const std::byte*>(decoder, kDecoderTargets);
    if (index < 0 || targets == nullptr) {
        return std::nullopt;
    }
    const auto* entry = targets + static_cast<std::size_t>(index) * kTargetSetStride;
    const auto attachments = Read<std::int32_t>(entry);
    if (attachments < 1 || attachments > D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT) {
        return std::nullopt;
    }
    const auto* surface = Read<const void*>(entry, kFirstColorSurface);
    if (surface != expectedSurface) {
        return std::nullopt;
    }
    return ReadKatanaEyeColorSurface(game, surface, device);
}

std::optional<KatanaEyeDepthTexture> ReadKatanaEyeDepthSurface(
    HMODULE game, const void* surface, ID3D12Device* device) noexcept {
    const auto* image = reinterpret_cast<const std::byte*>(game);
    constexpr std::uint8_t surfaceConstructor[]{
        0x48, 0x8d, 0x05, 0x7b, 0xb6, 0x34, 0x01, 0x48, 0x89, 0x01, 0x48, 0x8b, 0xf9,
        0x48, 0x89, 0x51, 0x10,
    };
    constexpr std::uint8_t surfaceState[]{0x48, 0x89, 0x5f, 0x18};
    constexpr std::uint8_t copySurface[]{0x4c, 0x8b, 0x43, 0x18, 0x48, 0x8b, 0x53, 0x10};
    if (image == nullptr || surface == nullptr || device == nullptr ||
        !Matches(image, 0x22134f6, surfaceConstructor) || !Matches(image, 0x2213516, surfaceState) ||
        !Matches(image, 0x2221585, copySurface) || Read<const void*>(surface) != image + kSurfaceVtable) {
        return std::nullopt;
    }
    auto texture = ReadDepthResource(Read<ID3D12Resource*>(surface, kSurfaceResource),
                                     Read<const D3D12_RESOURCE_STATES*>(surface, kSurfaceState), device);
    if (texture) {
        const auto desc = texture->resource->GetDesc();
        if (desc.Width != Read<std::uint32_t>(surface, kSurfaceWidth) ||
            desc.Height != Read<std::uint32_t>(surface, kSurfaceHeight)) {
            texture.reset();
        }
    }
    return texture;
}

std::optional<KatanaEyeDepthTexture> ReadKatanaEyeBoundDepthTarget(
    HMODULE game, const void* decoder, ID3D12Device* device, const void* expectedSurface) noexcept {
    const auto* image = reinterpret_cast<const std::byte*>(game);
    constexpr std::uint8_t targetIndex[]{0x48, 0x63, 0x41, 0x2c};
    constexpr std::uint8_t targetLookup[]{
        0x48, 0x69, 0xc8, 0x68, 0x02, 0x00, 0x00, 0x48, 0x03, 0x4f, 0x20, 0x74, 0x0e, 0x3b, 0x11,
        0x7d, 0x0a, 0x48, 0x63, 0xc2, 0x4c, 0x8b, 0x7c, 0xc1, 0x10,
    };
    constexpr std::uint8_t depthSlotRead[]{0x4c, 0x8b, 0x56, 0x08, 0x4d, 0x85, 0xd2, 0x74, 0x65};
    if (image == nullptr || decoder == nullptr || device == nullptr || expectedSurface == nullptr ||
        !Matches(image, 0x222141d, targetIndex) || !Matches(image, 0x2221441, targetLookup) ||
        !Matches(image, 0x221f1f5, depthSlotRead)) {
        return std::nullopt;
    }

    const auto index = Read<std::int32_t>(decoder, kDecoderTargetIndex);
    const auto* targets = Read<const std::byte*>(decoder, kDecoderTargets);
    if (index < 0 || targets == nullptr) {
        return std::nullopt;
    }
    const auto* entry = targets + static_cast<std::size_t>(index) * kTargetSetStride;
    const auto* surface = Read<const void*>(entry, kDepthSurface);
    if (surface != expectedSurface) {
        return std::nullopt;
    }
    return ReadKatanaEyeDepthSurface(game, surface, device);
}

std::optional<KatanaEyeColorTexture> ReadKatanaEyeColorPlane(
    HMODULE game, const void* plane, ID3D12Device* device) noexcept {
    const auto* image = reinterpret_cast<const std::byte*>(game);
    // The native read-only Plane getter follows holder+0x20 for forwarded
    // bindings and returns the current texture from the leaf's +0xB8.
    constexpr std::uint8_t planeForwarder[]{0x48, 0x8b, 0x48, 0x20, 0x48, 0x85, 0xc9, 0x74, 0x14};
    constexpr std::uint8_t planeTexture[]{0x48, 0x8b, 0x81, 0xb8, 0, 0, 0, 0xc3};
    if (image == nullptr || device == nullptr || !HasTextureLayout(image) ||
        !Matches(image, 0x1c3d420, planeForwarder) || !Matches(image, 0x1c3d435, planeTexture)) {
        return std::nullopt;
    }

    for (std::size_t links = 0; plane != nullptr && links < 8; ++links) {
        const auto* vtable = Read<const void*>(plane);
        if (vtable != image + kPlaneVtable && vtable != image + kDerivedPlaneVtable) {
            return std::nullopt;
        }
        const auto* holder = Read<const void*>(plane, kPlaneForwarder);
        if (holder == nullptr) {
            return ReadTexture(image, Read<const void*>(plane, kPlaneTexture), device);
        }
        plane = Read<const void*>(holder, kHolderObject);
    }
    return std::nullopt;
}

bool InstallKatanaEyeOutputMarkers(HMODULE game, KatanaEyeOutputMarkerCallback callback) noexcept {
    if (callback == nullptr || game == nullptr) {
        return false;
    }
    if (const auto installed = markerCallback.load(std::memory_order_acquire)) {
        return installed == callback;
    }
    auto* image = reinterpret_cast<std::byte*>(game);
    if (!HasMarkerLayout(image)) {
        return false;
    }

    try {
        auto hook = std::make_unique<SafetyHookInline>(safetyhook::create_inline(
            image + kDrawFlush, &DecodeDrawFlush, SafetyHookInline::StartDisabled));
        if (!*hook) {
            return false;
        }
        originalDrawFlush.store(hook->original<DrawFlush>(), std::memory_order_release);
        if (!hook->enable()) {
            originalDrawFlush.store(nullptr, std::memory_order_release);
            return false;
        }
        // The pinned module and the original trampoline remain live for decoding.
        hook.release();
        markerCallback.store(callback, std::memory_order_release);
        return true;
    } catch (...) {
        return false;
    }
}

const void* AppendKatanaEyeOutputMarker(void* writer, std::uint8_t ticket) noexcept {
    if (writer == nullptr || ticket == 0 || !markerCallback.load(std::memory_order_acquire)) {
        return nullptr;
    }
    const auto begin = Read<std::uintptr_t>(writer, kWriterRingBegin);
    const auto end = Read<std::uintptr_t>(writer, kWriterRingEnd);
    const auto cursor = Read<std::uintptr_t>(writer, kWriterCursor);
    if (begin == 0 || cursor < begin || end < cursor || end - cursor < sizeof(std::uint32_t) ||
        cursor % alignof(std::uint32_t) != 0) {
        return nullptr;
    }

    auto* command = reinterpret_cast<void*>(cursor);
    Write(command, 0, kMarkerBits | (static_cast<std::uint32_t>(ticket) << 16));
    Write(writer, kWriterCursor, cursor + sizeof(std::uint32_t));
    return command;
}

namespace {

bool IsPlausibleProbeAddress(std::uintptr_t addr, std::uintptr_t alignMask) noexcept {
    return addr >= 0x10000u && addr < 0x0000800000000000ull && (addr & alignMask) == 0u;
}

struct RawProbeTexture {
    const void* vtable{};
    ID3D12Resource* resource{};
    const D3D12_RESOURCE_STATES* statePtr{};
    const void* parent{};
    D3D12_RESOURCE_STATES stateValue{};
    bool hasState{};
};

bool TryReadRawProbeTexture(const void* texture, RawProbeTexture& out) noexcept {
    out = {};
    const auto addr = reinterpret_cast<std::uintptr_t>(texture);
    if (!IsPlausibleProbeAddress(addr, 7u)) {
        return false;
    }
    __try {
        const auto* base = static_cast<const std::byte*>(texture);
        out.vtable = *reinterpret_cast<const void* const*>(base);
        out.resource = *reinterpret_cast<ID3D12Resource* const*>(base + kTextureResource);
        out.statePtr = *reinterpret_cast<const D3D12_RESOURCE_STATES* const*>(base + kTextureState);
        out.parent = *reinterpret_cast<const void* const*>(base + kTextureParent);
        const auto stateAddr = reinterpret_cast<std::uintptr_t>(out.statePtr);
        if (IsPlausibleProbeAddress(stateAddr, 3u)) {
            out.stateValue = *out.statePtr;
            out.hasState = true;
        }
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        out = {};
        return false;
    }
}

struct RawProbeSurface {
    const void* vtable{};
    ID3D12Resource* resource{};
    const D3D12_RESOURCE_STATES* statePtr{};
    D3D12_RESOURCE_STATES stateValue{};
    bool hasState{};
};

bool TryReadRawProbeSurface(const void* surface, RawProbeSurface& out) noexcept {
    out = {};
    const auto addr = reinterpret_cast<std::uintptr_t>(surface);
    if (!IsPlausibleProbeAddress(addr, 7u)) {
        return false;
    }
    __try {
        const auto* base = static_cast<const std::byte*>(surface);
        out.vtable = *reinterpret_cast<const void* const*>(base);
        out.resource = *reinterpret_cast<ID3D12Resource* const*>(base + kSurfaceResource);
        out.statePtr = *reinterpret_cast<const D3D12_RESOURCE_STATES* const*>(base + kSurfaceState);
        const auto stateAddr = reinterpret_cast<std::uintptr_t>(out.statePtr);
        if (IsPlausibleProbeAddress(stateAddr, 3u)) {
            out.stateValue = *out.statePtr;
            out.hasState = true;
        }
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        out = {};
        return false;
    }
}

}  // namespace

void SetKatanaProbeMarkerCallback(KatanaEyeOutputMarkerCallback callback) noexcept {
    probeMarkerCallback.store(callback, std::memory_order_release);
}

const void* AppendKatanaProbeMarker(void* writer, std::uint8_t ticket) noexcept {
    if (writer == nullptr || ticket == 0 || !probeMarkerCallback.load(std::memory_order_acquire) ||
        !markerCallback.load(std::memory_order_acquire)) {
        return nullptr;
    }
    const auto begin = Read<std::uintptr_t>(writer, kWriterRingBegin);
    const auto end = Read<std::uintptr_t>(writer, kWriterRingEnd);
    const auto cursor = Read<std::uintptr_t>(writer, kWriterCursor);
    // Leave ample headroom so diagnostic markers never crowd native commands or 0xD7 capture markers.
    if (begin == 0 || cursor < begin || end < cursor || end - cursor < 64u ||
        cursor % alignof(std::uint32_t) != 0) {
        return nullptr;
    }

    auto* command = reinterpret_cast<void*>(cursor);
    Write(command, 0, kProbeMarkerBits | (static_cast<std::uint32_t>(ticket) << 16));
    Write(writer, kWriterCursor, cursor + sizeof(std::uint32_t));
    return command;
}

std::optional<KatanaProbeResource> ReadKatanaProbeTexture(
    HMODULE game, const void* texture, ID3D12Device* device) noexcept {
    const auto* image = reinterpret_cast<const std::byte*>(game);
    if (image == nullptr || texture == nullptr || device == nullptr || !HasTextureLayout(image)) {
        return std::nullopt;
    }
    RawProbeTexture raw{};
    if (!TryReadRawProbeTexture(texture, raw) || raw.vtable != image + kTextureVtable ||
        raw.resource == nullptr || !SameDevice(raw.resource, device)) {
        return std::nullopt;
    }
    const auto* inlineState = reinterpret_cast<const D3D12_RESOURCE_STATES*>(
        static_cast<const std::byte*>(texture) + kTextureInlineState);
    const bool isAlias = raw.parent != nullptr || raw.statePtr != inlineState;
    return KatanaProbeResource{ComPtr<ID3D12Resource>(raw.resource), raw.stateValue, raw.hasState, isAlias};
}

std::optional<KatanaProbeResource> ReadKatanaProbeBoundColorTarget(
    HMODULE game, const void* decoder, ID3D12Device* device,
    const void* expectedSurface, const void** outActualSurface) noexcept {
    if (outActualSurface != nullptr) {
        *outActualSurface = nullptr;
    }
    const auto* image = reinterpret_cast<const std::byte*>(game);
    constexpr std::uint8_t targetIndex[]{0x48, 0x63, 0x41, 0x2c};
    constexpr std::uint8_t targetLookup[]{
        0x48, 0x69, 0xc8, 0x68, 0x02, 0x00, 0x00, 0x48, 0x03, 0x4f, 0x20, 0x74, 0x0e, 0x3b, 0x11,
        0x7d, 0x0a, 0x48, 0x63, 0xc2, 0x4c, 0x8b, 0x7c, 0xc1, 0x10,
    };
    if (image == nullptr || decoder == nullptr || device == nullptr ||
        !Matches(image, 0x222141d, targetIndex) || !Matches(image, 0x2221441, targetLookup)) {
        return std::nullopt;
    }
    const auto index = Read<std::int32_t>(decoder, kDecoderTargetIndex);
    const auto* targets = Read<const std::byte*>(decoder, kDecoderTargets);
    if (index < 0 || targets == nullptr) {
        return std::nullopt;
    }
    const auto* entry = targets + static_cast<std::size_t>(index) * kTargetSetStride;
    const auto attachments = Read<std::int32_t>(entry);
    if (attachments < 1 || attachments > D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT) {
        return std::nullopt;
    }
    const auto* surface = Read<const void*>(entry, kFirstColorSurface);
    if (outActualSurface != nullptr) {
        *outActualSurface = surface;
    }
    if (surface == nullptr || (expectedSurface != nullptr && surface != expectedSurface)) {
        return std::nullopt;
    }
    RawProbeSurface raw{};
    if (!TryReadRawProbeSurface(surface, raw) || raw.vtable != image + kSurfaceVtable ||
        raw.resource == nullptr || !SameDevice(raw.resource, device)) {
        return std::nullopt;
    }
    return KatanaProbeResource{ComPtr<ID3D12Resource>(raw.resource), raw.stateValue, raw.hasState, false};
}

bool RecordKatanaEyeColorCopy(ID3D12GraphicsCommandList* list, const KatanaEyeColorTexture& source,
                              ID3D12Resource* destination) noexcept {
    auto* resource = source.resource.Get();
    if (list == nullptr || resource == nullptr || destination == nullptr || resource == destination ||
        list->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT || !CanCopyFrom(source.recordedState)) {
        return false;
    }

    ComPtr<ID3D12Device> device;
    if (FAILED(list->GetDevice(IID_PPV_ARGS(device.GetAddressOf()))) || !device ||
        !SameDevice(resource, device.Get()) || !SameDevice(destination, device.Get())) {
        return false;
    }

    const auto from = resource->GetDesc();
    const auto to = destination->GetDesc();
    if (from.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || to.Dimension != from.Dimension ||
        to.Width != from.Width || to.Height != from.Height ||
        (to.Format != from.Format && to.Format != EyeColorStorage(from.Format)) ||
        from.DepthOrArraySize != 1 || to.DepthOrArraySize != 1 || from.MipLevels != 1 || to.MipLevels != 1 ||
        from.SampleDesc.Count != 1 || to.SampleDesc.Count != 1 || from.SampleDesc.Quality != to.SampleDesc.Quality) {
        return false;
    }

    const bool transition = (source.recordedState & D3D12_RESOURCE_STATE_COPY_SOURCE) == 0;
    if (transition) {
        const auto barrier = Transition(resource, source.recordedState, D3D12_RESOURCE_STATE_COPY_SOURCE);
        list->ResourceBarrier(1, &barrier);
    }
    list->CopyResource(destination, resource);
    if (transition) {
        const auto barrier = Transition(resource, D3D12_RESOURCE_STATE_COPY_SOURCE, source.recordedState);
        list->ResourceBarrier(1, &barrier);
    }
    return true;
}

bool RecordKatanaEyeDepthCopy(ID3D12GraphicsCommandList* list, const KatanaEyeDepthTexture& source,
                              ID3D12Resource* destination) noexcept {
    auto* resource = source.resource.Get();
    if (list == nullptr || resource == nullptr || destination == nullptr || resource == destination ||
        list->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT || !CanCopyFromDepth(source.recordedState)) {
        return false;
    }

    ComPtr<ID3D12Device> device;
    if (FAILED(list->GetDevice(IID_PPV_ARGS(device.GetAddressOf()))) || !device ||
        !SameDevice(resource, device.Get()) || !SameDevice(destination, device.Get())) {
        return false;
    }

    const auto from = resource->GetDesc();
    const auto to = destination->GetDesc();
    const auto fromFamily = KatanaDepthCaptureFormat(from.Format);
    const auto toFamily = KatanaDepthCaptureFormat(to.Format);
    if (fromFamily == DXGI_FORMAT_UNKNOWN || fromFamily != toFamily ||
        from.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || to.Dimension != from.Dimension ||
        to.Width != from.Width || to.Height != from.Height ||
        from.DepthOrArraySize != 1 || to.DepthOrArraySize != 1 || from.MipLevels != 1 || to.MipLevels != 1 ||
        from.SampleDesc.Count != 1 || to.SampleDesc.Count != 1 || from.SampleDesc.Quality != to.SampleDesc.Quality) {
        return false;
    }

    const bool transition = (source.recordedState & D3D12_RESOURCE_STATE_COPY_SOURCE) == 0;
    if (transition) {
        const auto barrier = Transition(resource, source.recordedState, D3D12_RESOURCE_STATE_COPY_SOURCE);
        list->ResourceBarrier(1, &barrier);
    }
    list->CopyResource(destination, resource);
    if (transition) {
        const auto barrier = Transition(resource, D3D12_RESOURCE_STATE_COPY_SOURCE, source.recordedState);
        list->ResourceBarrier(1, &barrier);
    }
    return true;
}

}  // namespace dwvr
