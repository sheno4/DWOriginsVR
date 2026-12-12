#include "katana_stock_stereo.hpp"

#include "katana_dlss_stereo.hpp"
#include "katana_eye_bindings.hpp"
#include "katana_eye_capture.hpp"
#include "katana_stereo.hpp"
#include "katana_stereo_state.hpp"
#include "katana_stereo_ui.hpp"
#include "katana_xr_resolution.hpp"
#include "log.hpp"
#include "mod.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <memory>
#include <span>
#include <vector>

namespace dwvr {

namespace stock_stereo_detail {

thread_local Recording recording;
std::atomic<bool> ready{};
const std::byte* gameImage{};

namespace {
std::atomic<std::uint64_t> reportedStages{};
}  // namespace

bool FirstReport(Stage stage) noexcept {
    const auto bit = static_cast<std::uint64_t>(stage);
    return (reportedStages.fetch_or(bit, std::memory_order_relaxed) & bit) == 0;
}

std::optional<ColorBinding> GetColorBinding(const void* writer) noexcept {
    if (!writer) {
        return std::nullopt;
    }
    const auto* targets = Read<const std::byte*>(writer, kWriterTargets);
    const auto index = Read<std::int32_t>(writer, kWriterTargetIndex);
    if (!targets || index < 0 || index >= Read<std::int32_t>(writer, kWriterTargetCount)) {
        return std::nullopt;
    }
    const auto* target = targets + static_cast<std::size_t>(index) * kTargetEntrySize;
    const auto* surface = Read<const void*>(target, 0x10);
    if (Read<std::uint32_t>(target) != 1 || !surface) {
        return std::nullopt;
    }
    return ColorBinding{index, surface};
}

void CaptureKatanaStereoEyeColor(Recording& work, std::uint32_t eye) noexcept {
    if (work.colorEyes != eye || (work.applyCompletedEyes & (1u << eye)) == 0u) {
        return;
    }
    const auto color = GetColorBinding(work.writer);
    const bool validTarget =
        color &&
        ((color->depth == work.base.depth && color->surface == work.base.surface) ||
         (color->depth == work.base.depth + 1 && color->surface != nullptr));
    if (!validTarget) {
        return;
    }
    ++work.colorEyes;
    if (work.pair && !MarkKatanaEyeCapture(*work.pair, eye, work.writer, color->surface)) {
        ResetKatanaEyeCapture(work.pair->frameSerial);
        work.pair.reset();
    }
}

}  // namespace stock_stereo_detail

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
constexpr std::size_t kAuthoredViewTable = 0x2f945e8;
constexpr std::size_t kViewport = 0x1e9c;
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

struct SceneRenderInputs {
    const void* scene{};
    const void* atmosphere{};
    const void* cloudMaterial{};
    const void* cloudDetailMaterial{};
    bool operator==(const SceneRenderInputs&) const = default;
};

thread_local SceneRenderInputs lastReportedScene;
thread_local unsigned sceneRevision;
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
    if (work.slot == 0 && IsNode(record, instance, kWorldColorBegin, kBeginSceneClass)) {
        // BeginScene::Execute (0x1FD6670) returns al=0 even after pushing/binding
        // the scene color target, so do not gate tracking on `executed`.
        const auto color = GetColorBinding(work.writer);
        work.primarySceneColor = color && color->depth > work.base.depth ? color->surface : nullptr;
        return;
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
    if (!work.stack || ctx.rsp + kChildStack != work.stack || !work.base.surface ||
        reinterpret_cast<const void*>(ctx.r12) != work.context ||
        Read<std::uint32_t>(work.context, 0x788) != (kNestedView | work.slot)) {
        return;
    }
    const auto* record = reinterpret_cast<const void*>(ctx.rbx);
    const auto* instance = record ? Read<const void*>(record, 0x30) : nullptr;
    if (!instance) {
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

    if (IsNode(record, instance, kHdrOutputEndNode, kHdrOutputClass)) {
        // Clear [renderCtx+0xB8] once #331 HdrOutput Mode=3 pops back to base depth
        // so the outer 0x4c54a89c wrapper's trailing Mode=3 never double-pops.
        const auto color = GetColorBinding(work.writer);
        if (color && color->depth == work.base.depth && Read<const void*>(work.context, 0xb8) != nullptr) {
            constexpr std::uintptr_t kNullPtr = 0;
            std::memcpy(static_cast<std::byte*>(const_cast<void*>(work.context)) + 0xb8, &kNullPtr, sizeof(kNullPtr));
        }
        return;
    }

    using Clear = bool (*)(const void*, std::uint32_t, std::uint32_t, float, std::uint32_t);
    if (work.pair && work.slot == kKatanaStereoRightSlot) {
        // BeginScene::Execute (0x1FD6670) returns al=0, so clear right-eye
        // shared GBuffer / DirectOcclusion targets unconditionally on those nodes.
        if (IsNode(record, instance, kGbufferBegin, kBeginSceneClass)) {
            // Clear all 7 shared GBuffer MRTs (including Velocity) before the right
            // eye's geometry draw so no stale left-eye pixels or motion vectors survive.
            if (reinterpret_cast<Clear>(gameImage + kClearBindings)(work.context, 0x0f, 0x00000000u, 1.0f, 0) &&
                FirstReport(Stage::RightGbufferCleared)) {
                Log("Katana cleared shared GBuffer MRTs before drawing the native right eye.");
            }
            return;
        }
        if (IsNode(record, instance, kDirectOcclusionBegin, kBeginSceneClass)) {
            // Clear shared DirectOcclusion (0x521c7ded:3) to (1,1,1,1) unoccluded
            // because DeferredIndirectPass only writes Alpha and SDF is skipped.
            if (reinterpret_cast<Clear>(gameImage + kClearBindings)(work.context, 0x0f, 0xffffffffu, 1.0f, 0) &&
                FirstReport(Stage::RightDirectOcclusionCleared)) {
                Log("Katana cleared shared DirectOcclusion before right-eye indirect lighting.");
            }
            return;
        }
    }

    const auto eye = work.slot == kKatanaStereoRightSlot ? 1u : 0u;
    if (IsNode(record, instance, kMainUiNode, kUiNodeClass)) {
        // Ensure pure eye capture ran even on any graph without #331 HdrOutput Mode=3.
        if (work.colorEyes == eye) {
            CaptureKatanaStereoEyeColor(work, eye);
        }
        return;
    }

    if (!executed || !IsNode(record, instance, kWorldApply, kApplyClass)) {
        return;
    }
    if ((work.viewEyes & work.applyEyes & (1u << eye)) != 0u) {
        work.applyCompletedEyes |= 1u << eye;
    }
}

std::uint32_t ViewSubsystemMask(const std::byte* view) noexcept {
    constexpr std::array<std::size_t, 11> offsets{
        0x3cf0, 0x3cf8, 0x3d00, 0x3d08, 0x3d18, 0x3d28, 0x3d30, 0x3d78, 0x3e20, 0x3e48, 0x3e80,
    };
    std::uint32_t mask{};
    for (std::size_t i = 0; i < offsets.size(); ++i) {
        if (Read<const void*>(view, offsets[i]) != nullptr) {
            mask |= 1u << i;
        }
    }
    return mask;
}

void ReportStereoPasses(const Recording& work, const SceneRenderInputs& inputs, bool restored) noexcept {
    // Count every wrapper, including ones which failed to capture both colors.
    // Trace every frame only on request. Opening the log in a draw loop can
    // otherwise cause missed handoffs on the render thread.
    static const bool trace = [] {
        wchar_t value[2]{};
        return GetEnvironmentVariableW(L"DWORIGINSVR_STEREO_TRACE", value, 2) == 1 && value[0] == L'1';
    }();
    struct Counts {
        SceneRenderInputs scene{};
        unsigned frames{}, incomplete{}, unequal{}, aligned{};
        bool sawComposite{}, sawOverhead{};
    };
    thread_local Counts counts;
    // PublishCompletedJob increments sceneEpoch for each package, including
    // consecutive frames of one scene. Group by the authored inputs instead.
    if (counts.scene != inputs) {
        counts = {};
        counts.scene = inputs;
    }
    const auto& samples = work.cloudSamples.inputs;
    const auto asymmetric = [](unsigned mask) {
        return (mask & 0x15u) != ((mask >> 1) & 0x15u);
    };
    const bool unequal = asymmetric(work.skyCallEyes) || asymmetric(work.skyCompositeEyes) ||
        asymmetric(work.skyProjectionEyes) || asymmetric(work.skyRayOpticsEyes) ||
        asymmetric(work.skyDomeOpticsEyes) || asymmetric(work.skyCenterMask) ||
        work.skyResults[0] != work.skyResults[1] || samples[0].has_value() != samples[1].has_value();
    const bool incomplete = work.colorEyes != 2 || !restored;
    const bool firstComposite = !counts.sawComposite && work.skyCompositeEyes == 3;
    const bool firstOverhead = !counts.sawOverhead &&
        (work.overheadMatched[0] || work.overheadMatched[1] || work.overheadFallback[0] || work.overheadFallback[1]);
    counts.sawComposite |= firstComposite;
    counts.sawOverhead |= firstOverhead;
    ++counts.frames;
    counts.incomplete += incomplete;
    counts.unequal += unequal;
    counts.aligned += work.cloudSamples.aligned;
    if (!trace && counts.frames != 1 && counts.frames % 600 != 0 && !firstComposite && !firstOverhead &&
        !(incomplete && counts.incomplete == 1) && !(unequal && counts.unequal == 1) &&
        !(work.cloudSamples.aligned && counts.aligned == 1)) {
        return;
    }
    char message[512]{};
    std::snprintf(message, sizeof(message),
        "Katana stereo passes epoch=%llu frame=%llu colors=%u restored=%u called=%#x pre=%u/%u "
        "optics=%#x rays=%#x dome=%#x centered=%#x composite=%#x cloudIn=%d/%d aligned=%u "
        "overhead=%u/%u fallback=%u/%u totals(frames=%u incomplete=%u unequalSky=%u aligned=%u).",
        static_cast<unsigned long long>(work.pair->sceneEpoch), static_cast<unsigned long long>(work.pair->frameSerial),
        work.colorEyes, static_cast<unsigned>(restored), work.skyCallEyes, work.skyResults[0], work.skyResults[1],
        work.skyProjectionEyes, work.skyRayOpticsEyes, work.skyDomeOpticsEyes, work.skyCenterMask, work.skyCompositeEyes,
        samples[0] ? static_cast<int>(samples[0]->phase) : -1, samples[1] ? static_cast<int>(samples[1]->phase) : -1,
        static_cast<unsigned>(work.cloudSamples.aligned), work.overheadMatched[0], work.overheadMatched[1],
        work.overheadFallback[0], work.overheadFallback[1], counts.frames, counts.incomplete, counts.unequal, counts.aligned);
    Log(message);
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
    if (work.pair && (work.colorEyes != 2 || !stateRestored)) {
        ReportStereoPasses(work, lastReportedScene, stateRestored);
        if (FirstReport(Stage::StereoColors)) {
            char message[146]{};
            std::snprintf(message, sizeof(message),
                          "Katana paired draw incomplete: right=%u viewMask=%u applyMask=%u colorEyes=%u restored=%u.",
                          static_cast<unsigned>(work.slot == kKatanaStereoRightSlot), work.viewEyes, work.applyEyes,
                          work.colorEyes, static_cast<unsigned>(stateRestored));
            Log(message);
        }
        ResetKatanaEyeCapture(work.pair->frameSerial);
    } else if (work.pair) {
        // The native World model draw gets this count from view+0x3a90.
        // Use its overflow convention and report only after both eye draws.
        const auto worldEntries = [](const std::byte* view) {
            const auto count = Read<std::int32_t>(view, 0x3a9c);
            return count >= 0 ? static_cast<std::uint32_t>(count) :
                                std::min(static_cast<std::uint32_t>(~count), Read<std::uint32_t>(view, 0x3a98));
        };
        const auto terrain = [](const std::byte* view) {
            return static_cast<unsigned>(Read<const void*>(view, 0x3ce0) != nullptr) |
                   (static_cast<unsigned>(Read<const void*>(view, 0x3d18) != nullptr) << 1) |
                   (static_cast<unsigned>(Read<const void*>(view, 0x3d20) != nullptr) << 2);
        };
        const auto* left = work.pair->views[0];
        const auto* right = work.pair->views[1];
        const SceneRenderInputs inputs{
            work.scene.scene, Read<const void*>(left, kKatanaSkyResourceOffset),
            Read<const void*>(left, 0x23e0), Read<const void*>(left, 0x23e8),
        };
        ReportStereoPasses(work, inputs, stateRestored);
        if (inputs != lastReportedScene) {
            lastReportedScene = inputs;
            const auto skyInputs = [](const void* view) {
                const auto* environment = Read<const void*>(view, 0x3cf0);
                if (!environment) {
                    return 0u;
                }
                return static_cast<unsigned>(Read<const void*>(environment, 0x80) != nullptr) |
                       (static_cast<unsigned>(Read<const void*>(environment, 0x88) != nullptr) << 1) |
                       (static_cast<unsigned>(Read<const void*>(environment, 0x90) != nullptr) << 2) |
                       (static_cast<unsigned>(Read<const void*>(environment, 0x1b40) != nullptr) << 3) |
                       (static_cast<unsigned>(Read<const void*>(environment, 0x1b28) != nullptr) << 4) |
                       (static_cast<unsigned>(Read<const void*>(environment, 0x1b38) != nullptr) << 5);
            };
            const auto* leftEnvironment = Read<const void*>(left, 0x3cf0);
            const auto* rightEnvironment = Read<const void*>(right, 0x3cf0);
            const bool sharedHistory = leftEnvironment && rightEnvironment &&
                Read<const void*>(leftEnvironment, 0x1b28) &&
                Read<const void*>(leftEnvironment, 0x1b28) == Read<const void*>(rightEnvironment, 0x1b28);
            const auto rev = ++sceneRevision;
            char message[256]{};
            std::snprintf(message, sizeof(message),
                          "Katana NatureSky scene=%u inputs=%#x/%#x called=%#x eyeOptics=%#x rayOptics=%#x "
                          "domeOptics=%#x prepasses=%u/%u composite=%#x sharedHistory=%u.",
                          rev, skyInputs(left), skyInputs(right), work.skyCallEyes, work.skyProjectionEyes,
                          (work.skyRayOpticsEyes | (work.skyRayOpticsEyes >> 2)) & 3u, work.skyDomeOpticsEyes,
                          work.skyResults[0], work.skyResults[1],
                          work.skyCompositeEyes, static_cast<unsigned>(sharedHistory));
            Log(message);
            const auto lightCount = [](const std::byte* view, std::size_t listOffset) {
                const auto* list = Read<const void*>(view, listOffset);
                return list ? Read<std::uint32_t>(list, 0xf4) : 0u;
            };
            std::snprintf(message, sizeof(message),
                          "Katana stereo scene=%u parity (L/R): entries=%u/%u shadowType=%u/%u shadowGroup=%u/%u "
                          "terrain=%#x/%#x subMask=%#x/%#x skyLight=%u/%u hdriFog=%#x/%#x pt=%u/%u spot=%u/%u.",
                          rev, worldEntries(left), worldEntries(right),
                          Read<std::uint32_t>(left, 0xe10), Read<std::uint32_t>(right, 0xe10),
                          Read<std::uint32_t>(left, 0xdcc), Read<std::uint32_t>(right, 0xdcc),
                          terrain(left), terrain(right),
                          ViewSubsystemMask(left), ViewSubsystemMask(right),
                          static_cast<unsigned>(HasSkyLight(Read<const void*>(left, kSkyLight))),
                          static_cast<unsigned>(HasSkyLight(Read<const void*>(right, kSkyLight))),
                          Read<std::uint32_t>(left, 0x3a7c), Read<std::uint32_t>(right, 0x3a7c),
                          lightCount(left, 0x3c78), lightCount(right, 0x3c78),
                          lightCount(left, 0x3c80), lightCount(right, 0x3c80));
            Log(message);
        }
        if ((work.dlssViewports[0] || work.dlssViewports[1]) && FirstReport(Stage::DlssViewports)) {
            char message[132]{};
            std::snprintf(message, sizeof(message), "Katana DLSS evaluation viewport left=%u right=%u.",
                          work.dlssViewports[0].value_or(UINT32_MAX), work.dlssViewports[1].value_or(UINT32_MAX));
            Log(message);
        }
        if (FirstReport(Stage::SceneLighting)) {
            constexpr std::size_t hdriMask = 0x3a7c;
            char message[168]{};
            std::snprintf(message, sizeof(message),
                          "Katana stereo lighting (left/right): sky light=%u/%u camera HDRI mask=%#x/%#x atmosphere=%u/%u.",
                          static_cast<unsigned>(HasSkyLight(Read<const void*>(left, kSkyLight))),
                          static_cast<unsigned>(HasSkyLight(Read<const void*>(right, kSkyLight))),
                          Read<std::uint32_t>(left, hdriMask), Read<std::uint32_t>(right, hdriMask),
                          static_cast<unsigned>(Read<const void*>(left, kKatanaSkyResourceOffset) != nullptr),
                          static_cast<unsigned>(Read<const void*>(right, kKatanaSkyResourceOffset) != nullptr));
            Log(message);
        }
        const auto leftTerrain = terrain(left);
        const auto rightTerrain = terrain(right);
        if (leftTerrain && FirstReport((leftTerrain & rightTerrain) == leftTerrain ?
                                       Stage::StereoWorldBindingsReady : Stage::StereoWorldBindingsMissing)) {
            char message[176]{};
            std::snprintf(message, sizeof(message),
                          "Katana stereo world bindings (left/right): entries=%u/%u terrain=%#x/%#x environment=%u/%u.",
                          worldEntries(left), worldEntries(right), leftTerrain, rightTerrain,
                          static_cast<unsigned>(Read<const void*>(left, 0x3cf0) != nullptr),
                          static_cast<unsigned>(Read<const void*>(right, 0x3cf0) != nullptr));
            Log(message);
        }
    }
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

constexpr std::uint8_t kSelectA[]{0xe8, 0x4c, 0xf0, 0x01, 0x00, 0xeb, 0x0f};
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
constexpr std::uint8_t kPushColorBindingBytes[]{0x48, 0x89, 0x5c, 0x24, 0x08, 0x57, 0x48, 0x83, 0xec, 0x30};
constexpr std::uint8_t kCopyColorBindingBytes[]{0x48, 0x83, 0xec, 0x38, 0x48, 0x8b, 0x05, 0x0d, 0x1a, 0x96, 0x01};
constexpr std::uint8_t kPopColorBindingBytes[]{0x4c, 0x63, 0x81, 0x9c, 0x29, 0x00, 0x00, 0x44, 0x8b, 0xca};
constexpr std::uint8_t kDlssEvaluation[]{0x48, 0x8b, 0x93, 0x80, 0x00, 0x00, 0x00};
constexpr std::uint8_t kRightBattleChild[]{0x49, 0x89, 0x04, 0x24, 0x48, 0x85, 0xc0};
constexpr std::uint8_t kApplyView[]{0xe8, 0xa9, 0x0e, 0xa0, 0xfe, 0xb1, 0x01, 0xeb, 0x02};
constexpr std::uint8_t kAfterApply[]{0x45, 0x84, 0xed, 0x74, 0x40, 0x49, 0x8b, 0x8f, 0xf0, 0x00, 0x00, 0x00};
constexpr std::uint8_t kLeave[]{0x4c, 0x8b, 0x7c, 0x24, 0x40, 0x4c, 0x8b, 0x74, 0x24, 0x48};

constexpr std::array kCoreSites{
    Site{0x1ca0ed3, kGuardRight, &GuardRightChild},
    Site{0x1ca0fb7, kEnter, &EnterChild},
    Site{0x1f9f135, kWorldView, &ObserveWorldView},
    Site{0x1fcf6f2, kApplyView, &ObserveApplyView},
    Site{0x1c54c07, kAfterApply, &AfterWorldNode},
    Site{0x1ca1009, kLeave, &LeaveWrapper},
    Site{0x7add8c, kLoadChildren, &LoadBattleChildren},
    Site{0x7ade2e, kRightBattleChild, &TrackRightBattleChild},
};
constexpr std::array kSelectSites{
    Site{0x18e76cf, kSelectA, &SelectGraph},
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
#ifdef DWORIGINSVR_SELECT_STOCK_STEREO
    const bool chooseStock = true;
#else
    wchar_t select[2]{};
    const bool chooseStock = GetEnvironmentVariableW(L"DWORIGINSVR_STOCK_STEREO", select, 2) == 1 &&
                             select[0] == L'1';
#endif
    const auto selectors = std::span{kSelectSites}.first(chooseStock ? kSelectSites.size() : 0);
    const auto skySites = GetKatanaStereoSkySites();
    const auto shadowFxSites = GetKatanaStereoShadowFxSites();
    const auto uiSites = GetKatanaStereoUiSites();
    const std::array<std::span<const Site>, 5> siteGroups{
        std::span{kCoreSites}, skySites, shadowFxSites, uiSites, selectors,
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
        std::memcmp(image + kClearBindings, kClearBindingsBytes, sizeof(kClearBindingsBytes)) != 0) {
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
        auto hooks = std::make_unique<std::vector<SafetyHookMid>>();
        hooks->reserve(kCoreSites.size() + skySites.size() + shadowFxSites.size() +
                       uiSites.size() + kSelectSites.size() + kDlssSites.size());
        for (const auto group : siteGroups) {
            for (const auto& site : group) {
                auto hook = safetyhook::create_mid(image + site.rva, site.callback);
                if (!hook) {
                    return false;
                }
                hooks->push_back(std::move(hook));
            }
        }
        gameImage = image;
        for (const auto& site : kDlssSites) {
            if (std::memcmp(image + site.rva, site.expected.data(), site.expected.size()) == 0) {
                hooks->push_back(safetyhook::create_mid(image + site.rva, site.callback));
            }
        }
        if (chooseStock && !InstallKatanaEyeBindings(game)) {
            Log("Katana did not install private right-eye graph bindings.");
        }
        if (chooseStock && !InstallKatanaDlssStereo(game)) {
            Log("Katana did not install per-eye DLSS stereo isolation.");
        }
        if (chooseStock && !InstallKatanaXrResolution(game)) {
            Log("Katana did not install OpenXR runtime resolution override.");
        }
        if (chooseStock && !InstallKatanaStereoUiInlineHooks(game)) {
            Log("Katana did not install dual-background 2D HUD matting hook.");
        }
        hooks.release();
        ready.store(true, std::memory_order_release);
        return true;
    } catch (...) {
        return false;
    }
}

}  // namespace dwvr
