#include "katana_render_trace.hpp"

#include "log.hpp"

#include <safetyhook.hpp>

#include <array>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <span>

namespace dwvr {
namespace {

constexpr std::size_t kPublishRva = 0x1ad8535;
constexpr std::size_t kNatureMaskRva = 0x1d0148a;
constexpr std::size_t kAttachNatureRva = 0x1d02fbb;
constexpr std::size_t kInputReferencesRva = 0x1fcf736;
constexpr std::size_t kResolveInputsRva = 0x1fd05b2;
constexpr std::uint8_t kPublishBytes[]{
    0x4c, 0x8b, 0xb6, 0x10, 0x86, 0x01, 0x00, 0x4d, 0x8d, 0xae, 0x58, 0x01, 0x00, 0x00,
};
constexpr std::uint8_t kNatureMaskBytes[]{
    0x89, 0x5c, 0x24, 0x50, 0x8b, 0xc3, 0x89, 0x5c, 0x24, 0x60,
};
constexpr std::uint8_t kAttachNatureBytes[]{
    0x48, 0x89, 0x9e, 0xf0, 0x3c, 0x00, 0x00, 0x48, 0x8d, 0x8d, 0x10, 0x01, 0x00, 0x00,
};
constexpr std::uint8_t kInputReferencesBytes[]{
    0x48, 0x89, 0x5d, 0xa8, 0x48, 0x89, 0x85, 0xa8, 0x00, 0x00, 0x00,
};
constexpr std::uint8_t kResolveInputsBytes[]{
    0x49, 0x8d, 0x86, 0xc8, 0x02, 0x00, 0x00, 0x33, 0xdb, 0x48, 0x8b, 0xc8,
};

constexpr std::size_t kViewArray = 0x158;
constexpr std::size_t kSceneViewPackage = 0x18610;
constexpr std::size_t kSceneCullMask = 0x19870;
constexpr std::size_t kJobCullMask = 0xa0;
constexpr std::size_t kViewMatrix = 0x80;
constexpr std::size_t kFarPlane = 0x144;
constexpr std::size_t kPostprocessViewCopy = 0x280;
constexpr std::array<std::uint32_t, 2> kSlots{0, 6};
constexpr ULONGLONG kReportIntervalMs = 4000;
constexpr ULONGLONG kMaxSnapshotAgeMs = 250;

using Address = std::uintptr_t;
using MatrixBits = std::array<std::uint32_t, 16>;

struct ViewTrace {
    Address view = 0;
    Address nature = 0;
    MatrixBits viewMatrix{};
};

struct RenderSnapshot {
    Address package = 0;
    std::uint64_t generation = 0;
    ULONGLONG publishedAt = 0;
    std::uint32_t cullMask = 0;
    std::uint32_t natureUpdateMask = 0;
    std::uint32_t natureMask = 0;
    std::array<ViewTrace, kSlots.size()> views{};
};

SRWLOCK traceLock = SRWLOCK_INIT;
std::atomic<bool> active{false};
std::array<RenderSnapshot, 8> snapshots{};
std::size_t nextSnapshot = 0;
std::uint64_t generation = 0;
std::array<ULONGLONG, kSlots.size()> lastNatureReport{};
std::array<ULONGLONG, kSlots.size()> lastReferenceReport{};
std::array<ULONGLONG, kSlots.size()> lastResolvedReport{};

template <typename T>
T Read(Address address) noexcept {
    T value{};
    std::memcpy(&value, reinterpret_cast<const void*>(address), sizeof(value));
    return value;
}

Address ViewAt(Address package, std::uint32_t slot) noexcept {
    return Read<Address>(package + kViewArray + slot * sizeof(Address));
}

RenderSnapshot* FindSnapshot(Address package) noexcept {
    for (auto& snapshot : snapshots) {
        if (snapshot.package == package) {
            return &snapshot;
        }
    }
    return nullptr;
}

bool ShouldReport(ULONGLONG now, ULONGLONG& last) noexcept {
    if (last != 0 && now - last < kReportIntervalMs) {
        return false;
    }
    last = now;
    return true;
}

void ObservePublish(SafetyHookContext& context) noexcept {
    if (!active.load(std::memory_order_acquire) || context.rsi == 0 || context.rbx == 0) {
        return;
    }
    const auto package = Read<Address>(context.rsi + kSceneViewPackage);
    if (package == 0 || !TryAcquireSRWLockExclusive(&traceLock)) {
        return;
    }
    auto* snapshot = FindSnapshot(package);
    if (!snapshot) {
        snapshot = &snapshots[nextSnapshot];
        nextSnapshot = (nextSnapshot + 1) % snapshots.size();
    }
    *snapshot = {};
    snapshot->package = package;
    snapshot->generation = ++generation;
    snapshot->publishedAt = GetTickCount64();
    snapshot->cullMask = Read<std::uint32_t>(context.rsi + kSceneCullMask) &
                         Read<std::uint32_t>(context.rbx + kJobCullMask);
    for (std::size_t i = 0; i < kSlots.size(); ++i) {
        snapshot->views[i].view = ViewAt(package, kSlots[i]);
    }
    ReleaseSRWLockExclusive(&traceLock);
}

void ObserveNatureMask(SafetyHookContext& context) noexcept {
    if (!active.load(std::memory_order_acquire) || context.rdi == 0 ||
        !TryAcquireSRWLockExclusive(&traceLock)) {
        return;
    }
    if (auto* snapshot = FindSnapshot(context.rdi)) {
        snapshot->natureUpdateMask = static_cast<std::uint32_t>(context.rbx);
    }
    ReleaseSRWLockExclusive(&traceLock);
}

// The attached object is StaticNature (sky/cloud/ocean/fog), not the root
// render graph. Neither this mask nor this association proves a scene draw.
void ObserveNature(SafetyHookContext& context) noexcept {
    if (!active.load(std::memory_order_acquire) || context.rsi == 0 ||
        context.rsp == 0 || context.rbx == 0) {
        return;
    }
    const auto package = Read<Address>(context.rsp + 0x70);
    if (package == 0 || !TryAcquireSRWLockExclusive(&traceLock)) {
        return;
    }
    const auto now = GetTickCount64();
    auto* snapshot = FindSnapshot(package);
    if (snapshot && now - snapshot->publishedAt <= kMaxSnapshotAgeMs) {
        for (std::size_t i = 0; i < kSlots.size(); ++i) {
            auto& view = snapshot->views[i];
            if (view.view != context.rsi || ViewAt(package, kSlots[i]) != context.rsi) {
                continue;
            }
            view.nature = context.rbx;
            view.viewMatrix = Read<MatrixBits>(context.rsi + kViewMatrix);
            snapshot->natureMask |= 1u << kSlots[i];
            if (ShouldReport(now, lastNatureReport[i])) {
                char message[240]{};
                std::snprintf(message, sizeof(message),
                              "Katana view nature slot=%u generation=%llu package=%p view=%p nature=%p "
                              "cull_mask=%08X nature_update_mask=%08X.",
                              kSlots[i], static_cast<unsigned long long>(snapshot->generation),
                              reinterpret_cast<void*>(package), reinterpret_cast<void*>(view.view),
                              reinterpret_cast<void*>(view.nature), snapshot->cullMask, snapshot->natureUpdateMask);
                Log(message);
            }
        }
    }
    ReleaseSRWLockExclusive(&traceLock);
}

void ReportInputs(Address frameBase, const char* path, Address color, Address depth, Address previousDepthRef,
                  std::array<ULONGLONG, kSlots.size()>& lastReport) noexcept {
    const auto slot = Read<std::uint32_t>(frameBase - 0x78);
    const auto package = Read<Address>(frameBase - 0x30);
    if ((slot != kSlots[0] && slot != kSlots[1]) || package == 0 ||
        !TryAcquireSRWLockExclusive(&traceLock)) {
        return;
    }
    const std::size_t i = slot == kSlots[0] ? 0 : 1;
    const auto now = GetTickCount64();
    if (ShouldReport(now, lastReport[i])) {
        const auto copy = frameBase + kPostprocessViewCopy;
        const auto* snapshot = FindSnapshot(package);
        const bool current = snapshot && now - snapshot->publishedAt <= kMaxSnapshotAgeMs;
        const auto source = ViewAt(package, slot);
        const bool matches = current && snapshot->views[i].nature != 0 &&
                             snapshot->views[i].view == source &&
                             snapshot->views[i].viewMatrix == Read<MatrixBits>(copy + kViewMatrix);
        char message[320]{};
        std::snprintf(message, sizeof(message),
                      "Katana %s slot=%u generation=%llu nature_match=%u nature_mask=%08X "
                      "package=%p view=%p color=%p depth=%p previous_depth_ref=%p far=%.0f.",
                      path, slot, static_cast<unsigned long long>(current ? snapshot->generation : 0),
                      static_cast<unsigned>(matches), current ? snapshot->natureMask : 0,
                      reinterpret_cast<void*>(package), reinterpret_cast<void*>(source),
                      reinterpret_cast<void*>(color), reinterpret_cast<void*>(depth),
                      reinterpret_cast<void*>(previousDepthRef),
                      Read<float>(copy + kFarPlane));
        Log(message);
    }
    ReleaseSRWLockExclusive(&traceLock);
}

void ObserveInputReferences(SafetyHookContext& context) noexcept {
    if (active.load(std::memory_order_acquire) && context.rbp != 0 && context.r14 != 0 &&
        Read<std::uint8_t>(context.rbp - 0x7a) != 0) {
        ReportInputs(context.rbp, "input references", Read<Address>(context.r14 + 0x48),
                     Read<Address>(context.r14 + 0x50), Read<Address>(context.r14 + 0x78),
                     lastReferenceReport);
    }
}

void ObserveResolvedInputs(SafetyHookContext& context) noexcept {
    if (active.load(std::memory_order_acquire) && context.rbp != 0 && context.r14 != 0 &&
        Read<std::uint8_t>(context.rbp - 0x7a) != 0) {
        ReportInputs(context.rbp, "resolved inputs", Read<Address>(context.rbp - 0x70),
                     Read<Address>(context.rbp - 0x50), Read<Address>(context.r14 + 0x78),
                     lastResolvedReport);
    }
}

struct ProbeSite {
    std::size_t rva;
    std::span<const std::uint8_t> bytes;
    void (*observe)(SafetyHookContext&) noexcept;
};

constexpr std::array kSites{
    ProbeSite{kPublishRva, kPublishBytes, &ObservePublish},
    ProbeSite{kNatureMaskRva, kNatureMaskBytes, &ObserveNatureMask},
    ProbeSite{kAttachNatureRva, kAttachNatureBytes, &ObserveNature},
    ProbeSite{kInputReferencesRva, kInputReferencesBytes, &ObserveInputReferences},
    ProbeSite{kResolveInputsRva, kResolveInputsBytes, &ObserveResolvedInputs},
};

}

bool InstallKatanaRenderTrace(HMODULE game) noexcept {
    if (!game) {
        return false;
    }
    auto* image = reinterpret_cast<std::byte*>(game);
    for (const auto& site : kSites) {
        if (std::memcmp(image + site.rva, site.bytes.data(), site.bytes.size()) != 0) {
            Log("Katana render trace skipped because a verified instruction sequence differs.");
            return false;
        }
    }
    try {
        auto hooks = std::make_unique<std::array<SafetyHookMid, kSites.size()>>();
        for (std::size_t i = 0; i < kSites.size(); ++i) {
            (*hooks)[i] = safetyhook::create_mid(image + kSites[i].rva, kSites[i].observe);
            if (!(*hooks)[i]) {
                Log("Could not install Katana's view graph trace.");
                return false;
            }
        }
        hooks.release();
        active.store(true, std::memory_order_release);
        Log("Installed read-only Katana nature binding and render input trace.");
        return true;
    } catch (...) {
        Log("Could not allocate Katana's view graph trace.");
        return false;
    }
}

}
