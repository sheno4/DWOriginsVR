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

// These sites publish a view package, attach a graph to an individual view,
// and bind the named postprocess inputs, respectively.
constexpr std::size_t kPublishRva = 0x1ad8535;
constexpr std::size_t kAttachGraphRva = 0x1d02fbb;
constexpr std::size_t kBindInputsRva = 0x1fd36fa;
constexpr std::size_t kNameInputsRva = 0x1fd3dae;
constexpr std::uint8_t kPublishBytes[]{
    0x4c, 0x8b, 0xb6, 0x10, 0x86, 0x01, 0x00, 0x4d, 0x8d, 0xae, 0x58, 0x01, 0x00, 0x00,
};
constexpr std::uint8_t kAttachGraphBytes[]{
    0x48, 0x89, 0x9e, 0xf0, 0x3c, 0x00, 0x00, 0x48, 0x8d, 0x8d, 0x10, 0x01, 0x00, 0x00,
};
constexpr std::uint8_t kBindInputsBytes[]{
    0x80, 0x7d, 0x86, 0x00, 0x4c, 0x8d, 0x8d, 0x80, 0x02, 0x00, 0x00,
};
constexpr std::uint8_t kNameInputsBytes[]{
    0x48, 0x89, 0x85, 0xc8, 0x3c, 0x00, 0x00, 0x48, 0x8d, 0x05, 0xe4, 0x9d, 0x56, 0x01,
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
    Address graph = 0;
    MatrixBits viewMatrix{};
};

struct RenderSnapshot {
    Address package = 0;
    std::uint64_t generation = 0;
    ULONGLONG publishedAt = 0;
    std::uint32_t cullMask = 0;
    std::uint32_t graphMask = 0;
    std::array<ViewTrace, kSlots.size()> views{};
};

SRWLOCK traceLock = SRWLOCK_INIT;
std::atomic<bool> active{false};
std::array<RenderSnapshot, 8> snapshots{};
std::size_t nextSnapshot = 0;
std::uint64_t generation = 0;
std::array<ULONGLONG, kSlots.size()> lastGraphReport{};
std::array<ULONGLONG, kSlots.size()> lastBindReport{};
std::array<ULONGLONG, kSlots.size()> lastInputReport{};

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

void ObserveGraph(SafetyHookContext& context) noexcept {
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
            view.graph = context.rbx;
            view.viewMatrix = Read<MatrixBits>(context.rsi + kViewMatrix);
            snapshot->graphMask |= 1u << kSlots[i];
            if (ShouldReport(now, lastGraphReport[i])) {
                char message[220]{};
                std::snprintf(message, sizeof(message),
                              "Katana view graph slot=%u generation=%llu package=%p view=%p graph=%p cull_mask=%08X.",
                              kSlots[i], static_cast<unsigned long long>(snapshot->generation),
                              reinterpret_cast<void*>(package), reinterpret_cast<void*>(view.view),
                              reinterpret_cast<void*>(view.graph), snapshot->cullMask);
                Log(message);
            }
        }
    }
    ReleaseSRWLockExclusive(&traceLock);
}

void ReportInputs(Address frameBase, const char* path, Address color, Address depth, Address auxiliary,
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
        const bool matches = current && snapshot->views[i].graph != 0 &&
                             snapshot->views[i].view == source &&
                             snapshot->views[i].viewMatrix == Read<MatrixBits>(copy + kViewMatrix);
        char message[320]{};
        std::snprintf(message, sizeof(message),
                      "Katana %s slot=%u generation=%llu graph_match=%u graph_mask=%08X "
                      "package=%p view=%p color=%p depth=%p auxiliary=%p far=%.0f.",
                      path, slot, static_cast<unsigned long long>(current ? snapshot->generation : 0),
                      static_cast<unsigned>(matches), current ? snapshot->graphMask : 0,
                      reinterpret_cast<void*>(package), reinterpret_cast<void*>(source),
                      reinterpret_cast<void*>(color), reinterpret_cast<void*>(depth),
                      reinterpret_cast<void*>(auxiliary),
                      Read<float>(copy + kFarPlane));
        Log(message);
    }
    ReleaseSRWLockExclusive(&traceLock);
}

void ObserveBoundInputs(SafetyHookContext& context) noexcept {
    if (active.load(std::memory_order_acquire) && context.rbp != 0 &&
        Read<std::uint8_t>(context.rbp - 0x7a) != 0) {
        ReportInputs(context.rbp, "inputs (previous depth)", Read<Address>(context.rbp - 0x70),
                     Read<Address>(context.rbp - 0x50), context.rbx, lastBindReport);
    }
}

void ObserveNamedInputs(SafetyHookContext& context) noexcept {
    if (active.load(std::memory_order_acquire) && context.rbp != 0) {
        ReportInputs(context.rbp, "inputs (normal)", Read<Address>(context.rbp + 0x3c60),
                     Read<Address>(context.rbp + 0x3c98), Read<Address>(context.rbp + 0x3cc0),
                     lastInputReport);
    }
}

struct ProbeSite {
    std::size_t rva;
    std::span<const std::uint8_t> bytes;
    void (*observe)(SafetyHookContext&) noexcept;
};

constexpr std::array kSites{
    ProbeSite{kPublishRva, kPublishBytes, &ObservePublish},
    ProbeSite{kAttachGraphRva, kAttachGraphBytes, &ObserveGraph},
    ProbeSite{kBindInputsRva, kBindInputsBytes, &ObserveBoundInputs},
    ProbeSite{kNameInputsRva, kNameInputsBytes, &ObserveNamedInputs},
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
        Log("Installed read-only Katana view graph and render input trace.");
        return true;
    } catch (...) {
        Log("Could not allocate Katana's view graph trace.");
        return false;
    }
}

}
