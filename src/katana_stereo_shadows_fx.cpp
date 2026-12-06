#include "katana_stereo_state.hpp"

#include "katana_eye_bindings.hpp"
#include "log.hpp"

#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>

namespace dwvr::stock_stereo_detail {
namespace {

void FixRightShadowCascadeCache(SafetyHookContext& ctx) noexcept {
    if (!ready.load(std::memory_order_acquire) || !ctx.rbp) {
        return;
    }
    // Engine array at +0x3c171a0 has 8 entries of 0x570 bytes (4 * 0x150
    // cascades each). At 0x1ef1408 Katana erroneously adds slot * 0x150 on
    // top of &table[slot], reading/writing 0x240 bytes OOB for slot 6.
    const auto slot = ReadAt<std::uint32_t>(ctx.rbp + 0xd0);
    if (slot == 0 || slot >= 8) {
        return;
    }
    constexpr std::size_t kShadowCascadeCacheTable = 0x3c171a0;
    constexpr std::size_t kShadowCascadeCacheStride = 0x570;
    constexpr std::size_t kShadowCascadeEntryStride = 0x150;
    const auto expectedEntry = reinterpret_cast<std::uintptr_t>(gameImage + kShadowCascadeCacheTable) +
                               static_cast<std::uintptr_t>(slot) * kShadowCascadeCacheStride;
    if (ctx.rbx == expectedEntry &&
        ctx.rdx == expectedEntry + static_cast<std::uintptr_t>(slot) * kShadowCascadeEntryStride) {
        ctx.rdx = ctx.rbx;
        if (FirstReport(Stage::RightShadowCacheFixed)) {
            Log("Katana fixed right-eye shadow cascade cache pointer overflow in World View.");
        }
    }
}

void EnableRightSubLightShadow(SafetyHookContext& ctx) noexcept {
    if (recording.pair && recording.slot == kKatanaStereoRightSlot &&
        static_cast<std::uint32_t>(ctx.r8) == kKatanaStereoRightSlot) {
        // Point- and spot-light shadow index getters disable slots 1..15.
        // Map the active stereo right eye back to slot 0's shared shadow atlas.
        ctx.r8 = 0;
        if (FirstReport(Stage::RightSubLightShadows)) {
            Log("Katana enabled point- and spot-light shadows for the native right eye.");
        }
    }
}

void InvalidateSharedStaticShadowCache(SafetyHookContext& ctx) noexcept {
    if (!recording.pair || !ctx.rcx) {
        return;
    }
    if (ReadAt<const void*>(ctx.rcx) != gameImage + kWorldShadowRendererVtable) {
        return;
    }
    // 0x3bb8f10 is a single global static shadow map array shared across Left
    // (slot 0) and Right (slot 6), while each eye owns its own WorldShadowRenderer.
    // Set the engine's built-in dirty flag (+0x1410) so each eye re-renders
    // static cascades for its own frustum instead of sampling the other eye's.
    constexpr std::size_t kStaticShadowDirtyOffset = 0x1410;
    constexpr std::uint8_t kDirty = 1;
    std::memcpy(reinterpret_cast<void*>(ctx.rcx + kStaticShadowDirtyOffset), &kDirty, sizeof(kDirty));
    if (FirstReport(Stage::WorldShadowStaticCacheReset)) {
        Log("Katana invalidated the shared static shadow map cache per eye.");
    }
}

void DisableVolumetricFogCrossEyeHistory(SafetyHookContext& ctx) noexcept {
    if (!recording.pair) {
        return;
    }
    // VolumetricFogScatter shares one 3D froxel history buffer and one previous
    // ViewProjection across both eyes. Apply the engine's own camera-cut
    // sentinel (-1.0f in xmm12) to prevent cross-eye temporal ghosting.
    ctx.xmm12.f32[0] = -1.0f;
    if (FirstReport(Stage::VolumetricFogStereoFresh)) {
        Log("Katana disabled cross-eye volumetric fog temporal history blending.");
    }
}

void MaskMeshletResolveLodSlot(SafetyHookContext& ctx) noexcept {
    if (!ready.load(std::memory_order_acquire) || !recording.context ||
        reinterpret_cast<const void*>(ctx.rdi) != recording.context) {
        return;
    }
    if ((ctx.r15 & kNestedView) != 0) {
        ctx.r15 &= ~std::uintptr_t{kNestedView};
        if (FirstReport(Stage::MeshletDualViewSlotFixed)) {
            Log("Katana masked the DualView nested-slot bit for meshlet LOD and HiZ passes.");
        }
    }
}

void MaskMeshletHiZSlot(SafetyHookContext& ctx) noexcept {
    if (!ready.load(std::memory_order_acquire) || !recording.context ||
        reinterpret_cast<const void*>(ctx.rdi) != recording.context) {
        return;
    }
    if ((ctx.rax & kNestedView) != 0) {
        ctx.rax &= ~std::uintptr_t{kNestedView};
        if (FirstReport(Stage::MeshletDualViewSlotFixed)) {
            Log("Katana masked the DualView nested-slot bit for meshlet LOD and HiZ passes.");
        }
    }
}

void MatchSceneLuminance(SafetyHookContext& ctx) noexcept {
    auto& work = recording;
    const auto slot = ReadAt<std::uint32_t>(ctx.rsp + 0x78);
    if (!IsStereoPass(ctx.r12, ctx.r13, slot)) {
        return;
    }
    // ViewSetting writes this scene luminance to a singleton. Preserve the
    // primary eye's value before the native compare and dirty-flag update.
    auto& luminance = ctx.xmm7.f32[0];
    if (slot == 0 && std::isfinite(luminance)) {
        work.primaryLuminance = luminance;
    } else if (slot == kKatanaStereoRightSlot && work.primaryLuminance) {
        luminance = *work.primaryLuminance;
    }
}

void MatchExposureScale(SafetyHookContext& ctx) noexcept {
    auto& work = recording;
    const auto slot = ReadAt<std::uint32_t>(ctx.rsp + 0x78);
    if (!IsStereoPass(ctx.r12, ctx.r13, slot)) {
        return;
    }
    auto& scale = ctx.xmm7.f32[0];
    if (slot == 0 && std::isfinite(scale)) {
        work.primaryExposureScale = scale;
    } else if (slot == kKatanaStereoRightSlot && work.primaryExposureScale) {
        const auto original = scale;
        // Both eyes upload the primary camera's exposure scale into their
        // own native exposure textures using separate node caches.
        scale = *work.primaryExposureScale;
        if (FirstReport(Stage::StereoExposure)) {
            char message[128]{};
            std::snprintf(message, sizeof(message), "Katana matched the right exposure scale (native=%g primary=%g).",
                          static_cast<double>(original), static_cast<double>(scale));
            Log(message);
        }
    }
}

const void* GetExposureSurface(const void* texture) noexcept {
    constexpr auto floatFormat = 4u;  // Katana R32G32B32A32_FLOAT view.
    if (!texture || Read<const void*>(texture) != gameImage + kExposureTextureVtable ||
        Read<std::uint16_t>(texture, 0x48) != 2 || Read<std::uint16_t>(texture, 0x4a) != 1 ||
        (Read<std::uint16_t>(texture, 0x4e) & 0x7f) != floatFormat) {
        return nullptr;
    }
    // The native texture's +0x68 is the first surface, as in ViewSetting's
    // exposure draw and the original surface accessor at 0x9D8C30.
    const auto* surface = Read<const void*>(texture, kExposureTextureSurface);
    return surface && Read<const void*>(surface) == gameImage + kSurfaceVtable &&
           Read<std::uint32_t>(surface, 0x48) == 2 && Read<std::uint32_t>(surface, 0x4c) == 1 &&
           Read<const void*>(surface, 0x10) && Read<const void*>(surface, 0x18) ? surface : nullptr;
}

bool CopyExposureSurface(void* writer, const void* source, const void* destination) noexcept {
    if (!source || !destination ||
        Read<std::uint32_t>(source, 0x40) != Read<std::uint32_t>(destination, 0x40) ||
        Read<std::uint32_t>(source, 0x44) != Read<std::uint32_t>(destination, 0x44) ||
        Read<std::uint32_t>(source, 0x5c) != Read<std::uint32_t>(destination, 0x5c) ||
        Read<const void*>(source, 0x10) == Read<const void*>(destination, 0x10) || !GetColorBinding(writer)) {
        return false;
    }

    // One color attachment with viewport and scissor, a full copy, and a pop.
    constexpr std::uintptr_t commandBytes = 64 + 44 + 8;
    const auto begin = Read<std::uintptr_t>(writer, 0x4070);
    const auto cursor = Read<std::uintptr_t>(writer, 0x4080);
    const auto end = Read<std::uintptr_t>(writer, 0x4078);
    if (!begin || cursor < begin || cursor > end || end - cursor < commandBytes) {
        return false;
    }

    using Push = bool (*)(void*, const void* const*, int, bool, std::uint32_t, std::uint32_t);
    using Copy = void (*)(void*, int, const void*, const void*, const void*);
    using Pop = void (*)(void*, int);
    if (!reinterpret_cast<Push>(gameImage + kPushColorBinding)(writer, &source, 1, false, 0, 0)) {
        return false;
    }
    // Null rectangles request a full copy with native resource tracking.
    reinterpret_cast<Copy>(gameImage + kCopyColorBinding)(writer, 0, nullptr, destination, nullptr);
    reinterpret_cast<Pop>(gameImage + kPopColorBinding)(writer, 1);
    return true;
}

void MatchPublishedExposure(SafetyHookContext& ctx) noexcept {
    auto& work = recording;
    const auto slot = ReadAt<std::uint32_t>(ctx.rsp + 0x78);
    if (!ctx.rsi || !IsStereoPass(ctx.r12, ctx.r13, slot) ||
        ReadAt<const void*>(ctx.rbp - 0x80) != work.writer) {
        return;
    }
    const auto* texture = reinterpret_cast<const void*>(ctx.rax);
    if (slot == 0) {
        work.primaryExposureTexture = GetExposureSurface(texture) ? texture : nullptr;
        return;
    }
    // The singleton still retains the left texture until this native setter.
    // Write the same two texels into the right node's own texture before it
    // is published. Apply may later use that private texture as a draw target.
    const auto published = ReadAt<const void*>(ctx.rsi + kPublishedExposureTexture);
    const auto eyeTextureOffset = kViewSettingEyeTextures + (slot - 1) * sizeof(void*);
    const bool rightOwnsTexture = texture && ctx.r14 &&
        ReadAt<const void*>(ctx.r14 + eyeTextureOffset) == texture;
    const auto* left = published && published == work.primaryExposureTexture ? GetExposureSurface(published) : nullptr;
    const auto* right = rightOwnsTexture ? GetExposureSurface(texture) : nullptr;
    const bool copied = CopyExposureSurface(work.writer, left, right);
    const auto success = work.worldPackage ? Stage::WorldExposureCopied : Stage::EyeExposureCopied;
    const auto unavailable = work.worldPackage ? Stage::WorldExposureUnavailable : Stage::EyeExposureUnavailable;
    if (FirstReport(copied ? success : unavailable)) {
        char message[192]{};
        std::snprintf(message, sizeof(message),
                      "Katana %s 2x1 exposure copy into the right eye: recorded=%u leftSurface=%u rightSurface=%u.",
                      work.worldPackage ? "world map" : "battle", static_cast<unsigned>(copied),
                      static_cast<unsigned>(left != nullptr), static_cast<unsigned>(right != nullptr));
        Log(message);
    }
}

void ProtectPrimaryReflectionHistory(SafetyHookContext& ctx) noexcept {
    if (ctx.rbx == kKatanaStereoRightSlot && IsStereoPass(ctx.rdi, ctx.r15, kKatanaStereoRightSlot)) {
        recording.rightReflectionBindings = HasKatanaRightReflectionBindings(
            recording.rightGraphOwner, reinterpret_cast<const void*>(ctx.r12), true);
        if (recording.rightReflectionBindings) {
            return;
        }
        // The stock in-place output swaps resources with its previous frame.
        // Run both native histories only once the right targets are private.
        ctx.rbx = 32;
        if (FirstReport(Stage::RightReflectionHistory)) {
            Log("Katana reserved temporal local reflection targets for the native primary eye.");
        }
    }
}

void SkipRightTemporalReflectionMerge(SafetyHookContext& ctx) noexcept {
    if (ctx.r15 == kKatanaStereoRightSlot && ctx.rdi && IsStereoPass(ctx.r14, ctx.rbx, kKatanaStereoRightSlot) &&
        (ReadAt<std::uint32_t>(ctx.rdi + 0xc4) & 0x300) == 0) {
        if (!recording.rightReflectionBindings || !HasKatanaRightReflectionBindings(
                recording.rightGraphOwner, reinterpret_cast<const void*>(ctx.rdi), false)) {
            ctx.r15 = 32;
        }
    }
}

void MatchApplyExposure(SafetyHookContext& ctx) noexcept {
    auto& work = recording;
    const auto slot = ReadAt<std::uint32_t>(ctx.rbp - 0x78);
    const auto eyeBit = slot == 0 ? 1u : 2u;
    if (!IsStereoPass(ctx.r13, ctx.rsi, slot) || (work.applyEyes & eyeBit) == 0) {
        return;
    }
    auto& multiplier = ctx.xmm2.f32[0];
    if (slot == 0 && std::isfinite(multiplier) && multiplier > 0.0f) {
        work.primaryApplyExposure = multiplier;
    } else if (slot == kKatanaStereoRightSlot && work.primaryApplyExposure) {
        multiplier = *work.primaryApplyExposure;
    }
}

void MatchToneMapScale(SafetyHookContext& ctx) noexcept {
    auto& work = recording;
    const auto renderContext = ReadAt<std::uintptr_t>(ctx.rsp + 0x50);
    const auto eye = work.slot == 0 ? 0u : 1u;
    if (!IsStereoPass(renderContext, reinterpret_cast<std::uintptr_t>(work.scene.package), work.slot) ||
        reinterpret_cast<const void*>(ctx.rbx) != work.writer || (work.applyEyes & (1u << eye)) == 0) {
        return;
    }
    auto& scale = ctx.xmm0.f32[0];
    if (eye == 0 && std::isfinite(scale) && scale > 0.0f) {
        work.primaryToneMapScale = scale;
    } else if (eye == 1 && work.primaryToneMapScale) {
        scale = *work.primaryToneMapScale;
        if (FirstReport(Stage::StereoToneMap)) {
            Log("Katana matched the right eye's native tone-map scale to the primary eye.");
        }
    }
}

constexpr std::uint8_t kPublishExposure[]{0x48, 0x85, 0xf6, 0x74, 0x0b, 0x48, 0x8b, 0xd0,
                                          0x48, 0x8b, 0xce, 0xe8, 0xb8, 0x49, 0x01, 0x00};
constexpr std::uint8_t kToneMapScale[]{0xf3, 0x0f, 0x10, 0x35, 0xd7, 0x3c, 0x5e, 0x01};
constexpr std::uint8_t kSceneLuminance[]{0xf3, 0x0f, 0x10, 0x46, 0x18, 0x0f, 0x28, 0xcf};
constexpr std::uint8_t kExposureScale[]{0x48, 0x8d, 0x0d, 0x5c, 0xb0, 0xf4, 0x01, 0xbe, 0x05, 0x00, 0x00, 0x00};
constexpr std::uint8_t kTemporalReflection[]{0x83, 0xfb, 0x20, 0x0f, 0x83, 0x69, 0x27, 0x00, 0x00};
constexpr std::uint8_t kTemporalReflectionMerge[]{0x41, 0x83, 0xff, 0x20, 0x0f, 0x83, 0x1f, 0x1b, 0x00, 0x00};
constexpr std::uint8_t kApplyExposure[]{0xe8, 0x2c, 0xc9, 0xf7, 0xff, 0xf3, 0x44, 0x0f, 0x10, 0x1d};
constexpr std::uint8_t kShadowCascadeCacheOob[]{
    0xe8, 0x88, 0x7f, 0xdc, 0xfe, 0x8b, 0x93, 0x60, 0x05, 0x00, 0x00, 0x4c, 0x8d, 0x83,
};
constexpr std::uint8_t kPointShadowSlot[]{
    0x48, 0x83, 0xec, 0x28, 0x41, 0x8d, 0x40, 0xff, 0x83, 0xf8, 0x0e, 0x76, 0x14,
};
constexpr std::uint8_t kSpotShadowSlot[]{
    0x41, 0x8d, 0x40, 0xff, 0x33, 0xd2, 0x4c, 0x8b, 0xc9, 0x83, 0xf8, 0x0e, 0x76, 0x14,
};
constexpr std::uint8_t kWorldShadowUpdateBytes[]{
    0x48, 0x89, 0x5c, 0x24, 0x10, 0x48, 0x89, 0x6c, 0x24, 0x18, 0x56, 0x57, 0x41, 0x56, 0x48, 0x83,
};
constexpr std::uint8_t kVolumetricFogHistory1Bytes[]{
    0x48, 0x83, 0x7b, 0x28, 0x00, 0x75, 0x07, 0x32, 0xc0, 0xe9, 0xa5, 0x02, 0x00, 0x00, 0x0f, 0x28,
};
constexpr std::uint8_t kVolumetricFogHistory2Bytes[]{
    0x48, 0x83, 0x7b, 0x28, 0x00, 0x75, 0x07, 0x32, 0xc0, 0xe9, 0xa8, 0x02, 0x00, 0x00, 0x0f, 0x28,
};
constexpr std::uint8_t kMeshletResolveLodSlotBytes[]{
    0x41, 0x83, 0xff, 0x20, 0x0f, 0x83, 0x0f, 0x03, 0x00, 0x00, 0x4b, 0x8b, 0xb4, 0xf9, 0x58, 0x01,
};
constexpr std::uint8_t kMeshletHiZSlotBytes[]{
    0x89, 0x44, 0x24, 0x60, 0x83, 0xf8, 0x20, 0x0f, 0x83, 0x96, 0x03, 0x00, 0x00, 0x4d, 0x8b, 0xb4,
};

constexpr std::array kShadowFxSites{
    Site{0x1ef1433, kShadowCascadeCacheOob, &FixRightShadowCascadeCache},
    Site{0xcb7450, kWorldShadowUpdateBytes, &InvalidateSharedStaticShadowCache},
    Site{0x1a6ac70, kPointShadowSlot, &EnableRightSubLightShadow},
    Site{0x1a6acd0, kSpotShadowSlot, &EnableRightSubLightShadow},
    Site{0x2661c2f, kVolumetricFogHistory1Bytes, &DisableVolumetricFogCrossEyeHistory},
    Site{0x2662214, kVolumetricFogHistory2Bytes, &DisableVolumetricFogCrossEyeHistory},
    Site{0x1cac166, kMeshletResolveLodSlotBytes, &MaskMeshletResolveLodSlot},
    Site{0x1cac6c1, kMeshletHiZSlotBytes, &MaskMeshletHiZSlot},
    Site{0x1ca3187, kSceneLuminance, &MatchSceneLuminance},
    Site{0x1ca33ec, kExposureScale, &MatchExposureScale},
    Site{kExposurePublishRva, kPublishExposure, &MatchPublishedExposure},
    Site{0x1fb7314, kTemporalReflection, &ProtectPrimaryReflectionHistory},
    Site{0x1fbbf3a, kTemporalReflectionMerge, &SkipRightTemporalReflectionMerge},
    Site{0x1fcf75f, kApplyExposure, &MatchApplyExposure},
    Site{0x1fcdf29, kToneMapScale, &MatchToneMapScale},
};

}  // namespace

std::span<const Site> GetKatanaStereoShadowFxSites() noexcept {
    return kShadowFxSites;
}

}  // namespace dwvr::stock_stereo_detail
