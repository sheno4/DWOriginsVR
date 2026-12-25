#include "katana_native_views_internal.hpp"

#include "katana_eye_adaptation_parity.hpp"
#include "log.hpp"

#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>

namespace dwvr::native_views_detail {
namespace {

// Exact mirror for pre-frustum-cull entry points: slot 6 strictly tracks slot 0
// (clearing bit 6 when slot 0 is hidden, preventing hidden battlefield models
// with default masks like 0xFFFFFFFE from leaking into the right eye).
std::uint32_t ExactMirrorMask(std::uint32_t mask, bool includeEffects, bool& clearedHidden,
                              bool& addedEffects) noexcept {
    std::uint32_t out = mask;
    if ((out & 1u) != 0) {
        out |= kRightEyeBit;
    } else if ((out & kRightEyeBit) != 0) {
        out &= ~kRightEyeBit;
        clearedHidden = true;
    }
    if (includeEffects) {
        if ((out & kLeftEffectsBit) != 0) {
            if ((out & kRightEffectsBit) == 0) {
                addedEffects = true;
            }
            out |= kRightEffectsBit;
        } else {
            out &= ~kRightEffectsBit;
        }
    }
    return out;
}

// Additive mirror for post-cull / submission entry points: mirrors left-only
// submissions (bit 0 -> bit 6, bit 1 -> bit 7) while preserving independent
// right-only peripheral frustum visibility (bit 0 == 0, bit 6 == 1).
std::uint32_t ExtendMask(std::uint32_t mask, bool includeEffects, bool& addedEffects) noexcept {
    std::uint32_t out = mask;
    if ((out & kEyeMask) == 1u) {
        out |= kRightEyeBit;
    }
    if (includeEffects && (out & kEffectsMask) == kLeftEffectsBit) {
        out |= kRightEffectsBit;
        addedEffects = true;
    }
    return out;
}

bool NeedsExactMirror(std::uint32_t mask, bool includeEffects) noexcept {
    const bool eyeMismatch = ((mask & 1u) != 0) != ((mask & kRightEyeBit) != 0);
    const bool effectsMismatch = includeEffects && (((mask & kLeftEffectsBit) != 0) != ((mask & kRightEffectsBit) != 0));
    return eyeMismatch || effectsMismatch;
}

bool NeedsExtendMirror(std::uint32_t mask, bool includeEffects) noexcept {
    return (mask & kEyeMask) == 1u || (includeEffects && (mask & kEffectsMask) == kLeftEffectsBit);
}

void MaybeLogMirrorExtras(bool clearedHidden, bool addedEffects) noexcept {
    if (clearedHidden && FirstRegistrationReport(RegistrationStage::RightHiddenMaskCleared)) {
        Log("Katana cleared hidden-from-primary right-eye object masks before culling.");
    }
    if (addedEffects && FirstRegistrationReport(RegistrationStage::RightEffectsRegistration)) {
        Log("Katana mirrored auxiliary slot-1 effects registration into slot 7 for the right eye.");
    }
}

template <std::size_t Count>
bool MirrorMaskSlotsExact(std::uintptr_t scene, const std::array<std::uintptr_t, Count>& addresses) noexcept {
    std::array<std::uint32_t, Count> masks{};
    bool anyCandidate = false;
    for (std::size_t i = 0; i < Count; ++i) {
        masks[i] = Read<std::uint32_t>(addresses[i]);
        anyCandidate |= NeedsExactMirror(masks[i], true);
    }
    if (!anyCandidate || !HasPreparedStereoViews(scene)) {
        return false;
    }
    const bool includeEffects = HasPreparedRightEffects(scene);
    bool changed = false;
    bool clearedHidden = false;
    bool addedEffects = false;
    for (std::size_t i = 0; i < Count; ++i) {
        const auto updated = ExactMirrorMask(masks[i], includeEffects, clearedHidden, addedEffects);
        if (updated != masks[i]) {
            std::memcpy(reinterpret_cast<void*>(addresses[i]), &updated, sizeof(updated));
            changed = true;
        }
    }
    MaybeLogMirrorExtras(clearedHidden, addedEffects);
    return changed;
}

void RegisterRightPlaceables(SafetyHookContext& ctx) noexcept {
    const std::array<std::uintptr_t, 3> addresses{ctx.rsp + 0x28, ctx.rsp + 0x30, ctx.rsp + 0x38};
    if (MirrorMaskSlotsExact(ctx.r9, addresses) &&
        FirstRegistrationReport(RegistrationStage::PlaceableRegistration)) {
        Log("Katana mirrored all scene provider registration masks to the native right view.");
    }
}

void RegisterRightWorld(SafetyHookContext& ctx) noexcept {
    // WorldTraversal (0x19c6f50) receives six incoming view masks:
    //   [rbp+3b88/3b90/3b98] = raw incoming opaque/alpha/shadow masks forwarded to children & 0x1a044b0
    //   [rbp+3ba0/3ba8/3bb0] = node-filtered opaque/alpha/shadow masks (incoming & node->viewMask)
    // Syncing all six with exact mirror fixes both missing child roads/props AND
    // hidden battlefield models whose node->viewMask cleared bit 0 while leaving bit 6 set.
    const std::array<std::uintptr_t, 6> addresses{
        ctx.rbp + 0x3b88, ctx.rbp + 0x3b90, ctx.rbp + 0x3b98,
        ctx.rbp + 0x3ba0, ctx.rbp + 0x3ba8, ctx.rbp + 0x3bb0,
    };
    if (MirrorMaskSlotsExact(Read<std::uintptr_t>(ctx.rbp + 0x70), addresses) &&
        FirstRegistrationReport(RegistrationStage::WorldRegistration)) {
        Log("Katana mirrored all six world geometry traversal masks to the native right view.");
    }
}

void MirrorRightWorldOpacity(SafetyHookContext& ctx) noexcept {
    if (!ctx.rbx || !ctx.rbp) {
        return;
    }
    // WorldTraversal reads a 16-float per-view-slot opacity/fade array at
    // [rbx + 0xa8 + slot * 4]. Camera-proximity and gameplay hiding fade slot 0
    // to 0.0f while leaving slot 6 at 1.0f, causing extra right-eye models.
    constexpr std::size_t kSlotOpacityArrayOffset = 0xa8;
    const auto leftAddr = ctx.rbx + kSlotOpacityArrayOffset;
    const auto rightAddr = ctx.rbx + kSlotOpacityArrayOffset + kKatanaStereoRightSlot * sizeof(float);
    const auto leftOpacity = Read<float>(leftAddr);
    const auto rightOpacity = Read<float>(rightAddr);
    if (leftOpacity == rightOpacity || !HasPreparedStereoViews(Read<std::uintptr_t>(ctx.rbp + 0x70))) {
        return;
    }
    std::memcpy(reinterpret_cast<void*>(rightAddr), &leftOpacity, sizeof(leftOpacity));
    if (FirstRegistrationReport(RegistrationStage::WorldOpacityParity)) {
        Log("Katana mirrored per-view-slot object opacity from slot 0 to slot 6 in WorldTraversal.");
    }
}

void RegisterRightStaticTerrain(SafetyHookContext& ctx) noexcept {
    const auto mask = static_cast<std::uint32_t>(ctx.r12);
    const auto image = reinterpret_cast<std::uintptr_t>(GetNativeViewImage());
    if (!NeedsExactMirror(mask, true) || !ctx.rbx ||
        Read<std::uintptr_t>(ctx.rbx) != image + kStaticTerrainVtable ||
        !HasPreparedStereoViews(ctx.r13)) {
        return;
    }
    const bool includeEffects = HasPreparedRightEffects(ctx.r13);
    bool clearedHidden = false;
    bool addedEffects = false;
    const auto updated = ExactMirrorMask(mask, includeEffects, clearedHidden, addedEffects);
    if (updated != mask) {
        ctx.r12 = updated;
        MaybeLogMirrorExtras(clearedHidden, addedEffects);
        if (FirstRegistrationReport(RegistrationStage::StaticTerrainRegistration)) {
            Log("Katana included the native right view in Static terrain registration.");
        }
    }
}

void ExtendRegisterMask(std::uintptr_t scene, std::uintptr_t& maskReg, RegistrationStage stage,
                        const char* logMessage) noexcept {
    const auto mask = static_cast<std::uint32_t>(maskReg);
    if (!NeedsExtendMirror(mask, true) || !HasPreparedStereoViews(scene)) {
        return;
    }
    const bool includeEffects = HasPreparedRightEffects(scene);
    bool addedEffects = false;
    const auto updated = ExtendMask(mask, includeEffects, addedEffects);
    if (updated != mask) {
        maskReg = (maskReg & ~std::uintptr_t{0xffffffffu}) | updated;
        MaybeLogMirrorExtras(false, addedEffects);
        if (FirstRegistrationReport(stage)) {
            Log(logMessage);
        }
    }
}

void ExtendStackMask(std::uintptr_t scene, std::uintptr_t maskAddr, RegistrationStage stage,
                     const char* logMessage) noexcept {
    const auto mask = Read<std::uint32_t>(maskAddr);
    if (!NeedsExtendMirror(mask, true) || !HasPreparedStereoViews(scene)) {
        return;
    }
    const bool includeEffects = HasPreparedRightEffects(scene);
    bool addedEffects = false;
    const auto updated = ExtendMask(mask, includeEffects, addedEffects);
    if (updated != mask) {
        std::memcpy(reinterpret_cast<void*>(maskAddr), &updated, sizeof(updated));
        MaybeLogMirrorExtras(false, addedEffects);
        if (FirstRegistrationReport(stage)) {
            Log(logMessage);
        }
    }
}

void RegisterRightLightsRcx(SafetyHookContext& ctx) noexcept {
    ExtendRegisterMask(ctx.rcx, ctx.rdi, RegistrationStage::SceneLightRegistration,
                       "Katana included the native right view in effective scene light registration.");
}

void RegisterRightLightsRbx(SafetyHookContext& ctx) noexcept {
    ExtendRegisterMask(ctx.rbx, ctx.rdi, RegistrationStage::SceneLightRegistration,
                       "Katana included the native right view in effective scene light registration.");
}

void RegisterRightLightsRax(SafetyHookContext& ctx) noexcept {
    ExtendRegisterMask(ctx.rax, ctx.rdi, RegistrationStage::SceneLightRegistration,
                       "Katana included the native right view in effective scene light registration.");
}

void ExtendSubmitR8(SafetyHookContext& ctx) noexcept {
    ExtendRegisterMask(ctx.rcx, ctx.r8, RegistrationStage::SceneSubmitRegistration,
                       "Katana mirrored direct Scene::Submit* registrations to the native right view.");
}

void ExtendSubmitR9(SafetyHookContext& ctx) noexcept {
    ExtendRegisterMask(ctx.rcx, ctx.r9, RegistrationStage::SceneSubmitRegistration,
                       "Katana mirrored direct Scene::Submit* registrations to the native right view.");
}

void ExtendSubmitRsp28(SafetyHookContext& ctx) noexcept {
    ExtendStackMask(ctx.rcx, ctx.rsp + 0x28, RegistrationStage::SceneSubmitRegistration,
                    "Katana mirrored direct Scene::Submit* registrations to the native right view.");
}

void ExtendSubmitRsp30(SafetyHookContext& ctx) noexcept {
    ExtendStackMask(ctx.rcx, ctx.rsp + 0x30, RegistrationStage::SceneSubmitRegistration,
                    "Katana mirrored direct Scene::Submit* registrations to the native right view.");
}

void ExtendFrustumCheckR15(SafetyHookContext& ctx) noexcept {
    ExtendRegisterMask(ctx.rax, ctx.r15, RegistrationStage::FrustumCheckRegistration,
                       "Katana mirrored early shadow/effect frustum-cull checks to the native right view.");
}

void ExtendFrustumCheckEax(SafetyHookContext& ctx) noexcept {
    const auto mask = static_cast<std::uint32_t>(ctx.rax);
    if (!NeedsExtendMirror(mask, true) || !HasPreparedStereoViews(ctx.rdi)) {
        return;
    }
    const bool includeEffects = HasPreparedRightEffects(ctx.rdi);
    bool addedEffects = false;
    const auto updated = ExtendMask(mask, includeEffects, addedEffects);
    if (updated != mask) {
        ctx.rax = (ctx.rax & ~std::uintptr_t{0xffffffffu}) | updated;
        std::memcpy(reinterpret_cast<void*>(ctx.rsp + 0x20), &updated, sizeof(updated));
        MaybeLogMirrorExtras(false, addedEffects);
        if (FirstRegistrationReport(RegistrationStage::FrustumCheckRegistration)) {
            Log("Katana mirrored early shadow/effect frustum-cull checks to the native right view.");
        }
    }
}

void RegisterRightWorldPostHidden(SafetyHookContext& ctx) noexcept {
    // 0x1419D22D0 applies hidden-flag and distance-cull masking to all seven
    // traversal masks [rbp+3b88..3bb8], clearing slot 0 while leaving slot 6 set.
    const std::array<std::uintptr_t, 7> addresses{
        ctx.rbp + 0x3b88, ctx.rbp + 0x3b90, ctx.rbp + 0x3b98, ctx.rbp + 0x3ba0,
        ctx.rbp + 0x3ba8, ctx.rbp + 0x3bb0, ctx.rbp + 0x3bb8,
    };
    if (MirrorMaskSlotsExact(Read<std::uintptr_t>(ctx.rbp + 0x70), addresses) &&
        FirstRegistrationReport(RegistrationStage::WorldPostHiddenRegistration)) {
        Log("Katana re-mirrored world traversal masks after hidden/distance culling.");
    }
}

void ExtendShadowMaskLoop(SafetyHookContext& ctx) noexcept {
    ExtendRegisterMask(ctx.rax, ctx.rsi, RegistrationStage::ShadowMaskRegistration,
                       "Katana mirrored shadow-renderer view mask checks to the native right view.");
}

void MirrorOldEffectMergeMask(SafetyHookContext& ctx) noexcept {
    const auto scene = selectedScene.load(std::memory_order_acquire);
    const auto mask = static_cast<std::uint32_t>(ctx.rdi);
    if (!NeedsExactMirror(mask, true) || !HasPreparedStereoViews(scene)) {
        return;
    }
    const bool includeEffects = HasPreparedRightEffects(scene);
    bool clearedHidden = false;
    bool addedEffects = false;
    // Mirror slot 0 -> slot 6 strictly (hiding hidden battlefield models from right
    // eye), but UNION View 1 effects (slot 1 | slot 7) so left-eye nasal culling on
    // HUD-aligned morale VFX (0x280/0x281) can never wipe right-eye visibility.
    std::uint32_t updated = ExactMirrorMask(mask, false, clearedHidden, addedEffects);
    if (includeEffects && (updated & kEffectsMask) != 0 && (updated & kEffectsMask) != kEffectsMask) {
        if ((updated & kRightEffectsBit) == 0) {
            addedEffects = true;
        }
        updated |= kEffectsMask;
    }
    if (updated != mask) {
        ctx.rdi = (ctx.rdi & ~std::uintptr_t{0xffffffffu}) | updated;
        MaybeLogMirrorExtras(clearedHidden, addedEffects);
        if (FirstRegistrationReport(RegistrationStage::OldEffectMergeMask)) {
            Log("Katana mirrored OldEffect merge view masks to the native right view.");
        }
    }
}

void SyncRightViewLightBuildPost(SafetyHookContext& ctx) noexcept {
    if (static_cast<std::uint32_t>(ctx.rsi) != kKatanaStereoRightSlot || !ctx.r13 ||
        !HasPreparedStereoViews(ctx.r14)) {
        return;
    }
    const auto leftView = Read<std::uintptr_t>(ctx.r13 + kViewSlots);
    const auto rightView = Read<std::uintptr_t>(ctx.r13 + kViewSlots + sizeof(void*) * kKatanaStereoRightSlot);
    if (!leftView || !rightView || leftView == rightView) {
        return;
    }
    bool synced = false;
    // Sync non-owning frame-arena directional/sky light entries read by 35+ passes.
    for (const std::size_t lightOffset : {std::size_t{0x3c68}, std::size_t{0x3c70}}) {
        const auto leftLight = Read<std::uintptr_t>(leftView + lightOffset);
        const auto rightLight = Read<std::uintptr_t>(rightView + lightOffset);
        if (leftLight != 0 && rightLight == 0) {
            std::memcpy(reinterpret_cast<void*>(rightView + lightOffset), &leftLight, sizeof(leftLight));
            synced = true;
        }
    }
    // Sync directional-shadow enable flag bit 31 on [view+0x3d0].
    constexpr std::size_t kLightFlagsOffset = 0x3d0;
    constexpr std::uint32_t kLightEnableBit = 0x80000000u;
    const auto leftFlags = Read<std::uint32_t>(leftView + kLightFlagsOffset);
    const auto rightFlags = Read<std::uint32_t>(rightView + kLightFlagsOffset);
    const auto desiredFlags = (rightFlags & ~kLightEnableBit) | (leftFlags & kLightEnableBit);
    if (desiredFlags != rightFlags) {
        std::memcpy(reinterpret_cast<void*>(rightView + kLightFlagsOffset), &desiredFlags, sizeof(desiredFlags));
        synced = true;
    }
    // Sync light cache count/index pair (+0x3a6c/+0x3a70) when right built zero.
    const auto leftCount = Read<std::uint32_t>(leftView + 0x3a70);
    const auto rightCount = Read<std::uint32_t>(rightView + 0x3a70);
    if (leftCount != 0 && rightCount == 0) {
        const auto leftIndex = Read<std::uint32_t>(leftView + 0x3a6c);
        std::memcpy(reinterpret_cast<void*>(rightView + 0x3a6c), &leftIndex, sizeof(leftIndex));
        std::memcpy(reinterpret_cast<void*>(rightView + 0x3a70), &leftCount, sizeof(leftCount));
        synced = true;
    }
    if (synced && FirstRegistrationReport(RegistrationStage::ViewLightBuildSynced)) {
        Log("Katana synchronized ViewLightBuild directional/sky light entries to slot 6.");
    }
}

thread_local KatanaPreExposureSyncState preExposureSync{};

// ScenePackage::UpdateViewsPreExposure (0x1EC2690) at 0x1EC27F4: both the EA2
// readback path and the fallback path have computed xmm2 = 1 / max(exposure, 1e-7)
// for package view slot esi; rbx = ScenePackage, r12 = &renderCtx[0x648 + slot*4],
// [rbp-11h] = renderCtx. Right's 3-frame readback ring can hold 0.0f after a
// scene-load reset (1e7 inverse exposure -> pure white right eye) or its 1e6
// boot value (black right eye). Feed slot 6 the primary eye's inverse exposure.
void SyncRightPreExposure(SafetyHookContext& ctx) noexcept {
    const auto slot = static_cast<std::uint32_t>(ctx.rsi);
    if (slot != 0u && slot != kKatanaStereoRightSlot) {
        return;
    }
    const auto package = ctx.rbx;
    if (!HasPreparedStereoPackage(package)) {
        if (slot == 0u) {
            preExposureSync.Reset();
        }
        return;
    }
    auto& invExposure = ctx.xmm2.f32[0];
    if (slot == 0u) {
        preExposureSync.RecordPrimary(reinterpret_cast<const void*>(package), invExposure);
        return;
    }
    const auto synced = preExposureSync.ConsumeRight(reinterpret_cast<const void*>(package));
    if (!synced) {
        return;
    }
    const float original = invExposure;
    invExposure = *synced;
    constexpr std::size_t kEa2ReadbackExposure = 0x648;
    constexpr std::size_t kEa2ReadbackAvgLum = 0x80;
    const auto renderCtx = Read<std::uintptr_t>(ctx.rbp - 0x11);
    if (renderCtx && ctx.r12 == renderCtx + kEa2ReadbackExposure + kKatanaStereoRightSlot * sizeof(float)) {
        const auto leftExposure = Read<float>(renderCtx + kEa2ReadbackExposure);
        const auto leftAvgLum = Read<float>(renderCtx + kEa2ReadbackExposure + kEa2ReadbackAvgLum);
        std::memcpy(reinterpret_cast<void*>(ctx.r12), &leftExposure, sizeof(leftExposure));
        std::memcpy(reinterpret_cast<void*>(ctx.r12 + kEa2ReadbackAvgLum), &leftAvgLum, sizeof(leftAvgLum));
    }
    const bool diverged = !std::isfinite(original) || std::fabs(original - *synced) > 0.25f * *synced;
    static std::atomic<unsigned> divergedCount{};
    const auto count = diverged ? divergedCount.fetch_add(1u, std::memory_order_relaxed) + 1u : 0u;
    if (FirstRegistrationReport(RegistrationStage::RightPreExposureSynced) || (diverged && count <= 16u)) {
        char message[192]{};
        std::snprintf(message, sizeof(message),
                      "Katana synced right-eye pre-exposure to primary (nativeInv=%g primaryInv=%g diverged=%u).",
                      static_cast<double>(original), static_cast<double>(*synced), count);
        Log(message);
    }
}


// Provider dispatchers (call qword ptr [reg+30h]) — all 9 sites in DWORIGINS.exe.
constexpr std::uint8_t kWorkerReg1Bytes[]{0xff, 0x50, 0x30, 0x48, 0x8b, 0x05, 0xf1, 0x3d, 0x0e, 0x02};
constexpr std::uint8_t kWorkerReg2Bytes[]{0xff, 0x50, 0x30, 0x48, 0x8b, 0x05, 0xde, 0x3c, 0x0e, 0x02};
constexpr std::uint8_t kListReg1Bytes[]{0xff, 0x50, 0x30, 0x48, 0x8b, 0x05, 0xa1, 0x15, 0x0e, 0x02};
constexpr std::uint8_t kListReg2Bytes[]{0xff, 0x50, 0x30, 0x48, 0x8b, 0x05, 0x6d, 0x14, 0x0e, 0x02};
constexpr std::uint8_t kDynRegBytes[]{0xff, 0x50, 0x30, 0x48, 0x8b, 0x05, 0x07, 0xa5, 0x1b, 0x02};
constexpr std::uint8_t kSpatialRegBytes[]{0xff, 0x50, 0x30, 0x48, 0x8b, 0x05, 0xd9, 0xd3, 0xe9, 0x01};
constexpr std::uint8_t kGroupRegBytes[]{0xff, 0x50, 0x30, 0x48, 0x8b, 0x05, 0xb3, 0xc7, 0xe9, 0x01};
constexpr std::uint8_t kFilteredRegBytes[]{0xff, 0x50, 0x30, 0x48, 0x8b, 0x05, 0x94, 0xb8, 0xe8, 0x01};
constexpr std::uint8_t kCameraFxRegBytes[]{0x41, 0xff, 0x52, 0x30, 0xf3, 0x0f, 0x10, 0x07, 0x4c, 0x8d, 0x5c, 0x24};

// World traversal, static terrain, lights, and early frustum-cull checks.
constexpr std::uint8_t kWorldRegBytes[]{0x8b, 0x85, 0x88, 0x3b, 0x00, 0x00, 0x89, 0x85, 0x0c, 0x01, 0x00, 0x00};
constexpr std::uint8_t kWorldOpacityBytes[]{0xf3, 0x0f, 0x10, 0x83, 0xa8, 0x00, 0x00, 0x00, 0x4c, 0x8d, 0x8d, 0x08, 0x02, 0x00, 0x00};
constexpr std::uint8_t kStaticTerrainMaskBytes[]{0x45, 0x85, 0xe4, 0x0f, 0x84, 0x6f, 0x01, 0x00, 0x00};
constexpr std::uint8_t kSceneLightMaskBytes[]{0x4d, 0x8d, 0x4d, 0x18, 0x0f, 0x84, 0x8e, 0x01, 0x00, 0x00};
constexpr std::uint8_t kDirectionalMaskBytes[]{0x4d, 0x8d, 0x47, 0x18, 0x0f, 0x84, 0xdc, 0x00, 0x00, 0x00};
constexpr std::uint8_t kDirectionalAltMaskBytes[]{0x4c, 0x8b, 0xb0, 0x10, 0x86, 0x01, 0x00, 0x0f, 0x84, 0xc6, 0x00, 0x00, 0x00};
constexpr std::uint8_t kFrustumR15Bytes[]{0x44, 0x23, 0xb8, 0x70, 0x98, 0x01, 0x00, 0x0f, 0x84, 0xfe, 0x00, 0x00};
constexpr std::uint8_t kFrustumEaxBytes[]{0x44, 0x23, 0xf8, 0x0f, 0x84, 0xf8, 0x00, 0x00, 0x00, 0x0f, 0x1f, 0x84};
constexpr std::uint8_t kPostHiddenCullBytes[]{
    0xf6, 0x83, 0xe8, 0x02, 0x00, 0x00, 0x01, 0x0f, 0x84, 0xad, 0x00, 0x00, 0x00, 0x8b, 0x85, 0xb8,
};
constexpr std::uint8_t kShadowMaskLoopBytes[]{
    0x23, 0xb0, 0x70, 0x98, 0x01, 0x00, 0x0f, 0x84, 0x09, 0x01, 0x00, 0x00, 0x0f, 0x1f, 0x40, 0x00,
};
constexpr std::uint8_t kOldEffectMergeBytes[]{
    0x44, 0x8b, 0xe7, 0x48, 0x89, 0xac, 0x24, 0x28, 0x01, 0x00, 0x00, 0x44, 0x23, 0xa4, 0x24, 0x48,
};
constexpr std::uint8_t kViewLightBuildPostBytes[]{
    0x83, 0x7c, 0x24, 0x50, 0x00, 0x49, 0x8b, 0x44, 0xde, 0x08, 0x4d, 0x8b, 0xac, 0xf5, 0x58, 0x01,
};
// mov rdx,[rbx+288h]; mov rcx,r15; call View::BuildLightTable (0x1EA3410).
constexpr std::uint8_t kPreExposureLightTableBytes[]{
    0x48, 0x8b, 0x93, 0x88, 0x02, 0x00, 0x00, 0x49, 0x8b, 0xcf, 0xe8, 0x0d, 0x0c, 0xfe, 0xff,
};

// Verified 8-byte entry prologues for all 39 Scene::Submit* functions (Build 21711288).
constexpr std::uint8_t kSub_1cfb910[]{0x4c, 0x89, 0x4c, 0x24, 0x20, 0x55, 0x56, 0x57};
constexpr std::uint8_t kSub_1cfba20[]{0x4c, 0x89, 0x4c, 0x24, 0x20, 0x48, 0x89, 0x54};
constexpr std::uint8_t kSub_1cfbb70[]{0x4c, 0x89, 0x4c, 0x24, 0x20, 0x44, 0x89, 0x44};
constexpr std::uint8_t kSub_1cfbdc0[]{0x4c, 0x89, 0x4c, 0x24, 0x20, 0x48, 0x89, 0x54};
constexpr std::uint8_t kSub_1cfbec0[]{0x4c, 0x89, 0x4c, 0x24, 0x20, 0x44, 0x89, 0x44};
constexpr std::uint8_t kSub_1cfc0b0[]{0x4c, 0x89, 0x4c, 0x24, 0x20, 0x48, 0x89, 0x54};
constexpr std::uint8_t kSub_1cfc1b0[]{0x4c, 0x89, 0x4c, 0x24, 0x20, 0x44, 0x89, 0x44};
constexpr std::uint8_t kSub_1cfc3d0[]{0x4c, 0x89, 0x4c, 0x24, 0x20, 0x44, 0x89, 0x44};
constexpr std::uint8_t kSub_1cfc5a0[]{0x4c, 0x89, 0x4c, 0x24, 0x20, 0x48, 0x89, 0x54};
constexpr std::uint8_t kSub_1cfc6e0[]{0x48, 0x89, 0x5c, 0x24, 0x20, 0x4c, 0x89, 0x44};
constexpr std::uint8_t kSub_1cfc840[]{0x44, 0x89, 0x4c, 0x24, 0x20, 0x4c, 0x89, 0x44};
constexpr std::uint8_t kSub_1cfca40[]{0x48, 0x89, 0x5c, 0x24, 0x08, 0x44, 0x89, 0x4c};
constexpr std::uint8_t kSub_1d04ce0[]{0x4c, 0x89, 0x4c, 0x24, 0x20, 0x48, 0x89, 0x54};
constexpr std::uint8_t kSub_1d052a0[]{0x4c, 0x89, 0x4c, 0x24, 0x20, 0x48, 0x89, 0x54};
constexpr std::uint8_t kSub_1d058a0[]{0x48, 0x8b, 0xc4, 0x48, 0x89, 0x50, 0x10, 0x55};
constexpr std::uint8_t kSub_1d05c20[]{0x48, 0x8b, 0xc4, 0x48, 0x89, 0x50, 0x10, 0x55};
constexpr std::uint8_t kSub_1d05f40[]{0x48, 0x89, 0x6c, 0x24, 0x10, 0x48, 0x89, 0x74};
constexpr std::uint8_t kSub_1d06020[]{0x48, 0x89, 0x6c, 0x24, 0x10, 0x48, 0x89, 0x74};
constexpr std::uint8_t kSub_1d060a0[]{0x4c, 0x8b, 0xdc, 0x55, 0x56, 0x57, 0x41, 0x55};
constexpr std::uint8_t kSub_1d06490[]{0x4c, 0x8b, 0xdc, 0x55, 0x56, 0x57, 0x41, 0x57};
constexpr std::uint8_t kSub_1d068b0[]{0x48, 0x89, 0x6c, 0x24, 0x10, 0x48, 0x89, 0x74};
constexpr std::uint8_t kSub_1d06950[]{0x48, 0x8b, 0xc4, 0x4c, 0x89, 0x48, 0x20, 0x48};
constexpr std::uint8_t kSub_1d06ca0[]{0x48, 0x8b, 0xc4, 0x4c, 0x89, 0x48, 0x20, 0x48};
constexpr std::uint8_t kSub_1d07050[]{0x48, 0x8b, 0xc4, 0x4c, 0x89, 0x48, 0x20, 0x48};
constexpr std::uint8_t kSub_1d07420[]{0x4c, 0x8b, 0xdc, 0x55, 0x56, 0x41, 0x54, 0x41};
constexpr std::uint8_t kSub_1d07760[]{0x4c, 0x8b, 0xdc, 0x55, 0x41, 0x54, 0x41, 0x55};
constexpr std::uint8_t kSub_1d079b0[]{0x48, 0x89, 0x5c, 0x24, 0x18, 0x55, 0x41, 0x54};
constexpr std::uint8_t kSub_1d07be0[]{0x4c, 0x89, 0x4c, 0x24, 0x20, 0x48, 0x89, 0x54};
constexpr std::uint8_t kSub_1d07d00[]{0x4c, 0x89, 0x4c, 0x24, 0x20, 0x48, 0x89, 0x54};
constexpr std::uint8_t kSub_1d07e10[]{0x4c, 0x8b, 0xdc, 0x56, 0x41, 0x54, 0x41, 0x55};
constexpr std::uint8_t kSub_1d08260[]{0x48, 0x89, 0x54, 0x24, 0x10, 0x53, 0x55, 0x56};
constexpr std::uint8_t kSub_1d084b0[]{0x41, 0x54, 0x41, 0x55, 0x48, 0x83, 0xec, 0x38};
constexpr std::uint8_t kSub_1d08660[]{0x40, 0x57, 0x48, 0x8b, 0x81, 0x10, 0x86, 0x01};
constexpr std::uint8_t kSub_1d09a30[]{0x41, 0x54, 0x41, 0x55, 0x41, 0x57, 0x48, 0x83};
constexpr std::uint8_t kSub_1d09b80[]{0x48, 0x8b, 0xc4, 0x4c, 0x89, 0x48, 0x20, 0x41};
constexpr std::uint8_t kSub_1d09ce0[]{0x4c, 0x8b, 0xdc, 0x57, 0x41, 0x54, 0x48, 0x83};
constexpr std::uint8_t kSub_1d09ea0[]{0x41, 0x56, 0x48, 0x83, 0xec, 0x20, 0x48, 0x8b};
constexpr std::uint8_t kSub_1d09f40[]{0x48, 0x89, 0x5c, 0x24, 0x18, 0x48, 0x89, 0x54};
constexpr std::uint8_t kSub_1d0a0f0[]{0x40, 0x55, 0x56, 0x41, 0x55, 0x41, 0x56, 0x41};

constexpr std::array kRegistrationSites{
    // All 9 scene-provider dispatchers (call [reg+30h]).
    Site{0x1ad7a05, kWorkerReg1Bytes, &RegisterRightPlaceables},
    Site{0x1ad7b18, kWorkerReg2Bytes, &RegisterRightPlaceables},
    Site{0x1ada255, kListReg1Bytes, &RegisterRightPlaceables},
    Site{0x1ada389, kListReg2Bytes, &RegisterRightPlaceables},
    Site{0x1a012ef, kDynRegBytes, &RegisterRightPlaceables},
    Site{0x1d1e41d, kSpatialRegBytes, &RegisterRightPlaceables},
    Site{0x1d1f043, kGroupRegBytes, &RegisterRightPlaceables},
    Site{0x1d2ff62, kFilteredRegBytes, &RegisterRightPlaceables},
    Site{0x19eb99c, kCameraFxRegBytes, &RegisterRightPlaceables},
    // World traversal, static terrain, lights, early frustum checks, head culling.
    Site{0x19c7042, kWorldRegBytes, &RegisterRightWorld},
    Site{0x19c70a8, kWorldOpacityBytes, &MirrorRightWorldOpacity},
    Site{0x19c7252, kPostHiddenCullBytes, &RegisterRightWorldPostHidden},
    Site{0x1f554de, kStaticTerrainMaskBytes, &RegisterRightStaticTerrain},
    Site{0x1d04b30, kSceneLightMaskBytes, &RegisterRightLightsRcx},
    Site{0x1dfe097, kDirectionalMaskBytes, &RegisterRightLightsRbx},
    Site{0x1dfe225, kDirectionalAltMaskBytes, &RegisterRightLightsRax},
    Site{0x1f56a81, kFrustumR15Bytes, &ExtendFrustumCheckR15},
    Site{0x1d236af, kFrustumEaxBytes, &ExtendFrustumCheckEax},
    Site{0x1e08d30, kShadowMaskLoopBytes, &ExtendShadowMaskLoop},
    Site{0x1a1bd1c, kOldEffectMergeBytes, &MirrorOldEffectMergeMask},
    Site{0x1d00e54, kViewLightBuildPostBytes, &SyncRightViewLightBuildPost},
    Site{0x1ec27f4, kPreExposureLightTableBytes, &SyncRightPreExposure},
    // Scene::Submit* Group 1 (terrain, roads/splines/decals, sky/env, static nature).
    Site{0x1cfb910, kSub_1cfb910, &ExtendSubmitR8},
    Site{0x1cfba20, kSub_1cfba20, &ExtendSubmitR8},
    Site{0x1cfbb70, kSub_1cfbb70, &ExtendSubmitR8},
    Site{0x1cfbdc0, kSub_1cfbdc0, &ExtendSubmitR8},
    Site{0x1cfbec0, kSub_1cfbec0, &ExtendSubmitR8},
    Site{0x1cfc0b0, kSub_1cfc0b0, &ExtendSubmitR8},
    Site{0x1cfc1b0, kSub_1cfc1b0, &ExtendSubmitR8},
    Site{0x1cfc3d0, kSub_1cfc3d0, &ExtendSubmitR8},
    Site{0x1cfc5a0, kSub_1cfc5a0, &ExtendSubmitR8},
    Site{0x1cfc6e0, kSub_1cfc6e0, &ExtendSubmitR9},
    Site{0x1cfc840, kSub_1cfc840, &ExtendSubmitR9},
    Site{0x1cfca40, kSub_1cfca40, &ExtendSubmitR9},
    // Scene::Submit* Group 2 (VFX/OldEffect, ribbons, trails, decals, volumes, visibility).
    Site{0x1d04ce0, kSub_1d04ce0, &ExtendSubmitR8},
    Site{0x1d052a0, kSub_1d052a0, &ExtendSubmitR8},
    Site{0x1d058a0, kSub_1d058a0, &ExtendSubmitR8},
    Site{0x1d05c20, kSub_1d05c20, &ExtendSubmitR8},
    Site{0x1d05f40, kSub_1d05f40, &ExtendSubmitR8},
    Site{0x1d06020, kSub_1d06020, &ExtendSubmitR8},
    Site{0x1d060a0, kSub_1d060a0, &ExtendSubmitR8},
    Site{0x1d06490, kSub_1d06490, &ExtendSubmitR8},
    Site{0x1d068b0, kSub_1d068b0, &ExtendSubmitR8},
    Site{0x1d06950, kSub_1d06950, &ExtendSubmitR8},
    Site{0x1d06ca0, kSub_1d06ca0, &ExtendSubmitR8},
    Site{0x1d07050, kSub_1d07050, &ExtendSubmitR8},
    Site{0x1d07420, kSub_1d07420, &ExtendSubmitR8},
    Site{0x1d07760, kSub_1d07760, &ExtendSubmitR8},
    Site{0x1d079b0, kSub_1d079b0, &ExtendSubmitR8},
    Site{0x1d07be0, kSub_1d07be0, &ExtendSubmitR8},
    Site{0x1d07d00, kSub_1d07d00, &ExtendSubmitR8},
    Site{0x1d07e10, kSub_1d07e10, &ExtendSubmitR8},
    Site{0x1d08260, kSub_1d08260, &ExtendSubmitR8},
    Site{0x1d084b0, kSub_1d084b0, &ExtendSubmitR8},
    Site{0x1d08660, kSub_1d08660, &ExtendSubmitR8},
    Site{0x1d09a30, kSub_1d09a30, &ExtendSubmitRsp28},
    Site{0x1d09b80, kSub_1d09b80, &ExtendSubmitRsp30},
    Site{0x1d09ce0, kSub_1d09ce0, &ExtendSubmitR8},
    Site{0x1d09ea0, kSub_1d09ea0, &ExtendSubmitR8},
    Site{0x1d09f40, kSub_1d09f40, &ExtendSubmitR8},
    Site{0x1d0a0f0, kSub_1d0a0f0, &ExtendSubmitR8},
};

}  // namespace

std::span<const Site> GetKatanaSceneRegistrationSites() noexcept {
    return kRegistrationSites;
}

}  // namespace dwvr::native_views_detail
