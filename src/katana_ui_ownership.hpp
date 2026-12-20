#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>

namespace dwvr::stock_stereo_detail::ui_detail {

struct UnitLayouts {
    static constexpr std::size_t kMaxPerOwner = 24;
    std::array<std::uintptr_t, kMaxPerOwner> layouts{};
};

// Intrusive bucket chains indexed by the existing fixed marker/layout slots.
// No heap allocation, tombstones, or eviction on hash collisions. Zero is
// the empty link; stored node indices are one-based.
template<std::size_t Slots, std::size_t Buckets>
class SlotIndex {
    static_assert(Slots <= UINT16_MAX && (Buckets & (Buckets - 1)) == 0);
    std::array<std::uint16_t, Buckets> heads_{};
    std::array<std::uint16_t, Slots> next_{};

    static std::size_t Bucket(std::uintptr_t key) noexcept {
        auto h = static_cast<std::uint64_t>(key) >> 3;
        h ^= h >> 30;
        h *= 0xbf58476d1ce4e5b9ull;
        return (h ^ (h >> 27)) & (Buckets - 1);
    }

public:
    void Insert(std::uintptr_t key, std::size_t slot) noexcept {
        if (!key) return;
        auto& head = heads_[Bucket(key)];
        next_[slot] = head;
        head = static_cast<std::uint16_t>(slot + 1);
    }
    void Erase(std::uintptr_t key, std::size_t slot) noexcept {
        if (!key) return;
        auto* link = &heads_[Bucket(key)];
        while (*link && *link != slot + 1) link = &next_[*link - 1];
        if (*link) *link = next_[slot];
    }
    template<class Visit>
    void VisitBucket(std::uintptr_t key, Visit visit) const noexcept {
        if (!key) return;
        for (auto link = heads_[Bucket(key)]; link; link = next_[link - 1]) visit(link - 1);
    }
};

// Mutations are serialized with the marker table under markerLock. Each
// layout has one owner; one owner pointer may occur in multiple markers.
template<std::size_t Owners>
class UiOwnership {
    static constexpr auto Width = UnitLayouts::kMaxPerOwner;
    static constexpr auto Missing = Owners * Width;
    std::array<UnitLayouts, Owners> rows_{};
    SlotIndex<Owners, 1024> owners_;
    SlotIndex<Missing, 16384> layouts_;

    std::size_t Find(std::uintptr_t layout) const noexcept {
        std::size_t found = Missing;
        layouts_.VisitBucket(layout, [&](std::size_t idx) {
            if (rows_[idx / Width].layouts[idx % Width] == layout) found = idx;
        });
        return found;
    }
    void Remove(std::size_t idx) noexcept {
        auto& key = rows_[idx / Width].layouts[idx % Width];
        layouts_.Erase(key, idx);
        key = 0;
    }

public:
    const UnitLayouts& Row(std::size_t slot) const noexcept { return rows_[slot]; }
    std::size_t OwnerOf(std::uintptr_t layout) const noexcept { return Find(layout) / Width; }

    void ReplaceMarker(std::size_t slot, std::uintptr_t oldOwner, std::uintptr_t newOwner) noexcept {
        owners_.Erase(oldOwner, slot);
        owners_.Insert(newOwner, slot);
        for (std::size_t i = 0; i < Width; ++i) {
            if (rows_[slot].layouts[i]) Remove(slot * Width + i);
        }
    }

    // Owners is the detach sentinel. Preserve original first-free ordering
    // and replacement of entry zero when a unit uses all 24 layout slots.
    void Bind(std::size_t slot, std::uintptr_t layout) noexcept {
        if (!layout) return;
        const auto old = Find(layout);
        if (old / Width == slot) return;
        if (old != Missing) Remove(old);
        if (slot == Owners) return;
        auto& row = rows_[slot].layouts;
        std::size_t pos = 0;
        while (pos < Width && row[pos]) ++pos;
        if (pos == Width) {
            pos = 0;
            Remove(slot * Width);
        }
        row[pos] = layout;
        layouts_.Insert(layout, slot * Width + pos);
    }

    template<class Markers, class Predicate>
    std::size_t FirstMarker(const Markers& markers, std::uintptr_t owner, Predicate matches) const noexcept {
        std::size_t first = Owners;
        owners_.VisitBucket(owner, [&](std::size_t i) {
            if (i < first && markers[i].owner == owner && matches(markers[i])) first = i;
        });
        return first;
    }

    template<class Markers>
    std::size_t Newest(const Markers& markers, std::span<const std::uintptr_t> ancestors,
                       std::span<const std::uintptr_t> layouts, std::uint64_t now,
                       std::uint64_t ttl) const noexcept {
        std::size_t best = Owners;
        std::uint64_t bestTick = 0;
        const auto consider = [&](std::size_t i) {
            if (i == Owners) return;
            const auto tick = markers[i].tickMs;
            // Match the ascending linear scan's last-wins rule on ties.
            if (tick && now - tick <= ttl && (tick > bestTick || (tick == bestTick && i > best))) {
                best = i;
                bestTick = tick;
            }
        };
        for (const auto owner : ancestors) {
            owners_.VisitBucket(owner, [&](std::size_t i) {
                if (markers[i].owner == owner) consider(i);
            });
        }
        for (const auto layout : layouts) consider(OwnerOf(layout));
        return best;
    }
};

}  // namespace dwvr::stock_stereo_detail::ui_detail
