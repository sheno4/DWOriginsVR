#include "katana_stock_stereo.hpp"

#include "katana_dlss_stereo.hpp"
#include "katana_eye_adaptation_parity.hpp"
#include "katana_eye_bindings.hpp"
#include "katana_eye_capture.hpp"
#include "katana_flash_probe.hpp"
#include "katana_stereo.hpp"
#include "katana_stereo_state.hpp"
#include "katana_stereo_ui.hpp"
#include "katana_xr_resolution.hpp"
#include "log.hpp"
#include "mod.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <memory>
#include <span>
#include <vector>

namespace dwvr {

namespace {

using namespace stock_stereo_detail;

constexpr std::uint32_t kBattleTask = 0xbd13a52e;
constexpr std::uint32_t kBattleGraph = 0x8698a511;
constexpr std::uint32_t kDualViewGraph = 0x4c54a89c;
constexpr std::uint32_t kReducedBattleGraph = 0x024496ee;
constexpr std::uint32_t kGraphRoot = 0x102e0433;
constexpr std::uint32_t kRenderGraphClass = 0xc10c91f9;
constexpr std::uint32_t kDualViewNode = 0x65055a15;
constexpr std::uint32_t kBattleViewSetting = 0xaade9a8c;
constexpr std::uint32_t kViewSettingClass = 0x5f0a8446;
constexpr std::uint32_t kBattleWaterPass = 0xe45567d8;
constexpr std::uint32_t kWaterPassClass = 0x1872e683;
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
constexpr std::uint32_t kNatureSkyClass = 0x1709f9d7;
constexpr std::size_t kAuthoredViewTable = 0x2f945e8;
constexpr std::size_t kDrsRect = 0x1e88;
constexpr std::size_t kViewport = 0x1e9c;
constexpr float kKatanaUnitsPerMeter = static_cast<float>(DWORIGINSVR_KATANA_UNITS_PER_METRE);
constexpr std::size_t kClearColorValue = 0x1fd80e0;
constexpr std::size_t kChildStack = 0xd0;
constexpr std::size_t kFileNodeEntrySize = 0x10;
constexpr std::uint64_t kFileNodeMagic = 0x303030304b474e49;

// The file provider preserves the _RGK header and the original node bytes.
// Match the wrapper asset and its RenderGraph record before changing a
// factory-local property. Both resource instances are still owned by Katana.
constexpr std::uint8_t kWrapperHeader[]{
    0x5f, 0x52, 0x47, 0x4b, 0x30, 0x30, 0x30, 0x30, 0x20, 0x00, 0x00, 0x00, 0x0e, 0x00, 0x00, 0x00,
    0x08, 0x00, 0x00, 0x00, 0xb1, 0x31, 0x0c, 0xde, 0x00, 0x00, 0x00, 0x00, 0x2c, 0x05, 0x00, 0x00,
};
constexpr std::uint8_t kWrapperChildRecord[]{
    0x49, 0x4e, 0x47, 0x4b, 0x30, 0x30, 0x30, 0x30, 0x44, 0x00, 0x00, 0x00, 0x15, 0x5a, 0x05, 0x65,
    0xf9, 0x91, 0x0c, 0xc1, 0x00, 0x00, 0x00, 0x00, 0x02, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00,
    0x02, 0x00, 0x00, 0x00, 0x05, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x90, 0x50, 0xa9, 0x20,
    0x05, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0xed, 0x26, 0x09, 0x17, 0xee, 0x96, 0x44, 0x02,
    0xff, 0xff, 0xff, 0xff,
};

std::atomic<bool> reportedSelection{};
std::atomic<bool> reportedColor{};

bool IsNode(const void* record, const void* instance, std::uint32_t id, std::uint32_t type) noexcept {
    if (!record || Read<const void*>(record, 0x30) != instance) {
        return false;
    }
    const auto* headerRef = Read<const void*>(record, 0x20);
    const auto* header = headerRef ? Read<const void*>(headerRef) : nullptr;
    return header && Read<std::uint32_t>(header, 0x0c) == id && Read<std::uint32_t>(header, 0x10) == type;
}

bool IsNodeClass(const void* record, const void* instance, std::uint32_t type) noexcept {
    if (!record || Read<const void*>(record, 0x30) != instance) {
        return false;
    }
    const auto* headerRef = Read<const void*>(record, 0x20);
    const auto* header = headerRef ? Read<const void*>(headerRef) : nullptr;
    return header && Read<std::uint32_t>(header, 0x10) == type;
}

bool IsDualViewRoot(const void* manager, const void* instance) noexcept {
    const auto* resource = Read<const void*>(manager, 0x120);
    const auto* graph = resource ? Read<const void*>(resource, 0x20) : nullptr;
    const auto* root = graph ? Read<const void*>(graph) : nullptr;
    if (!IsNode(root, nullptr, kGraphRoot, 0)) {
        return false;
    }
    const auto* firstNode = Read<const void*>(root, 0x38);
    return IsNode(firstNode, instance, kDualViewNode, kRenderGraphClass);
}

bool IsOriginalBattleChild(const void* graph) noexcept {
    const auto* root = Read<const void*>(graph);
    if (!IsNode(root, nullptr, kGraphRoot, 0)) {
        return false;
    }
    const auto* fileNodes = Read<const std::byte*>(root, 0x20);
    if (!fileNodes || Read<std::uint32_t>(fileNodes, 8) != 0) {
        return false;
    }
    // The provider keeps one descriptor for every serialized node, even
    // when it filters that node out of the executable chain. In particular
    // it skips the water record (0xe45567d8) that distinguishes the full asset.
    const auto* settings = fileNodes + kFileNodeEntrySize;
    const auto* water = settings + kFileNodeEntrySize;
    const auto* settingsHeader = Read<const void*>(settings);
    const auto* waterHeader = Read<const void*>(water);
    return Read<std::uint32_t>(settings, 8) == 1 && Read<std::uint32_t>(water, 8) == 2 &&
           settingsHeader && Read<std::uint64_t>(settingsHeader) == kFileNodeMagic &&
           Read<std::uint32_t>(settingsHeader, 0x0c) == kBattleViewSetting &&
           Read<std::uint32_t>(settingsHeader, 0x10) == kViewSettingClass &&
           waterHeader && Read<std::uint64_t>(waterHeader) == kFileNodeMagic &&
           Read<std::uint32_t>(waterHeader, 0x0c) == kBattleWaterPass &&
           Read<std::uint32_t>(waterHeader, 0x10) == kWaterPassClass;
}

bool IsFullView(const void* view) noexcept {
    constexpr std::array full{0.0f, 0.0f, 1.0f, 1.0f};
    return view && Read<std::array<float, 4>>(view, kViewport) == full;
}

bool IsDefaultSdrColor(const void* context, const void* writer, const void* surface) noexcept {
    return Read<std::uint8_t>(writer, 0x4378) == 0 && Read<const void*>(writer, 0x47a8) == nullptr &&
           Read<const void*>(context, 0xb8) == nullptr &&
           Read<std::uint32_t>(surface, 0x48) > 0 && Read<std::uint32_t>(surface, 0x4c) > 0;
}

void SelectGraph(SafetyHookContext& ctx) noexcept {
    if (ready.load(std::memory_order_acquire) && static_cast<std::uint32_t>(ctx.rdx) == kBattleTask &&
        static_cast<std::uint32_t>(ctx.r8) == kBattleGraph) {
        ctx.r8 = kDualViewGraph;
        if (!reportedSelection.exchange(true)) {
            Log("Native stereo requested Katana's two-view wrapper for the original battle graph.");
        }
    }
}

bool IsBattleWrapperFactory(const SafetyHookContext& ctx) noexcept {
    if (ReadAt<const void*>(ctx.rbp + 0x57) != gameImage + 0x1922fc0) {
        return false;
    }
    const auto nodeFrame = ReadAt<std::uintptr_t>(ctx.rbp + 0x4f);
    if (!nodeFrame || ReadAt<const void*>(nodeFrame + 0x68) != gameImage + 0x918a90) {
        return false;
    }
    const auto* file = ReadAt<const void*>(nodeFrame + 0x40);
    if (!file || std::memcmp(file, kWrapperHeader, sizeof(kWrapperHeader)) != 0) {
        return false;
    }
    const auto* table = Read<const std::byte*>(file, 0x20);
    const auto* record = ReadAt<const void*>(nodeFrame + 0x90);
    if (!table || record != table + 0x10 || Read<std::uint32_t>(record, 8) != 1) {
        return false;
    }
    const auto* node = Read<const void*>(record);
    return node && std::memcmp(node, kWrapperChildRecord, sizeof(kWrapperChildRecord)) == 0;
}

void LoadBattleChildren(SafetyHookContext& ctx) noexcept {
    if (ready.load(std::memory_order_acquire) && static_cast<std::uint32_t>(ctx.rax) == 2 &&
        ReadAt<std::uint32_t>(ctx.rbp - 0x2d) == kReducedBattleGraph &&
        ReadAt<std::uint32_t>(ctx.rbp - 0x31) == UINT32_MAX && IsBattleWrapperFactory(ctx)) {
        std::memcpy(reinterpret_cast<void*>(ctx.rbp - 0x2d), &kBattleGraph, sizeof(kBattleGraph));
        if (FirstReport(Stage::BattleChildren)) {
            Log("Katana will load the original battle graph in both native child instances.");
        }
    }
}

void TrackRightBattleChild(SafetyHookContext& ctx) noexcept {
    if (ready.load(std::memory_order_acquire) && ctx.rax && ctx.r12 == ctx.rbp - 9 && ctx.r14 == 1 &&
        ctx.r15 == reinterpret_cast<std::uintptr_t>(gameImage + kAuthoredViewTable + sizeof(std::uint32_t)) &&
        ReadAt<std::uint32_t>(ctx.rbp - 0x2d) == kBattleGraph && IsBattleWrapperFactory(ctx)) {
        TrackKatanaRightGraph(reinterpret_cast<const void*>(ctx.rax));
    }
}

void GuardRightChild(SafetyHookContext& ctx) noexcept {
    if (!ready.load(std::memory_order_acquire) ||
        ctx.r14 != reinterpret_cast<std::uintptr_t>(gameImage + kAuthoredViewTable + sizeof(std::uint32_t)) ||
        static_cast<std::uint32_t>(ctx.rsi) != kKatanaStereoRightSlot) {
        return;
    }
    auto& work = recording;
    if (ctx.rsp != work.stack || reinterpret_cast<const void*>(ctx.r13) != work.context ||
        reinterpret_cast<const void*>(ctx.r12) != work.package) {
        return;
    }
    if (work.pair && work.slot == 0) {
        ClearKatanaStereoUiPass();
        if (work.colorEyes == 0) {
            CaptureKatanaStereoEyeColor(work, 0u);
        }
    }
    if (work.pair && work.colorEyes == 1 &&
        View(work.scene.package, kKatanaStereoRightSlot) == work.pair->views[1]) {
        const auto readRenderer = [](const std::byte* view) noexcept -> const std::byte* {
            const auto* wrapper = view ? Read<const void*>(view, 0x3d38) : nullptr;
            const auto* holder = wrapper ? Read<const void*>(wrapper, 0x20) : nullptr;
            return holder ? Read<const std::byte*>(holder, 0) : nullptr;
        };
        // Follow the same ownership chain as the native World View accessor.
        // A null renderer takes the original no-shadow path; WorldShadowRenderer
        // must own its cascade bounds, and any other shadow renderer type must
        // match the primary eye's live renderer class.
        const auto* leftRenderer = readRenderer(work.pair->views[0]);
        const auto* rightRenderer = readRenderer(work.pair->views[1]);
        bool compatible = !rightRenderer;
        if (rightRenderer) {
            const auto* vtable = Read<const void*>(rightRenderer, 0);
            if (vtable == gameImage + kWorldShadowRendererVtable) {
                compatible = Read<const void*>(rightRenderer, 0xca0) == rightRenderer + 0x250;
            } else {
                compatible = leftRenderer != nullptr && vtable == Read<const void*>(leftRenderer, 0);
            }
        }
        if (compatible) {
            return;
        }
        if (FirstReport(Stage::ShadowBounds)) {
            Log("Katana skipped a stereo eye pair with incompatible right shadow bounds.");
        }
    }
    // The native wrapper skips out-of-range entries before dereferencing a view.
    ctx.rsi = 32;
}

void EnterChild(SafetyHookContext& ctx) noexcept {
    if (!ready.load(std::memory_order_acquire) || !ctx.r13 || !ctx.r12 || !ctx.rbp || !ctx.rbx) {
        return;
    }
    const auto* renderContext = reinterpret_cast<const void*>(ctx.r13);
    const auto* manager = reinterpret_cast<const void*>(ctx.rbp);
    const auto* package = reinterpret_cast<const void*>(ctx.r12);
    const auto* graph = ReadAt<const void*>(ctx.rbx + 0x20);
    const auto slot = Read<std::uint32_t>(renderContext, 0x788);
    const auto childMembers = ReadAt<std::uintptr_t>(ctx.rsp + 0x30);
    if (!graph || childMembers < 0x18 ||
        !IsDualViewRoot(manager, reinterpret_cast<const void*>(childMembers - 0x18))) {
        return;
    }
    auto* writer = Read<void*>(renderContext, kWriter);
    const auto activeColor = GetColorBinding(writer);
    const bool originalBattle = IsOriginalBattleChild(graph);
    if (slot == kNestedView) {
        if (FirstReport(Stage::Graph)) {
            Log("Katana is executing the authored dual-view render graph.");
        }
        recording = {};
        recording.stack = ctx.rsp;
        recording.context = renderContext;
        recording.package = package;
        recording.graph = graph;
        recording.writer = writer;
        recording.entryDepth = activeColor ? activeColor->depth : 0;
        if (!originalBattle) {
            if (FirstReport(Stage::MissingBattleChild)) {
                Log("Katana could not identify the original battle graph in the stereo wrapper.");
            }
            return;
        }
        if (const auto frame = TakeKatanaScenePackage(manager, package)) {
            recording.scene = *frame;
        }
        const auto* left = View(package, 0);
        recording.worldPackage =
            left && IsKatanaGameplayDepthRange(Read<float>(left, 0x140), Read<float>(left, 0x144));
        if (!recording.scene.scene) {
            if (recording.worldPackage && FirstReport(Stage::Scene)) {
                Log("Katana dual-view world draw has no matching native view job package.");
            }
            return;
        }
        const bool fullView = IsFullView(left);
        if (!activeColor || !fullView || !IsDefaultSdrColor(renderContext, writer, activeColor->surface)) {
            if (FirstReport(Stage::ColorTarget)) {
                char message[238]{};
                std::snprintf(message, sizeof(message),
                              "Katana dual-view color target rejected: set=%u full=%u hdr=%u override=%u "
                              "intermediate=%u target=%ux%u context=%ux%u.",
                              static_cast<unsigned>(activeColor.has_value()), static_cast<unsigned>(fullView),
                              writer ? static_cast<unsigned>(Read<std::uint8_t>(writer, 0x4378)) : 0u,
                              static_cast<unsigned>(writer && Read<const void*>(writer, 0x47a8)),
                              static_cast<unsigned>(Read<const void*>(renderContext, 0xb8) != nullptr),
                              activeColor ? Read<std::uint32_t>(activeColor->surface, 0x48) : 0u,
                              activeColor ? Read<std::uint32_t>(activeColor->surface, 0x4c) : 0u,
                              Read<std::uint32_t>(renderContext, 0x778), Read<std::uint32_t>(renderContext, 0x77c));
                Log(message);
            }
            return;
        }
        recording.base = *activeColor;
        auto pair = ClaimKatanaStereoViews(recording.scene);
        if (pair && pair->views[0] == View(package, 0) &&
            pair->views[1] == View(package, kKatanaStereoRightSlot) &&
            IsFullView(pair->views[1]) && BeginKatanaEyeCapture(*pair)) {
            recording.pair = pair;
            recording.flashProbeActive =
                BeginKatanaFlashProbeFrame(*pair, GetKatanaNativeViewStats().monoSkippedRight);
        }
        return;
    }

    if (originalBattle && slot == (kNestedView | kKatanaStereoRightSlot) && ctx.rsp == recording.stack &&
        renderContext == recording.context && package == recording.scene.package &&
        graph != recording.graph && recording.slot == 0) {
        // Fallback if a non-standard graph skipped #331/#334 on the left eye.
        ClearKatanaStereoUiPass();
        if (recording.colorEyes == 0) {
            CaptureKatanaStereoEyeColor(recording, 0u);
        }
        const auto postFlushColor = GetColorBinding(writer);
        if (recording.colorEyes == 1 && recording.pair && postFlushColor &&
            postFlushColor->depth == recording.base.depth && postFlushColor->surface == recording.base.surface) {
            recording.slot = kKatanaStereoRightSlot;
            recording.rightGraphOwner = reinterpret_cast<const void*>(ctx.rbx);
            recording.worldDepthStackIndex = -1;
            recording.worldDepthColorSurface = nullptr;
            recording.worldDepthSurface = nullptr;
        }
    }
}

void ObserveWorldView(SafetyHookContext& ctx) noexcept {
    auto& work = recording;
    if (!work.base.surface || reinterpret_cast<const void*>(ctx.r12) != work.context ||
        reinterpret_cast<const void*>(ctx.r14) != work.scene.package ||
        static_cast<std::uint32_t>(ctx.r15) != work.slot ||
        Read<std::uint32_t>(work.context, 0x788) != (kNestedView | work.slot)) {
        return;
    }
    // The native View has accepted this view after checking its render data.
    const auto eye = work.slot == kKatanaStereoRightSlot ? 1u : 0u;
    const auto* view = reinterpret_cast<const void*>(ctx.rdx);
    const auto* expected = work.pair ? work.pair->views[eye] : View(work.scene.package, work.slot);
    if (view && view == expected) {
        work.viewEyes |= 1u << eye;
        if (work.flashProbeActive) {
            work.flashProbeCpu[eye].viewAccepted = 1u;
        }
    }
}

void ObserveApplyView(SafetyHookContext& ctx) noexcept {
    auto& work = recording;
    if (!work.base.surface || !ctx.rdx || reinterpret_cast<const void*>(ctx.r13) != work.context ||
        reinterpret_cast<const void*>(ctx.rsi) != work.scene.package ||
        reinterpret_cast<const void*>(ctx.r15) != work.writer ||
        Read<std::uint32_t>(work.context, 0x788) != (kNestedView | work.slot) ||
        ReadAt<std::uint32_t>(ctx.rbp - 0x78) != work.slot) {
        return;
    }
    // Native Apply is about to copy this exact submitted view into its
    // local postprocess input. Its material subpasses may be offscreen.
    const auto eye = work.slot == kKatanaStereoRightSlot ? 1u : 0u;
    const auto* expected = work.pair ? work.pair->views[eye] : View(work.scene.package, work.slot);
    if (reinterpret_cast<const void*>(ctx.rdx) == expected) {
        work.applyEyes |= 1u << eye;
        if (work.pair && ctx.rbp) {
            constexpr std::size_t kApplyDeltaTimeOffset = 0x8c;
            if (eye == 0u) {
                const float dt = ReadAt<float>(ctx.rbp + kApplyDeltaTimeOffset);
                if (std::isfinite(dt) && dt >= 0.0f) {
                    work.primaryApplyDeltaTime = dt;
                }
            } else if (work.primaryApplyDeltaTime) {
                const float dt = *work.primaryApplyDeltaTime;
                std::memcpy(reinterpret_cast<void*>(ctx.rbp + kApplyDeltaTimeOffset), &dt, sizeof(dt));
            }
            if (work.flashProbeActive) {
                work.flashProbeCpu[eye].applyEntered = 1u;
                work.flashProbeCpu[eye].applyDeltaTime = ReadAt<float>(ctx.rbp + kApplyDeltaTimeOffset);
            }
        }
    }
}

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
    if (work.flashProbeActive && current->colorSurface) {
        MarkKatanaFlashProbeBoundColor(work.pair->frameSerial, eye, FlashProbeStage::P0b_PreEndScene,
                                       work.writer, current->colorSurface);
    }
    work.worldDepthStackIndex = -1;
    work.worldDepthColorSurface = nullptr;
    work.worldDepthSurface = nullptr;

    if ((work.depthEyes & (1u << eye)) != 0u) {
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

void ObserveDlssViewport(std::uintptr_t viewport) noexcept {
    auto& work = recording;
    if (work.pair && work.colorEyes < work.dlssViewports.size() && (work.applyEyes & (1u << work.colorEyes))) {
        // These native wrappers pass a 40-byte Streamline ViewportHandle.
        // Its integer value follows the 32-byte BaseStructure.
        work.dlssViewports[work.colorEyes] = ReadAt<std::uint32_t>(viewport + 0x20);
    }
}

void ObserveDlssEvaluation(SafetyHookContext& ctx) noexcept {
    ObserveDlssViewport(ctx.rsp + 0x38);
}

void CompleteWorldColorClear(const void* record, const void* instance, bool& executed) noexcept {
    auto& work = recording;
    if (!IsStereoPass(reinterpret_cast<std::uintptr_t>(work.context),
                      reinterpret_cast<std::uintptr_t>(work.scene.package), work.slot)) {
        return;
    }
    if (IsNode(record, instance, kWorldColorBegin, kBeginSceneClass)) {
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
    if (work.flashProbeActive && IsNode(record, instance, kWorldColorClear, kClearSceneClass)) {
        const auto curEye = work.slot == kKatanaStereoRightSlot ? 1u : 0u;
        work.flashProbeCpu[curEye].checkSkip780 =
            static_cast<std::int32_t>(Read<std::uint32_t>(work.context, 0x780));
        if (executed) {
            work.flashProbeCpu[curEye].sceneClearState = 1u;
        }
    }
    if (work.slot != kKatanaStereoRightSlot || !IsNode(record, instance, kWorldColorClear, kClearSceneClass)) {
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
        if (work.flashProbeActive) {
            work.flashProbeCpu[1].sceneClearState = 3u;
        }
        return;
    }
    const auto depth = Read<std::int32_t>(work.context, 0x820);
    if (depth < 1 || depth > 32 ||
        Read<std::uint32_t>(work.context, 0x834 + (static_cast<std::size_t>(depth) - 1) * 4) != 0) {
        if (work.flashProbeActive) {
            work.flashProbeCpu[1].sceneClearState = 3u;
        }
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
    if (work.flashProbeActive) {
        work.flashProbeCpu[1].sceneClearState = executed ? 2u : 3u;
    }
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
    if (IsNode(record, instance, kHdrOutputEndNode, kHdrOutputClass)) {
        // Clear [renderCtx+0xB8] once #331 HdrOutput Mode=3 pops back to entry depth
        // (even on warmup/non-world frames where work.base.surface is null) so the
        // outer 0x4c54a89c wrapper's trailing Mode=3 never double-pops.
        const auto color = GetColorBinding(work.writer);
        const auto baseDepth = work.base.surface ? work.base.depth : work.entryDepth;
        if (color && color->depth <= baseDepth && Read<const void*>(work.context, 0xb8) != nullptr) {
            constexpr std::uintptr_t kNullPtr = 0;
            std::memcpy(static_cast<std::byte*>(const_cast<void*>(work.context)) + 0xb8, &kNullPtr, sizeof(kNullPtr));
        }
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

    if (IsNodeClass(record, instance, kUiNodeClass)) {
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
        if (IsNode(record, instance, kGbufferBegin, kBeginSceneClass)) {
            if (checkBeginScenePushed() &&
                reinterpret_cast<Clear>(gameImage + kClearBindings)(work.context, 0x0f, 0x00000000u, 1.0f, 0) &&
                FirstReport(Stage::RightGbufferCleared)) {
                Log("Katana cleared shared GBuffer MRTs before drawing the native right eye.");
            }
            return;
        }
        if (IsNode(record, instance, kDirectOcclusionBegin, kBeginSceneClass)) {
            if (checkBeginScenePushed()) {
                // Clear shared DirectOcclusion (0x521c7ded:3) to (1,1,1,1) unoccluded
                // because DeferredIndirectPass only writes Alpha and SDF is skipped.
                if (work.flashProbeActive) {
                    work.flashProbeCpu[1].directOccCleared = 1u;
                }
                if (reinterpret_cast<Clear>(gameImage + kClearBindings)(work.context, 0x0f, 0xffffffffu, 1.0f, 0) &&
                    FirstReport(Stage::RightDirectOcclusionCleared)) {
                    Log("Katana cleared shared DirectOcclusion before right-eye indirect lighting.");
                }
            } else {
                if (work.flashProbeActive) {
                    work.flashProbeCpu[1].directOccCleared = 2u;
                }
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
    if (work.flashProbeActive && work.pair && work.worldDepthColorSurface &&
        IsNodeClass(record, instance, kNatureSkyClass)) {
        MarkKatanaFlashProbeBoundColor(work.pair->frameSerial, eye, FlashProbeStage::P0a_PostSky,
                                       work.writer, work.worldDepthColorSurface);
    }
    if (IsNode(record, instance, kMainUiNode, kUiNodeClass)) {
        // Ensure pure eye capture ran even on any graph without #331 HdrOutput Mode=3.
        if (work.colorEyes == eye) {
            CaptureKatanaStereoEyeColor(work, eye);
        }
        return;
    }

    if (work.flashProbeActive && work.pair && IsNode(record, instance, kWorldApply, kApplyClass)) {
        work.flashProbeCpu[eye].applyExecuted = executed ? 1u : 0u;
        const auto curColor = GetColorBinding(work.writer);
        work.flashProbeCpu[eye].postApplySurface = curColor ? curColor->surface : nullptr;
        MarkKatanaFlashProbeBoundColor(work.pair->frameSerial, eye, FlashProbeStage::P5b_PostApplyRt,
                                       work.writer, curColor ? curColor->surface : nullptr);
    }
    if (!executed || !IsNode(record, instance, kWorldApply, kApplyClass)) {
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
    const auto currentEye = work.slot == kKatanaStereoRightSlot ? 1u : 0u;
    if (work.colorEyes == currentEye) {
        CaptureKatanaStereoEyeColor(work, currentEye);
    }
    const auto activeColor = GetColorBinding(work.writer);
    const bool stateRestored = activeColor && activeColor->depth == work.base.depth &&
                               activeColor->surface == work.base.surface;
    if (work.flashProbeActive && work.pair) {
        const auto worldEntries = [](const std::byte* view) {
            if (!view) return 0u;
            const auto count = Read<std::int32_t>(view, 0x3a9c);
            return count >= 0 ? static_cast<std::uint32_t>(count) :
                                std::min(static_cast<std::uint32_t>(~count), Read<std::uint32_t>(view, 0x3a98));
        };
        for (std::uint32_t e = 0; e < 2u; ++e) {
            auto& cpu = work.flashProbeCpu[e];
            cpu.eye = e;
            cpu.slot = e == 0u ? 0u : kKatanaStereoRightSlot;
            cpu.scene = work.pair->scene;
            cpu.package = work.pair->package;
            cpu.skyResult = work.skyResults[e];
            cpu.cloudPhase = work.cloudSamples.inputs[e]
                                 ? static_cast<std::int32_t>(work.cloudSamples.inputs[e]->phase)
                                 : -1;
            cpu.worldEntries = worldEntries(work.pair->views[e]);
            cpu.primaryLum = work.primaryLuminance.value_or(-1.0f);
            cpu.primaryExpScale = work.primaryExposureScale.value_or(-1.0f);
            cpu.applyExpMult = work.primaryApplyExposure.value_or(-1.0f);
            cpu.toneMapScale = work.primaryToneMapScale.value_or(-1.0f);
            CommitKatanaFlashProbeCpu(work.pair->frameSerial, cpu);
        }
        EndKatanaFlashProbeRecording(work.pair->frameSerial);
    }
    ReportKatanaStereoLeave(work, stateRestored);
    const bool hasColor = work.colorEyes != 0 && stateRestored;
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

constexpr std::uint8_t kSelectA[]{
    0x44, 0x89, 0x74, 0x24, 0x30, 0x44, 0x88, 0x74, 0x24, 0x28, 0x44, 0x88, 0x74, 0x24, 0x20,
};
constexpr std::uint8_t kSelectB[]{0xe8, 0x12, 0x6e, 0xb7, 0x00, 0x48, 0x8b, 0x9c, 0x24};
constexpr std::uint8_t kLoadChildren[]{0x33, 0xc0, 0x48, 0x89, 0x45, 0xf7, 0x44, 0x8b, 0x45, 0xd3};
constexpr std::uint8_t kGraphFactoryFrame[]{
    0x48, 0x8b, 0xc4, 0x48, 0x89, 0x50, 0x10, 0x55, 0x41, 0x54, 0x41, 0x55, 0x41, 0x56, 0x41, 0x57,
    0x48, 0x8d, 0x68, 0xa9, 0x48, 0x81, 0xec, 0x90, 0x00, 0x00, 0x00,
};
constexpr std::uint8_t kNodeFactoryFrame[]{
    0x40, 0x55, 0x41, 0x54, 0x41, 0x55, 0x41, 0x56, 0x41, 0x57, 0x48, 0x83, 0xec, 0x70,
    0x48, 0x8d, 0x6c, 0x24, 0x30,
};
constexpr std::uint8_t kGraphProviderNodeCall[]{0xe8, 0x50, 0xa3, 0x00, 0x01, 0x48, 0x8b, 0x08};
constexpr std::uint8_t kEnter[]{0x4d, 0x8b, 0xcc, 0x48, 0x8b, 0x43, 0x20, 0x48, 0x8b, 0xd5};
constexpr std::uint8_t kGuardRight[]{0x83, 0xfe, 0x20, 0x0f, 0x83, 0x1c, 0x01, 0x00, 0x00};
constexpr std::uint8_t kShadowAccessor[]{0x48, 0x8b, 0x81, 0x38, 0x3d, 0x00, 0x00, 0x48, 0x85, 0xc0,
                                         0x74, 0x09, 0x48, 0x8b, 0x40, 0x20, 0x48, 0x85, 0xc0, 0x75, 0x03,
                                         0x33, 0xc0, 0xc3, 0x48, 0x8b, 0x00, 0xc3};
constexpr std::uint8_t kShadowVtableStore[]{0x48, 0x8d, 0x05, 0x59, 0x82, 0x73, 0x02, 0x48, 0x89, 0x07};
constexpr std::uint8_t kShadowBoundsStore[]{0x48, 0x8d, 0x86, 0x50, 0x02, 0x00, 0x00,
                                            0xc7, 0x86, 0x90, 0x0c, 0x00, 0x00, 0x02, 0x00, 0x00, 0x00,
                                            0x8b, 0x8e, 0x90, 0x0c, 0x00, 0x00,
                                            0x48, 0x89, 0x86, 0xa0, 0x0c, 0x00, 0x00};
constexpr std::uint8_t kWorldView[]{0x48, 0x89, 0x9c, 0x24, 0xb0, 0x0b, 0x00, 0x00, 0x33, 0xc0};
constexpr std::uint8_t kClearColorValueBytes[]{0x48, 0x85, 0xd2, 0x74, 0x3a, 0xf6, 0x41, 0x28, 0x02};
constexpr std::uint8_t kClearBindingsBytes[]{0x48, 0x83, 0xec, 0x38, 0x48, 0x8b, 0x49, 0x20, 0x45, 0x8b, 0xd0};
constexpr std::uint8_t kWriterSetViewportBytes[]{0x48, 0x83, 0xec, 0x18, 0x48, 0x63, 0x81, 0x9c, 0x29, 0x00, 0x00, 0x4c};
constexpr std::uint8_t kWriterSetScissorRectBytes[]{0x48, 0x63, 0x81, 0x9c, 0x29, 0x00, 0x00, 0x4c, 0x8b, 0xc1, 0x85, 0xc0};
constexpr std::uint8_t kWriterRingFlushBytes[]{0x40, 0x53, 0x56, 0x57, 0x48, 0x83, 0xec, 0x30, 0x48, 0x8b, 0xb1, 0x78};
constexpr std::uint8_t kPushColorBindingBytes[]{0x48, 0x89, 0x5c, 0x24, 0x08, 0x57, 0x48, 0x83, 0xec, 0x30};
constexpr std::uint8_t kCopyColorBindingBytes[]{0x48, 0x83, 0xec, 0x38, 0x48, 0x8b, 0x05, 0x0d, 0x1a, 0x96, 0x01};
constexpr std::uint8_t kPopColorBindingBytes[]{0x4c, 0x63, 0x81, 0x9c, 0x29, 0x00, 0x00, 0x44, 0x8b, 0xca};
constexpr std::uint8_t kDlssEvaluation[]{0x48, 0x8b, 0x93, 0x80, 0x00, 0x00, 0x00};
constexpr std::uint8_t kRightBattleChild[]{0x49, 0x89, 0x04, 0x24, 0x48, 0x85, 0xc0};
constexpr std::uint8_t kBeginSceneExecuteBytes[]{
    0x4c, 0x8b, 0xdc, 0x55, 0x53, 0x56, 0x57, 0x41, 0x55,
    0x49, 0x8d, 0x6b, 0xb8, 0x48, 0x81, 0xec, 0x20, 0x01,
};
constexpr std::uint8_t kEndSceneExecuteBytes[]{
    0xc1, 0xe8, 0x18, 0xa8, 0x01, 0x74, 0x49, 0x45, 0x8b, 0x9a, 0xc0, 0x81, 0x16, 0x00,
};
constexpr std::uint8_t kApplyView[]{
    0x48, 0x8d, 0x8d, 0x80, 0x02, 0x00, 0x00, 0xe8, 0xa9, 0x0e, 0xa0, 0xfe, 0xb1, 0x01, 0xeb, 0x02,
};
constexpr std::uint8_t kAfterApply[]{0x45, 0x84, 0xed, 0x74, 0x40, 0x49, 0x8b, 0x8f, 0xf0, 0x00, 0x00, 0x00};
constexpr std::uint8_t kLeave[]{0x4c, 0x8b, 0x7c, 0x24, 0x40, 0x4c, 0x8b, 0x74, 0x24, 0x48};

constexpr std::array kCoreSites{
    Site{0x1ca0ed3, kGuardRight, &GuardRightChild},
    Site{0x1ca0fb7, kEnter, &EnterChild},
    Site{0x1f9f135, kWorldView, &ObserveWorldView},
    Site{0x1fcf6eb, kApplyView, &ObserveApplyView},
    Site{0x1fd6670, kBeginSceneExecuteBytes, &BeforeBeginScene},
    Site{0x1fd718a, kEndSceneExecuteBytes, &BeforeEndScene},
    Site{0x1c54c07, kAfterApply, &AfterWorldNode},
    Site{0x1ca1009, kLeave, &LeaveWrapper},
    Site{0x7add8c, kLoadChildren, &LoadBattleChildren},
    Site{0x7ade2e, kRightBattleChild, &TrackRightBattleChild},
};
constexpr std::array kSelectSites{
    Site{0x18e76c0, kSelectA, &SelectGraph},
    Site{0xd8f909, kSelectB, &SelectGraph},
};
constexpr std::array kDlssSites{
    Site{0x18a0c5d, kDlssEvaluation, &ObserveDlssEvaluation},
};

}  // namespace

bool InstallKatanaStockStereoGraph(HMODULE game) noexcept {
    if (!game || ready.load(std::memory_order_acquire)) {
        return false;
    }
    const auto skySites = GetKatanaStereoSkySites();
    const auto shadowFxSites = GetKatanaStereoShadowFxSites();
    const auto exposureFxSites = GetKatanaStereoExposureFxSites();
    const auto waterFxSites = GetKatanaStereoWaterFxSites();
    const auto uiSites = GetKatanaStereoUiSites();
    const auto uiOverheadSites = GetKatanaStereoUiOverheadSites();
    const auto uiPacketSites = GetKatanaStereoUiPacketSites();
    const auto uiSslSites = GetKatanaStereoUiSslSites();
    const std::array<std::span<const Site>, 10> siteGroups{
        std::span{kCoreSites}, skySites, shadowFxSites, exposureFxSites, waterFxSites,
        uiSites, uiOverheadSites, uiPacketSites, uiSslSites, std::span{kSelectSites},
    };
    auto* image = reinterpret_cast<std::byte*>(game);
    constexpr std::array<std::uint32_t, 2> authoredViews{0, kKatanaStereoRightSlot};
    if (std::memcmp(image + kAuthoredViewTable, authoredViews.data(), sizeof(authoredViews)) != 0) {
        Log("Native dual-view graph capture skipped due to a different view-slot table.");
        return false;
    }
    if (std::memcmp(image + 0x7add10, kGraphFactoryFrame, sizeof(kGraphFactoryFrame)) != 0 ||
        std::memcmp(image + 0x1922de0, kNodeFactoryFrame, sizeof(kNodeFactoryFrame)) != 0 ||
        std::memcmp(image + 0x918a8b, kGraphProviderNodeCall, sizeof(kGraphProviderNodeCall)) != 0) {
        Log("Native battle graph capture skipped due to different factory frames.");
        return false;
    }
    if (std::memcmp(image + 0x1cf9250, kShadowAccessor, sizeof(kShadowAccessor)) != 0 ||
        std::memcmp(image + 0xcb6f08, kShadowVtableStore, sizeof(kShadowVtableStore)) != 0 ||
        std::memcmp(image + 0x23584bc, kShadowBoundsStore, sizeof(kShadowBoundsStore)) != 0) {
        Log("Native dual-view graph capture skipped due to different shadow renderer layout.");
        return false;
    }
    if (std::memcmp(image + kClearColorValue, kClearColorValueBytes, sizeof(kClearColorValueBytes)) != 0 ||
        std::memcmp(image + kClearBindings, kClearBindingsBytes, sizeof(kClearBindingsBytes)) != 0 ||
        std::memcmp(image + kWriterSetViewport, kWriterSetViewportBytes, sizeof(kWriterSetViewportBytes)) != 0 ||
        std::memcmp(image + kWriterSetScissorRect, kWriterSetScissorRectBytes, sizeof(kWriterSetScissorRectBytes)) != 0 ||
        std::memcmp(image + kWriterRingFlush, kWriterRingFlushBytes, sizeof(kWriterRingFlushBytes)) != 0) {
        Log("Native dual-view graph capture skipped due to different native color clear layout.");
        return false;
    }
    if (std::memcmp(image + kPushColorBinding, kPushColorBindingBytes, sizeof(kPushColorBindingBytes)) != 0 ||
        std::memcmp(image + kCopyColorBinding, kCopyColorBindingBytes, sizeof(kCopyColorBindingBytes)) != 0 ||
        std::memcmp(image + kPopColorBinding, kPopColorBindingBytes, sizeof(kPopColorBindingBytes)) != 0) {
        Log("Native dual-view graph capture skipped due to a different exposure copy layout.");
        return false;
    }
    for (const auto group : siteGroups) {
        for (const auto& site : group) {
            if (std::memcmp(image + site.rva, site.expected.data(), site.expected.size()) != 0) {
                char message[128]{};
                std::snprintf(message, sizeof(message),
                              "Native dual-view graph capture skipped due to different instructions at RVA 0x%zx.",
                              site.rva);
                Log(message);
                return false;
            }
        }
    }
    try {
        gameImage = image;
        packetTrackingActive.store(true, std::memory_order_release);
        auto hooks = std::make_unique<std::vector<SafetyHookMid>>();
        hooks->reserve(kCoreSites.size() + skySites.size() + shadowFxSites.size() +
                       exposureFxSites.size() + waterFxSites.size() + uiSites.size() +
                       uiOverheadSites.size() + uiPacketSites.size() + uiSslSites.size() +
                       kSelectSites.size() + kDlssSites.size());
        for (const auto group : siteGroups) {
            for (const auto& site : group) {
                auto hook = safetyhook::create_mid(image + site.rva, site.callback);
                if (!hook) {
                    packetTrackingActive.store(false, std::memory_order_release);
                    gameImage = nullptr;
                    return false;
                }
                hooks->push_back(std::move(hook));
            }
        }
        for (const auto& site : kDlssSites) {
            if (std::memcmp(image + site.rva, site.expected.data(), site.expected.size()) == 0) {
                hooks->push_back(safetyhook::create_mid(image + site.rva, site.callback));
            }
        }
        if (!InstallKatanaEyeBindings(game)) {
            Log("Katana did not install private right-eye graph bindings.");
        }
        if (!InstallKatanaDlssStereo(game)) {
            Log("Katana did not install per-eye DLSS stereo isolation.");
        }
        if (!InstallKatanaXrResolution(game)) {
            Log("Katana did not install OpenXR runtime resolution override.");
        }
        if (!InstallKatanaStereoUiInlineHooks(game)) {
            Log("Katana did not install dual-background 2D HUD matting hook.");
        }
        hooks.release();
        ready.store(true, std::memory_order_release);
        return true;
    } catch (...) {
        packetTrackingActive.store(false, std::memory_order_release);
        gameImage = nullptr;
        return false;
    }
}

}  // namespace dwvr
