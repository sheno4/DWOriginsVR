#pragma once

#include "katana_eye_resources.hpp"

namespace dwvr {

struct KatanaNativeViewPair;

enum class KatanaEyeGraphStatus {
    Ready,
    DependenciesPending,
    AlreadyLoaded,
    UnsupportedGame,
    InvalidGraph,
    MissingNativeFactory,
    FileCreationFailed,
    TargetImportFailed,
    NodeCreationFailed,
    EdgeAllocationFailed,
    NodeInitializationFailed,
};

class KatanaEyeGraph {
public:
    KatanaEyeGraph() = default;
    ~KatanaEyeGraph() noexcept;
    KatanaEyeGraph(const KatanaEyeGraph&) = delete;
    KatanaEyeGraph& operator=(const KatanaEyeGraph&) = delete;

    // Load, poll, and reset in Katana's serialized resource phase. The
    // manager, resource thread, and resource owner stay live until Reset.
    // Ready means that Katana has created and initialized the nodes.
    KatanaEyeGraphStatus Load(HMODULE game, void* manager, void* resourceThread,
                              std::uint32_t domain, std::span<const std::byte> graph,
                              std::span<const std::byte> targetDatabase,
                              std::uint32_t ownerNameHash = 0) noexcept;
    KatanaEyeGraphStatus PollDependencies() noexcept;

    // Resolve the geometry passes against the current package, on the
    // render thread. This can allocate native surfaces without recording draws.
    bool PrepareGeometryTargets(void* context, const void* package,
                                const KatanaNativeViewPair& views,
                                std::uint32_t width, std::uint32_t height) noexcept;

    // Node caches release their references before the imported targets and
    // RGK file are released.
    void Reset() noexcept;

private:
    struct NativeGraph {
        void* root{};
        void* nodes{};
    };
    static_assert(sizeof(NativeGraph) == 16);

    KatanaEyeResources resources_;
    NativeGraph graph_;
    std::array<void*, 12> geometryPasses_{};
    std::size_t geometryPassCount_{};
    HMODULE game_{};
    void* manager_{};
    void* resourceThread_{};
    void* allocationOwner_{};
    void* fileProvider_{};
    void* file_{};
    std::uint32_t allocationMode_{};
    std::uint32_t domain_{};
    bool ready_{};
};

}  // namespace dwvr
