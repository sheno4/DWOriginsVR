#include "katana_stock_stereo.hpp"

#include "katana_eye_capture.hpp"
#include "katana_native_views.hpp"
#include "log.hpp"
#include "mod.hpp"

#include <safetyhook.hpp>

#include <array>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <memory>
#include <span>

namespace dwvr {
namespace {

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
constexpr std::uint32_t kNestedView = 0x80000000;
constexpr std::uint32_t kSharedEffectsView = 1;
constexpr std::size_t kAuthoredViewTable = 0x2f945e8;
constexpr std::size_t kWorldShadowRendererVtable = 0x33ef168;
constexpr std::size_t kTargetEntrySize = 0x268;
constexpr std::size_t kSlotArray = 0x158;
constexpr std::size_t kViewport = 0x1e9c;
constexpr std::size_t kWriter = 0x20;
constexpr std::size_t kWriterTargets = 0x2990;
constexpr std::size_t kWriterTargetCount = 0x2998;
constexpr std::size_t kWriterTargetIndex = 0x299c;
constexpr std::size_t kChildStack = 0xd0;
constexpr std::size_t kWaterClockOffset = 0x6e0;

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

struct ColorBinding {
    std::int32_t depth{};
    const void* surface{};
};

struct WaterClock {
    float lastTime{};
    std::array<float, 4> deltas{};
    std::uint32_t nextDelta{};
};
static_assert(sizeof(WaterClock) == 0x18);

struct Recording {
    KatanaScenePackage scene;
    std::optional<KatanaNativeViewPair> pair;
    std::uintptr_t stack{};
    const void* context{};
    const void* package{};
    const void* manager{};
    const void* graph{};
    void* writer{};
    ColorBinding base;
    void* water{};
    WaterClock waterClock;
    std::uintptr_t waterFrame{};
    std::uint32_t slot{};
    std::uint32_t viewEyes{};
    std::uint32_t applyEyes{};
    std::uint32_t colorEyes{};
    bool worldPackage{};
    bool activeBattleChild{};
};

thread_local Recording recording;
alignas(8) thread_local std::array<std::byte, kWaterClockOffset + sizeof(WaterClock)> rightWaterClock;
std::atomic<bool> ready{};
std::atomic<bool> reportedSelection{};
std::atomic<bool> reportedColor{};
std::atomic<std::uint32_t> reportedStages{};
const std::byte* gameImage{};

enum class Stage : std::uint32_t {
    Graph = 1u << 0,
    Scene = 1u << 1,
    ColorTarget = 1u << 2,
    Draw = 1u << 3,
    RightOwner = 1u << 4,
    StereoColors = 1u << 5,
    SharedEffects = 1u << 6,
    StereoEnvironment = 1u << 7,
    ShadowBounds = 1u << 8,
    BattleChildren = 1u << 9,
    MissingBattleChild = 1u << 10,
    MeshletWorkspace = 1u << 11,
};

bool FirstReport(Stage stage) noexcept {
    const auto bit = static_cast<std::uint32_t>(stage);
    return (reportedStages.fetch_or(bit, std::memory_order_relaxed) & bit) == 0;
}

template <typename T>
T Read(const void* address, std::size_t offset = 0) noexcept {
    T result{};
    std::memcpy(&result, static_cast<const std::byte*>(address) + offset, sizeof(result));
    return result;
}

template <typename T>
T ReadAt(std::uintptr_t address) noexcept {
    return Read<T>(reinterpret_cast<const void*>(address));
}

bool IsNode(const void* record, const void* instance, std::uint32_t id, std::uint32_t type) noexcept {
    if (!record || Read<const void*>(record, 0x30) != instance) {
        return false;
    }
    const auto* headerRef = Read<const void*>(record, 0x20);
    const auto* header = headerRef ? Read<const void*>(headerRef) : nullptr;
    return header && Read<std::uint32_t>(header, 0x0c) == id && Read<std::uint32_t>(header, 0x10) == type;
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
    const auto* viewSetting = Read<const void*>(root, 0x38);
    const auto* settingsInstance = viewSetting ? Read<const void*>(viewSetting, 0x30) : nullptr;
    if (!settingsInstance || !IsNode(viewSetting, settingsInstance, kBattleViewSetting, kViewSettingClass)) {
        return false;
    }
    // The full graph starts with its water pass. The reduced child goes
    // directly from ViewSetting to SignedDistanceField.
    const auto* water = Read<const void*>(viewSetting, 0x38);
    const auto* waterInstance = water ? Read<const void*>(water, 0x30) : nullptr;
    return waterInstance && IsNode(water, waterInstance, kBattleWaterPass, kWaterPassClass);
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

const void* View(const void* package, std::uint32_t slot) noexcept {
    return Read<const void*>(package, kSlotArray + slot * sizeof(void*));
}

bool IsFullView(const void* view) noexcept {
    constexpr std::array full{0.0f, 0.0f, 1.0f, 1.0f};
    return view && Read<std::array<float, 4>>(view, kViewport) == full;
}

bool HasDistinctMeshletWorkspace(const KatanaNativeViewPair& pair) noexcept {
    constexpr std::size_t workspaceOffset = 0x3e50;
    const auto* left = Read<const void*>(pair.views[0], workspaceOffset);
    const auto* right = Read<const void*>(pair.views[1], workspaceOffset);
    return !left || (right && right != left);
}

bool IsDefaultSdrColor(const void* context, const void* writer, const void* surface) noexcept {
    return Read<std::uint8_t>(writer, 0x4378) == 0 && Read<const void*>(writer, 0x47a8) == nullptr &&
           Read<const void*>(context, 0xb8) == nullptr &&
           Read<std::uint32_t>(surface, 0x48) == Read<std::uint32_t>(context, 0x778) &&
           Read<std::uint32_t>(surface, 0x4c) == Read<std::uint32_t>(context, 0x77c);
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

void LoadBattleChildren(SafetyHookContext& ctx) noexcept {
    if (!ready.load(std::memory_order_acquire) || static_cast<std::uint32_t>(ctx.rax) != 2 ||
        ReadAt<std::uint32_t>(ctx.rbp - 0x2d) != kReducedBattleGraph ||
        ReadAt<std::uint32_t>(ctx.rbp - 0x31) != UINT32_MAX ||
        ReadAt<const void*>(ctx.rbp + 0x57) != gameImage + 0x1922fc0) {
        return;
    }
    const auto nodeFrame = ReadAt<std::uintptr_t>(ctx.rbp + 0x4f);
    if (!nodeFrame || ReadAt<const void*>(nodeFrame + 0x68) != gameImage + 0x918a90) {
        return;
    }
    const auto* file = ReadAt<const void*>(nodeFrame + 0x40);
    if (!file || std::memcmp(file, kWrapperHeader, sizeof(kWrapperHeader)) != 0) {
        return;
    }
    const auto* table = Read<const std::byte*>(file, 0x20);
    const auto* record = ReadAt<const void*>(nodeFrame + 0x90);
    if (!table || record != table + 0x10 || Read<std::uint32_t>(record, 8) != 1) {
        return;
    }
    const auto* node = Read<const void*>(record);
    if (node && std::memcmp(node, kWrapperChildRecord, sizeof(kWrapperChildRecord)) == 0) {
        std::memcpy(reinterpret_cast<void*>(ctx.rbp - 0x2d), &kBattleGraph, sizeof(kBattleGraph));
        if (FirstReport(Stage::BattleChildren)) {
            Log("Katana will load the original battle graph in both native child instances.");
        }
    }
}

void GuardRightChild(SafetyHookContext& ctx) noexcept {
    if (!ready.load(std::memory_order_acquire) ||
        ctx.r14 != reinterpret_cast<std::uintptr_t>(gameImage + kAuthoredViewTable + sizeof(std::uint32_t)) ||
        static_cast<std::uint32_t>(ctx.rsi) != kKatanaStereoRightSlot) {
        return;
    }
    const auto& work = recording;
    if (ctx.rsp != work.stack || reinterpret_cast<const void*>(ctx.r13) != work.context ||
        reinterpret_cast<const void*>(ctx.r12) != work.package) {
        return;
    }
    if (work.pair && work.colorEyes == 1 &&
        View(work.scene.package, kKatanaStereoRightSlot) == work.pair->views[1]) {
        // Follow the same ownership chain as the native World View accessor.
        // A null renderer takes the original no-shadow path. An existing
        // renderer must own the bounds expected by the world draw.
        const auto* wrapper = Read<const void*>(work.pair->views[1], 0x3d38);
        const auto* holder = wrapper ? Read<const void*>(wrapper, 0x20) : nullptr;
        const auto* renderer = holder ? Read<const std::byte*>(holder, 0) : nullptr;
        if (!renderer ||
            (Read<const void*>(renderer, 0) == gameImage + kWorldShadowRendererVtable &&
             Read<const void*>(renderer, 0xca0) == renderer + 0x250)) {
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
        recording.manager = manager;
        recording.graph = graph;
        recording.writer = writer;
        recording.activeBattleChild = originalBattle;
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
        recording.worldPackage = left && Read<float>(left, 0x144) == 250000.0f;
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
            pair->views[1] == View(package, kKatanaStereoRightSlot) && IsFullView(pair->views[1])) {
            if (!HasDistinctMeshletWorkspace(*pair)) {
                if (FirstReport(Stage::MeshletWorkspace)) {
                    Log("Katana skipped an eye pair without independent meshlet workspace.");
                }
            } else if (BeginKatanaEyeCapture(*pair)) {
                recording.pair = pair;
            }
        }
        return;
    }

    if (originalBattle && slot == (kNestedView | kKatanaStereoRightSlot) && ctx.rsp == recording.stack &&
        renderContext == recording.context && package == recording.scene.package &&
        graph != recording.graph && recording.colorEyes == 1 && recording.pair &&
        activeColor && activeColor->depth == recording.base.depth && activeColor->surface == recording.base.surface) {
        recording.slot = kKatanaStereoRightSlot;
        recording.activeBattleChild = true;
    }
}

bool IsActiveBattleChild(std::uintptr_t context, std::uintptr_t package, std::uintptr_t manager,
                         std::uint32_t nestedSlot) noexcept {
    const auto& work = recording;
    return work.activeBattleChild && context == reinterpret_cast<std::uintptr_t>(work.context) &&
           package == reinterpret_cast<std::uintptr_t>(work.package) &&
           manager == reinterpret_cast<std::uintptr_t>(work.manager) &&
           nestedSlot == (kNestedView | work.slot) && Read<std::uint32_t>(work.context, 0x788) == nestedSlot;
}

void ResolveBattleMeshletSlot(SafetyHookContext& ctx) noexcept {
    if (IsActiveBattleChild(ctx.rdi, ctx.rbx, ctx.rbp, static_cast<std::uint32_t>(ctx.r15))) {
        ctx.r15 &= ~kNestedView;
    }
}

void GenerateBattleHiZSlot(SafetyHookContext& ctx) noexcept {
    if (IsActiveBattleChild(ctx.rdi, ctx.rbx, ctx.rsi, static_cast<std::uint32_t>(ctx.rax))) {
        ctx.rax &= ~kNestedView;
    }
}

void EnterWaterClock(SafetyHookContext& ctx) noexcept {
    auto& work = recording;
    const auto context = ReadAt<std::uintptr_t>(ctx.rbp + 0x88);
    const auto slot = ReadAt<std::uint32_t>(ctx.rbp - 0x60);
    if (!ctx.rsi || slot != work.slot ||
        !IsActiveBattleChild(context, ctx.r13, ReadAt<std::uintptr_t>(ctx.rbp - 0x28), kNestedView | slot) ||
        ReadAt<const void*>(ctx.rbp + 0x4748) != gameImage + 0x1fe6758) {
        return;
    }
    auto* water = reinterpret_cast<void*>(ctx.rsi);
    if (slot == 0) {
        // Keep the pre-advance samples so the next eye uses the same time
        // delta. Only the left pass commits the shared clock.
        work.water = water;
        work.waterClock = Read<WaterClock>(water, kWaterClockOffset);
    } else if (water == work.water && work.waterClock.nextDelta < work.waterClock.deltas.size()) {
        // In this block the engine only accesses the clock and averages its
        // four deltas. Give that calculation private storage for this eye.
        std::memcpy(rightWaterClock.data() + kWaterClockOffset, &work.waterClock, sizeof(work.waterClock));
        work.waterFrame = ctx.rbp;
        ctx.rsi = reinterpret_cast<std::uintptr_t>(rightWaterClock.data());
    }
}

void LeaveWaterClock(SafetyHookContext& ctx) noexcept {
    auto& work = recording;
    if (ctx.rbp == work.waterFrame && ctx.rsi == reinterpret_cast<std::uintptr_t>(rightWaterClock.data())) {
        ctx.rsi = reinterpret_cast<std::uintptr_t>(work.water);
        work.waterFrame = 0;
    }
}

void LeaveChild(SafetyHookContext& ctx) noexcept {
    auto& work = recording;
    if (ctx.rsp == work.stack && reinterpret_cast<const void*>(ctx.r13) == work.context &&
        reinterpret_cast<const void*>(ctx.r12) == work.package) {
        work.activeBattleChild = false;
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

void RouteSharedEffectsView(SafetyHookContext& ctx) noexcept {
    const auto& work = recording;
    constexpr auto relativeSlot = kKatanaStereoRightSlot + kSharedEffectsView;
    if (!work.pair || work.slot != kKatanaStereoRightSlot || work.colorEyes != 1 || !ctx.r14 ||
        reinterpret_cast<const void*>(ctx.r10) != work.context ||
        reinterpret_cast<const void*>(ctx.r12) != work.scene.package ||
        static_cast<std::uint32_t>(ctx.rcx) != relativeSlot ||
        (ReadAt<std::uint8_t>(ctx.r14 + 0x137) & 0x7fu) != kSharedEffectsView ||
        View(work.scene.package, relativeSlot) ||
        !View(work.scene.package, kSharedEffectsView)) {
        return;
    }
    // The scene supplies one auxiliary effects view. Both eyes use that
    // view for these authored effects while the world view remains per-eye.
    ctx.rcx = kSharedEffectsView;
    if (FirstReport(Stage::SharedEffects)) {
        Log("Katana resolved the shared auxiliary effects view for the right eye.");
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

void AfterWorldApply(SafetyHookContext& ctx) noexcept {
    auto& work = recording;
    if (!work.stack || ctx.rsp + kChildStack != work.stack || !work.base.surface ||
        reinterpret_cast<const void*>(ctx.r12) != work.context || !(ctx.rdi & 0xff) ||
        Read<std::uint32_t>(work.context, 0x788) != (kNestedView | work.slot)) {
        return;
    }
    const auto* record = reinterpret_cast<const void*>(ctx.rbx);
    const auto* instance = record ? Read<const void*>(record, 0x30) : nullptr;
    if (!instance || !IsNode(record, instance, kWorldApply, kApplyClass)) {
        return;
    }
    const auto color = GetColorBinding(work.writer);
    const auto eye = work.slot == kKatanaStereoRightSlot ? 1u : 0u;
    if (!color || color->depth != work.base.depth || color->surface != work.base.surface ||
        work.colorEyes != eye || (work.viewEyes & work.applyEyes & (1u << eye)) == 0) {
        return;
    }
    // Copy before the native child can draw its screen layout for slot 2.
    ++work.colorEyes;
    if (work.pair && !MarkKatanaEyeCapture(*work.pair, eye, work.writer, color->surface)) {
        ResetKatanaEyeCapture(work.pair->frameSerial);
        work.pair.reset();
    }
}

void LeaveWrapper(SafetyHookContext& ctx) noexcept {
    auto& work = recording;
    if (!work.stack || ctx.rsp != work.stack || reinterpret_cast<const void*>(ctx.r13) != work.context) {
        return;
    }
    const auto activeColor = GetColorBinding(work.writer);
    const bool stateRestored = activeColor && activeColor->depth == work.base.depth &&
                               activeColor->surface == work.base.surface;
    if (work.pair && (work.colorEyes != 2 || !stateRestored)) {
        if (FirstReport(Stage::StereoColors)) {
            char message[146]{};
            std::snprintf(message, sizeof(message),
                          "Katana paired draw incomplete: right=%u viewMask=%u applyMask=%u colorEyes=%u restored=%u.",
                          static_cast<unsigned>(work.slot == kKatanaStereoRightSlot), work.viewEyes, work.applyEyes,
                          work.colorEyes, static_cast<unsigned>(stateRestored));
            Log(message);
        }
        ResetKatanaEyeCapture(work.pair->frameSerial);
    } else if (work.pair && FirstReport(Stage::StereoEnvironment)) {
        // The separate environment task publishes this native per-view binding.
        constexpr std::size_t environmentOffset = 0x3cf0;
        const auto left = Read<const void*>(work.pair->views[0], environmentOffset);
        const auto right = Read<const void*>(work.pair->views[1], environmentOffset);
        char message[128]{};
        std::snprintf(message, sizeof(message), "Katana primary stereo environment ready: left=%u right=%u.",
                      static_cast<unsigned>(left != nullptr), static_cast<unsigned>(right != nullptr));
        Log(message);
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
    work = {};
}

struct Site {
    std::size_t rva;
    std::span<const std::uint8_t> expected;
    void (*callback)(SafetyHookContext&) noexcept;
};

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
constexpr std::uint8_t kResolveMeshletSlot[]{0x41, 0x83, 0xff, 0x20, 0x0f, 0x83, 0x0f, 0x03, 0x00, 0x00};
constexpr std::uint8_t kGenerateHiZSlot[]{0x89, 0x44, 0x24, 0x60, 0x83, 0xf8, 0x20, 0x0f, 0x83, 0x96, 0x03, 0x00, 0x00};
constexpr std::uint8_t kChildReturn[]{0x8b, 0x84, 0x24, 0x88, 0x00, 0x00, 0x00, 0xff, 0xc0};
constexpr std::uint8_t kWaterClockBegin[]{0xf3, 0x41, 0x0f, 0x10, 0x95, 0xa4, 0x02, 0x00, 0x00};
constexpr std::uint8_t kWaterClockEnd[]{0x48, 0x8d, 0x95, 0xa0, 0x00, 0x00, 0x00, 0x48, 0x8d, 0x4d, 0x90};
constexpr std::uint8_t kShadowAccessor[]{0x48, 0x8b, 0x81, 0x38, 0x3d, 0x00, 0x00, 0x48, 0x85, 0xc0,
                                        0x74, 0x09, 0x48, 0x8b, 0x40, 0x20, 0x48, 0x85, 0xc0, 0x75, 0x03,
                                        0x33, 0xc0, 0xc3, 0x48, 0x8b, 0x00, 0xc3};
constexpr std::uint8_t kShadowVtableStore[]{0x48, 0x8d, 0x05, 0x59, 0x82, 0x73, 0x02, 0x48, 0x89, 0x07};
constexpr std::uint8_t kShadowBoundsStore[]{0x48, 0x8d, 0x86, 0x50, 0x02, 0x00, 0x00,
                                           0xc7, 0x86, 0x90, 0x0c, 0x00, 0x00, 0x02, 0x00, 0x00, 0x00,
                                           0x8b, 0x8e, 0x90, 0x0c, 0x00, 0x00,
                                           0x48, 0x89, 0x86, 0xa0, 0x0c, 0x00, 0x00};
constexpr std::uint8_t kWorldView[]{0x48, 0x89, 0x9c, 0x24, 0xb0, 0x0b, 0x00, 0x00, 0x33, 0xc0};
constexpr std::uint8_t kEffectsView[]{0x89, 0x4d, 0x98, 0x83, 0xf9, 0x20, 0x0f, 0x83, 0x02, 0x16, 0x00, 0x00};
constexpr std::uint8_t kApplyView[]{0xe8, 0xa9, 0x0e, 0xa0, 0xfe, 0xb1, 0x01, 0xeb, 0x02};
constexpr std::uint8_t kAfterApply[]{0x45, 0x84, 0xed, 0x74, 0x40, 0x49, 0x8b, 0x8f, 0xf0, 0x00, 0x00, 0x00};
constexpr std::uint8_t kLeave[]{0x4c, 0x8b, 0x7c, 0x24, 0x40, 0x4c, 0x8b, 0x74, 0x24, 0x48};
constexpr std::array kSites{
    Site{0x1ca0ed3, kGuardRight, &GuardRightChild},
    Site{0x1ca0fb7, kEnter, &EnterChild},
    Site{0x1ca0fce, kChildReturn, &LeaveChild},
    Site{0x1cac166, kResolveMeshletSlot, &ResolveBattleMeshletSlot},
    Site{0x1cac6c1, kGenerateHiZSlot, &GenerateBattleHiZSlot},
    Site{0x1f6656f, kWaterClockBegin, &EnterWaterClock},
    Site{0x1f66610, kWaterClockEnd, &LeaveWaterClock},
    Site{0x1f9f135, kWorldView, &ObserveWorldView},
    Site{0x1f9bc7a, kEffectsView, &RouteSharedEffectsView},
    Site{0x1fcf6f2, kApplyView, &ObserveApplyView},
    Site{0x1c54c07, kAfterApply, &AfterWorldApply},
    Site{0x1ca1009, kLeave, &LeaveWrapper},
    Site{0x7add8c, kLoadChildren, &LoadBattleChildren},
};
constexpr std::array kSelectSites{
    Site{0x18e76cf, kSelectA, &SelectGraph},
    Site{0xd8f909, kSelectB, &SelectGraph},
};

}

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
    const std::array<std::span<const Site>, 2> siteGroups{std::span{kSites}, selectors};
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
    for (const auto group : siteGroups) {
        for (const auto& site : group) {
            if (std::memcmp(image + site.rva, site.expected.data(), site.expected.size()) != 0) {
                Log("Native dual-view graph capture skipped due to different game instructions.");
                return false;
            }
        }
    }
    try {
        auto hooks = std::make_unique<std::array<SafetyHookMid, kSites.size() + kSelectSites.size()>>();
        std::size_t index{};
        for (const auto group : siteGroups) {
            for (const auto& site : group) {
                auto& hook = (*hooks)[index++];
                hook = safetyhook::create_mid(image + site.rva, site.callback);
                if (!hook) {
                    return false;
                }
            }
        }
        gameImage = image;
        hooks.release();
        ready.store(true, std::memory_order_release);
        return true;
    } catch (...) {
        return false;
    }
}

}
