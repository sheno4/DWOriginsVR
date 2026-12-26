#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>

namespace dwvr::stereo_perf {

// Diagnostics only. Totals span scene changes like "submitted"; never use
// these counters as synchronization or as evidence of headset display FPS.
struct Counter {
    std::atomic<std::uint64_t> value{};
    void Add(std::uint64_t n = 1) noexcept { value.fetch_add(n, std::memory_order_relaxed); }
    std::uint64_t Read() const noexcept { return value.load(std::memory_order_relaxed); }
};

inline Counter allocations, acquisitions, signals, published, superseded, accepted;
inline Counter directSamples, stagedSamples, depthDirectSamples, depthStagedSamples;
inline Counter hudCylinderFrames, hudShaderFrames, shadowsShared, shadowsPerEye, localShadowsShared, xrBatchedSubmits;
inline Counter skyAmbientShared, oceanFftShared, uiPacketCacheHits, wmMistLocked;
inline Counter skinningDeduped, skinningShadowSkipped, simMeshesDeduped, terrainAtlasShared;
inline Counter slotsBusy, colorTimeouts, depthTimeouts;
inline Counter waitFrameNs, waitImageNs, endFrameNs;

template<class Call>
auto Timed(Counter& ns, Call call) {
    using Clock = std::chrono::steady_clock;
    const auto start = Clock::now();
    const auto result = call();
    ns.Add(static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
        Clock::now() - start).count()));
    return result;
}

}  // namespace dwvr::stereo_perf
