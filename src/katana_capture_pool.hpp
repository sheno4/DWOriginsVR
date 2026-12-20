#pragma once

#include <d3d12.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>

namespace dwvr::capture_detail {

// Each pool belongs to one DIRECT queue and one marker kind. The caller
// validates single-slice, single-mip, non-MSAA textures before looking up.
struct TextureKey {
    UINT64 width{};
    UINT height{};
    DXGI_FORMAT format{};
    UINT quality{};
    D3D12_RESOURCE_FLAGS flags{};

    bool operator==(const TextureKey&) const noexcept = default;
};

// Only the decoder, under the capture lock, can acquire from the pool.
// All other owners copy an existing strong lease (never a weak/raw lookup).
// The producer holds it until its signal completes; the consumer holds it
// through XR's copy fence, including any extra frames using a held HUD.
template<class Resource, std::size_t Capacity>
class CapturePool {
public:
    template<class Create>
    std::shared_ptr<Resource> Acquire(const TextureKey& key, Create create) noexcept {
        if (key_ != key) {
            cached_ = {};
            key_ = key;
        }
        std::shared_ptr<Resource>* empty{};
        for (auto& item : cached_) {
            if (!item) {
                empty = &item;
                break;
            }
            if (item.use_count() == 1) return item;
        }
        // Unexpectedly deep pipelines can spill without blocking or stealing
        // a live slot. The excess allocation is released with its last user.
        auto resource = create();
        if (empty) *empty = resource;
        return resource;
    }

private:
    TextureKey key_{};
    std::array<std::shared_ptr<Resource>, Capacity> cached_{};
};

// Values on different queues are never comparable. Only advance a queue's
// timeline on success. Zero denotes a recorded but not yet fenced copy.
struct CaptureTimeline {
    std::uint64_t last{};

    template<class Signal>
    std::uint64_t Submit(Signal signal) noexcept {
        if (last >= UINT64_MAX - 1 || !signal(last + 1)) return 0;
        return ++last;
    }

    static bool Complete(std::uint64_t value, std::uint64_t completed) noexcept {
        return completed == UINT64_MAX || (value != 0 && completed >= value);
    }
};

}  // namespace dwvr::capture_detail
