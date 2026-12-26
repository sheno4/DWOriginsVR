#include "katana_stereo_ui_internal.hpp"

#include "katana_native_views.hpp"
#include "katana_stereo.hpp"
#include "log.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <optional>
#include <span>

namespace dwvr::stock_stereo_detail {
namespace {

using namespace ui_detail;

constexpr std::size_t kWorldMapTownUpdatePosRva = 0x15e6270;
constexpr std::size_t kMiscBHelperWorldGateRva = 0x15cf327;
constexpr std::size_t kMiscBHelperWorldMergeRva = 0x15cf342;
constexpr std::size_t kUnitApplyScreenPosRva = 0x17e8980;
constexpr std::size_t kWorldToScreenRva = 0x184fdf0;

constexpr std::uintptr_t kW2sDrawPriorityReturnRva = 0x1defeb;
constexpr std::uintptr_t kW2sOverworldReturnRva = 0x10b36bc;
constexpr std::uintptr_t kW2sMiscAnchorAReturnRva = 0x128e12f;
constexpr std::uintptr_t kW2sOverworldMapReturnRva = 0x13869b2;
constexpr std::uintptr_t kW2sMiscAnchorBReturnRva = 0x17c519f;
constexpr std::uintptr_t kW2sOverheadFeetReturnRva = 0x17e88d0;
constexpr std::uintptr_t kW2sUnitAnchorReturnRva = 0x17e85bd;

constexpr std::uintptr_t kOverworldDepthReturnRva = 0x10b3747;
constexpr std::uintptr_t kMiscDepthAReturnRva = 0x128e2f0;
constexpr std::uintptr_t kMiscDepthBReturnRva = 0x17c5360;
constexpr std::uintptr_t kUnitDepthReturnRva = 0x17e87c3;

constexpr std::uintptr_t kOverworldMapCall1RetRva = 0x13853da;
constexpr std::uintptr_t kOverworldMapCall2RetRva = 0x13854e7;
constexpr std::uintptr_t kMiscACall1RetRva = 0x128b8c6;
constexpr std::uintptr_t kMiscACall2RetRva = 0x128d67d;

// #334 2D HUD interact-prompt callers (widget class 0x14e2e60, whose 0x14e389b and
// 0x14e3977 unconditionally clear SslInstance+0x194 bit 1 to force #334 2D HUD):
// - 0x15f1e4d: World Map "按 A 进入城镇 / 进入小战斗" proximity prompt (MiscB)
// - 0x128adfa: Battlefield interact prompt twin (MiscA)
constexpr std::uintptr_t kMiscAFixedHudPromptRetRva = 0x128adfa;
constexpr std::uintptr_t kMiscBFixedHudPromptRetRva = 0x15f1e4d;

// Remaining #328 MiscA (0x128e020) and MiscB (0x17c5090) widget-positioning callers
// that forward into SetRootPos (0x17e3890) -> BindUnitLayout (0x11cd2f0).
constexpr std::uintptr_t kMiscASetRootCall1RetRva = 0x1289615;
constexpr std::uintptr_t kMiscASetRootCall2RetRva = 0x1289761;
constexpr std::uintptr_t kMiscASetRootCall3RetRva = 0x1289d5b;
constexpr std::uintptr_t kMiscBSetRootCall1RetRva = 0x1605e96;
constexpr std::uintptr_t kMiscBSetRootCall2RetRva = 0x1608e72;
constexpr std::uintptr_t kMiscBSetRootCall3RetRva = 0x1609382;

constexpr std::uintptr_t kHelper1282c90SetRootRetRva = 0x1282d00;
constexpr std::uintptr_t kHelper1286350SetRootRetRva = 0x12863cc;
constexpr std::uintptr_t kHelper15cf2d0SetRootRetRva = 0x15cf358;


struct UnitProjection {
    KatanaCameraBasis camera{};
    std::uintptr_t owner{}, sortOut{}, stack{}, source{}, result{}, depthReturn{};
    std::uintptr_t callerReturn{}, callerStack{};
    std::optional<OverheadMarker> marker;
};
thread_local alignas(16) UnitProjection unit{};

struct PendingOwnerMarker {
    OverheadMarker marker{};
    std::uintptr_t callerReturn{};
    std::uintptr_t callerStack{};
    bool active{};
    bool viaSetRootPos{};
    std::uint8_t commits{};
};
thread_local PendingOwnerMarker pendingOwner{};

struct OverheadHeadVpCache {
    std::uintptr_t scene{};
    std::array<std::byte, 64> viewProj{};
    ULONGLONG tickMs{};
    bool valid{};
};
SRWLOCK headVpLock = SRWLOCK_INIT;
OverheadHeadVpCache cachedHeadVp{};



ULONGLONG MarkerTtlMs(const OverheadMarker& marker) noexcept {
    return marker.owner != 0u ? kOverheadOwnedMarkerTtlMs : kOverheadAnonMarkerTtlMs;
}

bool IsFixed2dHudPromptCaller(std::uintptr_t sourceRva, std::uintptr_t callerRva) noexcept {
    return (sourceRva == kW2sMiscAnchorBReturnRva && callerRva == kMiscBFixedHudPromptRetRva) ||
           (sourceRva == kW2sMiscAnchorAReturnRva && callerRva == kMiscAFixedHudPromptRetRva);
}

bool IsSetRootPosPendingOwnerCaller(std::uintptr_t sourceRva, std::uintptr_t callerRva) noexcept {
    if (sourceRva == kW2sMiscAnchorAReturnRva) {
        return callerRva == kMiscASetRootCall1RetRva || callerRva == kMiscASetRootCall2RetRva ||
               callerRva == kMiscASetRootCall3RetRva;
    }
    if (sourceRva == kW2sMiscAnchorBReturnRva) {
        return callerRva == kMiscBSetRootCall1RetRva || callerRva == kMiscBSetRootCall2RetRva ||
               callerRva == kMiscBSetRootCall3RetRva;
    }
    return false;
}

bool MatchesSetRootPosHelperRet(std::uintptr_t pendingCallerRva, std::uintptr_t setRootPosCallerRva) noexcept {
    switch (pendingCallerRva) {
        case kMiscASetRootCall1RetRva:
        case kMiscBSetRootCall1RetRva:
            return setRootPosCallerRva == kHelper1282c90SetRootRetRva;
        case kMiscASetRootCall2RetRva:
            return setRootPosCallerRva == kHelper1286350SetRootRetRva;
        case kMiscASetRootCall3RetRva:
            return setRootPosCallerRva == kHelper1282c90SetRootRetRva ||
                   setRootPosCallerRva == kHelper1286350SetRootRetRva;
        case kMiscBSetRootCall2RetRva:
        case kMiscBSetRootCall3RetRva:
            return setRootPosCallerRva == kHelper15cf2d0SetRootRetRva;
        default:
            return false;
    }
}

std::uint8_t MaxSetRootPosCommits(std::uintptr_t pendingCallerRva) noexcept {
    // 0x1605e96 positions two sibling widgets ([rbx+0x88] and [rbx+0x90]) from one
    // MiscB projection, and 0x1289d5b can dispatch to both 0x1282c90 and 0x1286350.
    return (pendingCallerRva == kMiscBSetRootCall1RetRva || pendingCallerRva == kMiscASetRootCall3RetRva)
               ? std::uint8_t{2}
               : std::uint8_t{1};
}

bool IsVerifiedPendingOwnerCaller(std::uintptr_t sourceRva, std::uintptr_t callerRva) noexcept {
    if (IsSetRootPosPendingOwnerCaller(sourceRva, callerRva)) {
        return true;
    }
    if (sourceRva == kW2sOverworldMapReturnRva) {
        return callerRva == kOverworldMapCall1RetRva || callerRva == kOverworldMapCall2RetRva;
    }
    if (sourceRva == kW2sMiscAnchorAReturnRva) {
        return callerRva == kMiscACall1RetRva || callerRva == kMiscACall2RetRva;
    }
    return false;
}

bool IsOverheadAnchorReturn(std::uintptr_t returnRva) noexcept {
    constexpr std::array<std::uintptr_t, 6> kAnchorReturns{
        kW2sOverworldReturnRva, kW2sMiscAnchorAReturnRva, 0x1385c93,
        kW2sOverworldMapReturnRva, kW2sMiscAnchorBReturnRva, kW2sUnitAnchorReturnRva,
    };
    for (const auto expected : kAnchorReturns) {
        if (returnRva == expected) {
            return true;
        }
    }
    return false;
}

void RecordOverheadMarker(const OverheadMarker& next) noexcept {
    const auto& worldPos = next.worldPos;
    constexpr float kDedupRadiusUnitsSq = 2500.0f;  // 50 cm at 100 units/m
    AcquireSRWLockExclusive(&markerLock);
    const auto now = GetTickCount64();
    const auto alive = [now](const OverheadMarker& entry) {
        return entry.tickMs != 0 && now - entry.tickMs <= MarkerTtlMs(entry);
    };
    const auto update = [&](OverheadMarker& entry) {
        // A worker that finished late must not roll an owner back.
        if (next.tickMs < entry.tickMs) return;
        const bool prevHasRoot = entry.hasRootCanvas;
        const auto prevRoot = entry.rootCanvas;
        entry = next;
        if (!entry.hasRootCanvas && prevHasRoot) {
            entry.hasRootCanvas = true;
            entry.rootCanvas = prevRoot;
        }
    };
    if (next.owner) {
        const auto index = uiOwnership.FirstMarker(sharedMarkers, next.owner, [&](const auto& entry) {
            return entry.scene == next.scene && entry.source == next.source && alive(entry);
        });
        if (index != kMaxOverheadMarkers) {
            update(sharedMarkers[index]);
            ReleaseSRWLockExclusive(&markerLock);
            return;
        }
    }
    // Anonymous markers still need spatial deduplication. Only a new owner
    // or an anonymous marker can reach the eviction scan.
    std::size_t fallbackSlot = 0;
    ULONGLONG oldestTick = UINT64_MAX;
    bool foundFree = false;
    for (std::size_t i = 0; i < sharedMarkers.size(); ++i) {
        auto& entry = sharedMarkers[i];
        if (alive(entry)) {
            if (!next.owner && !entry.owner && entry.scene == next.scene && entry.source == next.source) {
                const float dx = entry.worldPos[0] - worldPos[0];
                const float dy = entry.worldPos[1] - worldPos[1];
                const float dz = entry.worldPos[2] - worldPos[2];
                if (dx * dx + dy * dy + dz * dz <= kDedupRadiusUnitsSq) {
                    update(entry);
                    ReleaseSRWLockExclusive(&markerLock);
                    return;
                }
            }
            if (!foundFree && entry.tickMs < oldestTick) {
                oldestTick = entry.tickMs;
                fallbackSlot = i;
            }
        } else if (!foundFree) {
            foundFree = true;
            fallbackSlot = i;
            if (next.owner || i >= markerLimit) break;
        }
    }
    uiOwnership.ReplaceMarker(fallbackSlot, sharedMarkers[fallbackSlot].owner, next.owner);
    sharedMarkers[fallbackSlot] = next;
    markerLimit = std::max(markerLimit, fallbackSlot + 1);
    ReleaseSRWLockExclusive(&markerLock);
}


void ReadUnitDepthMap(SafetyHookContext& ctx) noexcept {
    // At 17b24a9 xmm8/7 still hold rows 2 and 3 of the inverse SSL
    // projection. The native instructions subsequently broadcast lane Z.
    if (!unit.marker || !unit.stack || unit.stack != ctx.rsp + 0x3a48 || !gameImage) return;
    const auto image = reinterpret_cast<std::uintptr_t>(gameImage);
    const auto retAddr = ReadAt<std::uintptr_t>(unit.stack);
    if (retAddr < image) return;
    const auto retRva = retAddr - image;
    if (retRva != unit.depthReturn) return;
    const bool ownerMatched =
        retRva == kUnitDepthReturnRva ? (unit.owner == ctx.rsi)
        : retRva == kOverworldDepthReturnRva ? (unit.owner == ctx.rbp)
        : (retRva == kMiscDepthAReturnRva || retRva == kMiscDepthBReturnRva) ? (unit.sortOut == ctx.rsi)
        : false;
    if (!ownerMatched) return;
    const auto* p = unit.camera.data() + 0xc0;
    unit.marker->depthMap = {ctx.xmm8.f32[2], ctx.xmm7.f32[2],
                             Read<float>(p, 0x28), Read<float>(p, 0x2c), Read<float>(p, 0x38)};
}

void FinishUnitProjection(SafetyHookContext& ctx) noexcept {
    // 17e883b skips the feet query for whole groups of units. All active
    // layouts, including those groups, converge here before restoring R14.
    if (!unit.stack || unit.stack + sizeof(std::uintptr_t) != ctx.rsp ||
        unit.depthReturn != kUnitDepthReturnRva || unit.owner != ctx.rsi ||
        unit.result != ctx.rbx || unit.source != ctx.r14) return;
    auto marker = unit.marker;
    unit.stack = 0;
    unit.depthReturn = 0;
    unit.marker.reset();
    if (!marker || !ctx.rbx || ReadAt<std::uint8_t>(ctx.rbx + 0x26)) return;
    // +25 branches straight to this exit at 17e869e with only the default Z.
    if (!ReadAt<std::uint8_t>(ctx.rbx + 0x25)) {
        const float z = ReadAt<float>(ctx.rbx + 0x1c);
        if (std::isfinite(z)) marker->sortZ = z;
    }
    RecordOverheadMarker(*marker);
}

void ForceUnitUiWorldSpace(SafetyHookContext& ctx) noexcept {
    // 0x17e8980 (UnitUI::ApplyScreenPos): all 14 world-projected battle unit UIs
    // converge here (in_lockon_cursor, in_target_icon, in_name_plate*, in_gauge_enemy_hp*,
    // in_headup, in_num_damage). In flatscreen, lock-on (0x10f9dc4) and LT Eyes of the
    // Sacred Bird (0x10ff947 / 0x11016b9) clear SslInstance+0x194 bit 1 and pass r8b=0
    // to dump these widgets onto #334 2D HUD. In VR, keep them in #328 3D world space.
    if (!ready.load(std::memory_order_acquire) || !ctx.rcx) {
        return;
    }
    std::uintptr_t targetPtr{};
    if (!TryReadPtr(ctx.rcx + 0x210, targetPtr) || !targetPtr) {
        return;
    }
    if (EnableWidgetDepthTestedPass(ctx.rcx)) {
        static std::atomic<bool> loggedUnitUiReroute{};
        if (!loggedUnitUiReroute.exchange(true, std::memory_order_relaxed)) {
            Log("Katana rerouted world-projected unit UI (lock-on / LT officer / target) from #334 2D HUD into #328 3D stereo world space.");
        }
    }
    if ((ctx.r8 & 0xffu) == 0u) {
        std::uint8_t behind = 1u;
        float sortZ = 0.0f;
        if (TryReadU8(ctx.rcx + 0x276, behind) && behind == 0u &&
            TryReadFloat(ctx.rcx + 0x26c, sortZ)) {
            if (const auto clamped = ClampKatanaUiSortZ(sortZ); clamped && *clamped == sortZ) {
                ctx.r8 = (ctx.r8 & ~std::uintptr_t{0xffu}) | 1u;
            }
        }
    }
}

void FinishOverworldProjection(SafetyHookContext& ctx) noexcept {
    // 10b3747: immediately after ProjectWorldPoint (17b23f0) in LT Eyes of the Sacred
    // Bird battle-zone placement (0x10b35b0, in_all_senkyo Pool B; normal 2D HUD Pool A
    // never calls 0x10b35b0). RBP = UiWidget*, XMM0.f32[0] = returned sortZ, and
    // 10b377c immediately invokes SetRootPosWrap (17e37e0 -> 17e3890 -> BindUnitLayout).
    if (ready.load(std::memory_order_acquire) && ctx.rbp) {
        if (EnableWidgetDepthTestedPass(ctx.rbp)) {
            static std::atomic<bool> loggedZoneUiReroute{};
            if (!loggedZoneUiReroute.exchange(true, std::memory_order_relaxed)) {
                Log("Katana rerouted LT battle-zone UI (in_all_senkyo) from #334 2D HUD into #328 3D stereo world space.");
            }
        }
    }
    if (!unit.stack || unit.stack + sizeof(std::uintptr_t) != ctx.rsp ||
        unit.depthReturn != kOverworldDepthReturnRva || unit.owner != ctx.rbp) return;
    auto marker = unit.marker;
    unit.stack = 0;
    unit.depthReturn = 0;
    unit.marker.reset();
    if (!marker) return;
    const float z = ctx.xmm0.f32[0];
    if (const auto clamped = ClampKatanaUiSortZ(z)) marker->sortZ = *clamped;
    RecordOverheadMarker(*marker);
}

template <std::uintptr_t ExpectedDepthRet>
void FinishMiscProjection(SafetyHookContext& ctx) noexcept {
    // 128e2f0 (0x128e020) and 17c5360 (0x17c5090): immediately after ProjectWorldPoint
    // (17b23f0). RSI = outSortZ*, XMM0.f32[0] = returned sortZ.
    if (!unit.stack || unit.stack + sizeof(std::uintptr_t) != ctx.rsp ||
        unit.depthReturn != ExpectedDepthRet || unit.sortOut != ctx.rsi) return;
    const auto callerRva = unit.callerReturn;
    const auto callerRsp = unit.callerStack;
    auto marker = unit.marker;
    unit.stack = 0;
    unit.depthReturn = 0;
    unit.sortOut = 0;
    unit.callerReturn = 0;
    unit.callerStack = 0;
    unit.marker.reset();
    pendingOwner = {};
    if (!marker) return;
    const float z = ctx.xmm0.f32[0];
    if (!std::isfinite(z)) return;
    marker->sortZ = z;
    if (IsVerifiedPendingOwnerCaller(marker->source, callerRva)) {
        const bool viaSetRootPos = IsSetRootPosPendingOwnerCaller(marker->source, callerRva);
        pendingOwner = {*marker, callerRva, callerRsp, true, viaSetRootPos, 0u};
    } else {
        RecordOverheadMarker(*marker);
    }
}

template <std::uintptr_t ExpectedCallerRet>
void CommitPendingOwnerMarker(SafetyHookContext& ctx) noexcept {
    if (!pendingOwner.active || pendingOwner.viaSetRootPos) return;
    const bool matched =
        pendingOwner.callerReturn == ExpectedCallerRet &&
        pendingOwner.callerStack == ctx.rsp &&
        ctx.rcx != 0u;
    auto marker = pendingOwner.marker;
    pendingOwner = {};
    if (!matched) return;
    marker.owner = ctx.rcx;
    RecordOverheadMarker(marker);
}

void RecordWorldMapTownMarker(SafetyHookContext& ctx) noexcept {
    // 0x15e6270 (WorldMapTownWidget::UpdatePos): RCX = WorldMapTownWidget* (owner),
    // RDX = TownData* ([+0x10..+0x18] = worldPos, [+0x20] = heightOffset, [+0x38] = sortZ).
    // In flatscreen, when walking near or focusing a World Map / DLC Inn marker
    // ([TownData+0x98] & 0x180), 0x15e54ed clears [RCX+0x4a9] = 0 so 0x15e62b7
    // demotes the expanded UI out of #328 onto #334 2D HUD (while still feeding
    // HMD-tracked [TownData+0x30/+0x34] from 0x15fd280/0x15fe583, which makes it
    // slide opposite to head turns). Since #328 already disables scene-depth
    // clipping in VR stereo (0x1eee9b9), restore [RCX+0x4a9] = 1 whenever the
    // widget is not center-lerping ([RCX+0x490] <= 0) and has valid in-front 3D
    // world projection + sortZ, so it expands cleanly in place in 3D world space.
    if (!ready.load(std::memory_order_acquire) || !ctx.rcx || !ctx.rdx) {
        return;
    }
    std::uint8_t depthTested = 0u;
    if (!TryReadU8(ctx.rcx + 0x4a9, depthTested)) {
        return;
    }
    if (depthTested == 0u) {
        float centerLerp = 1.0f;
        if (!TryReadFloat(ctx.rcx + 0x490, centerLerp) || !std::isfinite(centerLerp) || centerLerp > 1e-4f) {
            return;
        }
    }
    std::array<float, 3> worldPos{};
    float yOffset = 0.0f;
    if (!TryReadFloat3(ctx.rdx + 0x10, worldPos) ||
        !TryReadFloat(ctx.rdx + 0x20, yOffset) || !std::isfinite(yOffset)) {
        return;
    }
    worldPos[1] += yOffset;
    if (!std::isfinite(worldPos[1])) {
        return;
    }
    XrPosef anchor{};
    std::array<XrView, 2> eyes{};
    std::uintptr_t scene{};
    if (!TryGetKatanaHeadTracking(anchor, eyes, &scene) || !scene) {
        return;
    }
    std::array<std::byte, 64> headVp{};
    const auto now = GetTickCount64();
    AcquireSRWLockShared(&headVpLock);
    const bool validVp = cachedHeadVp.valid && cachedHeadVp.scene == scene &&
                         now - cachedHeadVp.tickMs <= kOverheadOwnedMarkerTtlMs;
    if (validVp) {
        headVp = cachedHeadVp.viewProj;
    }
    ReleaseSRWLockShared(&headVpLock);
    if (!validVp) {
        return;
    }
    float ndcX{};
    float ndcY{};
    if (!ProjectKatanaWorldToNdc(worldPos, headVp, ndcX, ndcY) ||
        std::fabs(ndcX) > 4.0f || std::fabs(ndcY) > 4.0f) {
        return;
    }
    float sortZ = 0.0f;
    std::optional<float> clampedSortZ;
    if (TryReadFloat(ctx.rdx + 0x38, sortZ)) {
        clampedSortZ = ClampKatanaUiSortZ(sortZ);
    }
    if (depthTested == 0u) {
        if (!clampedSortZ || *clampedSortZ != sortZ) {
            return;
        }
        constexpr std::uint8_t kDepthTested = 1u;
        std::memcpy(reinterpret_cast<void*>(ctx.rcx + 0x4a9), &kDepthTested, sizeof(kDepthTested));
        static std::atomic<bool> loggedTownExpandedReroute{};
        if (!loggedTownExpandedReroute.exchange(true, std::memory_order_relaxed)) {
            Log("Katana kept proximity-expanded World Map / Inn town UI in #328 3D stereo world space.");
        }
    }
    OverheadMarker marker{worldPos, ndcX, ndcY, now, kW2sMiscAnchorBReturnRva, ctx.rcx, scene};
    if (clampedSortZ) {
        marker.sortZ = *clampedSortZ;
    }
    RecordOverheadMarker(marker);
}

void KeepMiscBHelperWorldSpace(SafetyHookContext& ctx) noexcept {
    // 0x15cf327 (inside 0x15cf2d0, called by 0x1608e83 and 0x16094a7 for DLC Inn /
    // World Map NPC, quest, and proximity-expanded markers): in flatscreen, when
    // [rdi+0x20d] != 0 (quest/expanded layout flag) or [rdi+0x210] != 0 (focused
    // closest interactable from 0x1609494), Katana clears bl=0, zeroes xmm7 (sortZ),
    // and clears SslInstance+0x194 bit 1 at 0x15cf38c to dump the widget onto #334
    // 2D HUD while still positioned by HMD-tracked MiscB coordinates. Keep valid
    // in-front markers in #328 3D world space with their real sortZ so they remain
    // anchored cleanly above the NPC/object in stereo.
    if (!ready.load(std::memory_order_acquire) || !gameImage || !ctx.rdi) {
        return;
    }
    std::uint8_t flag20d = 0u;
    std::uint8_t flag210 = 0u;
    if (!TryReadU8(ctx.rdi + 0x20d, flag20d) || !TryReadU8(ctx.rdi + 0x210, flag210) ||
        (flag20d == 0u && flag210 == 0u)) {
        return;
    }
    const float sortZ = ctx.xmm7.f32[0];
    if (const auto clamped = ClampKatanaUiSortZ(sortZ); clamped && *clamped == sortZ) {
        ctx.rbx = (ctx.rbx & ~std::uintptr_t{0xffu}) | 1u;
        ctx.rip = reinterpret_cast<std::uintptr_t>(gameImage + kMiscBHelperWorldMergeRva);
        static std::atomic<bool> loggedMiscBReroute{};
        if (!loggedMiscBReroute.exchange(true, std::memory_order_relaxed)) {
            Log("Katana kept DLC Inn / World Map quest and proximity-expanded UI in #328 3D stereo world space.");
        }
    }
}

void TrackWorldToScreenOverheadUi(SafetyHookContext& ctx) noexcept {
    if (!ready.load(std::memory_order_acquire) || !gameImage || !ctx.rsp || !ctx.r9) {
        return;
    }
    const auto camPtr = ReadAt<std::uintptr_t>(ctx.rsp + 0x28);
    if (!camPtr) {
        return;
    }
    const auto image = reinterpret_cast<std::uintptr_t>(gameImage);
    const auto returnAddr = ReadAt<std::uintptr_t>(ctx.rsp);
    if (returnAddr < image) {
        return;
    }
    const auto returnRva = returnAddr - image;
    // Both calls in 0x17e83b0 use the same R14 camera and stack. A pose
    // publication between them must not change the unit's layout bounds.
    const bool isUnit = returnRva == kW2sUnitAnchorReturnRva;
    const bool isOverworld = returnRva == kW2sOverworldReturnRva;
    const bool isOverworldMap = returnRva == kW2sOverworldMapReturnRva;
    const bool isMiscA = returnRva == kW2sMiscAnchorAReturnRva;
    const bool isMiscB = returnRva == kW2sMiscAnchorBReturnRva;
    const std::uintptr_t pairedDepthReturn =
        isUnit ? kUnitDepthReturnRva
        : isOverworld ? kOverworldDepthReturnRva
        : isMiscA ? kMiscDepthAReturnRva
        : isMiscB ? kMiscDepthBReturnRva
                  : 0u;
    if (pairedDepthReturn || isOverworldMap) {
        pendingOwner = {};
    }
    if (pairedDepthReturn) {
        unit.stack = 0;
        unit.depthReturn = 0;
        unit.sortOut = 0;
        unit.callerReturn = 0;
        unit.callerStack = 0;
        unit.marker.reset();
    } else if (returnRva == kW2sOverheadFeetReturnRva) {
        if (unit.depthReturn == kUnitDepthReturnRva && unit.owner == ctx.rsi &&
            unit.stack == ctx.rsp && unit.source == camPtr) {
            const auto replacement = reinterpret_cast<std::uintptr_t>(unit.camera.data());
            std::memcpy(reinterpret_cast<void*>(ctx.rsp + 0x28), &replacement, sizeof(replacement));
        }
        return;
    }
    std::uintptr_t callerRva{};
    std::uintptr_t callerRsp{};
    if (isOverworldMap) {
        // 0x13868d0 prologue: push rdi (+8), sub rsp, 0x70 => return at [rsp+0x80], caller RSP at rsp+0x88.
        const auto callerAddr = ReadAt<std::uintptr_t>(ctx.rsp + 0x80);
        if (callerAddr >= image) callerRva = callerAddr - image;
        callerRsp = ctx.rsp + 0x88;
    } else if (isMiscA || isMiscB) {
        // 0x128e020 / 0x17c5090 prologues: push rsi, rdi, r14 (+0x18), sub rsp, 0xb0 => return at [rsp+0xd0], caller RSP at rsp+0xd8.
        const auto callerAddr = ReadAt<std::uintptr_t>(ctx.rsp + 0xd0);
        if (callerAddr >= image) callerRva = callerAddr - image;
        callerRsp = ctx.rsp + 0xd8;
    }

    // W2S only reads the VP and near/far fields through camera+0x144.
    thread_local alignas(16) KatanaCameraBasis scratch{};
    if (IsFixed2dHudPromptCaller(returnRva, callerRva)) {
        // Keep Katana's head-independent 2D gameplay camera (normalized to 16:9
        // for the #334 HUD canvas) so turning/tilting the HMD never shifts the
        // fixed #334 "Enter Town / Skirmish" prompt in the opposite direction.
        std::memcpy(scratch.data(), reinterpret_cast<const void*>(camPtr), scratch.size());
        if (NormalizeKatanaFlat2dAspect(scratch, kKatanaOverheadCanvasAspect)) {
            const auto replacement = reinterpret_cast<std::uintptr_t>(scratch.data());
            std::memcpy(reinterpret_cast<void*>(ctx.rsp + 0x28), &replacement, sizeof(replacement));
        }
        static std::atomic<bool> loggedFixedHudPrompt{};
        if (!loggedFixedHudPrompt.exchange(true, std::memory_order_relaxed)) {
            Log("Katana kept #334 2D HUD interact prompt (World Map / battle) on fixed gameplay camera.");
        }
        return;
    }

    XrPosef anchor{};
    std::array<XrView, 2> eyes{};
    std::uintptr_t scene{};
    if (!TryGetKatanaHeadTracking(anchor, eyes, &scene)) {
        return;
    }
    // Officer draw-priority uses conservative visibility padding; UI callers
    // project against the 16:9-aspect cyclopean union HMD FOV so all visible
    // units stay in-bounds and maintain 1:1 square UI pixels on portrait HMDs.
    const bool isOverheadUiCaller = IsOverheadAnchorReturn(returnRva);
    auto& headW2sCam = pairedDepthReturn ? unit.camera : scratch;
    std::memcpy(headW2sCam.data(), reinterpret_cast<const void*>(camPtr), headW2sCam.size());
    const bool appliedHeadCam =
        isOverheadUiCaller
            ? ApplyKatanaHeadOverheadW2sCamera(headW2sCam, anchor, eyes, kUnitsPerMeter, kKatanaOverheadCanvasAspect)
            : ApplyKatanaHeadCullingCamera(headW2sCam, anchor, eyes, kUnitsPerMeter,
                                           returnRva == kW2sDrawPriorityReturnRva ? 1.25f : 1.0f);
    if (!appliedHeadCam) {
        return;
    }
    if (pairedDepthReturn) {
        unit.owner = isUnit ? ctx.rsi : isOverworld ? ctx.rbp : 0u;
        unit.sortOut = (isMiscA || isMiscB) ? ctx.rsi : 0u;
        unit.stack = ctx.rsp;
        unit.source = camPtr;
        unit.result = isUnit ? ctx.rcx : 0u;
        unit.depthReturn = pairedDepthReturn;
        unit.callerReturn = callerRva;
        unit.callerStack = callerRsp;
    }
    const auto replacement = reinterpret_cast<std::uintptr_t>(headW2sCam.data());
    std::memcpy(reinterpret_cast<void*>(ctx.rsp + 0x28), &replacement, sizeof(replacement));

    if (!IsOverheadAnchorReturn(returnRva)) {
        return;
    }
    std::array<float, 3> worldPos{};
    std::memcpy(worldPos.data(), reinterpret_cast<const void*>(ctx.r9), sizeof(worldPos));
    const std::span<const std::byte, 64> headVp{headW2sCam.data() + 0x100, 64};
    const auto now = GetTickCount64();
    if (scene) {
        AcquireSRWLockExclusive(&headVpLock);
        cachedHeadVp.scene = scene;
        std::memcpy(cachedHeadVp.viewProj.data(), headVp.data(), headVp.size());
        cachedHeadVp.tickMs = now;
        cachedHeadVp.valid = true;
        ReleaseSRWLockExclusive(&headVpLock);
    }
    float ndcX{};
    float ndcY{};
    const bool pendingOwned = IsVerifiedPendingOwnerCaller(returnRva, callerRva);
    const bool willHaveOwner = isUnit || isOverworld || pendingOwned;
    const float ndcLimit = willHaveOwner ? 4.0f : 1.05f;
    if (ProjectKatanaWorldToNdc(worldPos, headVp, ndcX, ndcY) &&
        std::fabs(ndcX) <= ndcLimit && std::fabs(ndcY) <= ndcLimit) {
        const std::uintptr_t markerOwner = isUnit ? ctx.rsi : isOverworld ? ctx.rbp : 0u;
        OverheadMarker marker{worldPos, ndcX, ndcY, now, returnRva, markerOwner, scene};
        if (isUnit || isOverworld || isMiscA || isMiscB) {
            unit.marker = marker;
        } else if (isOverworldMap && pendingOwned) {
            pendingOwner = {marker, callerRva, callerRsp, true, false, 0u};
        } else {
            RecordOverheadMarker(marker);
        }
    }
}



constexpr std::uint8_t kWorldToScreenBytes[]{
    0x48, 0x83, 0xec, 0x48, 0x4c, 0x8b, 0x54, 0x24,
    0x70, 0x33, 0xc0, 0x41, 0x0f, 0x28, 0x21, 0x4c,
};

constexpr std::uint8_t kUnitDepthMapBytes[]{0x0f, 0x28, 0x2f, 0xf3, 0x0f, 0x10, 0xb4, 0x24, 0x98, 0x01, 0x00, 0x00};
constexpr std::uint8_t kUnitDoneBytes[]{0x44, 0x0f, 0x28, 0x7c, 0x24, 0x70, 0x44, 0x0f,
                                        0x28, 0x9c, 0x24, 0xa0, 0x00, 0x00, 0x00};
constexpr std::uint8_t kOverworldDoneBytes[]{0xf3, 0x0f, 0x10, 0x5c, 0x24, 0x34, 0x0f, 0x28, 0xd7};
constexpr std::uint8_t kMiscADoneBytes[]{0xf3, 0x0f, 0x11, 0x84, 0x24, 0xe8, 0x00, 0x00, 0x00, 0x8b, 0x84, 0x24};
constexpr std::uint8_t kMiscBDoneBytes[]{0xf3, 0x0f, 0x11, 0x84, 0x24, 0xd0, 0x00, 0x00, 0x00, 0x8b, 0x84, 0x24};
constexpr std::uint8_t kOverworldMapCommitBytes[]{0xf3, 0x41, 0x0f, 0x5c, 0xd8, 0xf3, 0x41, 0x0f, 0x5e, 0xc9, 0xf3, 0x0f};
constexpr std::uint8_t kMiscACommit1Bytes[]{0xf3, 0x0f, 0x10, 0x4c, 0x24, 0x30, 0x0f, 0x28, 0xde, 0xf3, 0x0f, 0x5c};
constexpr std::uint8_t kMiscACommit2Bytes[]{0xf3, 0x41, 0x0f, 0x5c, 0xcb, 0xf3, 0x0f, 0x11, 0x7c, 0x24, 0x20, 0xf3};
constexpr std::uint8_t kWorldMapTownUpdateBytes[]{
    0x48, 0x89, 0x5c, 0x24, 0x08, 0x57, 0x48, 0x83,
    0xec, 0x50, 0x48, 0x8b, 0x41, 0x60, 0x48, 0x8b,
};
constexpr std::uint8_t kMiscBHelperWorldGateBytes[]{
    0x80, 0xbf, 0x0d, 0x02, 0x00, 0x00, 0x00, 0x75,
    0x0d, 0x80, 0xbf, 0x10, 0x02, 0x00, 0x00, 0x00,
};
constexpr std::uint8_t kUnitApplyScreenPosBytes[]{
    0x48, 0x89, 0x5c, 0x24, 0x08, 0x57, 0x48, 0x83,
    0xec, 0x40, 0x48, 0x83, 0xb9, 0x10, 0x02, 0x00,
};

constexpr std::array kStereoUiOverheadSites{
    Site{kWorldMapTownUpdatePosRva, kWorldMapTownUpdateBytes, &RecordWorldMapTownMarker},
    Site{kMiscBHelperWorldGateRva, kMiscBHelperWorldGateBytes, &KeepMiscBHelperWorldSpace},
    Site{kUnitApplyScreenPosRva, kUnitApplyScreenPosBytes, &ForceUnitUiWorldSpace},
    Site{0x17e8914, kUnitDoneBytes, &FinishUnitProjection},
    Site{0x10b3747, kOverworldDoneBytes, &FinishOverworldProjection},
    Site{0x128e2f0, kMiscADoneBytes, &FinishMiscProjection<kMiscDepthAReturnRva>},
    Site{0x17c5360, kMiscBDoneBytes, &FinishMiscProjection<kMiscDepthBReturnRva>},
    Site{0x1385435, kOverworldMapCommitBytes, &CommitPendingOwnerMarker<kOverworldMapCall1RetRva>},
    Site{0x1385548, kOverworldMapCommitBytes, &CommitPendingOwnerMarker<kOverworldMapCall2RetRva>},
    Site{0x128b8f3, kMiscACommit1Bytes, &CommitPendingOwnerMarker<kMiscACall1RetRva>},
    Site{0x128d6b2, kMiscACommit2Bytes, &CommitPendingOwnerMarker<kMiscACall2RetRva>},
    Site{0x17b24a9, kUnitDepthMapBytes, &ReadUnitDepthMap},
    Site{kWorldToScreenRva, kWorldToScreenBytes, &TrackWorldToScreenOverheadUi},
};

}  // namespace

namespace ui_detail {

bool IsOwnerBoundSource(std::uintptr_t sourceRva) noexcept {
    return sourceRva == kW2sUnitAnchorReturnRva || sourceRva == kW2sOverworldReturnRva ||
           sourceRva == kW2sOverworldMapReturnRva || sourceRva == kW2sMiscAnchorAReturnRva ||
           sourceRva == kW2sMiscAnchorBReturnRva;
}

void CommitPendingOwnerAtSetRootPos(std::uintptr_t owner, std::uint32_t slot,
                                    std::uintptr_t bindRsp, std::uintptr_t setRootPosCallerRva) noexcept {
    if (!pendingOwner.active || !pendingOwner.viaSetRootPos) {
        return;
    }
    if (bindRsp >= pendingOwner.callerStack) {
        pendingOwner = {};
        return;
    }
    if (slot != 0u || !owner || (pendingOwner.callerStack - bindRsp) > 0x300u ||
        !MatchesSetRootPosHelperRet(pendingOwner.callerReturn, setRootPosCallerRva)) {
        return;
    }
    auto marker = pendingOwner.marker;
    marker.owner = owner;
    RecordOverheadMarker(marker);
    if (++pendingOwner.commits >= MaxSetRootPosCommits(pendingOwner.callerReturn)) {
        pendingOwner = {};
    }
}

std::size_t SnapshotOverheadMarkers(std::span<OverheadMarker> outMarkers,
                                    std::span<UnitLayouts> outLayouts,
                                    const void* scene) noexcept {
    std::size_t count = 0;
    const std::size_t limit = std::min(outMarkers.size(), outLayouts.size());
    AcquireSRWLockShared(&markerLock);
    const auto now = GetTickCount64();
    for (std::size_t i = 0; i < markerLimit && count < limit; ++i) {
        const auto& entry = sharedMarkers[i];
        if (entry.scene != reinterpret_cast<std::uintptr_t>(scene) || !entry.tickMs ||
            now - entry.tickMs > MarkerTtlMs(entry)) continue;
        outMarkers[count] = entry;
        outLayouts[count] = uiOwnership.Row(i);
        ++count;
    }
    ReleaseSRWLockShared(&markerLock);
    return count;
}


}  // namespace ui_detail

bool CopyKatanaUnitDepthProjection(std::uintptr_t returnRva, std::uintptr_t owner, std::uintptr_t returnSlot,
                                   std::span<std::byte> camera) noexcept {
    if (!unit.stack || unit.stack != returnSlot || unit.depthReturn != returnRva ||
        (unit.owner && unit.owner != owner) || camera.size() < unit.camera.size()) return false;
    // ProjectWorldPoint reads clip Z/W at camera+100. Its temporary camera
    // can be fetched from a different view between the W2S and depth calls.
    std::memcpy(camera.data() + 0x100, unit.camera.data() + 0x100, 64);
    return true;
}


std::span<const Site> GetKatanaStereoUiOverheadSites() noexcept {
    return kStereoUiOverheadSites;
}

}  // namespace dwvr::stock_stereo_detail
