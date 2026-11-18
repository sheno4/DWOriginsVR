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
constexpr std::uint32_t kGraphRoot = 0x102e0433;
constexpr std::uint32_t kRenderGraphClass = 0xc10c91f9;
constexpr std::uint32_t kDualViewNode = 0x65055a15;
constexpr std::uint32_t kApplyClass = 0xb2d30063;
constexpr std::uint32_t kWorldApply = 0x00010cb5;
constexpr std::uint32_t kNestedView = 0x80000000;
constexpr std::uint32_t kRightView = 4;
constexpr std::uint32_t kAuthoredRightView = 6;
constexpr std::uint32_t kSharedEffectsView = 1;
constexpr std::size_t kAuthoredViewTable = 0x2f945e8;
constexpr std::size_t kTargetEntrySize = 0x268;
constexpr std::size_t kSlotArray = 0x158;
constexpr std::size_t kViewport = 0x1e9c;
constexpr std::size_t kViewParticipationMask = 0x3a7c;
constexpr std::size_t kWriter = 0x20;
constexpr std::size_t kWriterTargets = 0x2990;
constexpr std::size_t kWriterTargetCount = 0x2998;
constexpr std::size_t kWriterTargetIndex = 0x299c;
constexpr std::size_t kChildStack = 0xd0;

struct ColorBinding {
    std::int32_t depth{};
    const void* surface{};
};

struct Recording {
    KatanaScenePackage scene;
    std::optional<KatanaNativeViewPair> pair;
    std::uintptr_t stack{};
    std::uintptr_t applyFrame{};
    const void* context{};
    const void* graph{};
    void* writer{};
    ColorBinding base;
    std::uint32_t slot{};
    std::uint32_t viewEyes{};
    std::uint32_t applyEyes{};
    std::uint32_t colorEyes{};
    std::optional<bool> leftFullApply;
    bool worldPackage{};
};

thread_local Recording recording;
std::atomic<bool> ready{};
std::atomic<bool> reportedSelection{};
std::atomic<bool> reportedColor{};
std::atomic<std::uint32_t> reportedStages{};
std::uintptr_t authoredRightEntry{};

enum class Stage : std::uint32_t {
    Graph = 1u << 0,
    Scene = 1u << 1,
    ColorTarget = 1u << 2,
    Draw = 1u << 3,
    RightOwner = 1u << 4,
    StereoColors = 1u << 5,
    SharedEffects = 1u << 6,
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

bool IsDefaultSdrColor(const void* context, const void* writer, const void* surface) noexcept {
    return Read<std::uint8_t>(writer, 0x4378) == 0 && Read<const void*>(writer, 0x47a8) == nullptr &&
           Read<const void*>(context, 0xb8) == nullptr &&
           Read<std::uint32_t>(surface, 0x48) == Read<std::uint32_t>(context, 0x778) &&
           Read<std::uint32_t>(surface, 0x4c) == Read<std::uint32_t>(context, 0x77c);
}

bool IsPairedView(const Recording& work, std::uintptr_t context, std::uintptr_t package,
                  std::uint32_t slot) noexcept {
    return work.pair && context == reinterpret_cast<std::uintptr_t>(work.context) &&
           package == reinterpret_cast<std::uintptr_t>(work.scene.package) && slot == work.slot &&
           work.colorEyes == (slot == 0 ? 0u : 1u) &&
           Read<std::uint32_t>(work.context, 0x788) == (kNestedView | slot);
}

void SelectGraph(SafetyHookContext& ctx) noexcept {
    if (ready.load(std::memory_order_acquire) && static_cast<std::uint32_t>(ctx.rdx) == kBattleTask &&
        static_cast<std::uint32_t>(ctx.r8) == kBattleGraph) {
        ctx.r8 = kDualViewGraph;
        if (!reportedSelection.exchange(true)) {
            Log("Native stereo development requested Katana's authored dual-view render graph.");
        }
    }
}

void RouteRightChild(SafetyHookContext& ctx) noexcept {
    const auto& work = recording;
    if (!work.pair || work.colorEyes != 1 || ctx.rsp != work.stack ||
        ctx.r14 != authoredRightEntry || static_cast<std::uint32_t>(ctx.rsi) != kAuthoredRightView ||
        reinterpret_cast<const void*>(ctx.r13) != work.context ||
        reinterpret_cast<const void*>(ctx.r12) != work.scene.package ||
        View(work.scene.package, kRightView) != work.pair->views[1]) {
        return;
    }
    // Preserve the wrapper's second graph instance and redirect only its
    // local view-slot index, before the game checks for the submitted view.
    ctx.rsi = kRightView;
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
    if (slot == kNestedView) {
        if (FirstReport(Stage::Graph)) {
            Log("Katana is executing the authored dual-view render graph.");
        }
        recording = {};
        recording.stack = ctx.rsp;
        recording.context = renderContext;
        recording.graph = graph;
        recording.writer = writer;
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
        if (pair && pair->views[0] == View(package, 0) && pair->views[1] == View(package, kRightView) &&
            IsFullView(pair->views[1]) && BeginKatanaEyeCapture(*pair)) {
            recording.pair = pair;
        }
        return;
    }

    if (slot == (kNestedView | kRightView) && ctx.rsp == recording.stack &&
        renderContext == recording.context && package == recording.scene.package &&
        graph != recording.graph && recording.colorEyes == 1 && recording.pair &&
        activeColor && activeColor->depth == recording.base.depth && activeColor->surface == recording.base.surface) {
        recording.slot = kRightView;
    }
}

void EnableRightExposure(SafetyHookContext& ctx) noexcept {
    if (static_cast<std::uint32_t>(ctx.rbx) == kRightView &&
        IsPairedView(recording, ctx.r12, ctx.r13, kRightView)) {
        // Enter the native exposure block with the real slot index. The
        // next instruction still checks the graph's authored enable flag.
        ctx.rax = 1;
    }
}

void SelectRightLightingInputs(SafetyHookContext& ctx) noexcept {
    if (static_cast<std::uint32_t>(ctx.r12) == kRightView &&
        IsPairedView(recording, ReadAt<std::uintptr_t>(ctx.rbp - 0x28),
                     ReadAt<std::uintptr_t>(ctx.rbp - 0x38), kRightView)) {
        // This selector otherwise defaults to zero for auxiliary views. Use
        // the primary eye's selection and let the native code resolve it
        // against the right eye's own render context and inputs.
        ctx.rax = Read<std::uint32_t>(recording.pair->views[0], kViewParticipationMask) != 1u;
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
    const auto eye = work.slot == kRightView ? 1u : 0u;
    const auto* view = reinterpret_cast<const void*>(ctx.rdx);
    const auto* expected = work.pair ? work.pair->views[eye] : View(work.scene.package, work.slot);
    if (view && view == expected) {
        work.viewEyes |= 1u << eye;
    }
}

void RouteSharedEffectsView(SafetyHookContext& ctx) noexcept {
    const auto& work = recording;
    if (!work.pair || work.slot != kRightView || !ctx.r14 ||
        reinterpret_cast<const void*>(ctx.r10) != work.context ||
        reinterpret_cast<const void*>(ctx.r12) != work.scene.package ||
        static_cast<std::uint32_t>(ctx.rcx) != kRightView + kSharedEffectsView ||
        (ReadAt<std::uint8_t>(ctx.r14 + 0x137) & 0x7fu) != kSharedEffectsView ||
        View(work.scene.package, kRightView + kSharedEffectsView) ||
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
    const auto eye = work.slot == kRightView ? 1u : 0u;
    const auto* expected = work.pair ? work.pair->views[eye] : View(work.scene.package, work.slot);
    if (reinterpret_cast<const void*>(ctx.rdx) == expected) {
        work.applyEyes |= 1u << eye;
        work.applyFrame = ctx.rbp;
    }
}

void MatchWorldApplyMode(SafetyHookContext& ctx) noexcept {
    auto& work = recording;
    if (ctx.rbp != work.applyFrame ||
        !IsPairedView(work, ctx.r13, ReadAt<std::uintptr_t>(ctx.rbp - 0x30), work.slot)) {
        return;
    }

    // The native AND combines the selected route with input availability.
    // Match the left eye's route without overriding that availability.
    const bool hasInput = (ctx.rax & 1u) != 0;
    if (work.slot == 0) {
        work.leftFullApply = hasInput && (ctx.rdi & 1u) != 0;
    } else if (work.leftFullApply) {
        ctx.rdi = (ctx.rdi & ~std::uintptr_t{0xff}) | static_cast<std::uintptr_t>(*work.leftFullApply);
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
    const auto eye = work.slot == kRightView ? 1u : 0u;
    if (!color || color->depth != work.base.depth || color->surface != work.base.surface ||
        work.colorEyes != eye || (work.viewEyes & work.applyEyes & (1u << eye)) == 0) {
        return;
    }
    // Copy before the native child can draw its screen layout for slot 2.
    ++work.colorEyes;
    work.applyFrame = 0;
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
                          static_cast<unsigned>(work.slot == kRightView), work.viewEyes, work.applyEyes,
                          work.colorEyes, static_cast<unsigned>(stateRestored));
            Log(message);
        }
        ResetKatanaEyeCapture(work.pair->frameSerial);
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
constexpr std::uint8_t kEnter[]{0x4d, 0x8b, 0xcc, 0x48, 0x8b, 0x43, 0x20, 0x48, 0x8b, 0xd5};
constexpr std::uint8_t kRouteRight[]{0x83, 0xfe, 0x20, 0x0f, 0x83, 0x1c, 0x01, 0x00, 0x00};
constexpr std::uint8_t kRightExposure[]{0x84, 0xc0, 0x0f, 0x84, 0xad, 0x04, 0x00, 0x00};
constexpr std::uint8_t kLightingSelection[]{0x4c, 0x8b, 0x6d, 0xd8, 0x48, 0x8d, 0x4d, 0xaf};
constexpr std::uint8_t kWorldView[]{0x48, 0x89, 0x9c, 0x24, 0xb0, 0x0b, 0x00, 0x00, 0x33, 0xc0};
constexpr std::uint8_t kEffectsView[]{0x89, 0x4d, 0x98, 0x83, 0xf9, 0x20, 0x0f, 0x83, 0x02, 0x16, 0x00, 0x00};
constexpr std::uint8_t kApplyView[]{0xe8, 0xa9, 0x0e, 0xa0, 0xfe, 0xb1, 0x01, 0xeb, 0x02};
constexpr std::uint8_t kApplyMode[]{0x40, 0x22, 0xf8, 0x44, 0x0f, 0x29, 0xb4, 0x24, 0x60, 0x46, 0x00, 0x00};
constexpr std::uint8_t kAfterApply[]{0x45, 0x84, 0xed, 0x74, 0x40, 0x49, 0x8b, 0x8f, 0xf0, 0x00, 0x00, 0x00};
constexpr std::uint8_t kLeave[]{0x4c, 0x8b, 0x7c, 0x24, 0x40, 0x4c, 0x8b, 0x74, 0x24, 0x48};
constexpr std::array kSites{
    Site{0x1ca0ed3, kRouteRight, &RouteRightChild},
    Site{0x1ca0fb7, kEnter, &EnterChild},
    Site{0x1ca31f9, kRightExposure, &EnableRightExposure},
    Site{0x1f93b5b, kLightingSelection, &SelectRightLightingInputs},
    Site{0x1f9f135, kWorldView, &ObserveWorldView},
    Site{0x1f9bc7a, kEffectsView, &RouteSharedEffectsView},
    Site{0x1fcf6f2, kApplyView, &ObserveApplyView},
    Site{0x1fcf947, kApplyMode, &MatchWorldApplyMode},
    Site{0x1c54c07, kAfterApply, &AfterWorldApply},
    Site{0x1ca1009, kLeave, &LeaveWrapper},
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
    const auto sites = std::span{kSites}.first(chooseStock ? kSites.size() : kSites.size() - 2);
    auto* image = reinterpret_cast<std::byte*>(game);
    constexpr std::array<std::uint32_t, 2> authoredViews{0, kAuthoredRightView};
    if (std::memcmp(image + kAuthoredViewTable, authoredViews.data(), sizeof(authoredViews)) != 0) {
        Log("Native dual-view graph capture skipped due to a different view-slot table.");
        return false;
    }
    for (const auto& site : sites) {
        if (std::memcmp(image + site.rva, site.expected.data(), site.expected.size()) != 0) {
            Log("Native dual-view graph capture skipped due to different game instructions.");
            return false;
        }
    }
    try {
        auto hooks = std::make_unique<std::array<SafetyHookMid, kSites.size()>>();
        for (std::size_t i = 0; i < sites.size(); ++i) {
            (*hooks)[i] = safetyhook::create_mid(image + sites[i].rva, sites[i].callback);
            if (!(*hooks)[i]) {
                return false;
            }
        }
        authoredRightEntry = reinterpret_cast<std::uintptr_t>(image + kAuthoredViewTable + sizeof(std::uint32_t));
        hooks.release();
        ready.store(true, std::memory_order_release);
        return true;
    } catch (...) {
        return false;
    }
}

}
