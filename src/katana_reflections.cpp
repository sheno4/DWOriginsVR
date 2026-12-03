#include "katana_reflections.hpp"

#include "log.hpp"

#include <bcrypt.h>
#include <safetyhook.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <span>
#include <unordered_map>

namespace dwvr {
namespace {

constexpr std::uint32_t kPlane = 0x72233e17;
constexpr std::size_t kPlaneProvider = 0x334b540;
constexpr std::size_t kRecordSize = 284;
constexpr std::size_t kArchiveSize = 210328;
constexpr std::uint32_t kStockCount = 747;
constexpr std::size_t kIndexBytes = 9984;
constexpr std::array<std::uint32_t, 7> kArchiveHeader{
    0x4b4f445f, 0x30303030, 28, 14, kStockCount, 0xd9643ef9, kArchiveSize,
};
constexpr auto kBodyBytes = kArchiveSize - sizeof(kArchiveHeader);
constexpr std::array<UCHAR, 32> kBodyHash{
    0x3f, 0xa0, 0x73, 0x51, 0xba, 0x48, 0xdb, 0x30, 0xe1, 0xe2, 0x4c, 0x9f, 0xa0, 0x99, 0x30, 0xfa,
    0xfe, 0xc3, 0xd2, 0xd4, 0xfa, 0x87, 0x1d, 0x90, 0x4c, 0x0f, 0xf1, 0x26, 0xc4, 0x1d, 0x7a, 0x49,
};

struct Plane {
    std::size_t offset;
    std::uint32_t stock;
    std::uint32_t right;
};

constexpr std::array kPlanes{
    Plane{204320, 0xf7edb0a1, 0xaa8b961c},
    Plane{205436, 0xf8813ee7, 0x88e959ca},
    Plane{102720, 0x80400bcf, 0xecc4601d},
    Plane{139888, 0xab287949, 0x07dea6ac},
};
constexpr auto kAnnexBytes = kPlanes.size() * kRecordSize;

struct Binding {
    std::uint32_t property;
    std::size_t offset;
    std::size_t plane;
};
constexpr std::array kProducer{
    Binding{0x9ea946a9, 405, 0}, Binding{0xc508e299, 417, 1},
    Binding{0xf571106e, 485, 2}, Binding{0x374d3b7e, 489, 3},
};
constexpr std::array kMerge{
    Binding{0x8e08c15b, 313, 0}, Binding{0x99e38b4b, 337, 1},
};

struct GraphBinding {
    const void* graph{};
    void* manager{};
    std::array<const void*, 2> history{};
    unsigned nodes{};
};

std::atomic<bool> active{};
const std::byte* image{};
thread_local std::uintptr_t archiveFrame{};
SRWLOCK graphsLock = SRWLOCK_INIT;
std::unordered_map<const void*, GraphBinding> rightGraphs;
std::atomic<bool> reportedArchive{};
std::atomic<bool> reportedGraph{};
std::atomic<bool> reportedNodes{};
std::atomic<bool> reportedReflection{};
std::atomic<bool> reportedHistoryMissing{};
std::atomic<bool> reportedTargetsMissing{};
std::atomic<bool> reportedIncompleteGraph{};

template <typename T>
T Read(const void* base, std::size_t offset = 0) noexcept {
    T value{};
    std::memcpy(&value, static_cast<const std::byte*>(base) + offset, sizeof(value));
    return value;
}

template <typename T>
T Stack(const SafetyHookContext& ctx, std::ptrdiff_t offset) noexcept {
    return Read<T>(reinterpret_cast<const void*>(ctx.rbp + offset));
}

std::byte* ArchiveHeader(const SafetyHookContext& ctx) noexcept {
    return reinterpret_cast<std::byte*>(ctx.rbp - 0x59);
}

void ReserveArchive(SafetyHookContext& ctx) noexcept {
    if (active.load(std::memory_order_acquire) && ctx.r11 == kBodyBytes && ctx.rsi == kIndexBytes &&
        ctx.rdx == kIndexBytes + 0x80 &&
        std::memcmp(ArchiveHeader(ctx), kArchiveHeader.data(), sizeof(kArchiveHeader)) == 0) {
        // Both record counts use the same 9,984-byte native index capacity.
        // Expand the allocation while leaving the stream's read count intact.
        ctx.rdx += kAnnexBytes;
        archiveFrame = ctx.rbp;
    }
}

void AppendReflectionPlanes(SafetyHookContext& ctx) noexcept {
    if (archiveFrame != ctx.rbp) {
        return;
    }
    archiveFrame = 0;
    auto* body = reinterpret_cast<std::byte*>(ctx.r12);
    auto* header = ArchiveHeader(ctx);
    if (!ctx.rbx || ctx.rax != kBodyBytes || ctx.r15 != ctx.rbx + 0x80 || ctx.rsi != kIndexBytes ||
        ctx.r12 != ctx.r15 + ctx.rsi ||
        std::memcmp(header, kArchiveHeader.data(), sizeof(kArchiveHeader)) != 0) {
        return;
    }
    BCRYPT_ALG_HANDLE algorithm{};
    if (BCryptOpenAlgorithmProvider(&algorithm, BCRYPT_SHA256_ALGORITHM, nullptr, 0) < 0) {
        return;
    }
    std::array<UCHAR, kBodyHash.size()> hash{};
    const auto status = BCryptHash(algorithm, nullptr, 0, reinterpret_cast<PUCHAR>(body), static_cast<ULONG>(kBodyBytes),
                                   hash.data(), static_cast<ULONG>(hash.size()));
    BCryptCloseAlgorithmProvider(algorithm, 0);
    if (status < 0 || hash != kBodyHash) {
        return;
    }
    for (const auto& plane : kPlanes) {
        const auto* record = body + plane.offset - sizeof(kArchiveHeader);
        if (Read<std::uint32_t>(record, 8) != kRecordSize - 1 ||
            Read<std::uint32_t>(record, 0xc) != plane.stock || Read<std::uint32_t>(record, 0x10) != kPlane) {
            return;
        }
    }
    auto* destination = body + kBodyBytes;
    for (const auto& plane : kPlanes) {
        std::memcpy(destination, body + plane.offset - sizeof(kArchiveHeader), kRecordSize);
        std::memcpy(destination + 0xc, &plane.right, sizeof(plane.right));
        destination += kRecordSize;
    }
    constexpr auto count = kStockCount + static_cast<std::uint32_t>(kPlanes.size());
    constexpr auto total = static_cast<std::uint32_t>(kArchiveSize + kAnnexBytes);
    std::memcpy(header + 0x10, &count, sizeof(count));
    std::memcpy(header + 0x18, &total, sizeof(total));
    if (!reportedArchive.exchange(true)) {
        Log("Katana's native object database received four private right-eye reflection entries.");
    }
}

const void* LookupPlane(void* manager, void* thread, const void* parameters, std::uint32_t key) noexcept {
    using Lookup = void* (*)(void*, void*, std::uint32_t, const void*);
    using Release = void (*)(void*, void*, void*);
    auto* holder = reinterpret_cast<Lookup>(image + 0x190a140)(manager, thread, key, parameters);
    if (!holder) {
        return nullptr;
    }
    const auto* wrapper = Read<const void*>(holder, 8);
    const auto* provider = wrapper ? Read<const void*>(wrapper, 0x18) : nullptr;
    const bool plane = provider && Read<const void*>(provider) == image + kPlaneProvider;
    reinterpret_cast<Release>(image + 0x18fff80)(holder, thread, manager);
    return plane ? wrapper : nullptr;
}

GraphBinding FindBinding(const void* owner) noexcept {
    AcquireSRWLockShared(&graphsLock);
    const auto entry = rightGraphs.find(owner);
    const auto result = entry == rightGraphs.end() ? GraphBinding{} : entry->second;
    ReleaseSRWLockShared(&graphsLock);
    return result;
}

void ForgetGraph(SafetyHookContext& ctx) noexcept {
    AcquireSRWLockExclusive(&graphsLock);
    rightGraphs.erase(reinterpret_cast<const void*>(ctx.r9));
    ReleaseSRWLockExclusive(&graphsLock);
}

void BindReflectionNode(SafetyHookContext& ctx) noexcept {
    if (!active.load(std::memory_order_acquire) || !ctx.rax ||
        Stack<const void*>(ctx, 0x68) != image + 0x918a90) {
        return;
    }
    const auto* fileRecord = Stack<const void*>(ctx, 0x90);
    const auto* record = fileRecord ? Read<const std::byte*>(fileRecord) : nullptr;
    if (!record || Read<std::uint64_t>(record) != 0x303030304b474e49) {
        return;
    }
    const auto node = Read<std::uint32_t>(record, 0xc);
    if (node != 0x00266da8 && node != 0x04a750ab) {
        return;
    }
    const auto* owner = Stack<const std::byte*>(ctx, 0xa0);
    const auto state = FindBinding(owner);
    if (!state.graph || Read<const void*>(owner, 0x20) != state.graph ||
        Stack<const void*>(ctx, 8) != owner + 0x48) {
        return;
    }
    const bool producer = node == 0x00266da8;
    if (Read<std::uint32_t>(record, 8) != (producer ? 497u : 366u) ||
        Read<std::uint32_t>(record, 0x10) != (producer ? 0xac078655u : 0xe1fe052eu)) {
        return;
    }
    const auto bindings = producer ? std::span<const Binding>{kProducer} : std::span<const Binding>{kMerge};
    std::array<std::byte*, kProducer.size()> descriptors{};
    auto* first = Read<std::byte*>(reinterpret_cast<const void*>(ctx.rax), 8);
    const auto count = Read<std::uint32_t>(reinterpret_cast<const void*>(ctx.rax));
    if (!first || count > Read<std::uint32_t>(record, 0x18)) {
        return;
    }
    for (std::size_t i = 0; i < bindings.size(); ++i) {
        const auto& binding = bindings[i];
        for (std::uint32_t field = 0; field < count; ++field) {
            auto* descriptor = first + field * 0x20;
            if (Read<std::uint32_t>(descriptor, 4) == binding.property) {
                if (descriptors[i] || Read<std::uint32_t>(descriptor) != 0x05000001 ||
                    Read<const void*>(descriptor, 0x18) != record + binding.offset ||
                    Read<std::uint32_t>(record, binding.offset) != kPlanes[binding.plane].stock) {
                    return;
                }
                descriptors[i] = descriptor;
            }
        }
        if (!descriptors[i]) {
            return;
        }
    }
    auto* manager = reinterpret_cast<void*>(ctx.rdi);
    auto* thread = Stack<void*>(ctx, 0);
    if (!manager) {
        return;
    }
    std::array<const void*, 2> history{};
    if (producer) {
        // The producer immediately resolves these histories. The output keys
        // are resolved later by the native passes in the frame package scope.
        for (std::size_t i = 0; i < history.size(); ++i) {
            const auto& plane = kPlanes[i + 2];
            history[i] = LookupPlane(manager, thread, owner + 0x48, plane.right);
            const auto* stock = LookupPlane(manager, thread, owner + 0x48, plane.stock);
            if (!history[i] || history[i] == stock || (i && history[0] == history[i])) {
                if (!reportedHistoryMissing.exchange(true)) {
                    char message[130]{};
                    std::snprintf(message, sizeof(message),
                                  "Katana right reflection history %#x unavailable in native graph domain %#x.",
                                  plane.right, Read<std::uint32_t>(owner, 0x4c) & 0xf);
                    Log(message);
                }
                return;
            }
        }
    }
    bool ready = false;
    AcquireSRWLockExclusive(&graphsLock);
    const auto entry = rightGraphs.find(owner);
    if (entry != rightGraphs.end() && entry->second.graph == state.graph &&
        (!entry->second.nodes || entry->second.manager == manager)) {
        for (std::size_t i = 0; i < bindings.size(); ++i) {
            const auto* key = &kPlanes[bindings[i].plane].right;
            std::memcpy(descriptors[i] + 0x18, &key, sizeof(key));
        }
        entry->second.manager = manager;
        if (producer) {
            entry->second.history = history;
        }
        entry->second.nodes |= producer ? 1u : 2u;
        ready = entry->second.nodes == 3;
    }
    ReleaseSRWLockExclusive(&graphsLock);
    if (ready && !reportedNodes.exchange(true)) {
        Log("Katana bound the right child's native reflection producer and merge to private targets.");
    }
}

struct Site {
    std::size_t rva;
    std::span<const std::uint8_t> bytes;
    safetyhook::MidHookFn callback;
};
constexpr std::uint8_t kReserve[]{0x49, 0x03, 0xd3, 0x49, 0x8b, 0x06, 0x41, 0xb8, 0x40, 0, 0, 0};
constexpr std::uint8_t kAppend[]{0x48, 0x89, 0x5d, 0x9f, 0x48, 0x8b, 0x45, 0xc7, 0x48, 0x8b, 0x50, 8};
constexpr std::uint8_t kBind[]{0x48, 0x8b, 0x4d, 8, 0x4c, 0x8b, 0xc8, 0x4d, 0x8b, 0x14, 0x24};
constexpr std::uint8_t kForget[]{0x40, 0x57, 0x48, 0x83, 0xec, 0x30, 0x48, 0xc7, 0x44, 0x24, 0x20, 0xfe, 0xff, 0xff, 0xff};
constexpr std::array kSites{
    Site{0x4dab0f, kReserve, &ReserveArchive}, Site{0x4dab99, kAppend, &AppendReflectionPlanes},
    Site{0x1922f9f, kBind, &BindReflectionNode}, Site{0x9185f0, kForget, &ForgetGraph},
};

}  // namespace

bool InstallKatanaReflectionBindings(HMODULE game) noexcept {
    if (!game || active.load(std::memory_order_acquire)) {
        return false;
    }
    auto* base = reinterpret_cast<std::byte*>(game);
    for (const auto& site : kSites) {
        if (std::memcmp(base + site.rva, site.bytes.data(), site.bytes.size()) != 0) {
            return false;
        }
    }
    try {
        auto hooks = std::make_unique<std::array<SafetyHookMid, kSites.size()>>();
        for (std::size_t i = 0; i < kSites.size(); ++i) {
            const auto& site = kSites[i];
            (*hooks)[i] = safetyhook::create_mid(base + site.rva, site.callback);
            if (!(*hooks)[i]) {
                return false;
            }
        }
        image = base;
        hooks.release();
        active.store(true, std::memory_order_release);
        return true;
    } catch (...) {
        return false;
    }
}

void TrackKatanaReflectionGraph(const void* owner) noexcept {
    if (!active.load(std::memory_order_acquire) || !owner ||
        Read<const void*>(owner, 0x18) == nullptr) {
        return;
    }
    const auto* graph = Read<const void*>(owner, 0x20);
    if (!graph) {
        return;
    }
    AcquireSRWLockExclusive(&graphsLock);
    bool tracked = false;
    try {
        rightGraphs.insert_or_assign(owner, GraphBinding{graph});
        tracked = true;
    } catch (...) {
    }
    ReleaseSRWLockExclusive(&graphsLock);
    if (tracked && !reportedGraph.exchange(true)) {
        Log("Katana tracked the right battle graph for separate reflection bindings.");
    }
}

bool CanRenderKatanaRightReflections(const void* owner, void* manager, const void* package) noexcept {
    const auto state = FindBinding(owner);
    if (state.nodes != 3 || state.manager != manager || !package) {
        if (!reportedIncompleteGraph.exchange(true)) {
            char message[120]{};
            std::snprintf(message, sizeof(message),
                          "Katana right reflection construction: graph=%u nodeMask=%#x manager=%u.",
                          static_cast<unsigned>(state.graph != nullptr), state.nodes,
                          static_cast<unsigned>(state.manager == manager));
            Log(message);
        }
        return false;
    }
    alignas(void*) std::array<std::byte, 16> parameters{};
    std::memcpy(parameters.data(), static_cast<const std::byte*>(package) + 0x2c0, parameters.size());
    std::array<const void*, kPlanes.size()> rightPlanes{};
    std::array<const void*, kPlanes.size()> stockPlanes{};
    for (std::size_t i = 0; i < kPlanes.size(); ++i) {
        rightPlanes[i] = LookupPlane(manager, nullptr, parameters.data(), kPlanes[i].right);
        stockPlanes[i] = LookupPlane(manager, nullptr, parameters.data(), kPlanes[i].stock);
    }
    const bool usesPrivatePlanes = std::ranges::all_of(rightPlanes, [&](const auto* plane) {
        return plane && std::ranges::find(stockPlanes, plane) == stockPlanes.end() &&
               std::ranges::count(rightPlanes, plane) == 1;
    }) && rightPlanes[2] == state.history[0] && rightPlanes[3] == state.history[1];
    if (!usesPrivatePlanes) {
        if (!reportedTargetsMissing.exchange(true)) {
            Log("Katana could not resolve all four private reflection planes in the native render package.");
        }
        return false;
    }
    if (!reportedReflection.exchange(true)) {
        Log("Katana validated independent right-eye reflection bindings in the render package.");
    }
    return true;
}

}  // namespace dwvr
