#pragma once

#include "katana_stereo_ui.hpp"

#include "katana_stereo.hpp"

#include <Windows.h>

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>

namespace dwvr::stock_stereo_detail::ui_detail {

inline constexpr float kUnitsPerMeter = static_cast<float>(DWORIGINSVR_KATANA_UNITS_PER_METRE);
static_assert(kUnitsPerMeter > 0.0f);

inline constexpr ULONGLONG kOverheadOwnedMarkerTtlMs = 1000;
inline constexpr ULONGLONG kOverheadAnonMarkerTtlMs = 250;
inline constexpr std::size_t kMaxOverheadMarkers = KatanaUiPacketMap::kMaxOwners;

inline constexpr std::size_t kWriterMinZOffset = 0x2a6c;
inline constexpr std::size_t kWriterMaxZOffset = 0x2aac;
inline constexpr std::size_t kWriterDepthEnableOffset = 0x2aef;
inline constexpr std::size_t kWriterScissorEnableOffset = 0x2b09;
inline constexpr std::size_t kWriterRingBeginOffset = 0x4070;
inline constexpr std::size_t kWriterRingEndOffset = 0x4078;
inline constexpr std::size_t kWriterCursorOffset = 0x4080;
inline constexpr std::uint32_t kDisableDepthTestOpcode = 0x0000000bu;
inline constexpr std::uint32_t kDisableScissorOpcode = 0x00000014u;

struct OverheadMarker {
    std::array<float, 3> worldPos{};
    float ndcX{};
    float ndcY{};
    ULONGLONG tickMs{};
    std::uintptr_t source{};
    std::uintptr_t owner{};
    std::uintptr_t scene{};
    std::optional<float> sortZ;
    KatanaUiDepthMap depthMap{};
    bool hasRootCanvas{};
    std::array<float, 3> rootCanvas{};
};


struct StereoUiPass {
    bool active{};
    bool hasVpOrig{};
    bool hasRootColor{};
    bool hasBlurElemMat{};
    std::uint32_t eye{};
    std::uint64_t dispatchGeneration{};
    ColorBinding rootColor{};
    std::array<std::byte, 64> eyeViewProj{};
    std::array<std::byte, 64> headToWorld{};
    std::array<std::byte, 64> vpOrig{};
    std::array<std::byte, 64> lastBlurElemMat{};
    std::optional<float> blurZ;
    const KatanaOverheadAnchor* blurOwner{};
    bool blurFromText{};
    bool blurHasPivot{};
    std::array<float, 3> blurPivot{};
    std::optional<float> sourceZ;
    const KatanaOverheadAnchor* sourceOwner{};
    bool sourceFromText{};
    bool sourceHasPivot{};
    std::array<float, 3> sourcePivot{};
    std::uintptr_t sourceStack{};
    std::uintptr_t singleItem{};
    std::uintptr_t singleMatrix{};
    bool singleFromText{};
    KatanaPendingTextOwner pendingText{};
};

struct HudDiagPass {
    bool active{};
    bool hasVpOrig{};
    std::uint32_t pass{};
    std::array<std::byte, 64> vpOrig{};
};

struct UnitLayouts {
    static constexpr std::size_t kMaxPerOwner = 24;
    std::array<std::uintptr_t, kMaxPerOwner> layouts{};
    void Clear() noexcept { layouts.fill(0); }
    bool Contains(std::uintptr_t layout) const noexcept {
        if (!layout) return false;
        for (const auto existing : layouts) {
            if (existing == layout) return true;
        }
        return false;
    }
    void Add(std::uintptr_t layout) noexcept {
        if (!layout) return;
        for (const auto existing : layouts) {
            if (existing == layout) return;
        }
        for (auto& slot : layouts) {
            if (!slot) {
                slot = layout;
                return;
            }
        }
        layouts[0] = layout;
    }
    void Remove(std::uintptr_t layout) noexcept {
        for (auto& slot : layouts) {
            if (slot == layout) slot = 0;
        }
    }
};

struct LayoutAnchorTable {
    static constexpr std::size_t kCapacity = 2048;
    struct Slot {
        std::uintptr_t layout{};
        const KatanaOverheadAnchor* anchor{};
        bool ambiguous{};
    };
    std::array<Slot, kCapacity> slots{};
    std::size_t count{};

    void Clear() noexcept {
        slots.fill({});
        count = 0;
    }
    static std::size_t Hash(std::uintptr_t layout) noexcept {
        std::uint64_t h = static_cast<std::uint64_t>(layout) >> 4;
        h ^= h >> 30;
        h *= 0xbf58476d1ce4e5b9ull;
        h ^= h >> 27;
        return static_cast<std::size_t>(h & (kCapacity - 1));
    }
    void Bind(std::uintptr_t layout, const KatanaOverheadAnchor* anchor) noexcept {
        if (!layout || !anchor) return;
        std::size_t idx = Hash(layout);
        for (std::size_t probe = 0; probe < kCapacity; ++probe) {
            auto& entry = slots[(idx + probe) & (kCapacity - 1)];
            if (!entry.layout) {
                entry = {layout, anchor, false};
                ++count;
                return;
            }
            if (entry.layout == layout) {
                if (entry.anchor != anchor) {
                    entry.anchor = nullptr;
                    entry.ambiguous = true;
                }
                return;
            }
        }
    }
    const KatanaOverheadAnchor* Find(std::uintptr_t layout) const noexcept {
        if (!layout || !count) return nullptr;
        std::size_t idx = Hash(layout);
        for (std::size_t probe = 0; probe < kCapacity; ++probe) {
            const auto& entry = slots[(idx + probe) & (kCapacity - 1)];
            if (!entry.layout) return nullptr;
            if (entry.layout == layout) return entry.ambiguous ? nullptr : entry.anchor;
        }
        return nullptr;
    }
};


struct DepthCalibration {
    const void* scene{};
    std::array<float, 4> lens{};
    ULONGLONG tick{};
    KatanaUiDepthMap map{};
};

extern SRWLOCK markerLock;
extern std::array<OverheadMarker, kMaxOverheadMarkers> sharedMarkers;
extern std::size_t markerLimit;
extern std::array<UnitLayouts, kMaxOverheadMarkers> unitLayouts;

extern SRWLOCK packetLock;
extern KatanaUiPacketMap sharedPackets;

extern thread_local StereoUiPass uiPass;
extern thread_local HudDiagPass hudDiag;
extern thread_local std::uint64_t sslDispatchGenerationCounter;
extern thread_local std::array<OverheadMarker, kMaxOverheadMarkers> tlFrameSnapshotMarkers;
extern thread_local std::array<UnitLayouts, kMaxOverheadMarkers> tlFrameSnapshotLayouts;
extern thread_local std::array<KatanaOverheadAnchor, kMaxOverheadMarkers> tlAnchors;
extern thread_local std::unique_ptr<LayoutAnchorTable> tlLayoutTable;
extern thread_local std::size_t tlFrameSnapshotCount;
extern thread_local DepthCalibration calibration;
extern thread_local alignas(16) std::array<std::byte, 64> tlEyeViewProj;
extern thread_local alignas(16) std::array<std::byte, 64> tlWorldElemMat;

bool EnsureWriterRingSpace(void* writer, std::size_t neededBytes) noexcept;
bool SameColorBinding(const ColorBinding& a, const ColorBinding& b) noexcept;
bool SyncSslGpuViewProj(std::uintptr_t sslCtx, std::span<const std::byte, 64> desiredVp) noexcept;
std::size_t SnapshotOverheadMarkers(std::span<OverheadMarker> outMarkers,
                                    std::span<UnitLayouts> outLayouts, const void* scene) noexcept;
bool IsOwnerBoundSource(std::uintptr_t sourceRva) noexcept;

bool IsPlausibleUserPtr(std::uintptr_t ptr) noexcept;
bool TryReadPtr(std::uintptr_t address, std::uintptr_t& out) noexcept;
bool TryReadU8(std::uintptr_t address, std::uint8_t& out) noexcept;
bool TryReadI16(std::uintptr_t address, std::int16_t& out) noexcept;
bool TryReadU32(std::uintptr_t address, std::uint32_t& out) noexcept;
bool TryWriteU32(std::uintptr_t address, std::uint32_t value) noexcept;
bool TryReadFloat(std::uintptr_t address, float& out) noexcept;
bool TryWriteFloat(std::uintptr_t address, float value) noexcept;
bool TryResolveWidgetSslFlagsPtr(std::uintptr_t widget, std::uintptr_t& outFlagsAddr) noexcept;
bool IsWidgetDepthTestedPass(std::uintptr_t widget) noexcept;
bool EnableWidgetDepthTestedPass(std::uintptr_t widget) noexcept;
bool TryReadFloat3(std::uintptr_t address, std::array<float, 3>& out) noexcept;
bool TryReadMatrixRows01(std::uintptr_t address, std::array<float, 6>& out) noexcept;
bool TryReadMatrix4x3(std::uintptr_t address, std::array<float, 12>& out) noexcept;

}  // namespace dwvr::stock_stereo_detail::ui_detail
