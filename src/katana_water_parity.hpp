#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace dwvr {

// Build 21711288 water/StaticNature stereo parity hook RVAs and skip targets.
// WaterRendererA (0x21A5AE0) executes sequentially for Left (slot 0) then Right
// (slot 6) on the same shared WaterObjA instances ([view+0x3CF8]), causing the
// right eye to advance ring slots, flip CPU FFT ping-pong buffers, advance
// simulation time/animated texture frames, and re-dispatch GPU FFT compute a
// second time within the same frame. Likewise 0x25E2EE0 and 0x25E7D10 advance
// shared StaticNature reflection/water UV accumulators once per eye.
inline constexpr std::size_t kWaterRendererAInlineUpdateRva = 0x21a6716;
inline constexpr std::size_t kWaterRendererAInlineUpdateSkipRva = 0x21a6851;
inline constexpr std::size_t kWaterObjAVirtualUpdateRva = 0x25fa630;
inline constexpr std::size_t kWaterObjAVirtualUpdateRetRva = 0x25fa787;
inline constexpr std::size_t kWaterObjADrawAUploadGateRva = 0x25fb37a;
inline constexpr std::size_t kWaterObjADrawAUploadSkipRva = 0x25fb3d1;
inline constexpr std::size_t kWaterObjADrawAGpuBuildRva = 0x25fb42f;
inline constexpr std::size_t kWaterObjADrawAGpuBuildSkipRva = 0x25fb66e;
inline constexpr std::size_t kStaticNatureReflectionUvRva = 0x25e2ee0;
inline constexpr std::size_t kStaticNatureSecondaryUvRva = 0x25e7d10;

// Build 21711288 live StaticNature OceanSim ([env+0x1300] -> [rbp+0x2320]).
// Environment (0x1D014A0) clones OceanEnv per view slot, so slot 0 and slot 6
// own separate OceanSim objects. Each one owns GPU rings that are only safe
// for one draw per frame: tile/horizon VB rings [+0x440/+0x448/+0x428]
// (capacity [+0x140] == 2), fence ring [+0x458], WaveRT [+0x2C0], FFT
// [+0x3E8] ping-pong and the CPU ripple pool [+0x7C8]. Never draw one eye
// with the other eye's OceanSim: the second eye rewrites mapped VBs that the
// first eye's command list has not consumed yet.
//
// The two instances diverge only through these inputs, which are synced:
//   - 0x26B9119: FFT::Create seeds [FFT+0xDC] from QPC/clock(), then fills
//     the Gaussian spectra [FFT+0xB8/+0xC0] through polar Box-Muller
//     (0x26B2BE0, global cached-pair flag 0x143C2A1E4). VR uses one fixed
//     seed and clears the cached pair so both eyes get identical spectra.
//   - 0x1FC6DAC: StaticNature wrapper dt ([rdi+0x2A4] - [rbx+0xC8]).
//   - 0x1EDAFA6 -> 0x1EDB109: process-global ripple cooldowns [0x143C17178]
//     and ripple spawns into [OceanSim+0x7C8]; the right eye skips its spawn
//     loop and receives the left pool after Update.
//   - 0x26662B0: OceanSim::Update entry (time +0x20 += dt feeds FFT time
//     [FFT+0x154]); right eye starts from the left eye's pre-update time/dt.
//   - 0x26664CC: OceanSim::Update tail; right eye copies the left eye's
//     CPU-only results: UV scroll, RNG-driven foam ring, timer and ripples.
//   - 0x2668B13: OceanSim mesh draw right after Camera::BuildProjection (0x23BFCF0)
//     which zeroes VR asymmetric _31/_32 frustum shifts on [rbp+0x100].
inline constexpr std::size_t kStaticNatureExecDtRva = 0x1fc6dac;
inline constexpr std::size_t kStaticNatureOceanRippleRva = 0x1edafa6;
inline constexpr std::size_t kStaticNatureOceanRippleSkipRva = 0x1edb109;
inline constexpr std::size_t kOceanSimFftUploadGateRva = 0x2665ef2;
inline constexpr std::size_t kOceanSimFftUploadExitRva = 0x2665fe0;
inline constexpr std::size_t kOceanSimVirtualUpdateRva = 0x26662b0;
inline constexpr std::size_t kOceanSimCpuFftDispatchRva = 0x2666456;
inline constexpr std::size_t kOceanSimCpuFftDispatchSkipRva = 0x2666488;
inline constexpr std::size_t kOceanSimVirtualUpdateRetRva = 0x26664e8;
inline constexpr std::size_t kOceanSimUpdateTailRva = 0x26664cc;
inline constexpr std::size_t kOceanFftCreateSeedRva = 0x26b9119;
inline constexpr std::size_t kOceanFftGaussianCachedFlagRva = 0x3c2a1e4;
inline constexpr std::size_t kOceanSimGpuBuildGateRva = 0x266746f;
inline constexpr std::size_t kOceanSimGpuBuildSkipRva = 0x26676ae;
inline constexpr std::size_t kOceanSimDrawFftBindRva = 0x2668610;
inline constexpr std::size_t kOceanSimDrawWaveRtBindRva = 0x26697a4;
inline constexpr std::size_t kOceanSimWaveRtGlobalEnableRva = 0x3bbbcae;
inline constexpr std::size_t kOceanSimMeshProjRva = 0x2668b13;
inline constexpr std::uint32_t kStereoOceanFftSeed = 0x4f43534du;

// OceanSim field layout (build 21711288).
inline constexpr std::size_t kOceanSimTime = 0x20;           // double
inline constexpr std::size_t kOceanSimEnableFft = 0x9d;      // uint8
inline constexpr std::size_t kOceanSimRingCapacity = 0x140;  // uint32
inline constexpr std::size_t kOceanSimRingIndex = 0x144;     // uint32
inline constexpr std::size_t kOceanSimFftTexArray = 0x160;   // Texture**
inline constexpr std::size_t kOceanSimFftPeriod = 0x170;     // float
inline constexpr std::size_t kOceanSimUvPeriod = 0x1d4;      // float[2]
inline constexpr std::size_t kOceanSimUvScroll = 0x1f0;      // float[2]
inline constexpr std::size_t kOceanSimWaveRt = 0x2c0;        // Texture*
inline constexpr std::size_t kOceanSimFft = 0x3e8;           // FFT*
inline constexpr std::size_t kOceanSimWaveBounds = 0x3f0;    // float[8] wave displacement AABB min/max
inline constexpr std::size_t kOceanSimWaveBoundsSize = 0x20;
inline constexpr std::size_t kOceanSimFoamTimer = 0x490;     // float + uint32 counter
inline constexpr std::size_t kOceanSimFoamRing = 0x520;      // 2 x 16 x 16 bytes
inline constexpr std::size_t kOceanSimFoamRingSize = 0x200;
inline constexpr std::size_t kOceanSimEventTimer = 0x738;    // float
inline constexpr std::size_t kOceanSimEnableWaveRt = 0x7c1;  // uint8
inline constexpr std::size_t kOceanSimRipple = 0x7c8;        // OceanRipple*
inline constexpr std::size_t kOceanSimMinSize = 0x7d0;
inline constexpr std::size_t kOceanFftGridX = 0x18;
inline constexpr std::size_t kOceanFftGridY = 0x1c;
inline constexpr std::size_t kOceanFftAmplitude = 0x20;      // float
inline constexpr std::size_t kOceanFftWaveParams = 0x30;     // 9 floats (wind vec4 + 0x40..0x50)
inline constexpr std::size_t kOceanFftWaveParamsSize = 0x24;
inline constexpr std::size_t kOceanFftDirtyFlags = 0x150;    // uint8[2] H0 rebuild flags
inline constexpr std::size_t kOceanRippleEntries = 0x58;     // 32-byte entries
inline constexpr std::size_t kOceanRippleCapacity = 0x60;
inline constexpr std::size_t kOceanRippleCursor = 0x7c;
inline constexpr std::size_t kOceanRippleEntrySize = 0x20;
inline constexpr std::uint32_t kOceanRippleMaxCapacity = 4096u;

struct KatanaOceanFftWaveState {
    float amplitude{};
    std::array<float, 9> params{};  // FFT +0x30..+0x53 (wind vec4, +0x40, +0x44, +0x48, +0x4C, +0x50)

    bool operator==(const KatanaOceanFftWaveState&) const = default;
};

inline KatanaOceanFftWaveState ReadOceanFftWaveState(const std::byte* fft) noexcept {
    KatanaOceanFftWaveState state{};
    if (!fft) {
        return state;
    }
    std::memcpy(&state.amplitude, fft + kOceanFftAmplitude, sizeof(state.amplitude));
    std::memcpy(state.params.data(), fft + kOceanFftWaveParams, kOceanFftWaveParamsSize);
    return state;
}

// Restores pre-update smoothed FFT wind/wave parameters onto the right twin if
// it drifted during monoSkipped frames, and marks both H0 ping-pong slots dirty.
inline bool SyncOceanFftWaveState(std::byte* rightFft, const KatanaOceanFftWaveState& expected) noexcept {
    if (!rightFft) {
        return false;
    }
    const auto current = ReadOceanFftWaveState(rightFft);
    if (current == expected) {
        return false;
    }
    std::memcpy(rightFft + kOceanFftAmplitude, &expected.amplitude, sizeof(expected.amplitude));
    std::memcpy(rightFft + kOceanFftWaveParams, expected.params.data(), kOceanFftWaveParamsSize);
    constexpr std::array<std::uint8_t, 2> kDirty{1u, 1u};
    std::memcpy(rightFft + kOceanFftDirtyFlags, kDirty.data(), kDirty.size());
    return true;
}

// Copies the CPU-side OceanSim::Update results that are not reproducible from
// time and dt alone. Camera fields [+0x500..+0x51C] stay per eye.
inline void CopyOceanSimUpdateResults(std::byte* right, const std::byte* left) noexcept {
    std::memcpy(right + kOceanSimTime, left + kOceanSimTime, sizeof(double));
    std::memcpy(right + kOceanSimUvScroll, left + kOceanSimUvScroll, 2 * sizeof(float));
    std::memcpy(right + kOceanSimWaveBounds, left + kOceanSimWaveBounds, kOceanSimWaveBoundsSize);
    std::memcpy(right + kOceanSimFoamTimer, left + kOceanSimFoamTimer, 2 * sizeof(std::uint32_t));
    std::memcpy(right + kOceanSimFoamRing, left + kOceanSimFoamRing, kOceanSimFoamRingSize);
    std::memcpy(right + kOceanSimEventTimer, left + kOceanSimEventTimer, sizeof(float));
}

// Copies one OceanRipple pool into another of the same capacity.
inline bool CopyOceanRipplePool(std::byte* right, const std::byte* left) noexcept {
    if (!right || !left || right == left) {
        return false;
    }
    std::uint32_t leftCapacity{};
    std::uint32_t rightCapacity{};
    std::memcpy(&leftCapacity, left + kOceanRippleCapacity, sizeof(leftCapacity));
    std::memcpy(&rightCapacity, right + kOceanRippleCapacity, sizeof(rightCapacity));
    std::byte* rightEntries{};
    const std::byte* leftEntries{};
    std::memcpy(&rightEntries, right + kOceanRippleEntries, sizeof(rightEntries));
    std::memcpy(&leftEntries, left + kOceanRippleEntries, sizeof(leftEntries));
    if (leftCapacity == 0u || leftCapacity != rightCapacity || leftCapacity > kOceanRippleMaxCapacity ||
        !rightEntries || !leftEntries || rightEntries == leftEntries) {
        return false;
    }
    std::memcpy(rightEntries, leftEntries, static_cast<std::size_t>(leftCapacity) * kOceanRippleEntrySize);
    std::memcpy(right + kOceanRippleCursor, left + kOceanRippleCursor, sizeof(std::uint32_t));
    return true;
}

// Two OceanSim objects are stereo twins only when their ring, FFT grid and
// scroll periods match; never copy state between different water bodies.
inline bool AreOceanSimStereoTwins(const std::byte* left, const std::byte* right) noexcept {
    if (!left || !right || left == right) {
        return false;
    }
    if (std::memcmp(left + kOceanSimRingCapacity, right + kOceanSimRingCapacity, sizeof(std::uint32_t)) != 0 ||
        std::memcmp(left + kOceanSimFftPeriod, right + kOceanSimFftPeriod, sizeof(float)) != 0 ||
        std::memcmp(left + kOceanSimUvPeriod, right + kOceanSimUvPeriod, 2 * sizeof(float)) != 0) {
        return false;
    }
    const std::byte* leftFft{};
    const std::byte* rightFft{};
    std::memcpy(&leftFft, left + kOceanSimFft, sizeof(leftFft));
    std::memcpy(&rightFft, right + kOceanSimFft, sizeof(rightFft));
    if (!leftFft || !rightFft || leftFft == rightFft) {
        return false;
    }
    return std::memcmp(leftFft + kOceanFftGridX, rightFft + kOceanFftGridX, 2 * sizeof(std::uint32_t)) == 0;
}

struct KatanaReflectionUvState {
    float blend{};
    std::array<float, 8> uv{};

    bool operator==(const KatanaReflectionUvState&) const = default;
};

struct KatanaSecondaryUvState {
    std::array<float, 2> uv{};

    bool operator==(const KatanaSecondaryUvState&) const = default;
};

enum class KatanaWaterUvReplayAction : std::uint8_t {
    PassThrough = 0,
    RestoreAndReplay = 1,
    ZeroDelta = 2,
};

// Deduplicates per-frame WaterObjA simulation updates, CPU FFT ping-pong flips,
// GPU ring-slot advances, and view-independent GPU surface builds ([rdi+0x330]
// / GPU FFT compute) across Left (eye 0) and Right (eye 1) in a stereo frame.
class KatanaWaterObjTracker {
public:
    static constexpr std::size_t kCapacity = 16;

    bool ShouldSkipUpdate(std::uint32_t eye, std::uintptr_t waterObj) noexcept {
        if (waterObj == 0u) {
            return false;
        }
        if (eye == 0u) {
            if (auto* slot = FindOrAdd(waterObj)) {
                slot->updatedOnLeft = true;
            }
            return false;
        }
        const auto* slot = Find(waterObj);
        if (slot && slot->updatedOnLeft) {
            ++updateSkips_;
            return true;
        }
        return false;
    }

    bool ShouldSkipDrawUpload(std::uint32_t eye, std::uintptr_t waterObj) noexcept {
        if (waterObj == 0u) {
            return false;
        }
        if (eye == 0u) {
            if (auto* slot = FindOrAdd(waterObj)) {
                slot->drawUploadOnLeft = true;
            }
            return false;
        }
        const auto* slot = Find(waterObj);
        if (slot && (slot->drawUploadOnLeft || slot->updatedOnLeft)) {
            ++drawUploadSkips_;
            return true;
        }
        return false;
    }

    bool ShouldSkipDrawGpuBuild(std::uint32_t eye, std::uintptr_t waterObj) noexcept {
        if (waterObj == 0u) {
            return false;
        }
        if (eye == 0u) {
            if (auto* slot = FindOrAdd(waterObj)) {
                slot->drawGpuBuildOnLeft = true;
            }
            return false;
        }
        const auto* slot = Find(waterObj);
        if (slot && slot->drawGpuBuildOnLeft) {
            ++gpuBuildSkips_;
            return true;
        }
        return false;
    }

    void Reset() noexcept {
        count_ = 0;
        updateSkips_ = 0;
        drawUploadSkips_ = 0;
        gpuBuildSkips_ = 0;
    }

    [[nodiscard]] std::uint32_t UpdateSkips() const noexcept { return updateSkips_; }
    [[nodiscard]] std::uint32_t DrawUploadSkips() const noexcept { return drawUploadSkips_; }
    [[nodiscard]] std::uint32_t GpuBuildSkips() const noexcept { return gpuBuildSkips_; }

private:
    struct Entry {
        std::uintptr_t waterObj{};
        bool updatedOnLeft{};
        bool drawUploadOnLeft{};
        bool drawGpuBuildOnLeft{};
    };

    Entry* Find(std::uintptr_t waterObj) noexcept {
        for (std::size_t i = 0; i < count_; ++i) {
            if (entries_[i].waterObj == waterObj) {
                return &entries_[i];
            }
        }
        return nullptr;
    }

    const Entry* Find(std::uintptr_t waterObj) const noexcept {
        for (std::size_t i = 0; i < count_; ++i) {
            if (entries_[i].waterObj == waterObj) {
                return &entries_[i];
            }
        }
        return nullptr;
    }

    Entry* FindOrAdd(std::uintptr_t waterObj) noexcept {
        if (auto* existing = Find(waterObj)) {
            return existing;
        }
        if (count_ >= kCapacity) {
            return nullptr;
        }
        auto& entry = entries_[count_++];
        entry = Entry{waterObj, false, false, false};
        return &entry;
    }

    std::array<Entry, kCapacity> entries_{};
    std::size_t count_{};
    std::uint32_t updateSkips_{};
    std::uint32_t drawUploadSkips_{};
    std::uint32_t gpuBuildSkips_{};
};

// Synchronizes per-eye calls to shared StaticNature UV/blend scroll helpers
// (0x25E2EE0 and 0x25E7D10) so each right-eye pass replays the exact pre-call
// state and delta-time used by the matching left-eye pass, leaving both eyes
// bit-identical and preserving normal 1x animation speed at end of frame.
template <typename StateT, std::size_t Capacity = 16>
class KatanaWaterUvTracker {
public:
    struct Decision {
        KatanaWaterUvReplayAction action{KatanaWaterUvReplayAction::PassThrough};
        StateT stateBefore{};
        float dt{};
    };

    Decision OnCall(std::uint32_t eye, std::uintptr_t object, const StateT& currentState, float dt) noexcept {
        if (object == 0u) {
            return {};
        }
        if (eye == 0u) {
            if (leftCount_ < Capacity) {
                leftEntries_[leftCount_++] = LeftEntry{object, currentState, dt};
            }
            return {};
        }

        std::size_t rightOrdinal = 0;
        RightCursor* cursor = FindOrAddCursor(object);
        if (cursor) {
            rightOrdinal = cursor->seen;
        }

        std::size_t matchedOrdinal = 0;
        std::size_t totalLeftForObject = 0;
        for (std::size_t i = 0; i < leftCount_; ++i) {
            if (leftEntries_[i].object != object) {
                continue;
            }
            if (matchedOrdinal == rightOrdinal) {
                if (cursor) {
                    ++cursor->seen;
                }
                ++replays_;
                return Decision{
                    KatanaWaterUvReplayAction::RestoreAndReplay,
                    leftEntries_[i].stateBefore,
                    leftEntries_[i].dt,
                };
            }
            ++matchedOrdinal;
            ++totalLeftForObject;
        }
        if (totalLeftForObject > 0u) {
            if (cursor) {
                ++cursor->seen;
            }
            ++zeroed_;
            return Decision{KatanaWaterUvReplayAction::ZeroDelta, {}, 0.0f};
        }
        return {};
    }

    void Reset() noexcept {
        leftCount_ = 0;
        cursorCount_ = 0;
        replays_ = 0;
        zeroed_ = 0;
    }

    [[nodiscard]] std::uint32_t Replays() const noexcept { return replays_; }
    [[nodiscard]] std::uint32_t Zeroed() const noexcept { return zeroed_; }

private:
    struct LeftEntry {
        std::uintptr_t object{};
        StateT stateBefore{};
        float dt{};
    };

    struct RightCursor {
        std::uintptr_t object{};
        std::size_t seen{};
    };

    RightCursor* FindOrAddCursor(std::uintptr_t object) noexcept {
        for (std::size_t i = 0; i < cursorCount_; ++i) {
            if (cursors_[i].object == object) {
                return &cursors_[i];
            }
        }
        if (cursorCount_ >= Capacity) {
            return nullptr;
        }
        auto& cursor = cursors_[cursorCount_++];
        cursor = RightCursor{object, 0};
        return &cursor;
    }

    std::array<LeftEntry, Capacity> leftEntries_{};
    std::size_t leftCount_{};
    std::array<RightCursor, Capacity> cursors_{};
    std::size_t cursorCount_{};
    std::uint32_t replays_{};
    std::uint32_t zeroed_{};
};

// Synchronizes StaticNature wrapper delta-time (0x1FC6DAC) from Left to Right
// per (flags, mode) node key so Right's separate StaticNature graph instance
// never applies a multi-second monoSkipped catch-up step.
class KatanaStaticNatureDtTracker {
public:
    static constexpr std::size_t kCapacity = 16;

    float Sync(std::uint32_t eye, std::uint32_t flags, std::uint32_t mode, float dt,
               bool& overridden) noexcept {
        overridden = false;
        const std::uint64_t key = (static_cast<std::uint64_t>(flags) << 32u) | mode;
        if (eye == 0u) {
            if (auto* entry = FindOrAdd(key)) {
                entry->dt = dt;
                entry->valid = true;
            }
            if (!hasFallback_) {
                fallbackDt_ = dt;
                hasFallback_ = true;
            }
            return dt;
        }
        if (const auto* entry = Find(key); entry && entry->valid) {
            overridden = true;
            ++matches_;
            return entry->dt;
        }
        if (hasFallback_) {
            overridden = true;
            ++matches_;
            return fallbackDt_;
        }
        return dt;
    }

    void Reset() noexcept {
        count_ = 0;
        hasFallback_ = false;
        fallbackDt_ = 0.0f;
        matches_ = 0;
    }

    [[nodiscard]] std::uint32_t Matches() const noexcept { return matches_; }

private:
    struct Entry {
        std::uint64_t key{};
        float dt{};
        bool valid{};
    };

    Entry* Find(std::uint64_t key) noexcept {
        for (std::size_t i = 0; i < count_; ++i) {
            if (entries_[i].key == key) {
                return &entries_[i];
            }
        }
        return nullptr;
    }

    Entry* FindOrAdd(std::uint64_t key) noexcept {
        if (auto* existing = Find(key)) {
            return existing;
        }
        if (count_ >= kCapacity) {
            return nullptr;
        }
        auto& entry = entries_[count_++];
        entry = Entry{key, 0.0f, false};
        return &entry;
    }

    std::array<Entry, kCapacity> entries_{};
    std::size_t count_{};
    bool hasFallback_{};
    float fallbackDt_{};
    std::uint32_t matches_{};
};

enum class KatanaOceanSimUpdateAction : std::uint8_t {
    PassThrough = 0,
    SyncFromLeft = 1,  // distinct twin: start from left pre-update time/dt
    SkipShared = 2,    // same object in both eyes: never advance it twice
};

struct KatanaOceanSimUpdateDecision {
    KatanaOceanSimUpdateAction action{KatanaOceanSimUpdateAction::PassThrough};
    std::uintptr_t left{};
    double preTime{};
    float dt{};
    bool hasFftWaveState{};
    KatanaOceanFftWaveState fftWaveState{};
};

// Pairs the k-th right-eye OceanSim call with the k-th left-eye call in the
// same stereo frame. Each eye keeps drawing its own OceanSim (own GPU rings);
// only simulation inputs and CPU-side results flow from left to right.
class KatanaOceanSimStereoSync {
public:
    static constexpr std::size_t kCapacity = 8;

    // 0x1EDAFA6: returns the paired left OceanSim for a right-eye call, or 0.
    std::uintptr_t MatchRipples(std::uint32_t eye, std::uintptr_t oceanSim) noexcept {
        if (oceanSim == 0u) {
            return 0u;
        }
        if (eye == 0u) {
            if (rippleLeftCount_ < kCapacity) {
                rippleLeft_[rippleLeftCount_] = oceanSim;
            }
            ++rippleLeftCount_;
            return 0u;
        }
        const std::size_t ordinal = rippleRightCount_++;
        return ordinal < rippleLeftCount_ && ordinal < kCapacity ? rippleLeft_[ordinal] : 0u;
    }

    void NoteRippleSkip() noexcept { ++rippleSkips_; }

    // 0x26662B0: OceanSim::Update entry.
    KatanaOceanSimUpdateDecision OnUpdate(std::uint32_t eye, std::uintptr_t oceanSim, double preTime, float dt,
                                          bool hasFftWaveState = false,
                                          const KatanaOceanFftWaveState& fftWaveState = {}) noexcept {
        if (oceanSim == 0u) {
            return {};
        }
        if (eye == 0u) {
            if (updateLeftCount_ < kCapacity) {
                updateLeft_[updateLeftCount_] = LeftUpdate{oceanSim, preTime, dt, hasFftWaveState, fftWaveState};
            }
            ++updateLeftCount_;
            return {};
        }
        const std::size_t ordinal = updateRightCount_++;
        if (ordinal >= updateLeftCount_ || ordinal >= kCapacity) {
            ++unmatched_;
            return {};
        }
        const auto& left = updateLeft_[ordinal];
        if (left.oceanSim == oceanSim) {
            ++sharedSkips_;
            return {KatanaOceanSimUpdateAction::SkipShared, left.oceanSim, left.preTime, left.dt,
                    left.hasFftWaveState, left.fftWaveState};
        }
        return {KatanaOceanSimUpdateAction::SyncFromLeft, left.oceanSim, left.preTime, left.dt,
                left.hasFftWaveState, left.fftWaveState};
    }

    // Called after the hook verified the pair are stereo twins.
    void BeginRightSync(std::uintptr_t right, std::uintptr_t left) noexcept {
        pendingRight_ = right;
        pendingLeft_ = left;
        ++syncs_;
    }

    void NoteRejectedPair() noexcept { ++rejected_; }

    // 0x26664CC: returns the left source for the right OceanSim being updated.
    std::uintptr_t TakeTailSource(std::uint32_t eye, std::uintptr_t oceanSim) noexcept {
        if (eye != 1u || oceanSim == 0u || oceanSim != pendingRight_) {
            return 0u;
        }
        const auto left = pendingLeft_;
        pendingRight_ = 0u;
        pendingLeft_ = 0u;
        ++tailCopies_;
        return left;
    }

    struct FftUploadSnapshot {
        std::uintptr_t oceanSim{};
        std::uint32_t ringIndex{};
        std::uintptr_t fftTexArray{};
        bool validFftSlot{};
    };

    struct GpuBuildSnapshot {
        std::uintptr_t oceanSim{};
        std::uint32_t ringIndex{};
        std::uintptr_t fftTexArray{};
        std::uintptr_t waveRt{};
        bool buildsFft{};
        bool buildsWaveRt{};
    };

    struct GpuShareBinding {
        std::uintptr_t rightOceanSim{};
        std::uint32_t leftRingIndex{};
        std::uintptr_t leftFftTexArray{};
        std::uintptr_t leftWaveRt{};
        bool shareFft{};
        bool shareWaveRt{};
    };

    // 0x2665EF2 (CPU FFT upload helper 0x2665ED0 when [OceanSim+0x9D] == 0):
    // pairs right-eye OceanSim texture lock + worker spin-wait + memcpy with
    // left-eye's finished CPU FFT displacement texture so right eye skips the
    // duplicate upload and binds left's texture read-only during OceanSim::Draw.
    const FftUploadSnapshot* OnFftUpload(std::uint32_t eye, const FftUploadSnapshot& snapshot) noexcept {
        if (snapshot.oceanSim == 0u) {
            return nullptr;
        }
        if (eye == 0u) {
            if (fftUploadLeftCount_ < kCapacity) {
                fftUploadLeft_[fftUploadLeftCount_] = snapshot;
            }
            ++fftUploadLeftCount_;
            return nullptr;
        }
        const std::size_t ordinal = fftUploadRightCount_++;
        return (ordinal < fftUploadLeftCount_ && ordinal < kCapacity) ? &fftUploadLeft_[ordinal] : nullptr;
    }

    void ActivateFftShare(std::uintptr_t rightOceanSim, const FftUploadSnapshot& left) noexcept {
        if (rightOceanSim == 0u || !left.validFftSlot || left.fftTexArray == 0u) {
            return;
        }
        auto* entry = FindOrAddGpuBinding(rightOceanSim);
        if (entry) {
            entry->leftRingIndex = left.ringIndex;
            entry->leftFftTexArray = left.fftTexArray;
            entry->shareFft = true;
        }
        ++fftUploadShares_;
    }

    void NoteFftUploadShare() noexcept { ++fftUploadShares_; }

    [[nodiscard]] bool ShouldSkipCpuFftDispatch(std::uint32_t eye, std::uintptr_t rightOceanSim) const noexcept {
        if (eye != 1u || rightOceanSim == 0u || rightOceanSim != pendingRight_ || pendingLeft_ == 0u) {
            return false;
        }
        if (const auto* binding = FindGpuShare(rightOceanSim); binding && binding->shareFft) {
            return true;
        }
        const std::size_t limit = fftUploadLeftCount_ < kCapacity ? fftUploadLeftCount_ : kCapacity;
        for (std::size_t i = 0; i < limit; ++i) {
            if (fftUploadLeft_[i].oceanSim == pendingLeft_ && fftUploadLeft_[i].validFftSlot &&
                fftUploadLeft_[i].fftTexArray != 0u) {
                return true;
            }
        }
        return false;
    }

    void NoteCpuFftSkip() noexcept { ++cpuFftSkips_; }

    // 0x266746F: pairs right-eye OceanSim GPU WaveRT/FFT pre-draw with left-eye's
    // matching ordinal build so right eye can skip duplicate GPU compute/WaveRT
    // passes and bind left's read-only FFT + WaveRT textures during OceanSim::Draw.
    const GpuBuildSnapshot* OnGpuBuild(std::uint32_t eye, const GpuBuildSnapshot& snapshot) noexcept {
        if (snapshot.oceanSim == 0u) {
            return nullptr;
        }
        if (eye == 0u) {
            if (gpuBuildLeftCount_ < kCapacity) {
                gpuBuildLeft_[gpuBuildLeftCount_] = snapshot;
            }
            ++gpuBuildLeftCount_;
            return nullptr;
        }
        const std::size_t ordinal = gpuBuildRightCount_++;
        return (ordinal < gpuBuildLeftCount_ && ordinal < kCapacity) ? &gpuBuildLeft_[ordinal] : nullptr;
    }

    void ActivateGpuShare(std::uintptr_t rightOceanSim, const GpuBuildSnapshot& left) noexcept {
        if (rightOceanSim == 0u) {
            return;
        }
        auto* entry = FindOrAddGpuBinding(rightOceanSim);
        if (entry) {
            if (left.buildsFft && left.fftTexArray != 0u) {
                entry->leftRingIndex = left.ringIndex;
                entry->leftFftTexArray = left.fftTexArray;
                entry->shareFft = true;
            }
            if (left.buildsWaveRt && left.waveRt != 0u) {
                entry->leftWaveRt = left.waveRt;
                entry->shareWaveRt = true;
            }
        }
        ++gpuShares_;
    }

    void NoteGpuShare() noexcept { ++gpuShares_; }

    const GpuShareBinding* FindGpuShare(std::uintptr_t rightOceanSim) const noexcept {
        if (rightOceanSim == 0u) {
            return nullptr;
        }
        for (std::size_t i = 0; i < gpuBindingCount_; ++i) {
            if (gpuBindings_[i].rightOceanSim == rightOceanSim) {
                return &gpuBindings_[i];
            }
        }
        return nullptr;
    }

    void NoteRippleCopy() noexcept { ++rippleCopies_; }

    void Reset() noexcept { *this = KatanaOceanSimStereoSync{}; }

    [[nodiscard]] std::uint32_t Syncs() const noexcept { return syncs_; }
    [[nodiscard]] std::uint32_t SharedSkips() const noexcept { return sharedSkips_; }
    [[nodiscard]] std::uint32_t Unmatched() const noexcept { return unmatched_; }
    [[nodiscard]] std::uint32_t Rejected() const noexcept { return rejected_; }
    [[nodiscard]] std::uint32_t TailCopies() const noexcept { return tailCopies_; }
    [[nodiscard]] std::uint32_t RippleSkips() const noexcept { return rippleSkips_; }
    [[nodiscard]] std::uint32_t RippleCopies() const noexcept { return rippleCopies_; }
    [[nodiscard]] std::uint32_t FftUploadShares() const noexcept { return fftUploadShares_; }
    [[nodiscard]] std::uint32_t CpuFftSkips() const noexcept { return cpuFftSkips_; }
    [[nodiscard]] std::uint32_t GpuShares() const noexcept { return gpuShares_; }

private:
    GpuShareBinding* FindOrAddGpuBinding(std::uintptr_t rightOceanSim) noexcept {
        for (std::size_t i = 0; i < gpuBindingCount_; ++i) {
            if (gpuBindings_[i].rightOceanSim == rightOceanSim) {
                return &gpuBindings_[i];
            }
        }
        if (gpuBindingCount_ < kCapacity) {
            auto& entry = gpuBindings_[gpuBindingCount_++];
            entry = GpuShareBinding{rightOceanSim, 0u, 0u, 0u, false, false};
            return &entry;
        }
        return nullptr;
    }

    struct LeftUpdate {
        std::uintptr_t oceanSim{};
        double preTime{};
        float dt{};
        bool hasFftWaveState{};
        KatanaOceanFftWaveState fftWaveState{};
    };

    std::array<std::uintptr_t, kCapacity> rippleLeft_{};
    std::size_t rippleLeftCount_{};
    std::size_t rippleRightCount_{};
    std::array<LeftUpdate, kCapacity> updateLeft_{};
    std::size_t updateLeftCount_{};
    std::size_t updateRightCount_{};
    std::array<FftUploadSnapshot, kCapacity> fftUploadLeft_{};
    std::size_t fftUploadLeftCount_{};
    std::size_t fftUploadRightCount_{};
    std::array<GpuBuildSnapshot, kCapacity> gpuBuildLeft_{};
    std::size_t gpuBuildLeftCount_{};
    std::size_t gpuBuildRightCount_{};
    std::array<GpuShareBinding, kCapacity> gpuBindings_{};
    std::size_t gpuBindingCount_{};
    std::uintptr_t pendingRight_{};
    std::uintptr_t pendingLeft_{};
    std::uint32_t syncs_{};
    std::uint32_t sharedSkips_{};
    std::uint32_t unmatched_{};
    std::uint32_t rejected_{};
    std::uint32_t tailCopies_{};
    std::uint32_t rippleSkips_{};
    std::uint32_t rippleCopies_{};
    std::uint32_t fftUploadShares_{};
    std::uint32_t cpuFftSkips_{};
    std::uint32_t gpuShares_{};
};

struct KatanaWaterParityState {
    KatanaWaterObjTracker waterObjs{};
    KatanaWaterUvTracker<KatanaReflectionUvState> reflectionUv{};
    KatanaWaterUvTracker<KatanaSecondaryUvState> secondaryUv{};
    KatanaStaticNatureDtTracker staticNatureDt{};
    KatanaOceanSimStereoSync oceanSims{};

    void Reset() noexcept {
        waterObjs.Reset();
        reflectionUv.Reset();
        secondaryUv.Reset();
        staticNatureDt.Reset();
        oceanSims.Reset();
    }
};

}  // namespace dwvr
