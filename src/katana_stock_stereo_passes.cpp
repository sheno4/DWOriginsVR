#include "katana_stereo_state.hpp"

#include "katana_eye_adaptation_parity.hpp"
#include "katana_eye_capture.hpp"
#include "katana_stereo_ui.hpp"
#include "katana_xr_resolution.hpp"
#include "log.hpp"
#include "mod.hpp"
#include "vr_launch_mode.hpp"

#include <array>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>

namespace dwvr::stock_stereo_detail {
namespace {

constexpr std::uint32_t kApplyClass = 0xb2d30063;
constexpr std::uint32_t kWorldApply = 0x00010cb5;
constexpr std::uint32_t kWorldColorBegin = 0x0027545a;
constexpr std::uint32_t kWorldColorClear = 0x4f9162df;
constexpr std::uint32_t kGbufferBegin = 0x3558e46d;
constexpr std::uint32_t kDirectOcclusionBegin = 0x325adb59;
constexpr std::uint32_t kMainUiNode = 0x0023cdd4;
constexpr std::uint32_t kUiNodeClass = 0x48570415;
constexpr std::uint32_t kHdrOutputEndNode = 0x01880985;
constexpr std::uint32_t kHdrOutputClass = 0x28916ad0;
constexpr std::uint32_t kBeginSceneClass = 0xe2c0442a;
constexpr std::uint32_t kClearSceneClass = 0xcd713e46;
constexpr std::size_t kDrsRect = 0x1e88;
constexpr std::size_t kChildStack = 0xd0;
constexpr float kKatanaUnitsPerMeter = static_cast<float>(DWORIGINSVR_KATANA_UNITS_PER_METRE);

std::atomic<bool> reportedColor{};

void BeforeBeginScene(SafetyHookContext& ctx) noexcept {
    auto& work = recording;
    if (!work.pair || !work.writer || !ctx.rcx || !ctx.rdx) {
        return;
    }
    if (ReadAt<const void*>(ctx.rdx + 0xf0) != work.context) {
        return;
    }
    const auto before = GetColorBinding(work.writer);
    work.beginSceneInstance = reinterpret_cast<const void*>(ctx.rcx);
    work.beginScenePreDepth = before ? before->depth : -1;
    work.beginScenePreSurface = before ? before->surface : nullptr;
}

void BeforeEndScene(SafetyHookContext& ctx) noexcept {
    auto& work = recording;
    if (!work.pair || !work.worldDepthSurface || !work.writer ||
        reinterpret_cast<const void*>(ctx.r10) != work.context ||
        reinterpret_cast<const void*>(ctx.r9) != work.scene.package ||
        reinterpret_cast<const void*>(ctx.rbx) != work.writer ||
        Read<std::uint32_t>(work.context, 0x788) != (kNestedView | work.slot)) {
        return;
    }
    const auto current = GetTargetBinding(work.writer);
    if (!current || current->depth != work.worldDepthStackIndex ||
        current->colorSurface != work.worldDepthColorSurface ||
        current->depthSurface != work.worldDepthSurface) {
        return;
    }
    const auto eye = work.slot == kKatanaStereoRightSlot ? 1u : 0u;
    work.worldDepthStackIndex = -1;
    work.worldDepthColorSurface = nullptr;
    work.worldDepthSurface = nullptr;

    if ((work.depthEyes & (1u << eye)) != 0u || !ActiveVrRuntimeOptions().depthEnabled) {
        return;
    }
    const auto* view = work.pair->views[eye];
    if (!view || kKatanaUnitsPerMeter <= 0.0f) {
        return;
    }
    const float nearMeters = Read<float>(view, 0x140) / kKatanaUnitsPerMeter;
    const float farMeters = Read<float>(view, 0x144) / kKatanaUnitsPerMeter;
    if (!std::isfinite(nearMeters) || !std::isfinite(farMeters) || nearMeters <= 0.0f || farMeters <= nearMeters) {
        return;
    }

    const auto colorW = Read<std::uint32_t>(current->colorSurface, 0x48);
    const auto colorH = Read<std::uint32_t>(current->colorSurface, 0x4c);
    const auto depthW = Read<std::uint32_t>(current->depthSurface, 0x48);
    const auto depthH = Read<std::uint32_t>(current->depthSurface, 0x4c);
    const float scaleX = (colorW > 0u && depthW >= colorW) ? static_cast<float>(colorW) / static_cast<float>(depthW)
                                                           : 1.0f;
    const float scaleY = (colorH > 0u && depthH >= colorH) ? static_cast<float>(colorH) / static_cast<float>(depthH)
                                                           : 1.0f;
    std::array<float, 4> activeUv{0.0f, 0.0f, scaleX, scaleY};
    const auto drs = Read<std::array<float, 4>>(view, kDrsRect);
    if (std::isfinite(drs[0]) && std::isfinite(drs[1]) && std::isfinite(drs[2]) && std::isfinite(drs[3]) &&
        drs[0] >= 0.0f && drs[1] >= 0.0f && drs[2] > 0.05f && drs[3] > 0.05f &&
        drs[0] + drs[2] <= 1.001f && drs[1] + drs[3] <= 1.001f) {
        activeUv = {drs[0] * scaleX, drs[1] * scaleY, drs[2] * scaleX, drs[3] * scaleY};
    }

    const auto cursor = Read<std::uintptr_t>(work.writer, 0x4080);
    const auto end = Read<std::uintptr_t>(work.writer, 0x4078);
    if (end <= cursor || end - cursor < 64u) {
        return;
    }

    const KatanaDepthCaptureInfo info{nearMeters, farMeters, activeUv};
    if (MarkKatanaEyeDepthCapture(*work.pair, eye, work.writer, current->depthSurface, info)) {
        work.depthEyes |= 1u << eye;
    }
}

void CompleteWorldColorClear(const void* record, const void* instance, bool& executed) noexcept {
    auto& work = recording;
    if (!IsStereoPass(reinterpret_cast<std::uintptr_t>(work.context),
                      reinterpret_cast<std::uintptr_t>(work.scene.package), work.slot)) {
        return;
    }
    if (IsGraphNode(record, instance, kWorldColorBegin, kBeginSceneClass)) {
        // BeginScene::Execute (0x1FD6670) returns al=0 even after pushing/binding
        // the scene color+depth targets, so do not gate tracking on `executed`.
        const auto binding = GetTargetBinding(work.writer);
        if (work.slot == 0) {
            work.primarySceneColor = binding && binding->depth > work.base.depth ? binding->colorSurface : nullptr;
        }
        if (work.pair && binding && binding->depth > work.base.depth &&
            binding->colorSurface && binding->depthSurface) {
            work.worldDepthStackIndex = binding->depth;
            work.worldDepthColorSurface = binding->colorSurface;
            work.worldDepthSurface = binding->depthSurface;
        }
        return;
    }
    if (work.slot != kKatanaStereoRightSlot || !IsGraphNode(record, instance, kWorldColorClear, kClearSceneClass)) {
        return;
    }
    if (executed) {
        if (FirstReport(Stage::RightNativeSceneClear)) {
            Log("Katana's native right-eye scene-color clear executed.");
        }
        return;
    }
    const auto color = GetColorBinding(work.writer);
    if (!work.primarySceneColor || !color || color->depth <= work.base.depth ||
        color->surface != work.primarySceneColor ||
        Read<const void*>(color->surface) != gameImage + kSurfaceVtable ||
        Read<std::uint32_t>(instance, 0x18) != 0x0f ||
        (Read<std::uint32_t>(instance, 0x28) & 5u) ||
        static_cast<std::int32_t>(Read<std::uint32_t>(work.context, 0x780)) >= 0) {
        return;
    }
    const auto depth = Read<std::int32_t>(work.context, 0x820);
    if (depth < 1 || depth > 32 ||
        Read<std::uint32_t>(work.context, 0x834 + (static_cast<std::size_t>(depth) - 1) * 4) != 0) {
        return;
    }

    // Only the inner sky check skipped the original color clear. Use the
    // node's authored clear color and the same native command without
    // changing the skip stack or the depth/stencil attachments.
    using ColorValue = std::uint32_t (*)(const void*, const void*);
    using Clear = bool (*)(const void*, std::uint32_t, std::uint32_t, float, std::uint32_t);
    const auto settings = Read<const void*>(work.scene.package, 0x288);
    const auto packed = reinterpret_cast<ColorValue>(gameImage + kClearColorValue)(instance, settings);
    executed = reinterpret_cast<Clear>(gameImage + kClearBindings)(work.context, 0x0f, packed, 1.0f, 0);
    if (executed && FirstReport(Stage::RightSceneClear)) {
        Log("Katana cleared the reused scene color before drawing the native right eye.");
    }
}

void AfterWorldNode(SafetyHookContext& ctx) noexcept {
    auto& work = recording;
    if (!work.stack || ctx.rsp + kChildStack != work.stack ||
        reinterpret_cast<const void*>(ctx.r12) != work.context ||
        Read<std::uint32_t>(work.context, 0x788) != (kNestedView | work.slot)) {
        return;
    }
    const auto* record = reinterpret_cast<const void*>(ctx.rbx);
    const auto* instance = record ? Read<const void*>(record, 0x30) : nullptr;
    if (!instance) {
        return;
    }
    const auto emitProbeIfActive = [&](bool nodeExecuted) noexcept {
        if (work.probeRole == asym_probe::CaptureRole::None || !work.pair || !work.writer) {
            work.probeNodeFileIdx = 0;
            work.probeNodeId = 0;
            work.probeNodeClass = 0;
            return;
        }
        const auto* headerRef = Read<const void*>(record, 0x20);
        const auto* header = headerRef ? Read<const void*>(headerRef, 0) : nullptr;
        if (!headerRef || !header) {
            work.probeNodeFileIdx = 0;
            work.probeNodeId = 0;
            work.probeNodeClass = 0;
            return;
        }
        const auto fileIdx = Read<std::uint32_t>(headerRef, 8);
        const auto nodeId = Read<std::uint32_t>(header, 0x0c);
        const auto classId = Read<std::uint32_t>(header, 0x10);
        const auto bound = GetColorBinding(work.writer);
        work.probeNodeFileIdx = 0;
        work.probeNodeId = 0;
        work.probeNodeClass = 0;
        if (!bound || !bound->surface) {
            return;
        }
        if (!nodeExecuted && bound->surface == work.probeLastSurface) {
            return;
        }
        work.probeLastSurface = bound->surface;
        const auto probeEye = work.slot == kKatanaStereoRightSlot ? 1u : 0u;
        OnKatanaAsymmetricProbeAfterNode(work.probeRole, *work.pair, probeEye, work.writer,
                                         bound->surface, fileIdx, nodeId, classId, nodeExecuted);
    };
    if (IsGraphNode(record, instance, kHdrOutputEndNode, kHdrOutputClass)) {
        // Clear [renderCtx+0xB8] once #331 HdrOutput Mode=3 pops back to entry depth
        // (even on warmup/non-world frames where work.base.surface is null) so the
        // outer 0x4c54a89c wrapper's trailing Mode=3 never double-pops.
        const auto color = GetColorBinding(work.writer);
        const auto baseDepth = work.base.surface ? work.base.depth : work.entryDepth;
        if (color && color->depth <= baseDepth && Read<const void*>(work.context, 0xb8) != nullptr) {
            constexpr std::uintptr_t kNullPtr = 0;
            std::memcpy(static_cast<std::byte*>(const_cast<void*>(work.context)) + 0xb8, &kNullPtr, sizeof(kNullPtr));
        }
        emitProbeIfActive((ctx.rdi & 0xff) != 0);
        return;
    }
    if (!work.base.surface) {
        return;
    }
    const bool nativeExecuted = (ctx.rdi & 0xff) != 0;
    bool executed = nativeExecuted;
    CompleteWorldColorClear(record, instance, executed);
    if (executed && !nativeExecuted) {
        ctx.rdi = (ctx.rdi & ~std::uintptr_t{0xff}) | 1u;
    }

    if (IsGraphNodeClass(record, instance, kUiNodeClass)) {
        ClearKatanaStereoUiPass();
    }

    using Clear = bool (*)(const void*, std::uint32_t, std::uint32_t, float, std::uint32_t);
    if (work.pair && work.slot == kKatanaStereoRightSlot) {
        const auto checkBeginScenePushed = [&]() noexcept -> bool {
            const auto current = GetColorBinding(work.writer);
            const bool contextNotSkipped = static_cast<std::int32_t>(Read<std::uint32_t>(work.context, 0x780)) >= 0;
            const bool pushed = ShouldClearRightBeginSceneTarget(
                contextNotSkipped, work.beginSceneInstance == instance, work.beginScenePreDepth,
                work.beginScenePreSurface, current ? current->depth : -1, current ? current->surface : nullptr,
                work.base.depth, work.base.surface, work.primarySceneColor);
            work.beginSceneInstance = nullptr;
            work.beginScenePreDepth = -1;
            work.beginScenePreSurface = nullptr;
            return pushed;
        };
        // BeginScene::Execute (0x1FD6670) returns al=0 even when it pushed a new
        // target, AND returns early without pushing when CheckSkip sets
        // [context+0x780] < 0 on loading/transition frames. Verify a fresh
        // offscreen target was actually pushed so DirectOcclusion's 0xFFFFFFFF
        // clear can never paint the eye's base color surface pure white.
        if (IsGraphNode(record, instance, kGbufferBegin, kBeginSceneClass)) {
            if (checkBeginScenePushed() &&
                reinterpret_cast<Clear>(gameImage + kClearBindings)(work.context, 0x0f, 0x00000000u, 1.0f, 0) &&
                FirstReport(Stage::RightGbufferCleared)) {
                Log("Katana cleared shared GBuffer MRTs before drawing the native right eye.");
            }
            return;
        }
        if (IsGraphNode(record, instance, kDirectOcclusionBegin, kBeginSceneClass)) {
            if (checkBeginScenePushed()) {
                // Clear shared DirectOcclusion (0x521c7ded:3) to (1,1,1,1) unoccluded
                // because DeferredIndirectPass only writes Alpha and SDF is skipped.
                if (reinterpret_cast<Clear>(gameImage + kClearBindings)(work.context, 0x0f, 0xffffffffu, 1.0f, 0) &&
                    FirstReport(Stage::RightDirectOcclusionCleared)) {
                    Log("Katana cleared shared DirectOcclusion before right-eye indirect lighting.");
                }
            } else {
                static std::atomic<bool> loggedSkippedDirectOcclusionClear{};
                if (!loggedSkippedDirectOcclusionClear.exchange(true, std::memory_order_acq_rel)) {
                    Log("Katana blocked right-eye DirectOcclusion white clear on a skipped BeginScene frame.");
                }
            }
            return;
        }
    }
    work.beginSceneInstance = nullptr;
    work.beginScenePreDepth = -1;
    work.beginScenePreSurface = nullptr;

    const auto eye = work.slot == kKatanaStereoRightSlot ? 1u : 0u;
    if (IsGraphNode(record, instance, kMainUiNode, kUiNodeClass)) {
        // Ensure pure eye capture ran even on any graph without #331 HdrOutput Mode=3.
        if (work.colorEyes == eye) {
            CaptureKatanaStereoEyeColor(work, eye);
        }
        return;
    }

    emitProbeIfActive(executed);

    if (!executed || !IsGraphNode(record, instance, kWorldApply, kApplyClass)) {
        return;
    }
    if ((work.viewEyes & work.applyEyes & (1u << eye)) != 0u) {
        work.applyCompletedEyes |= 1u << eye;
        if (work.pair) ReportKatanaApplyViewport();
    }
}

void LeaveWrapper(SafetyHookContext& ctx) noexcept {
    auto& work = recording;
    if (!work.stack || ctx.rsp != work.stack || reinterpret_cast<const void*>(ctx.r13) != work.context) {
        return;
    }
    ClearKatanaStereoUiPass();
    RestoreRightShadowWrapper(work);
    const auto currentEye = work.slot == kKatanaStereoRightSlot ? 1u : 0u;
    if (work.colorEyes == currentEye) {
        CaptureKatanaStereoEyeColor(work, currentEye);
    }
    const auto activeColor = GetColorBinding(work.writer);
    const bool stateRestored = activeColor && activeColor->depth == work.base.depth &&
                               activeColor->surface == work.base.surface;
    ReportKatanaStereoLeave(work, stateRestored);
    const bool hasColor = work.colorEyes != 0 && stateRestored;
    if (work.pair && work.probeRole != asym_probe::CaptureRole::None) {
        OnKatanaAsymmetricProbeLeaveFrame(work.probeRole, *work.pair, work.colorEyes == 2u && stateRestored);
    }
    if (work.base.surface && !hasColor && FirstReport(Stage::Draw)) {
        char message[144]{};
        std::snprintf(message, sizeof(message),
                      "Katana dual-view world color incomplete: viewMask=%u applyMask=%u colorEyes=%u restored=%u.",
                      work.viewEyes, work.applyEyes, work.colorEyes, static_cast<unsigned>(stateRestored));
        Log(message);
    }
    if (hasColor && !work.scene.rightOwnerReady && FirstReport(Stage::RightOwner)) {
        Log("Katana dual-view world color ready. Waiting for the original right camera resource.");
    }
    const bool hasWorldView = work.scene.scene && work.base.surface && stateRestored && (work.viewEyes & 1);
    if (hasWorldView) {
        PrepareKatanaNativeScene(work.scene.scene);
        SetKatanaStereoScene(work.scene.rightOwnerReady ? work.scene.scene : nullptr);
    } else if (work.scene.scene || !work.worldPackage) {
        PrepareKatanaNativeScene(nullptr);
        SetKatanaStereoScene(nullptr);
    }
    if (hasColor && !reportedColor.exchange(true)) {
        Log("Matched Katana's final full-view color pass to its native world scene package.");
    }
    SyncKatanaXrResolution(work.context);
    work = {};
}

constexpr std::uint8_t kBeginSceneExecuteBytes[]{
    0x4c, 0x8b, 0xdc, 0x55, 0x53, 0x56, 0x57, 0x41, 0x55,
    0x49, 0x8d, 0x6b, 0xb8, 0x48, 0x81, 0xec, 0x20, 0x01,
};
constexpr std::uint8_t kEndSceneExecuteBytes[]{
    0xc1, 0xe8, 0x18, 0xa8, 0x01, 0x74, 0x49, 0x45, 0x8b, 0x9a, 0xc0, 0x81, 0x16, 0x00,
};
constexpr std::uint8_t kAfterApply[]{0x45, 0x84, 0xed, 0x74, 0x40, 0x49, 0x8b, 0x8f, 0xf0, 0x00, 0x00, 0x00};
constexpr std::uint8_t kLeave[]{0x4c, 0x8b, 0x7c, 0x24, 0x40, 0x4c, 0x8b, 0x74, 0x24, 0x48};

constexpr std::array kPassSites{
    Site{0x1fd6670, kBeginSceneExecuteBytes, &BeforeBeginScene},
    Site{0x1fd718a, kEndSceneExecuteBytes, &BeforeEndScene},
    Site{0x1c54c07, kAfterApply, &AfterWorldNode},
    Site{0x1ca1009, kLeave, &LeaveWrapper},
};

}  // namespace

std::span<const Site> GetKatanaStockStereoPassSites() noexcept {
    return kPassSites;
}

}  // namespace dwvr::stock_stereo_detail
