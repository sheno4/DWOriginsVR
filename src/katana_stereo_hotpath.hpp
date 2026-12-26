#pragma once

#include <openxr/openxr.h>

#include <array>
#include <atomic>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>

namespace dwvr {

enum class FastReadStatus : std::uint8_t {
    Hit = 0,
    Miss = 1,
    Contended = 2,
};

// Lock-free seqlock cache for the most recently published stereo (scene, package)
// pair. Written exclusively under the handoff SRWLOCK; read on every worker-thread
// Scene::Submit* / WorldTraversal hook without acquiring a shared lock.
class PreparedStereoFastCache {
public:
    void Publish(std::uintptr_t scene, std::uintptr_t package) noexcept {
        const auto s = seq_.load(std::memory_order_relaxed);
        seq_.store(s + 1u, std::memory_order_relaxed);
        std::atomic_thread_fence(std::memory_order_release);
        scene_.store(scene, std::memory_order_relaxed);
        package_.store(package, std::memory_order_relaxed);
        seq_.store(s + 2u, std::memory_order_release);
    }

    void Clear() noexcept { Publish(0u, 0u); }

    void InvalidateIfPackage(std::uintptr_t package) noexcept {
        if (package != 0u && package_.load(std::memory_order_relaxed) == package) {
            Clear();
        }
    }

    bool Matches(std::uintptr_t scene, std::uintptr_t package) const noexcept {
        if (!scene || !package) {
            return false;
        }
        for (unsigned attempt = 0; attempt < 4u; ++attempt) {
            const auto s1 = seq_.load(std::memory_order_acquire);
            if ((s1 & 1u) != 0u) {
                continue;
            }
            const auto cachedScene = scene_.load(std::memory_order_relaxed);
            const auto cachedPkg = package_.load(std::memory_order_relaxed);
            std::atomic_thread_fence(std::memory_order_acquire);
            if (seq_.load(std::memory_order_relaxed) == s1) {
                return cachedScene == scene && cachedPkg == package;
            }
        }
        return false;
    }

    bool MatchesPackage(std::uintptr_t package) const noexcept {
        if (!package) {
            return false;
        }
        for (unsigned attempt = 0; attempt < 4u; ++attempt) {
            const auto s1 = seq_.load(std::memory_order_acquire);
            if ((s1 & 1u) != 0u) {
                continue;
            }
            const auto cachedPkg = package_.load(std::memory_order_relaxed);
            std::atomic_thread_fence(std::memory_order_acquire);
            if (seq_.load(std::memory_order_relaxed) == s1) {
                return cachedPkg == package;
            }
        }
        return false;
    }

private:
    std::atomic<std::uint64_t> seq_{0u};
    std::atomic<std::uintptr_t> scene_{0u};
    std::atomic<std::uintptr_t> package_{0u};
};

// Lock-free seqlock snapshot for active OpenXR head tracking poses read by
// high-frequency frustum-culling and overhead-UI hooks across worker threads.
// All payload fields are relaxed atomics so concurrent readers never incur a
// C++ data race; writers are serialized by the caller's exclusive lock.
class HeadTrackingFastSnapshot {
public:
    void Store(const XrPosef& anchor, const std::array<XrView, 2>& eyes,
               std::uintptr_t scene, std::uint64_t tickMs) noexcept {
        const auto s = seq_.load(std::memory_order_relaxed);
        seq_.store(s + 1u, std::memory_order_relaxed);
        std::atomic_thread_fence(std::memory_order_release);

        std::array<float, kFloatCount> raw{};
        PackPose(anchor, raw.data());
        PackPose(eyes[0].pose, raw.data() + 7u);
        PackFov(eyes[0].fov, raw.data() + 14u);
        PackPose(eyes[1].pose, raw.data() + 18u);
        PackFov(eyes[1].fov, raw.data() + 25u);
        for (std::size_t i = 0; i < kFloatCount; ++i) {
            floats_[i].store(std::bit_cast<std::uint32_t>(raw[i]), std::memory_order_relaxed);
        }
        scene_.store(scene, std::memory_order_relaxed);
        tickMs_.store(tickMs, std::memory_order_relaxed);
        valid_.store(1u, std::memory_order_relaxed);

        seq_.store(s + 2u, std::memory_order_release);
    }

    void Clear() noexcept {
        const auto s = seq_.load(std::memory_order_relaxed);
        seq_.store(s + 1u, std::memory_order_relaxed);
        std::atomic_thread_fence(std::memory_order_release);
        valid_.store(0u, std::memory_order_relaxed);
        scene_.store(0u, std::memory_order_relaxed);
        tickMs_.store(0u, std::memory_order_relaxed);
        seq_.store(s + 2u, std::memory_order_release);
    }

    FastReadStatus TryRead(std::uint64_t nowTickMs, std::uint64_t maxAgeMs,
                           std::uintptr_t requiredScene, XrPosef& outAnchor,
                           std::array<XrView, 2>& outEyes, std::uintptr_t* outScene = nullptr) const noexcept {
        for (unsigned attempt = 0; attempt < 8u; ++attempt) {
            const auto s1 = seq_.load(std::memory_order_acquire);
            if ((s1 & 1u) != 0u) {
                continue;
            }
            const auto valid = valid_.load(std::memory_order_relaxed);
            const auto scene = scene_.load(std::memory_order_relaxed);
            const auto tickMs = tickMs_.load(std::memory_order_relaxed);
            std::array<float, kFloatCount> raw{};
            if (valid != 0u) {
                for (std::size_t i = 0; i < kFloatCount; ++i) {
                    raw[i] = std::bit_cast<float>(floats_[i].load(std::memory_order_relaxed));
                }
            }
            std::atomic_thread_fence(std::memory_order_acquire);
            if (seq_.load(std::memory_order_relaxed) != s1) {
                continue;
            }
            if (valid == 0u || (requiredScene != 0u && scene != requiredScene)) {
                return FastReadStatus::Miss;
            }
            if (nowTickMs >= tickMs && (nowTickMs - tickMs) > maxAgeMs) {
                return FastReadStatus::Miss;
            }
            UnpackPose(raw.data(), outAnchor);
            outEyes[0] = XrView{XR_TYPE_VIEW, nullptr, {}, {}};
            outEyes[1] = XrView{XR_TYPE_VIEW, nullptr, {}, {}};
            UnpackPose(raw.data() + 7u, outEyes[0].pose);
            UnpackFov(raw.data() + 14u, outEyes[0].fov);
            UnpackPose(raw.data() + 18u, outEyes[1].pose);
            UnpackFov(raw.data() + 25u, outEyes[1].fov);
            if (outScene) {
                *outScene = scene;
            }
            return FastReadStatus::Hit;
        }
        return FastReadStatus::Contended;
    }

private:
    static constexpr std::size_t kFloatCount = 29u;

    static void PackPose(const XrPosef& p, float* dst) noexcept {
        dst[0] = p.orientation.x;
        dst[1] = p.orientation.y;
        dst[2] = p.orientation.z;
        dst[3] = p.orientation.w;
        dst[4] = p.position.x;
        dst[5] = p.position.y;
        dst[6] = p.position.z;
    }

    static void UnpackPose(const float* src, XrPosef& p) noexcept {
        p.orientation = {src[0], src[1], src[2], src[3]};
        p.position = {src[4], src[5], src[6]};
    }

    static void PackFov(const XrFovf& f, float* dst) noexcept {
        dst[0] = f.angleLeft;
        dst[1] = f.angleRight;
        dst[2] = f.angleUp;
        dst[3] = f.angleDown;
    }

    static void UnpackFov(const float* src, XrFovf& f) noexcept {
        f = {src[0], src[1], src[2], src[3]};
    }

    std::atomic<std::uint64_t> seq_{0u};
    std::atomic<std::uint32_t> valid_{0u};
    std::atomic<std::uintptr_t> scene_{0u};
    std::atomic<std::uint64_t> tickMs_{0u};
    std::array<std::atomic<std::uint32_t>, kFloatCount> floats_{};
};

// Thread-local per-wrapper O(1) cache mapping DrawPacket* -> resolved overhead
// anchor + pivot so right-eye #328 draws (and repeated packet uploads on left)
// resolve without re-acquiring packetLock or re-scanning layout chains.
template <typename AnchorT, std::size_t Capacity = 1024u>
class PacketAnchorFrameCache {
    static_assert((Capacity & (Capacity - 1u)) == 0u);
    static constexpr std::size_t kMaxEntries = (Capacity * 3u) / 4u;

public:
    void Clear() noexcept {
        if (count_ == 0u) {
            return;
        }
        slots_.fill({});
        count_ = 0u;
    }

    bool Find(std::uintptr_t packet, const AnchorT*& outAnchor, bool& outHasPivot,
              std::array<float, 3>& outPivot) const noexcept {
        if (!packet || count_ == 0u) {
            return false;
        }
        std::size_t idx = Hash(packet);
        for (std::size_t probe = 0; probe < Capacity; ++probe) {
            const auto& slot = slots_[(idx + probe) & (Capacity - 1u)];
            if (!slot.packet) {
                return false;
            }
            if (slot.packet == packet) {
                outAnchor = slot.anchor;
                outHasPivot = slot.hasPivot;
                outPivot = slot.pivot;
                return true;
            }
        }
        return false;
    }

    void Insert(std::uintptr_t packet, const AnchorT* anchor, bool hasPivot,
                const std::array<float, 3>& pivot) noexcept {
        if (!packet || count_ >= kMaxEntries) {
            return;
        }
        std::size_t idx = Hash(packet);
        for (std::size_t probe = 0; probe < Capacity; ++probe) {
            auto& slot = slots_[(idx + probe) & (Capacity - 1u)];
            if (!slot.packet) {
                slot = Entry{packet, anchor, hasPivot, pivot};
                ++count_;
                return;
            }
            if (slot.packet == packet) {
                slot = Entry{packet, anchor, hasPivot, pivot};
                return;
            }
        }
    }

    [[nodiscard]] std::size_t Count() const noexcept { return count_; }

private:
    struct Entry {
        std::uintptr_t packet{};
        const AnchorT* anchor{};
        bool hasPivot{};
        std::array<float, 3> pivot{};
    };

    static std::size_t Hash(std::uintptr_t packet) noexcept {
        std::uint64_t h = static_cast<std::uint64_t>(packet) >> 4;
        h ^= h >> 30;
        h *= 0xbf58476d1ce4e5b9ull;
        h ^= h >> 27;
        return static_cast<std::size_t>(h & (Capacity - 1u));
    }

    std::array<Entry, Capacity> slots_{};
    std::size_t count_{};
};

// Cross-thread per-frame cache mapping constructed Katana View* pointers to
// the original 2D gameplay camera's (eye, at, up) vectors and deduplicating
// in-place directional-light rotations in PostBuild_1EA46F0 across stereo eyes.
// Callers synchronize access with an external lock.
class KatanaPostBuildLightCameraCache {
public:
    static constexpr std::size_t kEyeAtUpBytes = 48u;
    static constexpr std::size_t kMatrixBytes = 64u;
    static constexpr std::size_t kViewCapacity = 16u;
    static constexpr std::size_t kLightCapacity = 32u;

    void Clear() noexcept {
        views_ = {};
        lights_ = {};
        nextView_ = 0u;
        nextLight_ = 0u;
    }

    void RecordView(std::uintptr_t view, std::uintptr_t package, bool isPrimaryEye,
                    std::span<const std::byte, kEyeAtUpBytes> gameplayEyeAtUp,
                    std::span<const std::byte> renderedViewMatrix = {},
                    std::span<const float> headForward = {}) noexcept {
        if (!view || !package) {
            return;
        }
        std::uint64_t generation = 0u;
        if (isPrimaryEye) {
            generation = ++nextGeneration_;
            for (auto& light : lights_) {
                if (light.package == package) {
                    light = {};
                }
            }
        } else {
            for (const auto& entry : views_) {
                if (entry.valid && entry.package == package && entry.generation > generation) {
                    generation = entry.generation;
                }
            }
            if (generation == 0u) {
                generation = ++nextGeneration_;
            }
        }
        ViewEntry record{};
        record.view = view;
        record.package = package;
        record.generation = generation;
        std::memcpy(record.gameplayEyeAtUp.data(), gameplayEyeAtUp.data(), kEyeAtUpBytes);
        if (renderedViewMatrix.size() == kMatrixBytes) {
            std::memcpy(record.renderedViewMatrix.data(), renderedViewMatrix.data(), kMatrixBytes);
            record.hasRenderedViewMatrix = true;
        }
        if (headForward.size() == 3u) {
            record.headForward = {headForward[0], headForward[1], headForward[2]};
        }
        record.valid = true;
        for (auto& entry : views_) {
            if (entry.valid && entry.view == view) {
                entry = record;
                return;
            }
        }
        views_[nextView_] = record;
        nextView_ = (nextView_ + 1u) % kViewCapacity;
    }

    bool TryLookupView(std::uintptr_t view,
                       std::array<std::byte, kEyeAtUpBytes>& outGameplayEyeAtUp) const noexcept {
        if (!view) {
            return false;
        }
        for (const auto& entry : views_) {
            if (entry.valid && entry.view == view) {
                outGameplayEyeAtUp = entry.gameplayEyeAtUp;
                return true;
            }
        }
        return false;
    }

    bool TryLookupViewOrMatrix(std::uintptr_t view,
                               std::span<const std::byte, kMatrixBytes> viewMatrix,
                               std::array<std::byte, kEyeAtUpBytes>& outGameplayEyeAtUp) const noexcept {
        std::array<float, 3> ignoredHeadForward{};
        return TryLookupBillboardBasis(view, viewMatrix, outGameplayEyeAtUp, ignoredHeadForward);
    }

    bool TryLookupBillboardBasis(std::uintptr_t view,
                                 std::span<const std::byte, kMatrixBytes> viewMatrix,
                                 std::array<std::byte, kEyeAtUpBytes>& outGameplayEyeAtUp,
                                 std::array<float, 3>& outHeadForward) const noexcept {
        if (view) {
            for (const auto& entry : views_) {
                if (entry.valid && entry.view == view) {
                    outGameplayEyeAtUp = entry.gameplayEyeAtUp;
                    outHeadForward = entry.headForward;
                    return true;
                }
            }
        }
        for (const auto& entry : views_) {
            if (entry.valid && entry.hasRenderedViewMatrix &&
                std::memcmp(entry.renderedViewMatrix.data(), viewMatrix.data(), kMatrixBytes) == 0) {
                outGameplayEyeAtUp = entry.gameplayEyeAtUp;
                outHeadForward = entry.headForward;
                return true;
            }
        }
        return false;
    }

    // Returns true if this directional light payload should be rotated now, or
    // false if another eye in the same stereo (package, generation) already did.
    bool TryClaimLightUpdate(std::uintptr_t view, std::uintptr_t lightPayload) noexcept {
        if (!view || !lightPayload) {
            return true;
        }
        const ViewEntry* matched = nullptr;
        for (const auto& entry : views_) {
            if (entry.valid && entry.view == view) {
                matched = &entry;
                break;
            }
        }
        if (!matched) {
            return true;
        }
        for (const auto& light : lights_) {
            if (light.package == matched->package && light.generation == matched->generation &&
                light.lightPayload == lightPayload) {
                return false;
            }
        }
        lights_[nextLight_] = LightEntry{matched->package, matched->generation, lightPayload};
        nextLight_ = (nextLight_ + 1u) % kLightCapacity;
        return true;
    }

private:
    struct ViewEntry {
        std::uintptr_t view{};
        std::uintptr_t package{};
        std::uint64_t generation{};
        std::array<std::byte, kEyeAtUpBytes> gameplayEyeAtUp{};
        std::array<std::byte, kMatrixBytes> renderedViewMatrix{};
        std::array<float, 3> headForward{};
        bool hasRenderedViewMatrix{};
        bool valid{};
    };

    struct LightEntry {
        std::uintptr_t package{};
        std::uint64_t generation{};
        std::uintptr_t lightPayload{};
    };

    std::array<ViewEntry, kViewCapacity> views_{};
    std::array<LightEntry, kLightCapacity> lights_{};
    std::size_t nextView_{};
    std::size_t nextLight_{};
    std::uint64_t nextGeneration_{};
};

}  // namespace dwvr
