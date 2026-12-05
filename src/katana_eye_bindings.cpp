#include "katana_eye_bindings.hpp"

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
constexpr std::size_t kStockIndexBytes = 9984;
constexpr std::size_t kExpandedIndexBytes = 10368;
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

constexpr std::array kReflectionPlanes{
    Plane{204320, 0xf7edb0a1, 0xaa8b961c},
    Plane{205436, 0xf8813ee7, 0x88e959ca},
    Plane{102720, 0x80400bcf, 0xecc4601d},
    Plane{139888, 0xab287949, 0x07dea6ac},
};
// The volumetric sky node ping-pongs and reprojects these targets. The
// stock graph names them once, so an entire second eye needs its own set.
constexpr std::array kCloudPlanes{
    Plane{156460, 0xbea80976, 0x716bd3fd},
    Plane{110016, 0x893a7143, 0xed3e753b},
    Plane{38296, 0x2ef87223, 0xa5d7c711},
    Plane{110896, 0x8b00bcf0, 0xcd643781},
    Plane{16404, 0x166aa90f, 0xcbeceef3},
    Plane{34564, 0x29b1431c, 0x8412a35b},
    Plane{190448, 0xe7fbd59d, 0xf6d1b96f},
    Plane{22492, 0x1e17f1ea, 0xb9eb42b9},
    Plane{136564, 0xa8ed3030, 0x4bffc8e5},
    Plane{42868, 0x3627e1b1, 0x59f8ac9d},
    Plane{41960, 0x353bb743, 0xc80afaeb},
    Plane{72872, 0x5acfc044, 0x036674bc},
    Plane{76916, 0x5e8b19e3, 0x37f10b4b},
    Plane{17256, 0x1900ba64, 0x4dabdcc4},
    Plane{174432, 0xd476ddf6, 0xd4ea24f1},
    Plane{26248, 0x223655f7, 0xd62ab54a},
    Plane{124648, 0x9b83e9b7, 0xacc90cda},
    Plane{141364, 0xac39b678, 0x6df2cc7b},
    Plane{112036, 0x8ba7968a, 0xf6b94583},
    Plane{101396, 0x7f371acb, 0xf6911f3f},
    Plane{180072, 0xdbfc07e5, 0x3b7f69f0},
    Plane{194260, 0xeb6ee7f2, 0x3d81adc9},
    Plane{58804, 0x4ad24b86, 0x6403ce74},
    Plane{34848, 0x29bb6d19, 0xb3e55e14},
};
constexpr std::array kTaaPlanes{
    Plane{208072, 0xfdb449d4, 0xb54ee614},
    Plane{86388, 0x6a5c6a52, 0xab8d6f42},
};
constexpr std::array kDepthHistoryPlanes{Plane{38892, 0x2fbbc100, 0xc3148c1f}};
constexpr std::array<std::span<const Plane>, 4> kPlaneGroups{
    kReflectionPlanes, kCloudPlanes, kTaaPlanes, kDepthHistoryPlanes,
};
constexpr auto kPlaneCount = kReflectionPlanes.size() + kCloudPlanes.size() +
                             kTaaPlanes.size() + kDepthHistoryPlanes.size();
constexpr auto kAnnexBytes = kPlaneCount * kRecordSize;
constexpr auto kCloudKeys = [] {
    std::array<std::uint32_t, kCloudPlanes.size()> keys{};
    std::ranges::transform(kCloudPlanes, keys.begin(), &Plane::right);
    return keys;
}();

struct Binding {
    std::uint32_t property;
    std::size_t offset;
    std::size_t plane;
    std::uint32_t count = 1;
};
constexpr std::array kProducer{
    Binding{0x9ea946a9, 405, 0}, Binding{0xc508e299, 417, 1},
    Binding{0xf571106e, 485, 2}, Binding{0x374d3b7e, 489, 3},
};
constexpr std::array kMerge{
    Binding{0x8e08c15b, 313, 0}, Binding{0x99e38b4b, 337, 1},
};
constexpr std::array kCloud{
    Binding{0x74881de7, 229, 0, 2}, Binding{0x4a1cf814, 237, 2, 2},
    Binding{0xa0d0d540, 245, 4, 2}, Binding{0xfe6d800e, 253, 6, 2},
    Binding{0xcc89c1ee, 261, 8, 4}, Binding{0x4b408b21, 277, 12, 4}, Binding{0xd39dc475, 293, 16, 4},
    Binding{0x919ca516, 330, 20, 2}, Binding{0x69ae9435, 338, 22, 2},
};
constexpr std::array kTaa{
    Binding{0xa7695089, 569, 0}, Binding{0x8e3c23fa, 573, 1},
};
// The NatureSky factory interleaves the single and split targets and leaves
// two empty entries. Its preload mask covers only the 24 cloud textures.
constexpr std::uint32_t kCloudPreload = 0x03fffdef;
constexpr std::uint32_t kProducerPreload = 0x21;
constexpr std::uint32_t kMergePreload = 0x5;

struct GraphBinding {
    const void* graph{};
    void* manager{};
    std::array<const void*, kReflectionPlanes.size()> reflection{};
    std::array<const void*, kReflectionPlanes.size()> stockReflection{};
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
std::atomic<bool> reportedCloudBound{};
std::atomic<bool> reportedCloudMissing{};
std::atomic<bool> reportedTaaBound{};
std::atomic<bool> reportedTaaMissing{};
std::atomic<bool> reportedApplyDepthHistory{};
std::atomic<bool> reportedSsaoDepthHistory{};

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
    if (active.load(std::memory_order_acquire) && ctx.r11 == kBodyBytes && ctx.rsi == kStockIndexBytes &&
        ctx.rdx == kStockIndexBytes + 0x80 &&
        std::memcmp(ArchiveHeader(ctx), kArchiveHeader.data(), sizeof(kArchiveHeader)) == 0) {
        // Reserve the native index capacity for 778 records and leave the
        // original stream's read count and local header intact until verified.
        ctx.rsi = kExpandedIndexBytes;
        ctx.rdx += kAnnexBytes + (kExpandedIndexBytes - kStockIndexBytes);
        archiveFrame = ctx.rbp;
    }
}

void AppendEyePlanes(SafetyHookContext& ctx) noexcept {
    if (archiveFrame != ctx.rbp) {
        return;
    }
    archiveFrame = 0;
    auto* body = reinterpret_cast<std::byte*>(ctx.r12);
    auto* header = ArchiveHeader(ctx);
    if (!ctx.rbx || ctx.rax != kBodyBytes || ctx.r15 != ctx.rbx + 0x80 || ctx.rsi != kExpandedIndexBytes ||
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
    for (const auto group : kPlaneGroups) {
        for (const auto& plane : group) {
            const auto* record = body + plane.offset - sizeof(kArchiveHeader);
            if (Read<std::uint32_t>(record, 8) != kRecordSize - 1 ||
                Read<std::uint32_t>(record, 0xc) != plane.stock || Read<std::uint32_t>(record, 0x10) != kPlane) {
                return;
            }
        }
    }
    auto* destination = body + kBodyBytes;
    for (const auto group : kPlaneGroups) {
        for (const auto& plane : group) {
            std::memcpy(destination, body + plane.offset - sizeof(kArchiveHeader), kRecordSize);
            std::memcpy(destination + 0xc, &plane.right, sizeof(plane.right));
            destination += kRecordSize;
        }
    }
    constexpr auto count = kStockCount + static_cast<std::uint32_t>(kPlaneCount);
    constexpr auto total = static_cast<std::uint32_t>(kArchiveSize + kAnnexBytes);
    std::memcpy(header + 0x10, &count, sizeof(count));
    std::memcpy(header + 0x18, &total, sizeof(total));
    if (!reportedArchive.exchange(true)) {
        Log("Katana's native object database received 31 private right-eye rendering targets.");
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
    const bool plane = Read<const void*>(holder, 0x20) && provider &&
                       Read<const void*>(provider) == image + kPlaneProvider;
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

struct ParsedNode {
    const std::byte* record;
    std::byte* fields;
    std::uint32_t count;
};

std::byte* FindField(const ParsedNode& node, std::uint32_t property, std::size_t offset,
                     std::uint32_t count) noexcept {
    std::byte* result = nullptr;
    for (std::uint32_t i = 0; i < node.count; ++i) {
        auto* field = node.fields + i * 0x20;
        if (Read<std::uint32_t>(field, 4) == property) {
            if (result || Read<std::uint32_t>(field) != (0x05000000 | count) ||
                Read<const void*>(field, 0x18) != node.record + offset) {
                return nullptr;
            }
            result = field;
        }
    }
    return result;
}

bool ValidateFields(const ParsedNode& node, std::span<const Binding> bindings, std::span<const Plane> planes,
                    std::span<std::byte*> fields) noexcept {
    for (std::size_t i = 0; i < bindings.size(); ++i) {
        const auto& binding = bindings[i];
        fields[i] = FindField(node, binding.property, binding.offset, binding.count);
        if (!fields[i]) {
            return false;
        }
        for (std::size_t x = 0; x < binding.count; ++x) {
            if (Read<std::uint32_t>(node.record, binding.offset + x * sizeof(std::uint32_t)) !=
                planes[binding.plane + x].stock) {
                return false;
            }
        }
    }
    return true;
}

void ReplaceField(std::byte* field, const std::uint32_t* values) noexcept {
    std::memcpy(field + 0x18, &values, sizeof(values));
}

void BindDepthHistory(const ParsedNode& node, void* manager, void* thread, const void* parameters,
                      bool apply) noexcept {
    // Apply samples the previous depth and stores the new depth into the
    // same Plane. SSAO must sample that Plane earlier in this eye's graph.
    const auto offset = apply ? 549u : 246u;
    const auto& plane = kDepthHistoryPlanes.front();
    auto* field = FindField(node, 0xf77cc383, offset, 1);
    if (!field || Read<std::uint32_t>(node.record, offset) != plane.stock) {
        return;
    }
    const auto* target = LookupPlane(manager, thread, parameters, plane.right);
    if (!target || target == LookupPlane(manager, thread, parameters, plane.stock)) {
        return;
    }
    ReplaceField(field, &plane.right);
    auto& reported = apply ? reportedApplyDepthHistory : reportedSsaoDepthHistory;
    if (!reported.exchange(true)) {
        Log(apply ? "Katana bound right-eye depth history for the native Apply read and write."
                  : "Katana bound right-eye depth history for the native SSAO read.");
    }
}

void BindTaaNode(const ParsedNode& node, void* manager, void* thread, const void* parameters) noexcept {
    std::array<std::byte*, kTaa.size()> fields{};
    if (!ValidateFields(node, kTaa, kTaaPlanes, fields)) {
        return;
    }
    const auto* primaryFormat = LookupPlane(manager, thread, parameters, kTaaPlanes[0].right);
    const auto* float16Format = LookupPlane(manager, thread, parameters, kTaaPlanes[1].right);
    if (!primaryFormat || !float16Format || primaryFormat == float16Format ||
        primaryFormat == LookupPlane(manager, thread, parameters, kTaaPlanes[0].stock) ||
        float16Format == LookupPlane(manager, thread, parameters, kTaaPlanes[1].stock)) {
        if (!reportedTaaMissing.exchange(true)) {
            Log("Katana could not resolve both private right-eye TAA3 internal targets.");
        }
        return;
    }
    for (std::size_t i = 0; i < fields.size(); ++i) {
        ReplaceField(fields[i], &kTaaPlanes[kTaa[i].plane].right);
    }
    if (!reportedTaaBound.exchange(true)) {
        Log("Katana bound independent TAA3 internal targets to the right-eye Apply node.");
    }
}

void BindCloudNode(const ParsedNode& node, void* manager, void* thread, const void* parameters) noexcept {
    std::array<std::byte*, kCloud.size()> fields{};
    auto* preload = FindField(node, 0x78a44f8b, 322, 1);
    if (!preload || Read<std::uint32_t>(node.record, 322) ||
        !ValidateFields(node, kCloud, kCloudPlanes, fields)) {
        return;
    }
    std::array<const void*, kCloudPlanes.size()> loaded{};
    for (std::size_t i = 0; i < loaded.size(); ++i) {
        const auto& plane = kCloudPlanes[i];
        loaded[i] = LookupPlane(manager, thread, parameters, plane.right);
        if (!loaded[i] || loaded[i] == LookupPlane(manager, thread, parameters, plane.stock) ||
            std::find(loaded.begin(), loaded.begin() + i, loaded[i]) != loaded.begin() + i) {
            if (!reportedCloudMissing.exchange(true)) {
                char message[108]{};
                std::snprintf(message, sizeof(message), "Katana right cloud target %#x unavailable in graph scope.",
                              plane.right);
                Log(message);
            }
            return;
        }
    }
    for (std::size_t i = 0; i < fields.size(); ++i) {
        ReplaceField(fields[i], kCloudKeys.data() + kCloud[i].plane);
    }
    ReplaceField(preload, &kCloudPreload);
    if (!reportedCloudBound.exchange(true)) {
        Log("Katana bound 24 private volumetric cloud surfaces to the right-eye NatureSky node.");
    }
}

void BindEyeNode(SafetyHookContext& ctx) noexcept {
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
    if (node != 0x00266da8 && node != 0x04a750ab && node != 0x8b23d986 &&
        node != 0x00010cb5 && node != 0x04780e8e) {
        return;
    }
    const auto* owner = Stack<const std::byte*>(ctx, 0xa0);
    const auto state = FindBinding(owner);
    if (!state.graph || Read<const void*>(owner, 0x20) != state.graph ||
        Stack<const void*>(ctx, 8) != owner + 0x48) {
        return;
    }
    auto* manager = reinterpret_cast<void*>(ctx.rdi);
    auto* thread = Stack<void*>(ctx, 0);
    const auto* parameters = owner + 0x48;
    const auto* descriptors = reinterpret_cast<const void*>(ctx.rax);
    const ParsedNode parsed{record, Read<std::byte*>(descriptors, 8), Read<std::uint32_t>(descriptors)};
    if (!manager || !parsed.fields || parsed.count > Read<std::uint32_t>(record, 0x18)) {
        return;
    }
    if (node == 0x00010cb5) {
        if (Read<std::uint32_t>(record, 8) == 641 && Read<std::uint32_t>(record, 0x10) == 0xb2d30063) {
            BindDepthHistory(parsed, manager, thread, parameters, true);
            BindTaaNode(parsed, manager, thread, parameters);
        }
        return;
    }
    if (node == 0x04780e8e) {
        if (Read<std::uint32_t>(record, 8) == 250 && Read<std::uint32_t>(record, 0x10) == 0x406cb6ff) {
            BindDepthHistory(parsed, manager, thread, parameters, false);
        }
        return;
    }
    if (node == 0x8b23d986) {
        if (Read<std::uint32_t>(record, 8) == 346 && Read<std::uint32_t>(record, 0x10) == 0x1709f9d7) {
            BindCloudNode(parsed, manager, thread, parameters);
        }
        return;
    }
    const bool producer = node == 0x00266da8;
    if (Read<std::uint32_t>(record, 8) != (producer ? 497u : 366u) ||
        Read<std::uint32_t>(record, 0x10) != (producer ? 0xac078655u : 0xe1fe052eu)) {
        return;
    }
    const auto bindings = producer ? std::span<const Binding>{kProducer} : std::span<const Binding>{kMerge};
    std::array<std::byte*, kProducer.size()> fields{};
    const auto preloadOffset = producer ? 477u : 362u;
    auto* preload = FindField(parsed, 0x78a44f8b, preloadOffset, 1);
    if (!preload || Read<std::uint32_t>(record, preloadOffset) ||
        !ValidateFields(parsed, bindings, kReflectionPlanes, fields)) {
        return;
    }
    // Use the same graph-domain lookup and retention the constructors use.
    // LookupPlane releases its temporary reference before the node factory
    // retains the plane, so an unretained plane can move to a new wrapper
    // address between the producer and merge BindEyeNode calls.
    std::array<const void*, kReflectionPlanes.size()> targets{};
    std::array<const void*, kReflectionPlanes.size()> stockTargets{};
    for (std::size_t i = 0; i < targets.size(); ++i) {
        const auto& plane = kReflectionPlanes[i];
        targets[i] = LookupPlane(manager, thread, parameters, plane.right);
        stockTargets[i] = LookupPlane(manager, thread, parameters, plane.stock);
        if (!targets[i] || targets[i] == stockTargets[i] ||
            std::find(targets.begin(), targets.begin() + i, targets[i]) != targets.begin() + i) {
            if (!reportedHistoryMissing.exchange(true)) {
                char message[116]{};
                std::snprintf(message, sizeof(message), "Katana right reflection target %#x unavailable in graph scope.",
                              plane.right);
                Log(message);
            }
            return;
        }
    }
    bool ready = false;
    AcquireSRWLockExclusive(&graphsLock);
    const auto entry = rightGraphs.find(owner);
    if (entry != rightGraphs.end() && entry->second.graph == state.graph &&
        (!entry->second.nodes || entry->second.manager == manager)) {
        for (std::size_t i = 0; i < bindings.size(); ++i) {
            ReplaceField(fields[i], &kReflectionPlanes[bindings[i].plane].right);
        }
        ReplaceField(preload, producer ? &kProducerPreload : &kMergePreload);
        entry->second.manager = manager;
        entry->second.reflection = targets;
        entry->second.stockReflection = stockTargets;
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
    Site{0x4dab0f, kReserve, &ReserveArchive}, Site{0x4dab99, kAppend, &AppendEyePlanes},
    Site{0x1922f9f, kBind, &BindEyeNode}, Site{0x9185f0, kForget, &ForgetGraph},
};

}  // namespace

bool InstallKatanaEyeBindings(HMODULE game) noexcept {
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

void TrackKatanaRightGraph(const void* owner) noexcept {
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
        Log("Katana tracked the right battle graph for separate rendering targets.");
    }
}

bool IsLivePlaneWrapper(const void* wrapper) noexcept {
    if (!wrapper || !image) {
        return false;
    }
    const auto* provider = Read<const void*>(wrapper, 0x18);
    return provider && Read<const void*>(provider) == image + kPlaneProvider && Read<const void*>(wrapper, 0x20);
}

bool HasKatanaRightReflectionBindings(const void* owner, const void* instance, bool producer) noexcept {
    const auto state = FindBinding(owner);
    if (state.nodes != 3 || !instance) {
        return false;
    }
    if (producer) {
        const std::array<const void*, kReflectionPlanes.size()> live{
            Read<const void*>(instance, 0xf8),
            Read<const void*>(instance, 0x120),
            Read<const void*>(instance, 0x70),
            Read<const void*>(instance, 0x78),
        };
        for (std::size_t i = 0; i < live.size(); ++i) {
            if (!IsLivePlaneWrapper(live[i]) || live[i] == state.stockReflection[i] ||
                std::find(live.begin(), live.begin() + i, live[i]) != live.begin() + i) {
                return false;
            }
        }
        if (live == state.reflection) {
            return true;
        }
        // If merge ran before producer during graph creation, reflection[0..1]
        // are already retained while reflection[2..3] were pre-retain lookups.
        if (live[0] == state.reflection[0] && live[1] == state.reflection[1]) {
            AcquireSRWLockExclusive(&graphsLock);
            if (const auto entry = rightGraphs.find(owner);
                entry != rightGraphs.end() && entry->second.graph == state.graph && entry->second.nodes == 3) {
                entry->second.reflection = live;
            }
            ReleaseSRWLockExclusive(&graphsLock);
            return true;
        }
        return false;
    }
    const auto* out0 = Read<const void*>(instance, 0x88);
    const auto* out1 = Read<const void*>(instance, 0x98);
    const bool bound = IsLivePlaneWrapper(out0) && IsLivePlaneWrapper(out1) &&
                       out0 == state.reflection[0] && out1 == state.reflection[1] &&
                       out0 != state.stockReflection[0] && out1 != state.stockReflection[1];
    if (bound && !reportedReflection.exchange(true)) {
        Log("Katana validated native graph-owned right-eye reflection outputs and histories.");
    }
    return bound;
}

}  // namespace dwvr
