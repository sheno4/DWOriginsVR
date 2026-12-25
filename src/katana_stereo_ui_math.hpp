#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>

#include <openxr/openxr.h>

namespace dwvr {

// Builds a row-vector 4x4 affine matrix mapping Katana StaticScreenLayout canvas
// space (supporting both Mode 1 Ortho and Mode 0 Perspective VP_orig by dividing
// by vp._44) onto a strictly upright, horizontal 3D plane floating straight ahead
// of headPos in gameplay/anchor forward yaw (zero pitch, zero roll, never follows HMD rotation).
bool BuildKatanaInSceneHudTransform(std::span<const std::byte, 64> vpOrigBytes,
                                    std::span<const std::byte, 64> anchorViewBytes,
                                    std::span<const std::byte, 64> headToWorldBytes,
                                    float unitsPerMeter, float distanceMeters,
                                    float widthMeters, float heightMeters,
                                    std::span<std::byte, 64> outAffineBytes,
                                    std::array<float, 3>* outPlaneCenter = nullptr) noexcept;

// Constant angular scale for #328 world-space overhead unit UI billboards and
// their head-aligned fallback plane so apparent size never jumps across
// battle or overworld map distances.
inline constexpr float kKatanaOverheadTanHalfY = 0.42f;
inline constexpr float kKatanaOverheadCanvasAspect = 16.0f / 9.0f;
inline constexpr float kOverheadFallbackDistanceMeters = 2.5f;

// Plan-A upright overhead billboard tilt schedule:
// - elevation <= 30 deg (battlefield units & vertical objective beacons):
//   tilt == 0 deg -> strictly vertical up == (0, 1, 0), never leaning toward the viewer.
// - elevation >= 45 deg (steep top-down World Map):
//   fixed world-space tilt == 22 deg -> readable without HMD pitch/roll wobble.
// - 30 deg < elevation < 45 deg: smooth C1 Hermite transition.
inline constexpr float kKatanaOverheadTiltStartDeg = 30.0f;
inline constexpr float kKatanaOverheadTiltFullDeg = 45.0f;
inline constexpr float kKatanaOverheadMaxTiltDeg = 22.0f;

float ComputeKatanaPlanAOverheadTiltRad(float elevationRad) noexcept;


bool IsKatanaUiCanvas(std::span<const std::byte, 64> vpBytes) noexcept;

// Katana's SSL setter (11cd2f7) and draw sort (28098c7) use the
// same threshold. This is a layer tolerance, not a unit identifier.
inline constexpr float kKatanaUiSortTolerance = 0.0011920928955078125f;

// Exact SSL orthographic sort-Z range used by UnitAnchorW2S (0x17e87fa: 0xc479fff0)
// and ProjectWorldPoint (0x17b23f0: [-1000, +1000]).
inline constexpr float kKatanaUiMinSortZ = -999.9990234375f;
inline constexpr float kKatanaUiMaxSortZ = 1000.0f;

std::optional<float> ClampKatanaUiSortZ(float sortZ) noexcept;

// Pointer-identity ownership cache mapping Katana UI DrawPacket* -> Layout*
// (plus bounded ancestor Layout* chain and exact same-generation root canvas pivot).
// 4-way set-associative (8192 sets x 4 ways = 32768 slots) gives O(1) bounded
// lookup with zero float-position collisions and automatic overwrite on reuse.
class KatanaUiPacketMap {
public:
    static constexpr std::size_t kMaxOwners = 512;
    static constexpr std::size_t kMaxLayouts = 4;
    struct Record {
        std::array<std::uintptr_t, kMaxLayouts> layouts{};
        bool hasPivot{};
        std::array<float, 3> pivot{};
    };
    void Clear() noexcept;
    void Bind(std::uintptr_t packet, std::uintptr_t layout) noexcept;
    void BindChain(std::uintptr_t packet, std::span<const std::uintptr_t> layoutChain,
                   bool hasPivot = false, const std::array<float, 3>& pivot = {}) noexcept;
    void Clone(std::uintptr_t srcPacket, std::uintptr_t dstPacket) noexcept;
    std::uintptr_t Find(std::uintptr_t packet) const noexcept;
    std::array<std::uintptr_t, kMaxLayouts> FindChain(std::uintptr_t packet) const noexcept;
    Record FindRecord(std::uintptr_t packet) const noexcept;
private:
    static constexpr std::size_t kSetCount = 8192;
    static constexpr std::size_t kWays = 4;
    struct Entry {
        std::uintptr_t packet{};
        std::array<std::uintptr_t, kMaxLayouts> layouts{};
        std::array<float, 3> pivot{};
        bool hasPivot{};
        std::uint64_t stamp{};
    };
    static std::size_t SetIndex(std::uintptr_t packet) noexcept;
    std::array<std::array<Entry, kWays>, kSetCount> sets{};
    std::uint64_t clock{};
};

// Scoped TLS handoff for Katana SSL Case 9 text draws (0x27F72B0), which copy a
// real DrawPacket* into a temporary stack DrawItem with [DrawItem+0x08] == 0 before
// invoking SslSingleUpload (0x27FB7A0) directly or via 0x27F9F40.
struct KatanaPendingTextOwner {
    std::uintptr_t packet{};
    std::uintptr_t drawItem{};
    std::uintptr_t expectedMatrix{};
    std::uintptr_t callerStack{};
    std::uint64_t dispatchGeneration{};
    bool indirect{};

    void Arm(std::uintptr_t realPacket, std::uintptr_t stackDrawItem,
             std::uintptr_t matrix, std::uintptr_t stack,
             std::uint64_t generation, bool isIndirect) noexcept;
    std::uintptr_t PropagateIndirect(std::uintptr_t item, std::uintptr_t currentStack,
                                     std::uint64_t generation) noexcept;
    std::uintptr_t ConsumeDirect(std::uintptr_t matrix, std::uintptr_t currentStack,
                                 std::uint64_t generation) noexcept;
    void Clear() noexcept;
};

struct KatanaOverheadAnchor {
    float x{}, y{}, depth{};
    std::optional<float> sortZ;
    std::array<float, 3> world{};
    bool unit{};
    bool hasRootCanvas{};
    std::array<float, 3> rootCanvas{};
};

struct KatanaOverheadPlacement {
    float depth{};
    bool matched{}, bySortZ{}, decoded{};
    const KatanaOverheadAnchor* anchor{};
};

struct KatanaUiDepthMap {
    float scale{}, bias{}, p33{}, p34{}, p43{};
    std::optional<float> Decode(float sortZ) const noexcept;
};

KatanaOverheadPlacement ResolveKatanaOverheadDepth(std::span<const KatanaOverheadAnchor> markers,
                                                   float x, float y, float sortZ, float fallback,
                                                   const KatanaUiDepthMap& map = {}) noexcept;

// Per-frame synthetic world-anchor cache for unowned #328 elements whose true
// forward depth was decoded from SSL sortZ (e.g. World Map town/unit icons and
// unowned battlefield objective beacons). Reconstructs the exact world position
// from (x, y, depth, headToWorld, tanX, tanY) and shares one anchor per
// (sortZ, spatial cluster) across all sub-parts and across both VR eyes so every
// icon, label, and beacon renders with rock-steady Plan-A world-locked axes.
class KatanaUnownedSortZAnchorCache {
public:
    static constexpr std::size_t kCapacity = 128;
    static constexpr float kSortZTolerance = 0.003f;
    static constexpr float kMaxNdcDeltaX = 0.14f;
    static constexpr float kMaxNdcDeltaY = 0.20f;

    void Clear() noexcept { count_ = 0; }
    std::size_t Count() const noexcept { return count_; }
    const KatanaOverheadAnchor* ResolveOrCreate(float sortZ, float ndcX, float ndcY, float depth,
                                                std::span<const std::byte, 64> headToWorldBytes,
                                                float tanX, float tanY) noexcept;

private:
    std::array<KatanaOverheadAnchor, kCapacity> entries_{};
    std::size_t count_{};
};

// Project the complete native element through one layout plane. Unowned
// parts retain the native NDC of every vertex, independent of draw order.
bool BuildKatanaOverheadRayElement(std::span<const std::byte, 64> elem,
                                  std::span<const std::byte, 64> vp,
                                  std::span<const std::byte, 64> headToWorld,
                                  float tanX, float tanY, float depth,
                                  std::span<std::byte, 64> out,
                                  const KatanaOverheadAnchor* group = nullptr,
                                  const std::array<float, 3>* packetPivotCanvas = nullptr) noexcept;

// Builds a row-vector 4x4 affine matrix mapping Katana StaticScreenLayout canvas
// space onto a roll-free upright plane facing the player's current HMD head pose
// at `distanceMeters`, used as the angular-size-matched fallback for #328.
bool BuildKatanaHeadAlignedPlaneTransform(std::span<const std::byte, 64> vpOrigBytes,
                                          std::span<const std::byte, 64> headToWorldBytes,
                                          float unitsPerMeter, float distanceMeters,
                                          float widthMeters, float heightMeters,
                                          std::span<std::byte, 64> outAffineBytes,
                                          std::array<float, 3>* outPlaneCenter = nullptr) noexcept;

// Anchors the UI at the unit in world space. Scale by forward depth so the
// projected size agrees with the fallback plane even near a frustum edge.
bool BuildKatanaWorldBillboardTransform(std::span<const std::byte, 64> vpOrigBytes,
                                        float pivotNdcX, float pivotNdcY,
                                        const std::array<float, 3>& worldPos,
                                        std::span<const std::byte, 64> headToWorldBytes,
                                        float unitsPerMeter,
                                        float nudgeTowardHeadMeters,
                                        std::span<std::byte, 64> outAffineBytes,
                                        std::array<float, 3>* outPivotOrigin = nullptr) noexcept;

// Evaluates a Katana SSL element matrix's origin clip-W (w0) and perspective-divided
// canvas NDC coordinates (ndcX, ndcY) through VP_orig (works for both Mode 1 Ortho
// and Mode 0 Perspective).
bool EvaluateKatanaUiElementWAndNdc(std::span<const std::byte, 64> elemMatBytes,
                                   std::span<const std::byte, 64> vpOrigBytes,
                                   float& outW, float& outNdcX, float& outNdcY) noexcept;

// Scales a reference-plane UI affine matrix (built at refW == vp._44 around
// pivotOrigin) to exact element clip-W (elementW) so elements with non-zero
// canvas Z in perspective SSL mode project with zero scale/pivot error.
bool AdjustKatanaUiAffineForW(std::span<const std::byte, 64> baseAffineBytes,
                              const std::array<float, 3>& pivotOrigin,
                              float refW, float elementW,
                              std::span<std::byte, 64> outAffineBytes) noexcept;

// #328 executes after temporal resolve. Use this eye's symmetric OpenXR
// bounding frustum without jitter when it matches the native lens.
bool BuildKatanaOverheadViewProjection(std::span<const std::byte> camera, const XrFovf& fov,
                                       std::span<std::byte, 64> out) noexcept;

// Keep perspective placement of the pivot while sizing glyphs and bars at
// the canvas reference depth. Native animation/health scaling stays in elem.
bool BuildKatanaOverheadElement(std::span<const std::byte, 64> elem,
                                std::span<const std::byte, 64> affine,
                                const std::array<float, 3>& pivot, float refW, float elementW,
                                std::span<std::byte, 64> out) noexcept;

// Projects a 3D world point through a row-vector ViewProjection matrix into NDC.
// Returns false if the point is behind the camera (clip.w <= 0) or non-finite.
bool ProjectKatanaWorldToNdc(const std::array<float, 3>& worldPos,
                             std::span<const std::byte, 64> viewProjBytes,
                             float& outNdcX, float& outNdcY) noexcept;

// Multiplies two row-vector 4x4 matrices (lhs * rhs).
bool MultiplyKatanaMatrix4x4(std::span<const std::byte, 64> lhsBytes,
                             std::span<const std::byte, 64> rhsBytes,
                             std::span<std::byte, 64> outBytes) noexcept;


}  // namespace dwvr
