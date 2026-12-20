#include "katana_stereo_state.hpp"

#include "katana_eye_adaptation_parity.hpp"
#include "katana_eye_bindings.hpp"
#include "katana_flash_probe.hpp"
#include "log.hpp"

#include <windows.h>
#include <d3d12.h>

#include <array>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>

namespace dwvr::stock_stereo_detail {
namespace {

thread_local KatanaLensModeBank lensModeBank{};
thread_local KatanaRightLensResetTracker rightLensResetTracker{};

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

const void* ReadPlaneTableTexture(std::uintptr_t planeTable, std::uint32_t planeIndex) noexcept {
    if (!planeTable || planeIndex == 0x7fffffffu) {
        return nullptr;
    }
    const auto meta = ReadAt<std::uintptr_t>(planeTable + 0x40);
    const auto entries = ReadAt<std::uintptr_t>(planeTable + 0x18);
    if (!meta || !entries || planeIndex >= ReadAt<std::uint32_t>(meta + 0x10)) {
        return nullptr;
    }
    const auto entry = entries + static_cast<std::size_t>(planeIndex) * 0x48u;
    const bool usePingPong = ReadAt<std::uint8_t>(entry + 1) != 0 && ReadAt<std::uint8_t>(entry) != 0;
    return ReadAt<const void*>(entry + (usePingPong ? 0x30u : 0x10u));
}

void GuardRightApplyEa2Swap(SafetyHookContext& ctx) noexcept {
    auto& work = recording;
    const auto slot = static_cast<std::uint32_t>(ctx.rdi);
    const bool isRightStereoApply =
        work.pair && work.slot == kKatanaStereoRightSlot &&
        slot == kKatanaStereoRightSlot &&
        ctx.rbp && ReadAt<std::uint32_t>(ctx.rbp - 0x78) == kKatanaStereoRightSlot &&
        reinterpret_cast<const void*>(ctx.r15) == work.writer &&
        (work.applyEyes & 2u) != 0u;
    work.rightEyeUsingPrimaryEa2 = false;
    work.rightEyeSkipEa2Compute = false;
    const auto ea2Plan = PlanRightEyeEa2Swap(isRightStereoApply, work.primaryEa2Texture);

    if (work.flashProbeActive && work.pair &&
        (slot == 0u || slot == kKatanaStereoRightSlot) && slot == work.slot &&
        ctx.rbp && ReadAt<std::uint32_t>(ctx.rbp - 0x78) == slot &&
        reinterpret_cast<const void*>(ctx.r15) == work.writer) {
        const std::uint32_t eye = slot == kKatanaStereoRightSlot ? 1u : 0u;
        const auto planeTable = ReadAt<std::uintptr_t>(ctx.rbp - 0x68);
        const auto* preDlssTex = ReadAt<const void*>(ctx.rbp - 0x70);
        if (!preDlssTex && planeTable) {
            preDlssTex = ReadPlaneTableTexture(planeTable, ReadAt<std::uint32_t>(ctx.rbp + 0x28));
        }
        const auto* dlssOutTex = ReadAt<const void*>(ctx.rbp - 0x50);
        if (!dlssOutTex && planeTable) {
            dlssOutTex = ReadPlaneTableTexture(planeTable, ReadAt<std::uint32_t>(ctx.rbp - 0x20));
        }
        constexpr std::size_t kLensSimulatePlaneIndexTable = 0xd20;
        const auto readLensPlane = [&](std::size_t planeSlot) noexcept -> const void* {
            if (!ctx.rsi || !planeTable) return nullptr;
            const auto idx = ReadAt<std::uint32_t>(
                ctx.rsi + kLensSimulatePlaneIndexTable + planeSlot * sizeof(std::uint32_t));
            return ReadPlaneTableTexture(planeTable, idx);
        };
        const auto* ownEa2Tex = readLensPlane(0x16);
        auto& cpu = work.flashProbeCpu[eye];
        cpu.lensEntered = 1u;
        cpu.apply4D50 = ReadAt<std::uint8_t>(ctx.rbp + 0x20);
        cpu.applyFirstExecParam = ReadAt<std::uint32_t>(ctx.rbp + 0x24);
        cpu.applyFlag80 = ReadAt<std::uint8_t>(ctx.rbp - 0x80);
        cpu.applyArg0C = ReadAt<std::uint32_t>(ctx.rbp + 0x0c);
        cpu.applyExpDiv88 = ReadAt<float>(ctx.rbp + 0x88);
        cpu.userExpScale = ReadAt<float>(ctx.rbp + 0x3f0);
        cpu.lensMode = ctx.rsi ? ReadAt<std::uint32_t>(ctx.rsi + 0x104) : 0u;
        cpu.ea2Action = static_cast<std::uint8_t>(ea2Plan);
        cpu.preDlssTex = preDlssTex;
        cpu.dlssOutTex = dlssOutTex;
        cpu.hdrLutTex = readLensPlane(0x03);
        cpu.ldrLutTex = readLensPlane(0x04);
        if (preDlssTex) {
            MarkKatanaFlashProbeTexture(work.pair->frameSerial, eye, FlashProbeStage::P0_PreDlss,
                                        work.writer, preDlssTex, false);
        }
        if (dlssOutTex && dlssOutTex != preDlssTex) {
            MarkKatanaFlashProbeTexture(work.pair->frameSerial, eye, FlashProbeStage::P1_DlssOut,
                                        work.writer, dlssOutTex, false);
        }
        if (eye == 0u || ea2Plan != KatanaRightEa2Action::UsePrimaryReadOnly) {
            cpu.ea2TexPre = ownEa2Tex;
            if (ownEa2Tex) {
                MarkKatanaFlashProbeTexture(work.pair->frameSerial, eye, FlashProbeStage::P2_Ea2Pre,
                                            work.writer, ownEa2Tex, true);
            }
        }
    }

    switch (ea2Plan) {
        case KatanaRightEa2Action::LeaveNative:
            return;
        case KatanaRightEa2Action::UsePrimaryReadOnly:
            // Enter the native swap block so Right's original EA2OutputExposureScale
            // is saved/AddRef'd in rbx and restored cleanly at 0x1FD305E; at 0x1FD2F90
            // we substitute Left's full native EA2OutputExposureScale read-only.
            work.rightEyeUsingPrimaryEa2 = true;
            return;
        case KatanaRightEa2Action::BypassToOwnUav:
            if (gameImage) {
                // Skip the broken slot 1..15 swap (which binds non-UAV 2x1 Right_2x1)
                // so Right keeps its own native UAV EA2OutputExposureScale texture.
                ctx.rip = reinterpret_cast<std::uintptr_t>(gameImage + 0x1fd2ffb);
                if (FirstReport(Stage::RightEa2FallbackOwnUav)) {
                    Log("Katana bypassed right-eye 2x1 non-UAV EA2 swap to retain native UAV exposure texture.");
                }
            }
            return;
    }
}

void SubstituteRightApplyEa2Texture(SafetyHookContext& ctx) noexcept {
    auto& work = recording;
    if (!work.rightEyeUsingPrimaryEa2 || !work.primaryEa2Texture || !work.pair ||
        work.slot != kKatanaStereoRightSlot || !ctx.rbp ||
        ReadAt<std::uint32_t>(ctx.rbp - 0x78) != kKatanaStereoRightSlot ||
        reinterpret_cast<const void*>(ctx.r15) != work.writer) {
        return;
    }
    ctx.rax = reinterpret_cast<std::uintptr_t>(work.primaryEa2Texture);
    constexpr std::uint8_t kSkipResetClear = 0;
    std::memcpy(reinterpret_cast<void*>(ctx.rbp + 0x20), &kSkipResetClear, sizeof(kSkipResetClear));
    work.rightEyeSkipEa2Compute = true;
    if (work.flashProbeActive) {
        work.flashProbeCpu[1].ea2TexPre = work.primaryEa2Texture;
        MarkKatanaFlashProbeTexture(work.pair->frameSerial, 1u, FlashProbeStage::P2_Ea2Pre,
                                    work.writer, work.primaryEa2Texture, true);
    }
    if (FirstReport(Stage::RightEa2SharedReadOnly)) {
        char message[192]{};
        std::snprintf(message, sizeof(message),
                      "Katana bound primary native EA2OutputExposureScale (%ux%u) read-only for right-eye bloom/exposure parity.",
                      static_cast<unsigned>(work.primaryEa2Width), static_cast<unsigned>(work.primaryEa2Height));
        Log(message);
    }
}

void FinalizeApplyEa2Texture(SafetyHookContext& ctx) noexcept {
    auto& work = recording;
    if (work.flashProbeActive && work.pair &&
        (work.slot == 0u || work.slot == kKatanaStereoRightSlot) && ctx.rbp &&
        ReadAt<std::uint32_t>(ctx.rbp - 0x78) == work.slot &&
        reinterpret_cast<const void*>(ctx.r15) == work.writer) {
        const std::uint32_t eye = work.slot == kKatanaStereoRightSlot ? 1u : 0u;
        auto& cpu = work.flashProbeCpu[eye];
        cpu.lensRet = ReadAt<std::uint8_t>(ctx.rbp - 0x7e);
        const void* ea2PostTex = nullptr;
        if (ctx.rsi && ctx.rdi) {
            constexpr std::size_t kLensSimulatePlaneIndexTable = 0xd20;
            constexpr std::size_t kEa2PlaneSlot = 0x16;
            const auto planeIndex = ReadAt<std::uint32_t>(
                ctx.rsi + kLensSimulatePlaneIndexTable + kEa2PlaneSlot * sizeof(std::uint32_t));
            ea2PostTex = ReadPlaneTableTexture(ctx.rdi, planeIndex);
        }
        if (!ea2PostTex) {
            ea2PostTex = ReadAt<const void*>(ctx.rbp + 0x50);
        }
        cpu.ea2TexPost = ea2PostTex;
        if (ea2PostTex) {
            MarkKatanaFlashProbeTexture(work.pair->frameSerial, eye, FlashProbeStage::P3_Ea2Post,
                                        work.writer, ea2PostTex, true);
        }
        const auto* scenePostTex = ReadAt<const void*>(ctx.rbp - 0x50);
        if (!scenePostTex) {
            scenePostTex = ReadAt<const void*>(ctx.rbp - 0x70);
        }
        if (scenePostTex) {
            MarkKatanaFlashProbeTexture(work.pair->frameSerial, eye, FlashProbeStage::P4_PostLensScene,
                                        work.writer, scenePostTex, false);
        }
        const auto curColor = GetColorBinding(work.writer);
        MarkKatanaFlashProbeBoundColor(work.pair->frameSerial, eye, FlashProbeStage::P5_PostLensRt,
                                       work.writer, curColor ? curColor->surface : nullptr);
    }
    if (work.rightEyeSkipEa2Compute || work.rightEyeUsingPrimaryEa2) {
        work.rightEyeSkipEa2Compute = false;
        work.rightEyeUsingPrimaryEa2 = false;
    }
    if (!work.pair || work.slot != 0 || !ctx.rbp ||
        ReadAt<std::uint32_t>(ctx.rbp - 0x78) != 0 ||
        reinterpret_cast<const void*>(ctx.r15) != work.writer ||
        (work.applyEyes & 1u) == 0u) {
        return;
    }
    const auto* ea2Tex = ReadAt<const void*>(ctx.rbp + 0x50);
    if (!ea2Tex && ctx.rsi && ctx.rdi) {
        constexpr std::size_t kLensSimulatePlaneIndexTable = 0xd20;
        constexpr std::size_t kEa2PlaneSlot = 0x16;
        const auto planeIndex =
            ReadAt<std::uint32_t>(ctx.rsi + kLensSimulatePlaneIndexTable + kEa2PlaneSlot * sizeof(std::uint32_t));
        ea2Tex = ReadPlaneTableTexture(ctx.rdi, planeIndex);
    }
    if (!ea2Tex || Read<const void*>(ea2Tex) != gameImage + kExposureTextureVtable) {
        work.primaryEa2Texture = nullptr;
        work.primaryEa2Width = 0;
        work.primaryEa2Height = 0;
        return;
    }
    const auto width = Read<std::uint16_t>(ea2Tex, 0x48);
    const auto height = Read<std::uint16_t>(ea2Tex, 0x4a);
    auto* d3dResource = Read<ID3D12Resource*>(ea2Tex, 0x10);
    const bool hasUav =
        d3dResource != nullptr && (d3dResource->GetDesc().Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) != 0;
    if (IsValidNativeEa2ExposureTexture(ea2Tex, work.primaryExposureTexture, width, height, hasUav)) {
        work.primaryEa2Texture = ea2Tex;
        work.primaryEa2Width = width;
        work.primaryEa2Height = height;
    } else {
        work.primaryEa2Texture = nullptr;
        work.primaryEa2Width = 0;
        work.primaryEa2Height = 0;
    }
}

void SkipRightEa2ComputePass(SafetyHookContext& ctx) noexcept {
    const auto& work = recording;
    if (!work.rightEyeSkipEa2Compute || !work.pair || work.slot != kKatanaStereoRightSlot ||
        !ctx.rcx || !ctx.rdx || !gameImage) {
        return;
    }
    const auto passDesc = ReadAt<std::uintptr_t>(ctx.rdx + 8);
    if (!passDesc) {
        return;
    }
    const auto passId = ReadAt<std::uint32_t>(passDesc + 4);
    const auto clearHistId = ReadAt<std::uint32_t>(ctx.rcx + 0x1cc);
    const auto calcHistId = ReadAt<std::uint32_t>(ctx.rcx + 0x1d0);
    const auto calcExpId = ReadAt<std::uint32_t>(ctx.rcx + 0x1d4);
    const auto calcHistMaskId = ReadAt<std::uint32_t>(ctx.rcx + 0x1ec);
    if (IsEa2ComputePassId(passId, clearHistId, calcHistId, calcExpId, calcHistMaskId)) {
        // plEyeAdaptation2::IsPassEnabled (0x28A34A0) returns 1 when disabled
        // (setae al after bt); caller 0x28B7030 inverts it via sete al.
        ctx.rax = 1;
        ctx.rip = reinterpret_cast<std::uintptr_t>(gameImage + 0x28a34d0);
    }
}

void SyncEyeAdaptation4KCB(SafetyHookContext& ctx) noexcept {
    if (!recording.pair || !ctx.r15 || !gameImage) {
        return;
    }
    const bool want4k = (ctx.rbx & 0xffu) != 0u;
    const auto* currentBloom = ReadAt<const void*>(ctx.r15 + 0x10);
    const auto* bloom4k = ReadAt<const void*>(ctx.r15 + 0x18);
    const auto* bloomDefault = ReadAt<const void*>(ctx.r15 + 0x20);
    auto* globalLastWant4k = const_cast<std::byte*>(gameImage + kEa2LastWant4kGlobalRva);
    std::uint8_t currentGlobal{};
    std::memcpy(&currentGlobal, globalLastWant4k, sizeof(currentGlobal));
    if (const auto primed = ResolveEyeAdaptation4KCBFlag(want4k, currentBloom, bloom4k, bloomDefault, currentGlobal)) {
        const auto value = *primed;
        std::memcpy(globalLastWant4k, &value, sizeof(value));
        if (FirstReport(Stage::EyeAdaptation4KCBIsolated)) {
            char message[160]{};
            std::snprintf(message, sizeof(message),
                          "Katana synchronized plEyeAdaptation2 4KCB bloom target per eye (slot=%u want4k=%u has4kTex=%u).",
                          recording.slot, static_cast<unsigned>(want4k), static_cast<unsigned>(bloom4k != nullptr));
            Log(message);
        }
    }
}


void IsolateLensSimulateModeGlobal(SafetyHookContext& ctx) noexcept {
    if (!recording.pair || !ctx.rbx || !gameImage) {
        return;
    }
    const std::size_t eye = recording.slot == kKatanaStereoRightSlot ? 1u : 0u;
    const auto currentMode = ReadAt<std::uint32_t>(ctx.rbx + 0x104);
    const auto prevMode = lensModeBank.SwapForEye(eye, currentMode);
    auto* globalPrevMode = const_cast<std::byte*>(gameImage + kLensSimulatePrevModeGlobalRva);
    std::memcpy(globalPrevMode, &prevMode, sizeof(prevMode));
    if (FirstReport(Stage::LensSimulateModeIsolated)) {
        Log("Katana isolated LensSimulate::Exec mode-transition global per stereo eye.");
    }
}

void SyncRightLensFirstExec(SafetyHookContext& ctx) noexcept {
    auto& work = recording;
    if (!work.pair || !ctx.rbx) {
        return;
    }
    if (work.slot != 0u && work.slot != kKatanaStereoRightSlot) {
        return;
    }
    const std::uint32_t eye = work.slot == kKatanaStereoRightSlot ? 1u : 0u;
    if (work.colorEyes != eye || (work.applyEyes & (1u << eye)) == 0u) {
        return;
    }
    const bool nativeFirstExec = static_cast<std::uint32_t>(ctx.rbp) != 0u;
    if (work.flashProbeActive) {
        work.flashProbeCpu[eye].nativeFirstExec = nativeFirstExec ? 1u : 0u;
    }
    if (eye == 0u) {
        work.primaryLensFirstExec = nativeFirstExec;
        return;
    }
    if (rightLensResetTracker.ShouldForceRightFirstExec(
            work.pair->frameSerial, work.pair->scene, reinterpret_cast<const void*>(ctx.rbx),
            work.primaryLensFirstExec, nativeFirstExec)) {
        ctx.rbp = 1u;
        if (work.flashProbeActive) {
            work.flashProbeCpu[1].forcedFirstExec = 1u;
        }
        static std::atomic<bool> loggedRightLensFirstExec{};
        if (!loggedRightLensFirstExec.exchange(true, std::memory_order_acq_rel)) {
            Log("Katana synchronized LensSimulate IsFirstExec reset to the right eye after scene/loading transition.");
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
constexpr std::uint8_t kApplyEa2SwapGateBytes[]{
    0x8d, 0x47, 0xff, 0x83, 0xf8, 0x0e, 0x0f, 0x87, 0xa2, 0x00, 0x00, 0x00, 0x8d, 0x53, 0x16, 0x48,
};
constexpr std::uint8_t kApplyEa2SwapAfterGetBytes[]{
    0x8b, 0xd7, 0x4c, 0x8b, 0xc0, 0x48, 0x8b, 0x7d, 0x98, 0x48, 0x8b, 0xcf, 0xe8, 0xef, 0xb2, 0xca,
};
constexpr std::uint8_t kApplyEa2FinalizeBytes[]{
    0x45, 0x84, 0xe4, 0x74, 0x27, 0x48, 0x85, 0xdb, 0x74, 0x22, 0xba, 0x16, 0x00, 0x00, 0x00, 0x48,
};
constexpr std::uint8_t kEa2IsPassEnabledBytes[]{
    0x48, 0x8b, 0x52, 0x08, 0x33, 0xc0, 0x44, 0x8b, 0x42, 0x04, 0x48, 0x8d, 0x91, 0xb8, 0x01, 0x00,
};
constexpr std::uint8_t kEa2LastWant4kBytes[]{
    0x38, 0x1d, 0x54, 0x5c, 0x38, 0x01, 0x0f, 0x84, 0xbb, 0x01, 0x00, 0x00, 0x84, 0xdb, 0x0f, 0x84,
};
constexpr std::uint8_t kLensSimulateModeGlobalBytes[]{
    0x83, 0x3d, 0x8a, 0x9e, 0xe4, 0x01, 0x00, 0x75, 0x09, 0x83, 0xbb, 0x04, 0x01, 0x00, 0x00, 0x00,
};
constexpr std::uint8_t kLensSimulateFirstExecBytes[]{
    0x4c, 0x8b, 0x8b, 0x28, 0x0a, 0x00, 0x00, 0x4c, 0x8b, 0x9b, 0x20, 0x08, 0x00, 0x00,
};

constexpr std::array kExposureFxSites{
    Site{0x1ca3187, kSceneLuminance, &MatchSceneLuminance},
    Site{0x1ca33ec, kExposureScale, &MatchExposureScale},
    Site{kExposurePublishRva, kPublishExposure, &MatchPublishedExposure},
    Site{0x1fb7314, kTemporalReflection, &ProtectPrimaryReflectionHistory},
    Site{0x1fbbf3a, kTemporalReflectionMerge, &SkipRightTemporalReflectionMerge},
    Site{0x1fcf75f, kApplyExposure, &MatchApplyExposure},
    Site{0x1fcdf29, kToneMapScale, &MatchToneMapScale},
    Site{0x1fd2f4d, kApplyEa2SwapGateBytes, &GuardRightApplyEa2Swap},
    Site{0x1fd2f90, kApplyEa2SwapAfterGetBytes, &SubstituteRightApplyEa2Texture},
    Site{0x1fd305e, kApplyEa2FinalizeBytes, &FinalizeApplyEa2Texture},
    Site{0x28a34a0, kEa2IsPassEnabledBytes, &SkipRightEa2ComputePass},
    Site{0x28a468a, kEa2LastWant4kBytes, &SyncEyeAdaptation4KCB},
    Site{0x1de01ef, kLensSimulateModeGlobalBytes, &IsolateLensSimulateModeGlobal},
    Site{0x1de0208, kLensSimulateFirstExecBytes, &SyncRightLensFirstExec},
};

}  // namespace

std::span<const Site> GetKatanaStereoExposureFxSites() noexcept {
    return kExposureFxSites;
}

}  // namespace dwvr::stock_stereo_detail
