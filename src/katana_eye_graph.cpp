#include "katana_eye_graph.hpp"

#include "game_build.hpp"
#include "katana_native_views.hpp"

#include <bcrypt.h>

#include <array>
#include <cassert>
#include <cstring>

namespace dwvr {
namespace {

constexpr std::size_t kMaxNodeCount = 69;
constexpr std::uint32_t kRenderGraphFileType = 0xb1630f51;
constexpr std::size_t kFileProviderVtable = 0x336a768;
constexpr std::size_t kGraphProviderVtable = 0x336bd90;
constexpr std::size_t kFindClass = 0x190d750;
constexpr std::size_t kParseFile = 0x4da420;
constexpr std::size_t kDestroyFile = 0x4da5d0;
constexpr std::size_t kRetainResource = 0x00dea20;
constexpr std::size_t kReleaseResource = 0x00df1b0;
constexpr std::size_t kCreateNode = 0x1922de0;
constexpr std::size_t kDestroyNodes = 0x1922bd0;
constexpr std::size_t kPrepareNodes = 0x1922d70;
constexpr std::size_t kInitializeOrder = 0x1923220;
constexpr std::size_t kPrepareBeginScene = 0x1fd6a60;
constexpr std::size_t kValidateAttachments = 0x2211dc0;
constexpr std::size_t kReadSurfaceScale = 0x9ce3a0;
constexpr std::size_t kNoDepthOverride = 0x8fa800;
constexpr std::size_t kScenePackageVtable = 0x35258b0;
constexpr std::size_t kPackageDomain = 0x2c0;
constexpr std::size_t kViewSlots = 0x158;
constexpr std::uint32_t kRightSlot = 4;
constexpr std::size_t kContextWriter = 0x20;
constexpr std::size_t kContextDepthMode = 0x1681c0;
constexpr std::size_t kWriterTargetCapacity = 0x2998;
constexpr std::size_t kWriterTargetIndex = 0x299c;
constexpr std::int32_t kNestedTargetCount = 2;

struct GeometryAsset {
    std::size_t bytes;
    std::size_t nodes;
    std::span<const std::size_t> beginScenes;
    std::array<UCHAR, 32> digest;
};

constexpr std::size_t kShortPasses[]{2, 8, 9, 15};
constexpr std::size_t kFullPasses[]{4, 10, 11, 17, 22, 27, 33, 39, 43, 53, 58, 62};
// Both generated assets close their targets with original EndScene node 99.
// The longer asset then builds the eye's HiZ history from its private depth.
constexpr GeometryAsset kGeometryAssets[]{
    {11788, 21, kShortPasses, {
        0x0d, 0x19, 0x5e, 0xb6, 0x90, 0x9f, 0x15, 0x98,
        0xef, 0x20, 0xb9, 0xb4, 0x97, 0x6f, 0x9f, 0x73,
        0xc8, 0x34, 0x43, 0x50, 0x6b, 0x28, 0x87, 0x1b,
        0xc2, 0xfb, 0xde, 0xc2, 0x0d, 0x31, 0xf0, 0x64,
    }},
    {38972, kMaxNodeCount, kFullPasses, {
        0x0e, 0x6a, 0xae, 0xc0, 0x93, 0x1e, 0x26, 0x77,
        0x9f, 0xed, 0x93, 0x89, 0x65, 0x59, 0x0a, 0x92,
        0x2f, 0xdb, 0x33, 0xeb, 0xbe, 0xb7, 0x0e, 0x7e,
        0x8b, 0x8c, 0xb1, 0xe7, 0x81, 0x89, 0xa1, 0x28,
    }},
};

struct MemoryStream;

// 0x1915F90 reads 32 bytes with slot +0x20 and advances the stream for
// extended headers with +0x10. 0x4DA579 reads the graph body with +0x20.
struct StreamVtable {
    void* reserved0{};
    void* reserved8{};
    std::size_t (*skip)(MemoryStream*, std::size_t) noexcept;
    void* reserved18{};
    std::size_t (*read)(MemoryStream*, void*, std::uint64_t, std::size_t) noexcept;
};
static_assert(offsetof(StreamVtable, skip) == 0x10);
static_assert(offsetof(StreamVtable, read) == 0x20);

struct MemoryStream {
    const StreamVtable* vtable;
    std::span<const std::byte> remaining;
};

struct FileContext {
    void* resourceThread;
    void* manager;
    std::uint32_t allocationMode;
};
static_assert(offsetof(FileContext, manager) == 8);
static_assert(offsetof(FileContext, allocationMode) == 0x10);

struct NodeLink {
    void* node;
    void* next;
};
static_assert(sizeof(NodeLink) == 16);

struct AllocationRequest {
    std::uint32_t tag = 0x306e;
    std::uint32_t padding{};
    void* label{};
};
static_assert(sizeof(AllocationRequest) == 16);

using FindClass = std::uint32_t (*)(void*, std::uint32_t);
using ParseFile = void* (*)(void*, const FileContext*, MemoryStream*);
using DestroyFile = void (*)(void*, const FileContext*, void*);
using RetainResource = std::int32_t (*)(void*);
using ReleaseResource = std::int32_t (*)(void*, void*, void*);
using FindAllocator = void* (*)(void*, void*, std::uint32_t);
using Allocate = void* (*)(void*, std::size_t, const AllocationRequest*);
using CreateNode = void** (*)(void*, void**, void*, void*, const void*, const void*, void*);
using DestroyNodes = void (*)(void*, void*, void*);
using PrepareNodes = bool (*)(void*, void*, void*, bool*);
using InitializeOrder = bool (*)(void*, void*, void*);
using PrepareBeginScene = bool (*)(void*, void*, const void*, const void*, const void*);
using ValidateAttachments = bool (*)(const void* const*, const void*, std::uint32_t);
using SurfaceScale = float (*)(const void*, std::uint32_t);
using SurfaceCount = std::uint32_t (*)(void*);
using ResolveSurface = const void* (*)(void*, void*, void*, std::uint32_t, float);

template <typename Result>
Result At(HMODULE game, std::size_t offset) noexcept {
    return reinterpret_cast<Result>(reinterpret_cast<std::uintptr_t>(game) + offset);
}

template <typename Value>
Value Read(const void* data, std::size_t offset) noexcept {
    Value value{};
    std::memcpy(&value, static_cast<const std::byte*>(data) + offset, sizeof(value));
    return value;
}

template <typename Value>
void Write(void* data, std::size_t offset, const Value& value) noexcept {
    std::memcpy(static_cast<std::byte*>(data) + offset, &value, sizeof(value));
}

template <typename Function>
Function Virtual(void* object, std::size_t offset) noexcept {
    return Read<Function>(Read<void*>(object, 0), offset);
}

const GeometryAsset* VerifiedGraph(std::span<const std::byte> bytes) noexcept {
    const GeometryAsset* asset = nullptr;
    for (const auto& candidate : kGeometryAssets) {
        if (candidate.bytes == bytes.size()) {
            asset = &candidate;
            break;
        }
    }
    if (!asset) {
        return nullptr;
    }
    BCRYPT_ALG_HANDLE algorithm{};
    if (BCryptOpenAlgorithmProvider(&algorithm, BCRYPT_SHA256_ALGORITHM, nullptr, 0) < 0) {
        return nullptr;
    }
    std::array<UCHAR, 32> digest{};
    const auto status = BCryptHash(algorithm, nullptr, 0,
        reinterpret_cast<UCHAR*>(const_cast<std::byte*>(bytes.data())),
        static_cast<ULONG>(bytes.size()), digest.data(), static_cast<ULONG>(digest.size()));
    BCryptCloseAlgorithmProvider(algorithm, 0);
    return status >= 0 && digest == asset->digest ? asset : nullptr;
}

std::size_t Skip(MemoryStream* stream, std::size_t bytes) noexcept {
    if (bytes > stream->remaining.size()) {
        return 0;
    }
    stream->remaining = stream->remaining.subspan(bytes);
    return bytes;
}

std::size_t ReadBytes(MemoryStream* stream, void* output, std::uint64_t offset, std::size_t bytes) noexcept {
    if (offset != 0 || bytes > stream->remaining.size()) {
        return 0;
    }
    std::memcpy(output, stream->remaining.data(), bytes);
    return Skip(stream, bytes);
}

constexpr StreamVtable kMemoryStream{nullptr, nullptr, &Skip, nullptr, &ReadBytes};

void* FindFileProvider(HMODULE game, void* manager) noexcept {
    const auto index = At<FindClass>(game, kFindClass)(static_cast<std::byte*>(manager) + 0x158,
                                                     kRenderGraphFileType);
    const auto pageSize = Read<std::uint32_t>(manager, 0x17c);
    const auto* pages = Read<const std::byte*>(manager, 0x160);
    if (index >= Read<std::uint32_t>(manager, 0x168) || pageSize == 0 || pages == nullptr) {
        return nullptr;
    }
    const auto page = index / pageSize * Read<std::uint32_t>(manager, 0x180);
    auto* provider = Read<void*>(pages, page + sizeof(void*) * (index % pageSize));
    return provider && Read<void*>(provider, 0) == At<void*>(game, kFileProviderVtable)
        ? provider : nullptr;
}

bool LinkNodes(void* allocator, void* source, void* destination) noexcept {
    const AllocationRequest request{};
    const auto allocate = Virtual<Allocate>(allocator, 0x28);
    auto* outgoing = allocate(allocator, sizeof(NodeLink), &request);
    if (outgoing == nullptr) {
        return false;
    }
    // Link the first allocation immediately so 0x1922BD0 will reclaim it
    // even if allocation of the corresponding incoming link fails.
    Write(outgoing, 0, NodeLink{destination, Read<void*>(source, 0x10)});
    Write(source, 0x10, outgoing);

    auto* incoming = allocate(allocator, sizeof(NodeLink), &request);
    if (incoming == nullptr) {
        return false;
    }
    Write(incoming, 0, NodeLink{source, Read<void*>(destination, 0x18)});
    Write(destination, 0x18, incoming);
    return true;
}

std::uint32_t PackageDomain(const void* package, void* manager) noexcept {
    const auto domain = Read<std::uint32_t>(package, kPackageDomain + 4) & 0x0f;
    return domain == 8 ? Read<std::uint32_t>(manager, 0x2f0) : domain;
}

bool CanBindPrivateTargets(const void* context) noexcept {
    const auto* writer = Read<const void*>(context, kContextWriter);
    if (!writer || (Read<std::uint32_t>(context, kContextDepthMode) & 0x30) != 0) {
        return false;
    }
    const auto capacity = Read<std::int32_t>(writer, kWriterTargetCapacity);
    const auto index = Read<std::int32_t>(writer, kWriterTargetIndex);
    // Native BeginScene can fail a push on capacity. EndScene still pops, so
    // both nested target levels in the audited geometry must fit up front.
    return index >= -1 && capacity >= kNestedTargetCount && index < capacity - kNestedTargetCount;
}

bool ValidatePass(HMODULE game, void* pass, void* manager, void* context, const void* package,
                  float scale, std::uint32_t width, std::uint32_t height) noexcept {
    const auto* parameters = static_cast<const std::byte*>(package) + kPackageDomain;
    const auto prepare = At<PrepareBeginScene>(game, kPrepareBeginScene);
    if (!prepare(pass, manager, package, nullptr, parameters)) {
        return false;
    }
    const auto flags = Read<std::uint32_t>(pass, 0x38);
    // The native preflight can complete with a rejected attachment. It sets
    // bit 26 on rejection and bit 29 once the result has been cached.
    if ((flags & 0x24000000) != 0x20000000) {
        return false;
    }
    std::array<const void*, 8> attachments{};
    const void* depthSurface{};
    const auto colors = flags & 0xff;
    const auto depthCount = (flags >> 30) & 1u;
    const auto attachmentCount = colors + depthCount;
    if (colors > attachments.size() || attachmentCount == 0) {
        return false;
    }
    const auto* wrappers = Read<const void*>(pass, 0x18);
    const auto* surfaces = Read<const void*>(pass, 0x20);
    if (!wrappers || !surfaces) {
        return false;
    }
    for (std::uint32_t index = 0; index < attachmentCount; ++index) {
        const auto* wrapper = Read<const void*>(wrappers, index * sizeof(void*));
        auto* target = wrapper == nullptr ? nullptr : Read<void*>(wrapper, 0x20);
        const auto surface = Read<std::uint32_t>(surfaces, index * sizeof(std::uint32_t));
        if (target == nullptr || surface >= Virtual<SurfaceCount>(target, 8)(target)) {
            return false;
        }
        // Resolve the current surface even when the node reused a prior
        // frame's resource wrapper cache. BeginScene takes the same path.
        const auto* descriptor = Virtual<ResolveSurface>(target, 0x38)(
            target, manager, context, surface, scale);
        if (descriptor == nullptr || Read<std::uint32_t>(descriptor, 0x48) != width ||
            Read<std::uint32_t>(descriptor, 0x4c) != height) {
            return false;
        }
        if (index < depthCount) {
            depthSurface = descriptor;
        } else {
            attachments[index - depthCount] = descriptor;
        }
    }
    return At<ValidateAttachments>(game, kValidateAttachments)(colors ? attachments.data() : nullptr,
                                                               depthSurface, colors);
}

}  // namespace

KatanaEyeGraph::~KatanaEyeGraph() noexcept {
    assert(manager_ == nullptr && "Reset the eye graph while the Katana resource manager is live");
}

KatanaEyeGraphStatus KatanaEyeGraph::Load(HMODULE game, void* manager, void* resourceThread,
                                         std::uint32_t domain, std::span<const std::byte> graphBytes,
                                         std::span<const std::byte> targetDatabase,
                                         std::uint32_t ownerNameHash) noexcept {
    using Status = KatanaEyeGraphStatus;
    if (manager_ != nullptr) {
        return Status::AlreadyLoaded;
    }
    if (game == nullptr || game != GetSupportedGame()) {
        return Status::UnsupportedGame;
    }
    const auto* asset = VerifiedGraph(graphBytes);
    if (!asset) {
        return Status::InvalidGraph;
    }
    if (manager == nullptr || domain >= 8) {
        return Status::MissingNativeFactory;
    }

    // The active wrapper supplies the same provider and allocation parameters
    // used by the engine at 0x918A8B. 0x1922DE0 only reads +0x18 and +0x48.
    auto* active = Read<void*>(manager, 0x120);
    auto* fileProvider = FindFileProvider(game, manager);
    if (active == nullptr || fileProvider == nullptr || Read<void*>(active, 0x40) != nullptr) {
        return Status::MissingNativeFactory;
    }
    auto* graphProvider = Read<void*>(active, 0x18);
    const auto mode = Read<std::uint32_t>(active, 0x48);
    if (graphProvider == nullptr || Read<void*>(graphProvider, 0) != At<void*>(game, kGraphProviderVtable) ||
        mode > 1 || Read<void*>(manager, 8) == nullptr) {
        return Status::MissingNativeFactory;
    }

    game_ = game;
    manager_ = manager;
    resourceThread_ = resourceThread;
    allocationOwner_ = active;
    fileProvider_ = fileProvider;
    allocationMode_ = mode;
    domain_ = domain;
    At<RetainResource>(game, kRetainResource)(allocationOwner_);

    MemoryStream stream{&kMemoryStream, graphBytes};
    const FileContext fileContext{resourceThread, manager, mode};
    file_ = At<ParseFile>(game, kParseFile)(fileProvider_, &fileContext, &stream);
    if (file_ == nullptr || !stream.remaining.empty()) {
        Reset();
        return Status::FileCreationFailed;
    }

    if (resources_.Import(game, manager, resourceThread, domain, targetDatabase, ownerNameHash)
        != KatanaEyeResourceStatus::Ready) {
        Reset();
        return Status::TargetImportFailed;
    }

    const auto createNode = At<CreateNode>(game, kCreateNode);
    std::array<void*, kMaxNodeCount> nodeStorage{};
    const auto nodes = std::span{nodeStorage}.first(asset->nodes);
    const auto* records = Read<const std::byte*>(file_, 0x20);
    for (std::size_t index = 0; index < nodes.size(); ++index) {
        // The optional name table supplies labels. 0x1915C60 accepts a null
        // table and still uses the record's typed field IDs and values.
        createNode(&graph_, &nodes[index], resourceThread, manager, records + index * 0x10,
                   nullptr, allocationOwner_);
        if (nodes[index] == nullptr) {
            Reset();
            return Status::NodeCreationFailed;
        }
    }
    geometryPassCount_ = asset->beginScenes.size();
    for (std::size_t index = 0; index < geometryPassCount_; ++index) {
        geometryPasses_[index] = Read<void*>(nodes[asset->beginScenes[index]], 0x30);
    }

    // Native modes 0 and 1 use the provider's +0x58 allocator path for
    // both allocation and destruction. EndScene's final edge returns to
    // the source root, which the native order builder treats as terminal.
    auto* allocator = Virtual<FindAllocator>(graphProvider, 0x58)(graphProvider, manager, mode);
    for (std::size_t index = 0; index < nodes.size(); ++index) {
        if (!LinkNodes(allocator, nodes[index], nodes[(index + 1) % nodes.size()])) {
            Reset();
            return Status::EdgeAllocationFailed;
        }
    }
    return PollDependencies();
}

KatanaEyeGraphStatus KatanaEyeGraph::PollDependencies() noexcept {
    using Status = KatanaEyeGraphStatus;
    if (ready_) {
        return Status::Ready;
    }
    if (graph_.root == nullptr) {
        return Status::NodeInitializationFailed;
    }
    bool failed{};
    const bool finished = At<PrepareNodes>(game_, kPrepareNodes)(&graph_, resourceThread_, manager_, &failed);
    if (failed) {
        Reset();
        return Status::NodeInitializationFailed;
    }
    if (!finished) {
        return Status::DependenciesPending;
    }
    ready_ = At<InitializeOrder>(game_, kInitializeOrder)(&graph_, resourceThread_, manager_);
    if (!ready_) {
        Reset();
        return Status::NodeInitializationFailed;
    }
    return Status::Ready;
}

bool KatanaEyeGraph::PrepareGeometryTargets(void* context, const void* package,
                                            const KatanaNativeViewPair& views,
                                            std::uint32_t width, std::uint32_t height) noexcept {
    if (!ready_ || context == nullptr || package == nullptr || views.package != package ||
        views.frameSerial == 0 || views.sceneEpoch == 0 ||
        views.views[0] == nullptr || views.views[1] == nullptr || views.views[0] == views.views[1] ||
        width == 0 || height == 0 ||
        Read<void*>(manager_, 0xf0) != context || Read<void*>(manager_, 0x120) != allocationOwner_ ||
        Read<const void*>(package, 0) != At<const void*>(game_, kScenePackageVtable) ||
        PackageDomain(package, manager_) != domain_ ||
        Read<const void*>(package, kViewSlots) != views.views[0] ||
        Read<const void*>(package, kViewSlots + sizeof(void*) * kRightSlot) != views.views[1] ||
        Virtual<const void*>(context, 0x220) != At<const void*>(game_, kNoDepthOverride) ||
        !CanBindPrivateTargets(context)) {
        return false;
    }
    // BeginScene uses slot 0 for the surface scale even when its views
    // render at an explicit right-eye offset.
    const auto scale = At<SurfaceScale>(game_, kReadSurfaceScale)(package, 0);
    for (auto* pass : std::span{geometryPasses_}.first(geometryPassCount_)) {
        if (!pass || !ValidatePass(game_, pass, manager_, context, package, scale, width, height)) {
            return false;
        }
    }
    return true;
}

void KatanaEyeGraph::Reset() noexcept {
    if (manager_ == nullptr) {
        return;
    }
    if (graph_.nodes != nullptr) {
        At<DestroyNodes>(game_, kDestroyNodes)(&graph_, manager_, allocationOwner_);
    }
    resources_.Reset();
    if (file_ != nullptr) {
        const FileContext fileContext{resourceThread_, manager_, allocationMode_};
        At<DestroyFile>(game_, kDestroyFile)(fileProvider_, &fileContext, file_);
    }
    At<ReleaseResource>(game_, kReleaseResource)(allocationOwner_, resourceThread_, manager_);
    game_ = nullptr;
    manager_ = nullptr;
    resourceThread_ = nullptr;
    allocationOwner_ = nullptr;
    fileProvider_ = nullptr;
    file_ = nullptr;
    allocationMode_ = 0;
    domain_ = 0;
    geometryPasses_.fill(nullptr);
    geometryPassCount_ = 0;
    ready_ = false;
}

}  // namespace dwvr
