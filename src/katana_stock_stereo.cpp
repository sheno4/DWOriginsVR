#include "katana_stock_stereo.hpp"

#include "katana_dlss_stereo.hpp"
#include "katana_eye_capture.hpp"
#include "katana_eye_bindings.hpp"
#include "katana_native_views.hpp"
#include "katana_stereo.hpp"
#include "log.hpp"
#include "mod.hpp"

#include <safetyhook.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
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
constexpr std::uint32_t kWorldColorBegin = 0x0027545a;
constexpr std::uint32_t kWorldColorClear = 0x4f9162df;
constexpr std::uint32_t kBeginSceneClass = 0xe2c0442a;
constexpr std::uint32_t kClearSceneClass = 0xcd713e46;
constexpr std::uint32_t kNestedView = 0x80000000;
constexpr std::size_t kAuthoredViewTable = 0x2f945e8;
constexpr std::size_t kWorldShadowRendererVtable = 0x33ef168;
constexpr std::size_t kTargetEntrySize = 0x268;
constexpr std::size_t kSlotArray = 0x158;
constexpr std::size_t kViewport = 0x1e9c;
constexpr std::size_t kSkyLight = 0x3c70;
constexpr std::size_t kWriter = 0x20;
constexpr std::size_t kWriterTargets = 0x2990;
constexpr std::size_t kWriterTargetCount = 0x2998;
constexpr std::size_t kWriterTargetIndex = 0x299c;
constexpr std::size_t kSkyCameraPayloadOffset = 0x10;
constexpr std::size_t kSkyDrawReturnOffset = 0x9238;
constexpr std::size_t kSkyDrawResultRva = 0x1fc95ba;
constexpr std::size_t kExposurePublishRva = 0x1ca3728;
constexpr std::size_t kExposureTextureVtable = 0x35629d8;
constexpr std::size_t kExposureTextureSurface = 0x68;
constexpr std::size_t kViewSettingEyeTextures = 0x468;
constexpr std::size_t kPublishedExposureTexture = 0x50;
constexpr std::size_t kSurfaceVtable = 0x355eb78;
constexpr std::size_t kClearColorValue = 0x1fd80e0;
constexpr std::size_t kClearBindings = 0x1c7d790;
constexpr std::size_t kPushColorBinding = 0x9d8b90;
constexpr std::size_t kCopyColorBinding = 0x220c040;
constexpr std::size_t kPopColorBinding = 0x9d8060;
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

struct ColorBinding {
    std::int32_t depth{};
    const void* surface{};
};

struct Recording {
    KatanaScenePackage scene;
    std::optional<KatanaNativeViewPair> pair;
    std::uintptr_t stack{};
    const void* context{};
    const void* package{};
    const void* graph{};
    const void* rightGraphOwner{};
    void* writer{};
    ColorBinding base;
    const void* primarySceneColor{};
    const void* primaryExposureTexture{};
    std::optional<float> primaryLuminance;
    std::optional<float> primaryExposureScale;
    std::optional<float> primaryApplyExposure;
    std::optional<float> primaryToneMapScale;
    std::uint32_t slot{};
    std::uint32_t viewEyes{};
    std::uint32_t applyEyes{};
    std::uint32_t colorEyes{};
    const std::byte* skyCameraPayload{};
    std::uintptr_t skyDrawCallerStack{};
    std::uint32_t skyProjectionEyes{};
    std::uint32_t skyRayOpticsEyes{};
    std::uint32_t skyCallEyes{};
    std::uint32_t skyCompositeEyes{};
    std::array<std::uint32_t, 2> skyResults{};
    std::array<std::optional<std::uint32_t>, 2> dlssViewports{};
    bool worldPackage{};
    bool rightReflectionBindings{};
};

thread_local Recording recording;
struct SceneRenderInputs {
    const void* scene{};
    const void* atmosphere{};
    const void* cloudMaterial{};
    const void* cloudDetailMaterial{};
    bool operator==(const SceneRenderInputs&) const = default;
};
thread_local SceneRenderInputs lastReportedScene;
thread_local unsigned sceneRevision;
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
    StereoWorldBindingsMissing = 1u << 7,
    ShadowBounds = 1u << 8,
    BattleChildren = 1u << 9,
    MissingBattleChild = 1u << 10,
    StereoWorldBindingsReady = 1u << 11,
    SharedSkyLight = 1u << 12,
    SceneLighting = 1u << 13,
    StereoExposure = 1u << 14,
    RightReflectionHistory = 1u << 15,
    RightSceneClear = 1u << 17,
    DlssViewports = 1u << 18,
    RightNativeSceneClear = 1u << 19,
    EyeExposureCopied = 1u << 20,
    EyeExposureUnavailable = 1u << 21,
    StereoToneMap = 1u << 22,
    WorldExposureCopied = 1u << 23,
    WorldExposureUnavailable = 1u << 24,
    RightShadowCacheFixed = 1u << 25,
    RightSubLightShadows = 1u << 26,
    SsaoAsymmetricRays = 1u << 27,
    ClusterAsymmetricFrustum = 1u << 28,
    NatureSkyUpdateOptics = 1u << 29,
    CsmAsymmetricBounds = 1u << 30,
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

bool IsStereoPass(std::uintptr_t context, std::uintptr_t package, std::uint32_t slot) noexcept {
    const auto& work = recording;
    return work.pair && reinterpret_cast<const void*>(context) == work.context &&
           reinterpret_cast<const void*>(package) == work.scene.package && slot == work.slot &&
           work.colorEyes == (slot == 0 ? 0u : 1u) &&
           Read<std::uint32_t>(work.context, 0x788) == (kNestedView | slot);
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
            pair->views[1] == View(package, kKatanaStereoRightSlot) &&
            IsFullView(pair->views[1]) && BeginKatanaEyeCapture(*pair)) {
            recording.pair = pair;
        }
        return;
    }

    if (originalBattle && slot == (kNestedView | kKatanaStereoRightSlot) && ctx.rsp == recording.stack &&
        renderContext == recording.context && package == recording.scene.package &&
        graph != recording.graph && recording.colorEyes == 1 && recording.pair &&
        activeColor && activeColor->depth == recording.base.depth && activeColor->surface == recording.base.surface) {
        recording.slot = kKatanaStereoRightSlot;
        recording.rightGraphOwner = reinterpret_cast<const void*>(ctx.rbx);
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

bool HasSkyLight(const void* record) noexcept {
    return record && Read<const void*>(record, 8);
}

void SupplyRightSkyLight(std::uintptr_t package, std::uintptr_t& lightRegister) noexcept {
    const auto& work = recording;
    if (!work.pair || work.slot != kKatanaStereoRightSlot || work.colorEyes != 1 ||
        reinterpret_cast<const void*>(package) != work.scene.package ||
        HasSkyLight(reinterpret_cast<const void*>(lightRegister))) {
        return;
    }
    const auto* sun = Read<const void*>(work.pair->views[0], kSkyLight);
    if (HasSkyLight(sun)) {
        // These consumers read the world light's direction and radiance. The
        // right view, render context and writable texture bindings stay intact.
        lightRegister = reinterpret_cast<std::uintptr_t>(sun);
        if (FirstReport(Stage::SharedSkyLight)) {
            Log("Katana supplied the same-frame directional light to a right-eye sky or exposure pass.");
        }
    }
}

void ResolveRightSkyUpdate(SafetyHookContext& ctx) noexcept {
    if (ctx.rsi == kKatanaStereoRightSlot && reinterpret_cast<const void*>(ctx.r15) == recording.context) {
        SupplyRightSkyLight(ctx.r13, ctx.rax);
    }
}

void ResolveRightSkyDraw(SafetyHookContext& ctx) noexcept {
    if (ctx.rdi == kKatanaStereoRightSlot && reinterpret_cast<const void*>(ctx.r15) == recording.context) {
        SupplyRightSkyLight(ctx.rsi, ctx.rcx);
    }
}

void ResolveRightSkyAmbient(SafetyHookContext& ctx) noexcept {
    if (recording.pair && reinterpret_cast<const void*>(ctx.rax) == recording.pair->views[1]) {
        SupplyRightSkyLight(ctx.rdi, ctx.r14);
    }
}

void PreserveSkyProjection(SafetyHookContext& ctx) noexcept {
    auto& work = recording;
    const auto slot = ReadAt<std::uint32_t>(ctx.rbp - 0x7c);
    if (!work.scene.package || slot != work.slot ||
        reinterpret_cast<const void*>(ctx.r12) != work.context ||
        ReadAt<const void*>(ctx.rbp - 0x70) != work.scene.package ||
        Read<std::uint32_t>(work.context, 0x788) != (kNestedView | slot) ||
        ctx.rcx != ctx.rbp + 0x1d40 || (ctx.rdx & 0xff) != 1 || (ctx.r8 & 0xff) != 1) {
        return;
    }
    const auto* view = slot == 0 ? work.scene.trackedPrimaryView
                                : (work.pair ? work.pair->views[1] : nullptr);
    constexpr std::size_t projection = 0xc0;
    constexpr std::size_t projectionSize = 16 * sizeof(float);
    auto* localCamera = reinterpret_cast<std::byte*>(ctx.rcx);
    if (!view || view != View(work.scene.package, slot) ||
        std::memcmp(localCamera + projection, view + projection, projectionSize) != 0) {
        return;
    }
    // Keep the eye's basis and frustum. The camera update can reconstruct
    // the look-at basis and apply the authored view angle a second time.
    constexpr std::size_t eyeHeight = 0x14;
    const auto* sourceCamera = reinterpret_cast<const std::byte*>(ctx.rbp + 0x1eb0);
    if (!PreserveKatanaSkyView({localCamera, KatanaCameraBasis{}.size()}, Read<float>(sourceCamera, eyeHeight))) {
        return;
    }
    // The original update still runs and sees both matrices up to date.
    localCamera[0x160] = std::byte{0};
    localCamera[0x161] = std::byte{0};
    ctx.rdx &= ~std::uintptr_t{0xff};
    ctx.r8 &= ~std::uintptr_t{0xff};
    const auto returnSlot = ctx.rbp + kSkyDrawReturnOffset;
    if (!work.skyCameraPayload && ReadAt<const void*>(returnSlot) == gameImage + kSkyDrawResultRva) {
        work.skyCameraPayload = localCamera + kSkyCameraPayloadOffset;
        work.skyDrawCallerStack = returnSlot + sizeof(std::uintptr_t);
    }
    work.skyProjectionEyes |= slot == 0 ? 1u : 2u;
}

void PreserveSkyRayOptics(SafetyHookContext& ctx) noexcept {
    auto& work = recording;
    if (!work.skyCameraPayload || ctx.rsp >= work.skyDrawCallerStack ||
        reinterpret_cast<const std::byte*>(ctx.r14) != work.skyCameraPayload ||
        !IsStereoPass(reinterpret_cast<std::uintptr_t>(work.context),
                      reinterpret_cast<std::uintptr_t>(work.scene.package), work.slot)) {
        return;
    }
    // The sky material holds the first camera's payload. The native cloud
    // branch has just built a second camera with a zero origin and its own
    // depth range. Restore this eye's orientation and lens before it unprojects
    // the four cloud rays from that second camera.
    constexpr auto cameraSize = KatanaCameraBasis{}.size();
    auto* rayCamera = reinterpret_cast<std::byte*>(ctx.rbp + 0x1b0);
    const auto* skyCamera = work.skyCameraPayload - kSkyCameraPayloadOffset;
    if (PreserveKatanaSkyRayOptics({rayCamera, cameraSize}, {skyCamera, cameraSize})) {
        work.skyRayOpticsEyes |= work.slot == 0 ? 1u : 2u;
    }
}

void ObserveSkyDrawResult(SafetyHookContext& ctx) noexcept {
    if (recording.skyDrawCallerStack == ctx.rsp) {
        recording.skyCameraPayload = nullptr;
        recording.skyDrawCallerStack = 0;
    }
    if (!recording.pair || reinterpret_cast<const void*>(ctx.rsi) != recording.scene.package) {
        return;
    }
    const auto slot = ReadAt<std::uint32_t>(ctx.rbp - 0x78);
    const auto arg = ReadAt<std::uintptr_t>(ctx.rbp - 0x60);
    if ((slot == 0 || slot == kKatanaStereoRightSlot) && arg &&
        IsStereoPass(ReadAt<std::uintptr_t>(arg + 0xf0), ctx.rsi, slot)) {
        const auto eye = slot == 0 ? 0u : 1u;
        recording.skyCallEyes |= 1u << eye;
        recording.skyResults[eye] = static_cast<std::uint32_t>(ctx.rax);
    }
}

void ObserveSkyComposite(SafetyHookContext& ctx) noexcept {
    const auto slot = ReadAt<std::uint32_t>(ctx.rbp - 0x7c);
    if ((slot == 0 || slot == kKatanaStereoRightSlot) &&
        IsStereoPass(ReadAt<std::uintptr_t>(ctx.rbp + 0x1d30), ReadAt<std::uintptr_t>(ctx.rbp - 0x70), slot)) {
        recording.skyCompositeEyes |= slot == 0 ? 1u : 2u;
    }
}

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

void FixSsaoRayParam1(SafetyHookContext& ctx) noexcept {
    if (!ready.load(std::memory_order_acquire) || !ctx.rbp || !ctx.rdi || ctx.r8 != ctx.rdi + 0x1340) {
        return;
    }
    const auto* projection = reinterpret_cast<const std::byte*>(ctx.rbp + 0x320);
    std::array<float, 4> ray{};
    if (ComputeKatanaAsymmetricUvToViewRay({projection, 16 * sizeof(float)}, ray)) {
        std::memcpy(reinterpret_cast<void*>(ctx.r8), ray.data(), sizeof(ray));
        if (FirstReport(Stage::SsaoAsymmetricRays)) {
            Log("Katana applied asymmetric VR projection rays to SSAO depth reconstruction.");
        }
    }
}

void FixSsaoRayParam2(SafetyHookContext& ctx) noexcept {
    if (!ready.load(std::memory_order_acquire) || !ctx.rbp) {
        return;
    }
    const auto* projection = reinterpret_cast<const std::byte*>(ctx.rbp + 0x320);
    std::array<float, 4> ray{};
    if (ComputeKatanaAsymmetricUvToViewRay({projection, 16 * sizeof(float)}, ray)) {
        std::memcpy(ctx.xmm9.f32, ray.data(), sizeof(ray));
        if (FirstReport(Stage::SsaoAsymmetricRays)) {
            Log("Katana applied asymmetric VR projection rays to SSAO depth reconstruction.");
        }
    }
}

void FixClusterLightFrustum(SafetyHookContext& ctx) noexcept {
    if (!ready.load(std::memory_order_acquire) || !ctx.rdi || !ctx.rbp || ctx.rdx != ctx.rbp - 0x29) {
        return;
    }
    auto* tempProjection = reinterpret_cast<std::byte*>(ctx.rdx);
    const auto* sourceProjection = reinterpret_cast<const std::byte*>(ctx.rdi + 0xb0);
    if (ApplyKatanaAsymmetricFrustumLens({tempProjection, 16 * sizeof(float)},
                                         {sourceProjection, 16 * sizeof(float)}) &&
        FirstReport(Stage::ClusterAsymmetricFrustum)) {
        Log("Katana preserved asymmetric VR frustum offsets for clustered light culling.");
    }
}

void PreserveNatureSkyUpdateProjection(SafetyHookContext& ctx) noexcept {
    if (!ready.load(std::memory_order_acquire) || !ctx.rbp) {
        return;
    }
    auto* localCamera = reinterpret_cast<std::byte*>(ctx.rbp + 0x1c70);
    const auto* sourceCamera = reinterpret_cast<const std::byte*>(ctx.rbp + 0x1de0);
    if (PreserveKatanaShiftedSkyView({localCamera, KatanaCameraBasis{}.size()},
                                     {sourceCamera, KatanaCameraBasis{}.size()}) &&
        FirstReport(Stage::NatureSkyUpdateOptics)) {
        Log("Katana preserved asymmetric VR optics in NatureSky aerial-perspective update.");
    }
}

void WidenCsmShadowFrustum(SafetyHookContext& ctx) noexcept {
    if (!ready.load(std::memory_order_acquire) || !ctx.r14 || !ctx.rsp) {
        return;
    }
    const auto* projection = reinterpret_cast<const std::byte*>(ctx.r14 + 0xb0);
    float maxTanX = 0.0f;
    float maxTanY = 0.0f;
    if (!ComputeKatanaAsymmetricMaxTan({projection, 16 * sizeof(float)}, maxTanX, maxTanY)) {
        return;
    }
    const auto tanX = ReadAt<float>(ctx.rsp + 0x38);
    const auto tanY = ReadAt<float>(ctx.rsp + 0x40);
    bool widened = false;
    if (maxTanX > tanX) {
        std::memcpy(reinterpret_cast<void*>(ctx.rsp + 0x38), &maxTanX, sizeof(maxTanX));
        widened = true;
    }
    if (maxTanY > tanY) {
        std::memcpy(reinterpret_cast<void*>(ctx.rsp + 0x40), &maxTanY, sizeof(maxTanY));
        widened = true;
    }
    if (widened && FirstReport(Stage::CsmAsymmetricBounds)) {
        Log("Katana widened CSM shadow frustum tangents for asymmetric VR eye lenses.");
    }
}

void ResolveRightLightingInput(SafetyHookContext& ctx) noexcept {
    if (static_cast<std::uint32_t>(ctx.rdx) != kKatanaStereoRightSlot || !recording.pair) {
        return;
    }
    // Get the input for the two ViewSetting exposure calls and NatureSky draw.
    // Other routines using this accessor keep their native per-view result.
    const auto* caller = ReadAt<const void*>(ctx.rsp);
    if (caller == gameImage + 0x1ca3113 || caller == gameImage + 0x1ca3984 || caller == gameImage + 0x1ee1f16) {
        SupplyRightSkyLight(ctx.rcx, ctx.rax);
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
        const auto color = GetColorBinding(work.writer);
        work.primarySceneColor = executed && color && color->depth > work.base.depth ? color->surface : nullptr;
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
    if (!executed || !IsNode(record, instance, kWorldApply, kApplyClass)) {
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
            char message[224]{};
            std::snprintf(message, sizeof(message),
                          "Katana NatureSky scene=%u inputs=%#x/%#x called=%#x eyeOptics=%#x rayOptics=%#x prepasses=%u/%u composite=%#x sharedHistory=%u.",
                          ++sceneRevision, skyInputs(left), skyInputs(right), work.skyCallEyes, work.skyProjectionEyes,
                          work.skyRayOpticsEyes, work.skyResults[0], work.skyResults[1], work.skyCompositeEyes,
                          static_cast<unsigned>(sharedHistory));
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
constexpr std::uint8_t kShadowAccessor[]{0x48, 0x8b, 0x81, 0x38, 0x3d, 0x00, 0x00, 0x48, 0x85, 0xc0,
                                        0x74, 0x09, 0x48, 0x8b, 0x40, 0x20, 0x48, 0x85, 0xc0, 0x75, 0x03,
                                        0x33, 0xc0, 0xc3, 0x48, 0x8b, 0x00, 0xc3};
constexpr std::uint8_t kShadowVtableStore[]{0x48, 0x8d, 0x05, 0x59, 0x82, 0x73, 0x02, 0x48, 0x89, 0x07};
constexpr std::uint8_t kShadowBoundsStore[]{0x48, 0x8d, 0x86, 0x50, 0x02, 0x00, 0x00,
                                           0xc7, 0x86, 0x90, 0x0c, 0x00, 0x00, 0x02, 0x00, 0x00, 0x00,
                                           0x8b, 0x8e, 0x90, 0x0c, 0x00, 0x00,
                                           0x48, 0x89, 0x86, 0xa0, 0x0c, 0x00, 0x00};
constexpr std::uint8_t kWorldView[]{0x48, 0x89, 0x9c, 0x24, 0xb0, 0x0b, 0x00, 0x00, 0x33, 0xc0};
constexpr std::uint8_t kSkyUpdate[]{0x48, 0x85, 0xc0, 0x0f, 0x84, 0x5a, 0x0f, 0x00, 0x00};
constexpr std::uint8_t kSkyDraw[]{0x48, 0x85, 0xc9, 0x0f, 0x84, 0xca, 0x01, 0x00, 0x00};
constexpr std::uint8_t kSkyAmbient[]{0x4d, 0x85, 0xf6, 0x74, 0x06, 0x4d, 0x8b, 0x76, 0x08};
constexpr std::uint8_t kSkyProjection[]{0xe8, 0x77, 0xd0, 0x4d, 0x00, 0x41, 0x0f, 0x28, 0x45, 0x00};
constexpr std::uint8_t kSkyRayOptics[]{0x0f, 0x28, 0x85, 0x30, 0x02, 0x00, 0x00,
                                     0x48, 0x8d, 0x95, 0x70, 0x02, 0x00, 0x00};
constexpr std::uint8_t kSkyDrawResult[]{0x4c, 0x8b, 0x75, 0x90, 0x8b, 0xd8, 0x4c, 0x8b, 0x7d, 0xb0};
constexpr std::uint8_t kSkySplitComposite[]{0xe8, 0x36, 0x76, 0x73, 0x00, 0x44, 0x8b, 0x4d, 0x98};
constexpr std::uint8_t kSkySingleComposite[]{0xe8, 0xe3, 0x75, 0x73, 0x00, 0x44, 0x8b, 0x4d, 0x98};
constexpr std::uint8_t kClearColorValueBytes[]{0x48, 0x85, 0xd2, 0x74, 0x3a, 0xf6, 0x41, 0x28, 0x02};
constexpr std::uint8_t kClearBindingsBytes[]{0x48, 0x83, 0xec, 0x38, 0x48, 0x8b, 0x49, 0x20, 0x45, 0x8b, 0xd0};
constexpr std::uint8_t kPushColorBindingBytes[]{0x48, 0x89, 0x5c, 0x24, 0x08, 0x57, 0x48, 0x83, 0xec, 0x30};
constexpr std::uint8_t kCopyColorBindingBytes[]{0x48, 0x83, 0xec, 0x38, 0x48, 0x8b, 0x05, 0x0d, 0x1a, 0x96, 0x01};
constexpr std::uint8_t kPopColorBindingBytes[]{0x4c, 0x63, 0x81, 0x9c, 0x29, 0x00, 0x00, 0x44, 0x8b, 0xca};
constexpr std::uint8_t kPublishExposure[]{0x48, 0x85, 0xf6, 0x74, 0x0b, 0x48, 0x8b, 0xd0,
                                         0x48, 0x8b, 0xce, 0xe8, 0xb8, 0x49, 0x01, 0x00};
constexpr std::uint8_t kToneMapScale[]{0xf3, 0x0f, 0x10, 0x35, 0xd7, 0x3c, 0x5e, 0x01};
constexpr std::uint8_t kDlssEvaluation[]{0x48, 0x8b, 0x93, 0x80, 0x00, 0x00, 0x00};
constexpr std::uint8_t kLightingInput[]{0x48, 0x85, 0xc0, 0x74, 0x05, 0x48, 0x8b, 0x40, 0x08, 0xc3};
constexpr std::uint8_t kSceneLuminance[]{0xf3, 0x0f, 0x10, 0x46, 0x18, 0x0f, 0x28, 0xcf};
constexpr std::uint8_t kExposureScale[]{0x48, 0x8d, 0x0d, 0x5c, 0xb0, 0xf4, 0x01, 0xbe, 0x05, 0x00, 0x00, 0x00};
constexpr std::uint8_t kTemporalReflection[]{0x83, 0xfb, 0x20, 0x0f, 0x83, 0x69, 0x27, 0x00, 0x00};
constexpr std::uint8_t kTemporalReflectionMerge[]{0x41, 0x83, 0xff, 0x20, 0x0f, 0x83, 0x1f, 0x1b, 0x00, 0x00};
constexpr std::uint8_t kRightBattleChild[]{0x49, 0x89, 0x04, 0x24, 0x48, 0x85, 0xc0};
constexpr std::uint8_t kApplyView[]{0xe8, 0xa9, 0x0e, 0xa0, 0xfe, 0xb1, 0x01, 0xeb, 0x02};
constexpr std::uint8_t kApplyExposure[]{0xe8, 0x2c, 0xc9, 0xf7, 0xff, 0xf3, 0x44, 0x0f, 0x10, 0x1d};
constexpr std::uint8_t kAfterApply[]{0x45, 0x84, 0xed, 0x74, 0x40, 0x49, 0x8b, 0x8f, 0xf0, 0x00, 0x00, 0x00};
constexpr std::uint8_t kLeave[]{0x4c, 0x8b, 0x7c, 0x24, 0x40, 0x4c, 0x8b, 0x74, 0x24, 0x48};
constexpr std::uint8_t kShadowCascadeCacheOob[]{
    0xe8, 0x88, 0x7f, 0xdc, 0xfe, 0x8b, 0x93, 0x60, 0x05, 0x00, 0x00, 0x4c, 0x8d, 0x83,
};
constexpr std::uint8_t kPointShadowSlot[]{
    0x48, 0x83, 0xec, 0x28, 0x41, 0x8d, 0x40, 0xff, 0x83, 0xf8, 0x0e, 0x76, 0x14,
};
constexpr std::uint8_t kSpotShadowSlot[]{
    0x41, 0x8d, 0x40, 0xff, 0x33, 0xd2, 0x4c, 0x8b, 0xc9, 0x83, 0xf8, 0x0e, 0x76, 0x14,
};
constexpr std::uint8_t kSsaoRayParam1[]{
    0xe8, 0x13, 0xe5, 0xc0, 0xfe, 0x48, 0x8b, 0x47, 0x20, 0x48, 0x85, 0xc0,
};
constexpr std::uint8_t kSsaoRayParam2[]{
    0x44, 0x0f, 0x11, 0x49, 0x04, 0x48, 0x8b, 0xcf, 0x45, 0x0f, 0x57, 0xd7,
};
constexpr std::uint8_t kClusterCullFrustum1[]{
    0xe8, 0x07, 0x4d, 0xd7, 0xfd, 0x48, 0x8d, 0x8b, 0xa0, 0x13, 0x00, 0x00, 0x0f, 0x29, 0x45, 0xd7,
};
constexpr std::uint8_t kClusterCullFrustum2[]{
    0xe8, 0x75, 0x48, 0xd7, 0xfd, 0x48, 0x8d, 0x8b, 0xa0, 0x13, 0x00, 0x00, 0x0f, 0x29, 0x45, 0xd7,
};
constexpr std::uint8_t kNatureSkyUpdateProj[]{
    0x0f, 0x28, 0x85, 0xf0, 0x1c, 0x00, 0x00, 0x48, 0x8d, 0x95, 0x30, 0x1d, 0x00, 0x00,
};
constexpr std::uint8_t kCsmShadowFrustumTan[]{
    0xe8, 0x39, 0x2a, 0xfe, 0xff, 0x44, 0x0f, 0x28, 0x84, 0x24, 0xa0, 0x05, 0x00, 0x00,
};
constexpr std::array kSites{
    Site{0x1ca0ed3, kGuardRight, &GuardRightChild},
    Site{0x1ca0fb7, kEnter, &EnterChild},
    Site{0x1f9f135, kWorldView, &ObserveWorldView},
    Site{0x1ee00bb, kSkyUpdate, &ResolveRightSkyUpdate},
    Site{0x1ee04a7, kNatureSkyUpdateProj, &PreserveNatureSkyUpdateProjection},
    Site{0x1fc941a, kSkyDraw, &ResolveRightSkyDraw},
    Site{0x1ee119b, kSkyAmbient, &ResolveRightSkyAmbient},
    Site{0x1ee1fb4, kSkyProjection, &PreserveSkyProjection},
    Site{0x2616bbc, kSkyRayOptics, &PreserveSkyRayOptics},
    Site{0x261701a, kSkyRayOptics, &PreserveSkyRayOptics},
    Site{kSkyDrawResultRva, kSkyDrawResult, &ObserveSkyDrawResult},
    Site{0x1ee4515, kSkySplitComposite, &ObserveSkyComposite},
    Site{0x1ee4568, kSkySingleComposite, &ObserveSkyComposite},
    Site{0x1ef1433, kShadowCascadeCacheOob, &FixRightShadowCascadeCache},
    Site{0x1a6ac70, kPointShadowSlot, &EnableRightSubLightShadow},
    Site{0x1a6acd0, kSpotShadowSlot, &EnableRightSubLightShadow},
    Site{0x1cf5ad8, kSsaoRayParam1, &FixSsaoRayParam1},
    Site{0x1cf6f96, kSsaoRayParam2, &FixSsaoRayParam2},
    Site{0x2372df4, kClusterCullFrustum1, &FixClusterLightFrustum},
    Site{0x2373286, kClusterCullFrustum2, &FixClusterLightFrustum},
    Site{0x23a9612, kCsmShadowFrustumTan, &WidenCsmShadowFrustum},
    Site{0x1ef7306, kLightingInput, &ResolveRightLightingInput},
    Site{0x1ca3187, kSceneLuminance, &MatchSceneLuminance},
    Site{0x1ca33ec, kExposureScale, &MatchExposureScale},
    Site{kExposurePublishRva, kPublishExposure, &MatchPublishedExposure},
    Site{0x1fb7314, kTemporalReflection, &ProtectPrimaryReflectionHistory},
    Site{0x1fbbf3a, kTemporalReflectionMerge, &SkipRightTemporalReflectionMerge},
    Site{0x1fcf6f2, kApplyView, &ObserveApplyView},
    Site{0x1fcf75f, kApplyExposure, &MatchApplyExposure},
    Site{0x1fcdf29, kToneMapScale, &MatchToneMapScale},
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
                Log("Native dual-view graph capture skipped due to different game instructions.");
                return false;
            }
        }
    }
    try {
        auto hooks = std::make_unique<std::array<SafetyHookMid, kSites.size() + kSelectSites.size() + kDlssSites.size()>>();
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
        for (const auto& site : kDlssSites) {
            if (std::memcmp(image + site.rva, site.expected.data(), site.expected.size()) == 0) {
                (*hooks)[index++] = safetyhook::create_mid(image + site.rva, site.callback);
            }
        }
        if (chooseStock && !InstallKatanaEyeBindings(game)) {
            Log("Katana did not install private right-eye graph bindings.");
        }
        if (chooseStock && !InstallKatanaDlssStereo(game)) {
            Log("Katana did not install per-eye DLSS stereo isolation.");
        }
        hooks.release();
        ready.store(true, std::memory_order_release);
        return true;
    } catch (...) {
        return false;
    }
}

}
