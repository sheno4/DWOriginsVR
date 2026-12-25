#include "katana_stereo_ui_internal.hpp"

#include "katana_stereo.hpp"
#include "log.hpp"
#include "stereo_perf.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <memory>
#include <new>
#include <optional>
#include <span>

namespace dwvr::stock_stereo_detail {
namespace {

using namespace ui_detail;

constexpr std::size_t kSslUploadWorldMatRva = 0x9040a0;
constexpr std::size_t kSslDepthDisableRva = 0x1eee9b9;
constexpr std::size_t kSslViewIdRva = 0x1fe3556;
constexpr std::size_t kSslUploadVpRva = 0x2261983;
constexpr std::size_t kSslDrawListEmptyRva = 0x27f3b8c;
constexpr std::size_t kSslDrawBatchMainRva = 0x27f6fec;
constexpr std::size_t kSslCase9DirectRva = 0x27f7460;
constexpr std::size_t kSslCase9IndirectRva = 0x27f759d;
constexpr std::size_t kSslCase9ThirdPathRva = 0x27f7697;
constexpr std::size_t kSslBlurCompositeRva = 0x27f8350;
constexpr std::size_t kSslCase5EntryRva = 0x27f9330;
constexpr std::size_t kSslDrawBatchRva = 0x27fa07c;
constexpr std::size_t kSslUploadMat1Rva = 0x27fb802;
constexpr std::size_t kSslCase6EntryRva = 0x28504f0;

constexpr std::size_t kSslCase8CompositeRetRva = 0x27f7906;
constexpr std::size_t kSslBlurMatUploadRetRva = 0x27f7f16;
constexpr std::size_t kDrawItemVtableRva = 0x3594728;

constexpr std::uintptr_t kSslSetRootCamReturnRva = 0x27f1f86;
constexpr std::uintptr_t kSslRenderRootReturnRva = 0x27f2ea7;
constexpr std::uintptr_t kSslDrawListReturnRva = 0x27f3b6f;
constexpr std::uintptr_t kSslSubPopReturnRva = 0x27f5fb1;

thread_local std::unique_ptr<KatanaUnownedSortZAnchorCache> tlUnownedSortZGroups;


void EnterStaticScreenLayout(SafetyHookContext& ctx) noexcept {
    uiPass = {};
    auto& work = recording;
    if (!ready.load(std::memory_order_acquire) || !IsActiveStereoGraph(ctx.r15, ctx.r14, work.slot)) {
        return;
    }
    if (work.slot == kKatanaStereoRightSlot) {
        const auto viewId = static_cast<std::uint32_t>(ctx.r13);
        if (viewId >= kKatanaStereoRightSlot && viewId < 32u) {
            const auto rightSlotPtr = ReadAt<std::uintptr_t>(ctx.r14 + kSlotArray + viewId * sizeof(void*));
            const auto remappedId = viewId - kKatanaStereoRightSlot;
            const auto leftSlotPtr = ReadAt<std::uintptr_t>(ctx.r14 + kSlotArray + remappedId * sizeof(void*));
            if (rightSlotPtr == 0 && leftSlotPtr != 0) {
                ctx.r13 = (ctx.r13 & ~std::uintptr_t{0xffffffffu}) | remappedId;
                if (FirstReport(Stage::RightSslViewRemapped)) {
                    Log("Katana enabled native stereo right-eye StaticScreenLayout UI pass.");
                }
            }
        }
    }

    // Flag != 0 (#328 StaticScreenLayout) is the hardware depth-tested bucket
    // for 3D-anchored overhead unit UI inside the 5K stereo scene.
    // Flag == 0 (#334 StaticScreenLayout) is ALL regular 2D HUD and menus,
    // captured via lossless dual-background matting inside HookSslDispatch.
    const bool isDepthTestedPass = ctx.rsi && (ReadAt<std::uint32_t>(ctx.rsi + 0x134) & 0x0Fu) != 0u;
    if (!isDepthTestedPass) {
        return;
    }

    const std::uint32_t eye = work.slot == kKatanaStereoRightSlot ? 1u : 0u;
    const auto* eyeViewObj = work.pair->views[eye];
    if (!eyeViewObj || !work.pair->views[0]) {
        return;
    }
    // One snapshot for every #328 dispatch of this wrapper, even if the
    // frame serial is zero or a scene cut reuses the preceding serial.
    if (!work.overheadSnapshotReady) {
        XrPosef anchor{};
        std::array<XrView, 2> eyes{};
        if (work.pair->hasPose) {
            anchor = work.pair->anchor;
            eyes = work.pair->eyes;
        } else if (!TryGetKatanaHeadTracking(anchor, eyes)) {
            return;
        }
        std::array<std::byte, 64> anchorView{};
        const std::span<const std::byte, 64> firstView{work.pair->views[0] + 0x80, 64};
        if (!DeriveKatanaAnchorView(firstView, anchor, eyes[0].pose, kUnitsPerMeter, anchorView) ||
            !DeriveKatanaHeadToWorld(anchorView, anchor, eyes, kUnitsPerMeter, work.overheadHeadToWorld)) {
            return;
        }
        if (!KatanaOverheadHeadTangents(eyes, 1.0f, kKatanaOverheadCanvasAspect,
                                        work.overheadTanX, work.overheadTanY)) return;
        std::array<float, 16> head{};
        std::memcpy(head.data(), work.overheadHeadToWorld.data(), sizeof(head));
        const auto count = SnapshotOverheadMarkers(tlFrameSnapshotMarkers, tlFrameSnapshotLayouts, work.pair->scene);
        if (!tlLayoutTable) tlLayoutTable.reset(new (std::nothrow) LayoutAnchorTable{});
        else tlLayoutTable->Clear();
        if (!tlPacketAnchorCache) tlPacketAnchorCache.reset(new (std::nothrow) PacketAnchorFrameCache<KatanaOverheadAnchor>{});
        else tlPacketAnchorCache->Clear();
        if (!tlUnownedSortZGroups) tlUnownedSortZGroups.reset(new (std::nothrow) KatanaUnownedSortZAnchorCache{});
        else tlUnownedSortZGroups->Clear();
        tlFrameSnapshotCount = 0;
        // The canvas depth conversion is independent of individual units.
        // Bridge brief marker gaps, but never carry it across camera cuts.
        const auto* projection = work.pair->views[0] + 0xc0;
        const std::array lens{Read<float>(projection), Read<float>(projection, 0x14),
                              Read<float>(projection, 0x28), Read<float>(projection, 0x38)};
        if (calibration.scene != work.pair->scene || calibration.lens != lens ||
            GetTickCount64() - calibration.tick > 2 * kOverheadOwnedMarkerTtlMs) {
            calibration = {};
        }
        for (std::size_t i = 0; i < count; ++i) {
            const auto& raw = tlFrameSnapshotMarkers[i];
            const float dx = head[12] - raw.worldPos[0];
            const float dy = head[13] - raw.worldPos[1];
            const float dz = head[14] - raw.worldPos[2];
            const float meters = std::sqrt(dx * dx + dy * dy + dz * dz) / kUnitsPerMeter;
            if (!(meters >= 0.25f && meters <= 5000.0f)) continue;
            const float forward = dx * head[8] + dy * head[9] + dz * head[10];
            if (raw.sortZ && raw.tickMs >= calibration.tick) {
                const auto decoded = raw.depthMap.Decode(*raw.sortZ);
                if (decoded && std::fabs(*decoded - forward) < 0.1f * forward) {
                    calibration = {work.pair->scene, lens, raw.tickMs, raw.depthMap};
                }
            }
            // Scene depth testing is selectively disabled for #328 at 0x1eee9b9,
            // so place billboards at true 3D depth with zero artificial vergence pull.
            const float depth = forward;
            if (depth <= 0.0f || !std::isfinite(depth)) continue;
            const bool unitAnchor = raw.owner != 0u && IsOwnerBoundSource(raw.source);
            auto* anchorSlot = &tlAnchors[tlFrameSnapshotCount++];
            *anchorSlot = {raw.ndcX, raw.ndcY, depth, raw.sortZ, raw.worldPos, unitAnchor,
                           raw.hasRootCanvas, raw.rootCanvas};
            if (unitAnchor) {
                ++work.overheadUnits;
                if (tlLayoutTable) {
                    bool boundAny = false;
                    for (const auto layout : tlFrameSnapshotLayouts[i].layouts) {
                        if (!layout) continue;
                        tlLayoutTable->Bind(layout, anchorSlot);
                        boundAny = true;
                    }
                    if (boundAny) ++work.overheadLayouts;
                }
            }
        }
        work.overheadSnapshotReady = true;
    }
    uiPass.headToWorld = work.overheadHeadToWorld;
    if (!work.pair->hasPose ||
        !BuildKatanaOverheadViewProjection({eyeViewObj, KatanaCameraBasis{}.size()},
                                           work.pair->eyes[eye].fov, uiPass.eyeViewProj)) {
        std::memcpy(uiPass.eyeViewProj.data(), eyeViewObj + 0x100, uiPass.eyeViewProj.size());
    }
    uiPass.eye = eye;
    uiPass.dispatchGeneration = ++sslDispatchGenerationCounter;
    uiPass.active = true;
}

void DisableOverheadDepthTest(SafetyHookContext& ctx) noexcept {
    // 0x1eee9b9: inside SSL_Dispatch right after Katana enables depth testing
    // ([rbx+0x2AEF] = 1) and right before SslRenderRoot. Native epilogue at
    // 0x1eee9e5 automatically restores the original depth-enable state (r15b).
    if (!uiPass.active || !ctx.rbx) {
        return;
    }
    auto* writer = reinterpret_cast<void*>(ctx.rbx);
    if (Read<std::uint8_t>(writer, kWriterDepthEnableOffset) == 0u) {
        ++recording.overheadDepthOff[uiPass.eye];
        return;
    }
    if (!EnsureWriterRingSpace(writer, sizeof(std::uint32_t))) {
        return;
    }
    const auto cursor = Read<std::uintptr_t>(writer, kWriterCursorOffset);
    constexpr std::uint8_t kDisabled = 0u;
    std::memcpy(static_cast<std::byte*>(writer) + kWriterDepthEnableOffset, &kDisabled, sizeof(kDisabled));
    std::memcpy(reinterpret_cast<void*>(cursor), &kDisableDepthTestOpcode, sizeof(kDisableDepthTestOpcode));
    const auto nextCursor = cursor + sizeof(std::uint32_t);
    std::memcpy(static_cast<std::byte*>(writer) + kWriterCursorOffset, &nextCursor, sizeof(nextCursor));
    ++recording.overheadDepthOff[uiPass.eye];
    if (FirstReport(Stage::OverheadDepthDisabled)) {
        Log("Katana disabled hardware scene-depth clipping for stereo #328 overhead UI passes.");
    }
}

void ObserveHudCase5(SafetyHookContext&) noexcept {
    if (hudDiag.active) {
        ++recording.hudCase5[hudDiag.pass];
    }
}

void ObserveHudCase6(SafetyHookContext& ctx) noexcept {
    // 0x28504F0: R8B = isDepthTested (1 in #328). Case 6 writes R8B -> R11B -> [writer+0x2AEF],
    // re-enabling hardware depth testing mid-#328 if not cleared here.
    if (uiPass.active && (ctx.r8 & 0xffu) != 0u) {
        ctx.r8 &= ~std::uintptr_t{0xffu};
        ++recording.overheadCase6Fixed[uiPass.eye];
    }
    if (hudDiag.active) {
        ++recording.hudCase6[hudDiag.pass];
    }
}

void ObserveSslDrawListEmpty(SafetyHookContext& ctx) noexcept {
    if (uiPass.active && ctx.rdi == ctx.rbx && ctx.r15 &&
        ReadAt<std::uint32_t>(ctx.r15 + 0x4a8) == 0u) {
        ++recording.overheadEmptyList[uiPass.eye];
    }
}

void OverrideStaticScreenLayoutViewProj(SafetyHookContext& ctx) noexcept {
    if ((!uiPass.active && !hudDiag.active) || !gameImage || !ctx.rdx || !ctx.rsp) {
        return;
    }
    const auto image = reinterpret_cast<std::uintptr_t>(gameImage);
    const auto returnAddr = ReadAt<std::uintptr_t>(ctx.rsp + 0x38);
    if (returnAddr < image) {
        return;
    }
    const auto returnRva = returnAddr - image;
    const bool isRootSetupCaller =
        returnRva == kSslSetRootCamReturnRva || returnRva == kSslRenderRootReturnRva;
    const bool isRootDrawListCaller =
        returnRva == kSslDrawListReturnRva && ctx.r15 && ReadAt<std::uint32_t>(ctx.r15 + 0x4a8) == 0u;
    // Verified at 0x27F5F8C: Katana only invokes 0x27F5FAC (ret 0x27F5FB1) when [ssl+0x4A8] == 0.
    const bool isRootSubPopCaller = returnRva == kSslSubPopReturnRva;
    if (!isRootSetupCaller && !isRootDrawListCaller && !isRootSubPopCaller) {
        return;
    }
    if (!uiPass.active) {
        std::memcpy(hudDiag.vpOrig.data(), reinterpret_cast<const void*>(ctx.rdx), hudDiag.vpOrig.size());
        hudDiag.hasVpOrig = IsKatanaUiCanvas(hudDiag.vpOrig);
        return;
    }
    if (isRootSetupCaller || !uiPass.hasRootColor) {
        if (const auto binding = GetColorBinding(recording.writer)) {
            uiPass.rootColor = *binding;
            uiPass.hasRootColor = true;
        }
    }
    std::memcpy(uiPass.vpOrig.data(), reinterpret_cast<const void*>(ctx.rdx), uiPass.vpOrig.size());
    uiPass.hasVpOrig = IsKatanaUiCanvas(uiPass.vpOrig);
    if (!uiPass.hasVpOrig) {
        ++recording.overheadBadVp[uiPass.eye];
        return;
    }
    tlEyeViewProj = uiPass.eyeViewProj;
    ctx.rdx = reinterpret_cast<std::uintptr_t>(tlEyeViewProj.data());
}

bool BuildWorldUiElementMatrix(std::span<const std::byte, 64> elemMat,
                               std::span<std::byte, 64> outWorldMat, std::optional<float> originalZ,
                               const KatanaOverheadAnchor* group, bool fromText,
                               const std::array<float, 3>* packetPivotCanvas) noexcept {
    float sortZ = Read<float>(elemMat.data(), 0x38);
    if (originalZ) sortZ = *originalZ;
    KatanaOverheadPlacement placement{};
    float elemX{}, elemY{};
    bool hasElemNdc{};
    if (group) {
        placement = {group->depth, true, false, false, group};
    } else {
        float w{};
        if (!EvaluateKatanaUiElementWAndNdc(elemMat, uiPass.vpOrig, w, elemX, elemY)) return false;
        hasElemNdc = true;
        placement = ResolveKatanaOverheadDepth({tlAnchors.data(), tlFrameSnapshotCount}, elemX, elemY, sortZ,
            kOverheadFallbackDistanceMeters * kUnitsPerMeter, calibration.map);
    }
    auto& work = recording;
    const KatanaOverheadAnchor* effectiveGroup =
        group ? group : (placement.bySortZ && placement.anchor && placement.anchor->unit ? placement.anchor : nullptr);
    if (!effectiveGroup && hasElemNdc && placement.matched && placement.decoded && tlUnownedSortZGroups) {
        // Promote unowned decoded-depth #328 elements (World Map town/unit icons and
        // unowned battlefield objective beacons) into shared per-frame world-space
        // anchors so both eyes render them with Plan-A rock-steady upright orientation.
        effectiveGroup = tlUnownedSortZGroups->ResolveOrCreate(
            sortZ, elemX, elemY, placement.depth, uiPass.headToWorld,
            work.overheadTanX, work.overheadTanY);
    }
    const std::array<float, 3>* effectivePivot =
        (group && packetPivotCanvas) ? packetPivotCanvas : nullptr;
    if (!BuildKatanaOverheadRayElement(elemMat, uiPass.vpOrig, uiPass.headToWorld,
                                        work.overheadTanX, work.overheadTanY,
                                        placement.depth, outWorldMat, effectiveGroup, effectivePivot)) return false;
    if (effectiveGroup) {
        ++work.overheadWorld[uiPass.eye];
        if (fromText) ++work.overheadTextOwned[uiPass.eye];
        if (effectivePivot || effectiveGroup->hasRootCanvas) ++work.overheadPivotHits[uiPass.eye];
    }
    if (placement.matched && FirstReport(Stage::WorldSpaceOverheadUiActive)) {
        Log("Katana #328 uses exact DrawPacket layout ownership and upright world-space overhead billboards.");
    }
    if (placement.bySortZ) ++work.overheadSortZ[uiPass.eye];
    if (placement.decoded) ++work.overheadDecoded[uiPass.eye];
    ++(placement.matched ? work.overheadMatched : work.overheadFallback)[uiPass.eye];
    return true;
}

template <bool Indirect>
void RecordCase9TextOwner(SafetyHookContext& ctx) noexcept {
    // 0x27f7460 (direct 0x27fb7a0) and 0x27f759d (indirect 0x27f9f40) in Case 9
    // text rendering (0x27f72b0). RBX = real DrawPacket*, [RSP+0x30] = stack DrawItem,
    // [RSP+0x40] = matrix. Never write into Katana's stack DrawItem.
    if (!uiPass.active || !uiPass.hasVpOrig || !ctx.rbx || !ctx.rsp) {
        return;
    }
    // The virtual matrix path also joins here. Keep the direct stack case only.
    if (!Indirect && ctx.rax != ctx.rsp + 0x40) return;
    uiPass.pendingText.Arm(ctx.rbx, ctx.rsp + 0x30, ctx.rsp + 0x40, ctx.rsp,
                           uiPass.dispatchGeneration, Indirect);
}

void RecordCase9TextThirdPath(SafetyHookContext& ctx) noexcept {
    // 0x27f7697: third Case 9 text upload path passing RBX (DrawPacket*) directly into 0x27f9f40.
    if (!uiPass.active || !uiPass.hasVpOrig || !ctx.rbx || !ctx.rsp) {
        return;
    }
    uiPass.pendingText.Arm(ctx.rbx, ctx.rbx, 0u, ctx.rsp, uiPass.dispatchGeneration, true);
}

void RecordSslSingleUploadItem(SafetyHookContext& ctx) noexcept {
    // 27f9f8f: both DrawItem and virtual-matrix paths converge here right before
    // tail-jumping to SslSingleUpload (27fb7a0). RBX = DrawItem*/DrawPacket*, RAX = matrix*.
    if (!uiPass.active) {
        if (hudDiag.active && gameImage && ctx.rsp) {
            const auto image = reinterpret_cast<std::uintptr_t>(gameImage);
            const auto retAddr = ReadAt<std::uintptr_t>(ctx.rsp + 0x38);
            if (retAddr >= image) {
                const auto retRva = retAddr - image;
                if (retRva == kSslCase8CompositeRetRva) {
                    ++recording.hudCase8Composites[hudDiag.pass];
                } else if (retRva == kSslBlurMatUploadRetRva) {
                    ++recording.hudBlurMatUploads[hudDiag.pass];
                }
            }
        }
        return;
    }
    if (!uiPass.hasVpOrig) return;
    const auto textPacket =
        uiPass.pendingText.PropagateIndirect(ctx.rbx, ctx.rsp, uiPass.dispatchGeneration);
    uiPass.singleItem = textPacket ? textPacket : ctx.rbx;
    uiPass.singleMatrix = ctx.rax;
    uiPass.singleFromText = textPacket != 0u;
}

template <unsigned Source>
const KatanaOverheadAnchor* LookupPacketOwner(const SafetyHookContext& ctx, std::uintptr_t matrix,
                                              bool& outFromText, bool& outHasPivot,
                                              std::array<float, 3>& outPivot) noexcept {
    outFromText = false;
    outHasPivot = false;
    outPivot = {};
    if (!gameImage || !tlLayoutTable || !tlLayoutTable->count) {
        if constexpr (Source == 2) {
            uiPass.singleItem = 0;
            uiPass.singleMatrix = 0;
            uiPass.singleFromText = false;
            uiPass.pendingText.Clear();
        }
        return nullptr;
    }
    const auto drawItemVtable = reinterpret_cast<std::uintptr_t>(gameImage + kDrawItemVtableRva);
    std::uintptr_t packet{};
    if constexpr (Source == 2) {
        if (uiPass.singleMatrix && uiPass.singleMatrix == matrix) {
            packet = uiPass.singleItem;
            outFromText = uiPass.singleFromText;
            uiPass.singleItem = 0;
            uiPass.singleMatrix = 0;
            uiPass.singleFromText = false;
            if (outFromText) {
                uiPass.pendingText.Clear();
            }
        } else if (const auto textPacket =
                       uiPass.pendingText.ConsumeDirect(matrix, ctx.rsp, uiPass.dispatchGeneration)) {
            packet = textPacket;
            outFromText = true;
        } else if (matrix >= 0x10) {
            std::uintptr_t maybeVt{};
            if (TryReadPtr(matrix - 0x10, maybeVt) && maybeVt == drawItemVtable) {
                TryReadPtr(matrix - 0x08, packet);
            }
        }
    } else {
        if (ctx.rbx) {
            TryReadPtr(ctx.rbx + 0x10, packet);
        }
    }
    for (unsigned depth = 0; depth < 2 && packet; ++depth) {
        std::uintptr_t pktVt{};
        if (!TryReadPtr(packet, pktVt) || pktVt != drawItemVtable) {
            break;
        }
        std::uintptr_t inner{};
        if (!TryReadPtr(packet + 0x08, inner)) {
            packet = 0;
            break;
        }
        packet = inner;
    }
    if (!packet) return nullptr;
    if (tlPacketAnchorCache) {
        const KatanaOverheadAnchor* cachedAnchor{};
        if (tlPacketAnchorCache->Find(packet, cachedAnchor, outHasPivot, outPivot)) {
            stereo_perf::uiPacketCacheHits.Add();
            return cachedAnchor;
        }
    }
    AcquireSRWLockShared(&packetLock);
    const auto rec = sharedPackets.FindRecord(packet);
    ReleaseSRWLockShared(&packetLock);
    const KatanaOverheadAnchor* resolvedAnchor = nullptr;
    for (const auto layout : rec.layouts) {
        if (!layout) break;
        if (const auto* anchor = tlLayoutTable->Find(layout)) {
            if (rec.hasPivot) {
                outHasPivot = true;
                outPivot = rec.pivot;
            }
            resolvedAnchor = anchor;
            break;
        }
    }
    if (tlPacketAnchorCache) {
        tlPacketAnchorCache->Insert(packet, resolvedAnchor, outHasPivot, outPivot);
    }
    return resolvedAnchor;
}

// All three native upload paths can replace _43 through SSL+480. Read the
// authored sort key and resolve exact DrawPacket* -> Layout* ownership first.
template<unsigned Source>
void ReadSslElementZ(SafetyHookContext& ctx) noexcept {
    if (!uiPass.active || !uiPass.hasVpOrig) return;
    const auto matrix = Source == 2 ? ctx.r8 : ctx.rax;
    uiPass.sourceZ.reset();
    uiPass.sourceOwner = nullptr;
    uiPass.sourceFromText = false;
    uiPass.sourceHasPivot = false;
    uiPass.sourcePivot = {};
    if (!matrix) return;
    uiPass.sourceStack = ctx.rsp;
    uiPass.sourceOwner = LookupPacketOwner<Source>(ctx, matrix, uiPass.sourceFromText,
                                                   uiPass.sourceHasPivot, uiPass.sourcePivot);
    const auto z = ReadAt<float>(matrix + 0x38);
    if (std::isfinite(z)) {
        uiPass.sourceZ = z;
    }
}

void ObserveHudElementDiag(std::uintptr_t sslCtx, std::uintptr_t elemMatReg) noexcept {
    if (!hudDiag.active || !sslCtx) {
        return;
    }
    if (ReadAt<std::uint32_t>(sslCtx + 0x4a8) != 0u) {
        ++recording.hudSubRtDraws[hudDiag.pass];
        return;
    }
    // Wide-quad classification runs a 4x4 matrix multiply + 2x hypot per #334
    // element x 2 passes purely for trace diagnostics; skip in normal play.
    if (!IsKatanaStereoTraceEnabled() || !hudDiag.hasVpOrig || !elemMatReg) {
        return;
    }
    std::array<std::byte, 64> elemMat{};
    std::memcpy(elemMat.data(), reinterpret_cast<const void*>(elemMatReg), elemMat.size());
    constexpr float kZero = 0.0f;
    constexpr float kOne = 1.0f;
    std::memcpy(elemMat.data() + 0x0c, &kZero, sizeof(kZero));
    std::memcpy(elemMat.data() + 0x1c, &kZero, sizeof(kZero));
    std::memcpy(elemMat.data() + 0x2c, &kZero, sizeof(kZero));
    std::memcpy(elemMat.data() + 0x3c, &kOne, sizeof(kOne));
    std::array<std::byte, 64> canvasBytes{};
    if (!MultiplyKatanaMatrix4x4(elemMat, hudDiag.vpOrig, canvasBytes)) {
        return;
    }
    const float w0 = Read<float>(canvasBytes.data(), 0x3c);
    if (!std::isfinite(w0) || w0 <= 1.0e-3f) {
        return;
    }
    const float sx = std::hypot(Read<float>(canvasBytes.data(), 0x00), Read<float>(canvasBytes.data(), 0x04)) / w0;
    const float sy = std::hypot(Read<float>(canvasBytes.data(), 0x10), Read<float>(canvasBytes.data(), 0x14)) / w0;
    if (sx >= 1.6f && sy >= 1.6f) {
        ++recording.hudWideQuads[hudDiag.pass];
    }
}

void TransformSslElementMatrix(std::uintptr_t sslCtx, std::uintptr_t& elemMatReg, std::uintptr_t stack) noexcept {
    if (!uiPass.active) {
        ObserveHudElementDiag(sslCtx, elemMatReg);
        return;
    }
    if (!uiPass.hasVpOrig || !sslCtx || !elemMatReg) {
        return;
    }
    // Never transform offscreen UI sub-RTs ([ssl+0x4A8] > 0) so masked minimaps,
    // gauges, and cached text stay pixel-exact 2D under Katana's sub-RT ortho VP.
    if (ReadAt<std::uint32_t>(sslCtx + 0x4a8) != 0u) {
        return;
    }
    bool onRootRt = true;
    if (uiPass.hasRootColor) {
        const auto cur = GetColorBinding(recording.writer);
        onRootRt = cur && SameColorBinding(*cur, uiPass.rootColor);
    }
    std::array<std::byte, 64> elemMat{};
    std::memcpy(elemMat.data(), reinterpret_cast<const void*>(elemMatReg), elemMat.size());
    const bool matchedCall = stack == uiPass.sourceStack;
    const auto originalZ = matchedCall ? uiPass.sourceZ : std::nullopt;
    const auto* ownerGroup = matchedCall ? uiPass.sourceOwner : nullptr;
    const bool fromText = matchedCall && uiPass.sourceFromText;
    const bool hasPivot = matchedCall && uiPass.sourceHasPivot;
    const auto pivot = uiPass.sourcePivot;
    uiPass.sourceZ.reset();
    uiPass.sourceOwner = nullptr;
    uiPass.sourceFromText = false;
    uiPass.sourceHasPivot = false;

    if (!onRootRt) {
        // SSL_BlurWidget pushes a temp screen-sized RT without bumping [ssl+0x4A8]
        // or changing GPU VP. Temporarily restore 2D VP_orig and keep M_elem in 2D
        // so the blur intermediate RT captures crisp pixels, and remember M_elem for
        // the final composite onto the root RT at kSslBlurCompositeRva.
        ++recording.overheadOffRoot[uiPass.eye];
        SyncSslGpuViewProj(sslCtx, uiPass.vpOrig);
        uiPass.lastBlurElemMat = elemMat;
        uiPass.blurZ = originalZ;
        uiPass.blurOwner = ownerGroup;
        uiPass.blurFromText = fromText;
        uiPass.blurHasPivot = hasPivot;
        uiPass.blurPivot = pivot;
        uiPass.hasBlurElemMat = true;
        return;
    }

    uiPass.hasBlurElemMat = false;
    SyncSslGpuViewProj(sslCtx, uiPass.eyeViewProj);
    if (BuildWorldUiElementMatrix(elemMat, tlWorldElemMat, originalZ, ownerGroup, fromText,
                                  hasPivot ? &pivot : nullptr)) {
        elemMatReg = reinterpret_cast<std::uintptr_t>(tlWorldElemMat.data());
    } else {
        ++recording.overheadRawFail[uiPass.eye];
    }
}

void RestoreSslBlurCompositeMatrix(SafetyHookContext& ctx) noexcept {
    if (!uiPass.active) {
        if (hudDiag.active) {
            const auto pass = hudDiag.pass;
            ++recording.hudBlurComposites[pass];
            if (static_cast<std::uint32_t>(ctx.r12) != 0u) {
                ++recording.hudBlurNested[pass];
            }
            if (const auto cur = GetColorBinding(recording.writer);
                cur && SameColorBinding(*cur, recording.base)) {
                ++recording.hudBlurOnRoot[pass];
            }
            if (ctx.rbx) {
                const auto sslWrap = ReadAt<std::uintptr_t>(ctx.rbx + 0x20);
                if (sslWrap) {
                    const auto rect = ReadAt<std::array<std::int32_t, 4>>(sslWrap + 0x1250);
                    const std::int32_t w = rect[2] - rect[0];
                    const std::int32_t h = rect[3] - rect[1];
                    if (w > recording.hudBlurMaxW) recording.hudBlurMaxW = w;
                    if (h > recording.hudBlurMaxH) recording.hudBlurMaxH = h;
                }
            }
            if (ctx.rbp >= 0x78u) {
                const bool doCopy = ReadAt<std::uint8_t>(ctx.rbp - 0x78) != 0u;
                recording.hudBlurDoCopyMask |= 1u << (pass * 2u + (doCopy ? 1u : 0u));
            }
        }
        return;
    }
    if (!uiPass.hasVpOrig || !uiPass.hasBlurElemMat || !ctx.rbx || !gameImage) {
        return;
    }
    if (ReadAt<std::uint32_t>(ctx.rbx + 0x4a8) != 0u) {
        return;
    }
    if (uiPass.hasRootColor) {
        const auto cur = GetColorBinding(recording.writer);
        if (!cur || !SameColorBinding(*cur, uiPass.rootColor)) {
            return;
        }
    }
    const auto sslWrap = ReadAt<std::uintptr_t>(ctx.rbx + 0x20);
    if (!sslWrap) {
        return;
    }
    const auto renderState = ReadAt<std::uintptr_t>(sslWrap + 0x28);
    if (!renderState) {
        return;
    }
    SyncSslGpuViewProj(ctx.rbx, uiPass.eyeViewProj);
    if (BuildWorldUiElementMatrix(uiPass.lastBlurElemMat, tlWorldElemMat, uiPass.blurZ, uiPass.blurOwner,
                                  uiPass.blurFromText, uiPass.blurHasPivot ? &uiPass.blurPivot : nullptr)) {
        using UploadWorldMatFn = void (*)(std::uintptr_t, std::uint32_t, const void*);
        reinterpret_cast<UploadWorldMatFn>(const_cast<std::byte*>(gameImage) + kSslUploadWorldMatRva)(
            renderState, 0u, tlWorldElemMat.data());
    } else {
        ++recording.overheadRawFail[uiPass.eye];
    }
    uiPass.hasBlurElemMat = false;
}

void TransformSslDrawBatchMainMatrix(SafetyHookContext& ctx) noexcept {
    TransformSslElementMatrix(ctx.rdi, ctx.r8, ctx.rsp);
}

void TransformSslDrawBatchMatrix(SafetyHookContext& ctx) noexcept {
    TransformSslElementMatrix(ctx.rsi, ctx.r8, ctx.rsp);
}

void TransformSslSingleMatrix(SafetyHookContext& ctx) noexcept {
    TransformSslElementMatrix(ctx.rbx, ctx.r8, ctx.rsp);
}


constexpr std::uint8_t kSslViewIdBytes[]{
    0x44, 0x89, 0x6c, 0x24, 0x50, 0x41, 0x83, 0xfd,
    0x20, 0x0f, 0x83, 0xf2, 0x05, 0x00, 0x00, 0x4b,
};
constexpr std::uint8_t kSslUploadVpBytes[]{
    0xe8, 0x98, 0x11, 0x1e, 0xfe, 0x84, 0xc0, 0x75,
    0x26, 0x49, 0x83, 0x08, 0x02, 0x0f, 0x28, 0x02,
};
constexpr std::uint8_t kSslDrawBatchMainBytes[]{
    0x48, 0x8b, 0x4f, 0x20, 0x8b, 0xd5, 0x48, 0x8b,
    0x49, 0x28, 0xe8, 0xa5, 0xd0, 0x10, 0xfe, 0x48,
};
constexpr std::uint8_t kSslBlurCompositeBytes[]{
    0x48, 0x8b, 0x83, 0x98, 0x04, 0x00, 0x00, 0x48,
    0x8d, 0x15, 0x92, 0xd2, 0x38, 0x01, 0x48, 0x8b,
};
constexpr std::uint8_t kSslDrawBatchBytes[]{
    0x48, 0x8b, 0x4e, 0x20, 0x8b, 0xd7, 0x48, 0x8b,
    0x49, 0x28, 0xe8, 0x15, 0xa0, 0x10, 0xfe, 0x48,
};
constexpr std::uint8_t kSslUploadMat1Bytes[]{
    0x48, 0x8b, 0x49, 0x28, 0xe8, 0x95, 0x88, 0x10,
    0xfe, 0x48, 0x8b, 0x5c, 0x24, 0x70, 0x48, 0x83,
};
constexpr std::uint8_t kSslDepthDisableBytes[]{0x80, 0xbc, 0x24, 0x80, 0x00, 0x00, 0x00, 0x00, 0x41, 0xb1, 0x01, 0x4c};
constexpr std::uint8_t kCase9DirectBytes[]{
    0x4c, 0x8b, 0xc0, 0x33, 0xd2, 0x48, 0x8b, 0xcf, 0xe8, 0x33, 0x43, 0x00, 0x00, 0x48, 0x8b, 0x57,
};
constexpr std::uint8_t kCase9IndirectBytes[]{0x48, 0x8d, 0x54, 0x24, 0x30, 0x48, 0x8b, 0xcf, 0xe8, 0x96, 0x29, 0x00};
constexpr std::uint8_t kCase9ThirdPathBytes[]{0x48, 0x8b, 0xd3, 0xc7, 0x05, 0x4c, 0xdf, 0x38, 0x01, 0x01, 0x00, 0x01, 0x00};
constexpr std::uint8_t kHudCase5EntryBytes[]{0x40, 0x55, 0x53, 0x56, 0x57, 0x41, 0x54, 0x41, 0x57, 0x48, 0x8d, 0x6c};
constexpr std::uint8_t kHudCase6EntryBytes[]{0x40, 0x55, 0x57, 0x41, 0x57, 0x48, 0x8d, 0x6c, 0x24, 0xf0, 0x48, 0x81};
constexpr std::uint8_t kSslDrawListEmptyBytes[]{0x48, 0x89, 0x5d, 0x48, 0x44, 0x89, 0x65, 0xf0, 0x48, 0x3b, 0xfb};
constexpr std::uint8_t kRawMainZ[]{0x48, 0x8b, 0x8f, 0x80, 0x04, 0x00, 0x00, 0x48, 0x85, 0xc9};
constexpr std::uint8_t kRawBatchZ[]{0x48, 0x8b, 0x8e, 0x80, 0x04, 0x00, 0x00, 0x48, 0x85, 0xc9};
constexpr std::uint8_t kRawSingleItemBytes[]{0x4c, 0x8b, 0xc0, 0x33, 0xd2, 0x48, 0x8b, 0xcf, 0x48, 0x8b, 0x5c, 0x24, 0x40};
constexpr std::uint8_t kRawSingleZ[]{0x48, 0x8b, 0x81, 0x80, 0x04, 0x00, 0x00, 0x8b, 0xfa, 0x48, 0x8b, 0xd9};

constexpr std::array kStereoUiSslSites{
    Site{kSslCase9DirectRva, kCase9DirectBytes, &RecordCase9TextOwner<false>},
    Site{kSslCase9IndirectRva, kCase9IndirectBytes, &RecordCase9TextOwner<true>},
    Site{kSslCase9ThirdPathRva, kCase9ThirdPathBytes, &RecordCase9TextThirdPath},
    Site{kSslDrawListEmptyRva, kSslDrawListEmptyBytes, &ObserveSslDrawListEmpty},
    Site{0x27f6fa4, kRawMainZ, &ReadSslElementZ<0>},
    Site{0x27fa034, kRawBatchZ, &ReadSslElementZ<1>},
    Site{0x27f9f8f, kRawSingleItemBytes, &RecordSslSingleUploadItem},
    Site{0x27fb7aa, kRawSingleZ, &ReadSslElementZ<2>},
    Site{kSslDepthDisableRva, kSslDepthDisableBytes, &DisableOverheadDepthTest},
    Site{kSslViewIdRva, kSslViewIdBytes, &EnterStaticScreenLayout},
    Site{kSslUploadVpRva, kSslUploadVpBytes, &OverrideStaticScreenLayoutViewProj},
    Site{kSslDrawBatchMainRva, kSslDrawBatchMainBytes, &TransformSslDrawBatchMainMatrix},
    Site{kSslBlurCompositeRva, kSslBlurCompositeBytes, &RestoreSslBlurCompositeMatrix},
    Site{kSslCase5EntryRva, kHudCase5EntryBytes, &ObserveHudCase5},
    Site{kSslCase6EntryRva, kHudCase6EntryBytes, &ObserveHudCase6},
    Site{kSslDrawBatchRva, kSslDrawBatchBytes, &TransformSslDrawBatchMatrix},
    Site{kSslUploadMat1Rva, kSslUploadMat1Bytes, &TransformSslSingleMatrix},
};

}  // namespace

std::span<const Site> GetKatanaStereoUiSslSites() noexcept {
    return kStereoUiSslSites;
}

}  // namespace dwvr::stock_stereo_detail
