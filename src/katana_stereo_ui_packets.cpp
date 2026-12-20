#include "katana_stereo_ui_internal.hpp"

#include "katana_stereo.hpp"
#include "log.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <span>

namespace dwvr::stock_stereo_detail {
namespace {

using namespace ui_detail;

constexpr std::size_t kWorkerCloneBeginRva = 0x218f7c7;
constexpr std::size_t kWorkerPushPacketRva = 0x218f7f1;
constexpr std::size_t kQueuePushDrawPacketRva = 0x280bb22;
constexpr std::size_t kTextClone1Rva = 0x2847a3e;
constexpr std::size_t kTextClone2Rva = 0x2849416;
constexpr std::size_t kAttachedUnitRootRva = 0x17e59a0;
constexpr std::uintptr_t kW2sOverworldReturnRva = 0x10b36bc;

constexpr std::size_t kDrawItemVtableRva = 0x3594728;
constexpr std::size_t kDrawPacketVtableRva = 0x35995d0;
constexpr std::size_t kDrawContainerSnapshotVtableRva = 0x3599c30;
constexpr std::size_t kDrawDoubleWrapperVtableRva = 0x359b5a8;
constexpr std::size_t kDrawNodeWrapperVtableRva = 0x359b650;
constexpr std::size_t kDrawSubWrapperVtableRva = 0x359b978;


struct UnitRootEntry {
    std::uintptr_t rootNode{};
    std::uintptr_t layout{};
    float slotOffsetX{};
    float slotOffsetY{};
    float slotOffsetZ{};
    bool hasSlotOffset{};
    bool offsetInCanvasSpace{};
    ULONGLONG tickMs{};
};

class UnitRootMap {
public:
    static constexpr std::size_t kSetCount = 256;
    static constexpr std::size_t kWays = 4;

    void Bind(const UnitRootEntry& next) noexcept {
        if (!next.rootNode || !next.layout) return;
        auto& set = sets_[SetIndex(next.rootNode)];
        std::size_t victim = 0;
        ULONGLONG oldest = UINT64_MAX;
        for (std::size_t i = 0; i < kWays; ++i) {
            if (set[i].rootNode == next.rootNode) {
                set[i] = next;
                return;
            }
            if (!set[i].rootNode) {
                victim = i;
                oldest = 0;
            } else if (set[i].tickMs < oldest) {
                oldest = set[i].tickMs;
                victim = i;
            }
        }
        set[victim] = next;
    }

    bool Find(std::uintptr_t rootNode, ULONGLONG now, UnitRootEntry& out) const noexcept {
        if (!rootNode) return false;
        const auto& set = sets_[SetIndex(rootNode)];
        for (const auto& entry : set) {
            if (entry.rootNode == rootNode && entry.tickMs != 0 &&
                now - entry.tickMs <= kOverheadOwnedMarkerTtlMs) {
                out = entry;
                return true;
            }
        }
        return false;
    }

private:
    static std::size_t SetIndex(std::uintptr_t node) noexcept {
        std::uint64_t h = static_cast<std::uint64_t>(node) >> 4;
        h ^= h >> 30;
        h *= 0xbf58476d1ce4e5b9ull;
        h ^= h >> 27;
        return static_cast<std::size_t>(h & (kSetCount - 1));
    }

    std::array<std::array<UnitRootEntry, kWays>, kSetCount> sets_{};
};

SRWLOCK rootNodeLock = SRWLOCK_INIT;
UnitRootMap sharedRootNodes{};
std::atomic<bool> hasAnyUnitRoots{};

struct WorkerCloneFrame {
    std::uintptr_t src{};
    std::uintptr_t stack{};
};
thread_local std::array<WorkerCloneFrame, 4> tlWorkerClones{};


void BindUnitLayout(SafetyHookContext& ctx) noexcept {
    // 17e8a83 (battle units), 128b91b/128d6ce (miscA), and 17e3864 (SetRootPosWrap,
    // including Overworld 10b377c, OverworldMap 138544b/138555e, and miscB 15f1ee7)
    // all enter 17e3890. At the 17e397e call RBP is the resolved node, RBX is its live
    // resource, RDI is the owner, RSI is the root slot index, RDX points to
    // the clamped root local position, XMM7.f32[0] = unitBaseX, -XMM6.f32[0] = unitBaseY.
    if (!packetTrackingActive.load(std::memory_order_acquire) || static_cast<unsigned>(ctx.rsi) >= 16u ||
        !ctx.rdi || !ctx.rbp || !ctx.rbx || !ctx.rsp || !gameImage || ctx.rcx != ctx.rbp ||
        ReadAt<const std::byte*>(ctx.rsp) != gameImage + 0x17e3983) return;
    const auto layout = ReadAt<std::uintptr_t>(ctx.rbx + 0x68);
    if (!layout || ReadAt<std::uintptr_t>(ctx.rbp + 0xd8) != layout) return;
    std::array<float, 3> clampedRoot{};
    const bool hasClamped = TryReadFloat3(ctx.rdx, clampedRoot);
    const float unitBaseX = ctx.xmm7.f32[0];
    const float unitBaseY = -ctx.xmm6.f32[0];
    const bool hasBase = hasClamped && std::isfinite(unitBaseX) && std::isfinite(unitBaseY);
    const float slotOffsetX = hasBase ? (clampedRoot[0] - unitBaseX) : 0.0f;
    const float slotOffsetY = hasBase ? (clampedRoot[1] - unitBaseY) : 0.0f;
    const bool hasSlotOffset = hasBase && std::isfinite(slotOffsetX) && std::isfinite(slotOffsetY);

    bool hasRootCanvas = false;
    std::array<float, 3> rootCanvas{};
    if (hasBase) {
        std::uintptr_t parent{};
        std::uintptr_t parentWorld{};
        std::array<float, 6> rows01{};
        std::array<float, 3> parentPos{};
        if (TryReadPtr(ctx.rbp + 0xd0, parent) && IsPlausibleUserPtr(parent) &&
            TryReadPtr(parent + 0xe0, parentWorld) &&
            TryReadMatrixRows01(parentWorld, rows01) &&
            TryReadFloat3(parentWorld + 0x30, parentPos)) {
            rootCanvas = {
                parentPos[0] + unitBaseX * rows01[0] + unitBaseY * rows01[3],
                parentPos[1] + unitBaseX * rows01[1] + unitBaseY * rows01[4],
                clampedRoot[2],
            };
        } else {
            rootCanvas = {unitBaseX, unitBaseY, clampedRoot[2]};
        }
        hasRootCanvas = std::isfinite(rootCanvas[0]) && std::isfinite(rootCanvas[1]) && std::isfinite(rootCanvas[2]);
    }

    const auto now = GetTickCount64();
    bool boundOwner = false;
    AcquireSRWLockExclusive(&markerLock);
    std::size_t ownerSlot = kMaxOverheadMarkers;
    ULONGLONG bestTick = 0;
    for (std::size_t i = 0; i < markerLimit; ++i) {
        const auto& marker = sharedMarkers[i];
        if (marker.owner == ctx.rdi && marker.tickMs != 0 &&
            now - marker.tickMs <= kOverheadOwnedMarkerTtlMs && marker.tickMs >= bestTick) {
            bestTick = marker.tickMs;
            ownerSlot = i;
        }
    }
    if (ownerSlot != kMaxOverheadMarkers) {
        for (std::size_t i = 0; i < markerLimit; ++i) {
            if (i != ownerSlot) unitLayouts[i].Remove(layout);
        }
        unitLayouts[ownerSlot].Add(layout);
        // LT Eyes of the Sacred Bird battle-zone UI (in_all_senkyo Pool B, 0x10b35b0)
        // calls SetRootPosWrap (0x17e37e0), keeping Z=0 instead of applying the projected
        // sortZ from ProjectWorldPoint (0x17b23f0). Write the clamped sortZ into the
        // SetRootPos stack buffer [rdx+8] so #328 painter's sort respects true zone depth.
        if (ready.load(std::memory_order_acquire) &&
            sharedMarkers[ownerSlot].source == kW2sOverworldReturnRva &&
            sharedMarkers[ownerSlot].sortZ) {
            if (const auto clampedSortZ = ClampKatanaUiSortZ(*sharedMarkers[ownerSlot].sortZ);
                clampedSortZ && TryWriteFloat(ctx.rdx + 8, *clampedSortZ)) {
                rootCanvas[2] = *clampedSortZ;
            }
        }
        if (hasRootCanvas) {
            sharedMarkers[ownerSlot].hasRootCanvas = true;
            sharedMarkers[ownerSlot].rootCanvas = rootCanvas;
        }
        boundOwner = true;
    }
    ReleaseSRWLockExclusive(&markerLock);
    if (boundOwner) {
        AcquireSRWLockExclusive(&rootNodeLock);
        sharedRootNodes.Bind({ctx.rbp, layout, slotOffsetX, slotOffsetY, 0.0f, hasSlotOffset, false, now});
        ReleaseSRWLockExclusive(&rootNodeLock);
        hasAnyUnitRoots.store(true, std::memory_order_release);
    }
}

void BindAttachedUnitLayout(SafetyHookContext& ctx) noexcept {
    // 0x17e59a0 inside Widget::SyncAttachedLayoutTransform (0x17e56b0):
    // Child widgets attached via Widget::AttachToParent (0x17e3680) — such as
    // officer fortitude shields + white glow strip (vtable 0x341f810, [r14+0x08])
    // and sub-badges — position their root node directly via LayoutNode::SetPos
    // (0x11cd2f0), bypassing SetRootPos (0x17e3890). At 0x17e59a0: RDI = childWidget,
    // RBX = childNode (non-null), XMM8/XMM9/XMM11 = target local (x, y, z).
    if (!packetTrackingActive.load(std::memory_order_acquire) || !ctx.rdi || !ctx.rbx) return;
    const float localX = ctx.xmm8.f32[0];
    const float localY = ctx.xmm9.f32[0];
    const float localZ = ctx.xmm11.f32[0];
    if (!std::isfinite(localX) || !std::isfinite(localY) || !std::isfinite(localZ)) return;

    std::uintptr_t childRes{};
    std::uintptr_t childLayout{};
    std::uintptr_t nodeLayout{};
    if (!TryReadPtr(ctx.rdi + 0x60, childRes) || !IsPlausibleUserPtr(childRes) ||
        !TryReadPtr(childRes + 0x68, childLayout) || !childLayout ||
        !TryReadPtr(ctx.rbx + 0xd8, nodeLayout) || nodeLayout != childLayout) {
        return;
    }

    std::uintptr_t directParent{};
    if (!TryReadPtr(ctx.rdi + 0x78, directParent) || !IsPlausibleUserPtr(directParent) ||
        directParent == ctx.rdi) {
        return;
    }
    std::uintptr_t directParentRes{};
    std::int16_t parentAnchorIdx = -1;
    const bool hasValidParentAnchor =
        TryReadPtr(directParent + 0x60, directParentRes) && IsPlausibleUserPtr(directParentRes) &&
        TryReadI16(ctx.rdi + 0x80, parentAnchorIdx) && parentAnchorIdx >= 0;

    std::array<std::uintptr_t, 8> ancestors{};
    std::array<std::uintptr_t, 8> ancestorLayouts{};
    std::size_t ancCount = 0;
    std::size_t ancLayoutCount = 0;
    std::uintptr_t cur = directParent;
    for (unsigned hop = 0; hop < ancestors.size(); ++hop) {
        bool cycle = (cur == ctx.rdi);
        for (std::size_t k = 0; k < ancCount && !cycle; ++k) {
            if (ancestors[k] == cur) cycle = true;
        }
        if (cycle) break;
        ancestors[ancCount++] = cur;
        std::uintptr_t ancRes{};
        std::uintptr_t ancLayout{};
        if (TryReadPtr(cur + 0x60, ancRes) && IsPlausibleUserPtr(ancRes) &&
            TryReadPtr(ancRes + 0x68, ancLayout) && ancLayout &&
            ancLayoutCount < ancestorLayouts.size()) {
            ancestorLayouts[ancLayoutCount++] = ancLayout;
        }
        std::uintptr_t nextParent{};
        if (!TryReadPtr(cur + 0x78, nextParent) || !IsPlausibleUserPtr(nextParent)) break;
        cur = nextParent;
    }
    if (!ancCount) return;

    const auto now = GetTickCount64();
    const auto findOwnerSlot = [&]() noexcept -> std::size_t {
        std::size_t slot = kMaxOverheadMarkers;
        ULONGLONG bestTick = 0;
        for (std::size_t i = 0; i < markerLimit; ++i) {
            const auto& marker = sharedMarkers[i];
            if (!marker.tickMs || now - marker.tickMs > kOverheadOwnedMarkerTtlMs ||
                marker.tickMs < bestTick) {
                continue;
            }
            bool matched = false;
            if (marker.owner) {
                for (std::size_t k = 0; k < ancCount; ++k) {
                    if (marker.owner == ancestors[k]) {
                        matched = true;
                        break;
                    }
                }
            }
            if (!matched) {
                for (std::size_t k = 0; k < ancLayoutCount; ++k) {
                    if (unitLayouts[i].Contains(ancestorLayouts[k])) {
                        matched = true;
                        break;
                    }
                }
            }
            if (matched) {
                bestTick = marker.tickMs;
                slot = i;
            }
        }
        return slot;
    };

    // Fast shared check so unrelated 2D HUD attached widgets take zero exclusive locks.
    AcquireSRWLockShared(&markerLock);
    bool needsUpdate = false;
    if (markerLimit != 0) {
        if (findOwnerSlot() != kMaxOverheadMarkers) {
            needsUpdate = true;
        } else {
            for (std::size_t i = 0; i < markerLimit; ++i) {
                if (unitLayouts[i].Contains(childLayout)) {
                    needsUpdate = true;
                    break;
                }
            }
        }
    }
    ReleaseSRWLockShared(&markerLock);
    if (!needsUpdate) return;

    bool boundOwner = false;
    bool parentHasRootCanvas = false;
    std::array<float, 3> parentRootCanvas{};
    AcquireSRWLockExclusive(&markerLock);
    const std::size_t ownerSlot = findOwnerSlot();
    if (ownerSlot != kMaxOverheadMarkers) {
        for (std::size_t i = 0; i < markerLimit; ++i) {
            if (i != ownerSlot) unitLayouts[i].Remove(childLayout);
        }
        unitLayouts[ownerSlot].Add(childLayout);
        parentHasRootCanvas = sharedMarkers[ownerSlot].hasRootCanvas;
        parentRootCanvas = sharedMarkers[ownerSlot].rootCanvas;
        boundOwner = true;
    } else {
        for (std::size_t i = 0; i < markerLimit; ++i) {
            unitLayouts[i].Remove(childLayout);
        }
    }
    ReleaseSRWLockExclusive(&markerLock);

    if (ready.load(std::memory_order_acquire) && boundOwner) {
        for (std::size_t k = 0; k < ancCount; ++k) {
            if (IsWidgetDepthTestedPass(ancestors[k])) {
                EnableWidgetDepthTestedPass(ctx.rdi);
                break;
            }
        }
    }

    if (boundOwner && hasValidParentAnchor && parentHasRootCanvas) {
        std::array<float, 3> childWorld{localX, localY, localZ};
        std::uintptr_t childParent{};
        std::uintptr_t parentWorld{};
        std::array<float, 12> m{};
        if (TryReadPtr(ctx.rbx + 0xd0, childParent) && IsPlausibleUserPtr(childParent) &&
            TryReadPtr(childParent + 0xe0, parentWorld) &&
            TryReadMatrix4x3(parentWorld, m)) {
            childWorld = {
                m[9] + localX * m[0] + localY * m[3] + localZ * m[6],
                m[10] + localX * m[1] + localY * m[4] + localZ * m[7],
                m[11] + localX * m[2] + localY * m[5] + localZ * m[8],
            };
        }
        const float slotOffsetX = childWorld[0] - parentRootCanvas[0];
        const float slotOffsetY = childWorld[1] - parentRootCanvas[1];
        const float slotOffsetZ = childWorld[2] - parentRootCanvas[2];
        if (std::isfinite(slotOffsetX) && std::isfinite(slotOffsetY) && std::isfinite(slotOffsetZ)) {
            AcquireSRWLockExclusive(&rootNodeLock);
            sharedRootNodes.Bind({ctx.rbx, childLayout, slotOffsetX, slotOffsetY, slotOffsetZ,
                                  true, true, now});
            ReleaseSRWLockExclusive(&rootNodeLock);
            hasAnyUnitRoots.store(true, std::memory_order_release);
        }
    }
}

std::size_t GameImageSizeBytes(const std::byte* image) noexcept {
    if (!image) return 0;
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(image);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew <= 0) return 0;
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(image + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) return 0;
    return static_cast<std::size_t>(nt->OptionalHeader.SizeOfImage);
}

bool IsDirectLayoutNodeWrapperVtable(std::uintptr_t rva) noexcept {
    switch (rva) {
        case kDrawNodeWrapperVtableRva:  // 0x359b650
        case 0x359ab20:
        case 0x3594160:
        case 0x3596170:
        case 0x35960b0:
        case 0x359c638:
        case 0x359cf40:
        case 0x359ceb0:
        case 0x359c950:
            return true;
        default:
            return false;
    }
}

bool IsSnapshotPacketVtable(std::uintptr_t rva) noexcept {
    switch (rva) {
        case kDrawPacketVtableRva:             // 0x35995d0
        case 0x3599670:
        case 0x35997c0:
        case 0x3599868:
        case 0x35998c8:
        case 0x3599930:
        case 0x35999e0:
        case 0x3599b10:
        case 0x3599ba0:
        case kDrawContainerSnapshotVtableRva:  // 0x3599c30
        case 0x359aee0:
        case 0x359afd8:
        case 0x3593f88:
            return true;
        default:
            return false;
    }
}

std::uintptr_t ResolveWrapperLayoutNode(std::uintptr_t obj, std::uintptr_t image, unsigned depth = 0) noexcept {
    if (depth >= 2u) return 0u;
    std::uintptr_t vt{};
    if (!TryReadPtr(obj, vt) || vt < image) return 0u;
    const auto rva = vt - image;
    if (IsDirectLayoutNodeWrapperVtable(rva)) {
        std::uintptr_t node{};
        return TryReadPtr(obj + 0x08, node) ? node : 0u;
    }
    if (rva == kDrawSubWrapperVtableRva) {
        std::uintptr_t sub{};
        std::uintptr_t node{};
        return TryReadPtr(obj + 0x08, sub) && TryReadPtr(sub + 0x78, node) ? node : 0u;
    }
    if (rva == kDrawDoubleWrapperVtableRva) {
        std::uintptr_t inner{};
        return TryReadPtr(obj + 0x08, inner) && inner ? ResolveWrapperLayoutNode(inner, image, depth + 1u) : 0u;
    }
    return 0u;
}

std::size_t CollectNodeLayoutAndPivot(std::uintptr_t node, std::uintptr_t image, std::size_t imageSize,
                                      std::array<std::uintptr_t, KatanaUiPacketMap::kMaxLayouts>& out,
                                      bool& outHasPivot, std::array<float, 3>& outPivot) noexcept {
    out = {};
    outHasPivot = false;
    outPivot = {};
    if (!IsPlausibleUserPtr(node) || !imageSize) return 0u;
    std::size_t count = 0;
    const bool checkRoots = hasAnyUnitRoots.load(std::memory_order_acquire);
    const ULONGLONG now = checkRoots ? GetTickCount64() : 0ull;
    std::uintptr_t cur = node;
    for (unsigned hop = 0; hop < 16u; ++hop) {
        std::uintptr_t vt{};
        if (!TryReadPtr(cur, vt) || vt < image || vt - image >= imageSize) break;
        std::uintptr_t layout{};
        if (!TryReadPtr(cur + 0xd8, layout)) break;
        if (layout && count < out.size()) {
            bool duplicate = false;
            for (std::size_t k = 0; k < count; ++k) {
                if (out[k] == layout) {
                    duplicate = true;
                    break;
                }
            }
            if (!duplicate) {
                out[count++] = layout;
            }
        }
        if (checkRoots && !outHasPivot) {
            UnitRootEntry rootEntry{};
            AcquireSRWLockShared(&rootNodeLock);
            const bool matchedRoot = sharedRootNodes.Find(cur, now, rootEntry);
            ReleaseSRWLockShared(&rootNodeLock);
            if (matchedRoot) {
                if (rootEntry.layout) {
                    bool present = false;
                    for (std::size_t k = 0; k < count; ++k) {
                        if (out[k] == rootEntry.layout) {
                            present = true;
                            break;
                        }
                    }
                    if (!present) {
                        if (count < out.size()) {
                            out[count++] = rootEntry.layout;
                        } else {
                            out[out.size() - 1] = rootEntry.layout;
                        }
                    }
                }
                std::uintptr_t worldMatPtr{};
                std::array<float, 3> rootWorld{};
                if (TryReadPtr(cur + 0xe0, worldMatPtr) && TryReadFloat3(worldMatPtr + 0x30, rootWorld)) {
                    std::array<float, 3> pivot = rootWorld;
                    if (rootEntry.hasSlotOffset) {
                        if (rootEntry.offsetInCanvasSpace) {
                            pivot = {
                                rootWorld[0] - rootEntry.slotOffsetX,
                                rootWorld[1] - rootEntry.slotOffsetY,
                                rootWorld[2] - rootEntry.slotOffsetZ,
                            };
                        } else {
                            std::uintptr_t rootParent{};
                            std::uintptr_t parentWorld{};
                            std::array<float, 6> rows01{};
                            if (TryReadPtr(cur + 0xd0, rootParent) && IsPlausibleUserPtr(rootParent) &&
                                TryReadPtr(rootParent + 0xe0, parentWorld) &&
                                TryReadMatrixRows01(parentWorld, rows01)) {
                                pivot = {
                                    rootWorld[0] - rootEntry.slotOffsetX * rows01[0] - rootEntry.slotOffsetY * rows01[3],
                                    rootWorld[1] - rootEntry.slotOffsetX * rows01[1] - rootEntry.slotOffsetY * rows01[4],
                                    rootWorld[2] - rootEntry.slotOffsetX * rows01[2] - rootEntry.slotOffsetY * rows01[5],
                                };
                            } else {
                                pivot = {
                                    rootWorld[0] - rootEntry.slotOffsetX,
                                    rootWorld[1] - rootEntry.slotOffsetY,
                                    rootWorld[2],
                                };
                            }
                        }
                    }
                    if (std::isfinite(pivot[0]) && std::isfinite(pivot[1]) && std::isfinite(pivot[2])) {
                        outPivot = pivot;
                        outHasPivot = true;
                    }
                }
            }
        }
        // Verified at 0x27DF9FF (LayoutNode::UpdateWorldTransform): [node + 0xD0] is parent LayoutNode*.
        std::uintptr_t parent{};
        if (!TryReadPtr(cur + 0xd0, parent) || !IsPlausibleUserPtr(parent) || parent == cur) break;
        cur = parent;
    }
    return count;
}

void TrackDrawPacketEnqueue(std::uintptr_t src, std::uintptr_t dst) noexcept {
    if (!packetTrackingActive.load(std::memory_order_acquire) || !gameImage || !src || !dst) return;
    const auto image = reinterpret_cast<std::uintptr_t>(gameImage);
    static const std::size_t imageSize = GameImageSizeBytes(gameImage);
    std::uintptr_t srcVt{};
    if (!TryReadPtr(src, srcVt) || srcVt < image || srcVt - image >= imageSize) {
        if (dst != src) {
            AcquireSRWLockExclusive(&packetLock);
            sharedPackets.BindChain(dst, {});
            ReleaseSRWLockExclusive(&packetLock);
        }
        return;
    }
    const auto srcRva = srcVt - image;
    if (IsDirectLayoutNodeWrapperVtable(srcRva) || srcRva == kDrawSubWrapperVtableRva ||
        srcRva == kDrawDoubleWrapperVtableRva) {
        const auto node = ResolveWrapperLayoutNode(src, image);
        std::array<std::uintptr_t, KatanaUiPacketMap::kMaxLayouts> chain{};
        bool hasPivot = false;
        std::array<float, 3> pivot{};
        const auto count = CollectNodeLayoutAndPivot(node, image, imageSize, chain, hasPivot, pivot);
        std::uintptr_t dstVt{};
        std::uintptr_t dstInner{};
        if (TryReadPtr(dst, dstVt) && dstVt == image + kDrawContainerSnapshotVtableRva) {
            TryReadPtr(dst + 0x08, dstInner);
        }
        AcquireSRWLockExclusive(&packetLock);
        sharedPackets.BindChain(dst, {chain.data(), count}, hasPivot, pivot);
        if (dstInner && dstInner != dst) {
            sharedPackets.BindChain(dstInner, {chain.data(), count}, hasPivot, pivot);
        }
        ReleaseSRWLockExclusive(&packetLock);
        return;
    }
    if (IsSnapshotPacketVtable(srcRva)) {
        if (dst != src) {
            std::uintptr_t srcInner{};
            std::uintptr_t dstInner{};
            std::uintptr_t dstVt{};
            if (srcRva == kDrawContainerSnapshotVtableRva &&
                TryReadPtr(dst, dstVt) && dstVt == image + kDrawContainerSnapshotVtableRva) {
                TryReadPtr(src + 0x08, srcInner);
                TryReadPtr(dst + 0x08, dstInner);
            }
            AcquireSRWLockExclusive(&packetLock);
            sharedPackets.Clone(src, dst);
            if (srcInner && dstInner && srcInner != dstInner) {
                sharedPackets.Clone(srcInner, dstInner);
            }
            ReleaseSRWLockExclusive(&packetLock);
        }
        return;
    }
    if (dst != src) {
        AcquireSRWLockExclusive(&packetLock);
        sharedPackets.BindChain(dst, {});
        ReleaseSRWLockExclusive(&packetLock);
    }
}

void TrackQueuePushDrawPacket(SafetyHookContext& ctx) noexcept {
    // 0x280BB22: serial DrawQueue push after optional vtable[+0x30] arena clone.
    // RSI = source live wrapper or snapshot packet, R14 = queued DrawPacket*.
    TrackDrawPacketEnqueue(ctx.rsi, ctx.r14);
}

void TrackWorkerCloneBegin(SafetyHookContext& ctx) noexcept {
    // 0x218F7C7: parallel UI worker before vtable[+0x30] arena clone (RBX = source wrapper/packet).
    if (!packetTrackingActive.load(std::memory_order_acquire) || !ctx.rbx || !ctx.rsp) return;
    std::size_t freeSlot = tlWorkerClones.size();
    for (std::size_t i = 0; i < tlWorkerClones.size(); ++i) {
        if (tlWorkerClones[i].stack != 0u && tlWorkerClones[i].stack < ctx.rsp) {
            tlWorkerClones[i] = {};
        }
        if (tlWorkerClones[i].stack == ctx.rsp) {
            tlWorkerClones[i] = {ctx.rbx, ctx.rsp};
            return;
        }
        if (tlWorkerClones[i].stack == 0u && freeSlot == tlWorkerClones.size()) {
            freeSlot = i;
        }
    }
    tlWorkerClones[freeSlot < tlWorkerClones.size() ? freeSlot : 0u] = {ctx.rbx, ctx.rsp};
}

void TrackWorkerPushPacket(SafetyHookContext& ctx) noexcept {
    // 0x218F7F1: parallel UI worker node insertion (RBX = final enqueued DrawPacket*).
    std::uintptr_t src = ctx.rbx;
    for (auto& frame : tlWorkerClones) {
        if (frame.stack != 0u && frame.stack < ctx.rsp) {
            frame = {};
        } else if (frame.stack == ctx.rsp) {
            if (frame.src) src = frame.src;
            frame = {};
            break;
        }
    }
    if (!packetTrackingActive.load(std::memory_order_acquire) || !ctx.rbx) return;
    TrackDrawPacketEnqueue(src, ctx.rbx);
}

void TrackTextClone(SafetyHookContext& ctx) noexcept {
    // 0x2847A3E (vtable 0x3594160) & 0x2849416 (vtable 0x359AB20):
    // immediately after text packet allocation (0x2843F00): RDI = live wrapper, RAX = cloned text packet.
    TrackDrawPacketEnqueue(ctx.rdi, ctx.rax);
}

void TrackDrawPacketNode(SafetyHookContext& ctx) noexcept {
    // 2846eb6: immediately after DrawPacket ctor (283e100) in DrawNodeWrapper (vtable 359b650).
    // RAX = DrawPacket*, RBX = DrawNodeWrapper*, [RBX+8] = LayoutNode*, [Node+0xd8] = Layout*.
    if (!packetTrackingActive.load(std::memory_order_acquire) || !gameImage || !ctx.rax || !ctx.rbx) return;
    const auto image = reinterpret_cast<std::uintptr_t>(gameImage);
    static const std::size_t imageSize = GameImageSizeBytes(gameImage);
    std::array<std::uintptr_t, KatanaUiPacketMap::kMaxLayouts> chain{};
    bool hasPivot = false;
    std::array<float, 3> pivot{};
    std::size_t count = 0;
    std::uintptr_t vt{};
    std::uintptr_t node{};
    if (TryReadPtr(ctx.rbx, vt) && vt == image + kDrawNodeWrapperVtableRva && TryReadPtr(ctx.rbx + 0x08, node)) {
        count = CollectNodeLayoutAndPivot(node, image, imageSize, chain, hasPivot, pivot);
    }
    AcquireSRWLockExclusive(&packetLock);
    sharedPackets.BindChain(ctx.rax, {chain.data(), count}, hasPivot, pivot);
    ReleaseSRWLockExclusive(&packetLock);
}

void TrackDrawPacketSub(SafetyHookContext& ctx) noexcept {
    // 2848e76: immediately after DrawPacket ctor (283e100) in DrawSubWrapper (vtable 359b978,
    // text/glyph/sub-widgets). [RBX+8] = Sub*, [Sub+0x78] = LayoutNode*, [Node+0xd8] = Layout*.
    if (!packetTrackingActive.load(std::memory_order_acquire) || !gameImage || !ctx.rax || !ctx.rbx) return;
    const auto image = reinterpret_cast<std::uintptr_t>(gameImage);
    static const std::size_t imageSize = GameImageSizeBytes(gameImage);
    std::array<std::uintptr_t, KatanaUiPacketMap::kMaxLayouts> chain{};
    bool hasPivot = false;
    std::array<float, 3> pivot{};
    std::size_t count = 0;
    std::uintptr_t vt{};
    std::uintptr_t sub{};
    std::uintptr_t node{};
    if (TryReadPtr(ctx.rbx, vt) && vt == image + kDrawSubWrapperVtableRva &&
        TryReadPtr(ctx.rbx + 0x08, sub) && TryReadPtr(sub + 0x78, node)) {
        count = CollectNodeLayoutAndPivot(node, image, imageSize, chain, hasPivot, pivot);
    }
    AcquireSRWLockExclusive(&packetLock);
    sharedPackets.BindChain(ctx.rax, {chain.data(), count}, hasPivot, pivot);
    ReleaseSRWLockExclusive(&packetLock);
}

void TrackDrawPacketClone(SafetyHookContext& ctx) noexcept {
    // 283e2e5: immediately after DrawPacket ctor (283e100) in DrawPacket::Clone (283e2d0).
    // RDI = source DrawPacket*, RAX = cloned DrawPacket*.
    if (!packetTrackingActive.load(std::memory_order_acquire) || !ctx.rax || !ctx.rdi) return;
    AcquireSRWLockExclusive(&packetLock);
    sharedPackets.Clone(ctx.rdi, ctx.rax);
    ReleaseSRWLockExclusive(&packetLock);
}


constexpr std::uint8_t kUnitRootBytes[]{
    0xf3, 0x0f, 0x10, 0x22, 0x4c, 0x8b, 0xc1, 0xf3, 0x0f, 0x10, 0x0d, 0x21, 0x43, 0x3e, 0x02,
};
constexpr std::uint8_t kAttachedUnitRootBytes[]{
    0x48, 0x8d, 0x4c, 0x24, 0x20, 0xf3, 0x44, 0x0f,
    0x11, 0x44, 0x24, 0x20, 0xf3, 0x44, 0x0f, 0x11,
};
constexpr std::uint8_t kDrawPacketNodeBytes[]{0x48, 0x8b, 0xf8, 0x48, 0x8d, 0x2d, 0x90, 0x47, 0xd5, 0x00, 0x48, 0x8b, 0x03};
constexpr std::uint8_t kDrawPacketSubBytes[]{0x48, 0x8b, 0xf8, 0x48, 0x8d, 0x2d, 0xf8, 0x2a, 0xd5, 0x00, 0x48, 0x8b, 0x03};
constexpr std::uint8_t kDrawPacketCloneBytes[]{0x0f, 0x10, 0x47, 0x08, 0x48, 0x8b, 0xd8, 0x0f, 0x11, 0x40, 0x08};
constexpr std::uint8_t kTextClone1Bytes[]{0x48, 0x8b, 0x17, 0x48, 0x8d, 0x1d, 0x18, 0xc7, 0xd4, 0x00, 0x48, 0x8b, 0xf0};
constexpr std::uint8_t kTextClone2Bytes[]{0x48, 0x8b, 0x17, 0x4c, 0x8d, 0x25, 0x00, 0x17, 0xd5, 0x00, 0x48, 0x8b, 0xd8};
constexpr std::uint8_t kWorkerCloneBeginBytes[]{0x48, 0x8b, 0x03, 0x48, 0x8b, 0xd5, 0x48, 0x8b, 0xcb, 0xff, 0x50, 0x30};
constexpr std::uint8_t kWorkerPushPacketBytes[]{0x48, 0x8b, 0x4f, 0x20, 0x0f, 0x57, 0xc0, 0xba, 0x28, 0x00, 0x00, 0x00};
constexpr std::uint8_t kQueuePushDrawPacketBytes[]{
    0x48, 0x8d, 0x4f, 0xf0, 0x49, 0x8b, 0xd6, 0xe8,
    0x82, 0xfd, 0xff, 0xff, 0x4d, 0x85, 0xff, 0x74,
};


constexpr std::array kStereoUiPacketSites{
    Site{0x11cd2f0, kUnitRootBytes, &BindUnitLayout},
    Site{kAttachedUnitRootRva, kAttachedUnitRootBytes, &BindAttachedUnitLayout},
    Site{kQueuePushDrawPacketRva, kQueuePushDrawPacketBytes, &TrackQueuePushDrawPacket},
    Site{kWorkerCloneBeginRva, kWorkerCloneBeginBytes, &TrackWorkerCloneBegin},
    Site{kWorkerPushPacketRva, kWorkerPushPacketBytes, &TrackWorkerPushPacket},
    Site{kTextClone1Rva, kTextClone1Bytes, &TrackTextClone},
    Site{kTextClone2Rva, kTextClone2Bytes, &TrackTextClone},
    Site{0x2846eb6, kDrawPacketNodeBytes, &TrackDrawPacketNode},
    Site{0x2848e76, kDrawPacketSubBytes, &TrackDrawPacketSub},
    Site{0x283e2e5, kDrawPacketCloneBytes, &TrackDrawPacketClone},
};

}  // namespace

std::span<const Site> GetKatanaStereoUiPacketSites() noexcept {
    return kStereoUiPacketSites;
}

}  // namespace dwvr::stock_stereo_detail
