#pragma once

#include <Windows.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>

namespace dwvr {

enum class KatanaEyeResourceStatus {
    Ready,
    AlreadyLoaded,
    UnsupportedGame,
    InvalidDatabase,
    MissingResourceDomain,
    MissingResourceOwner,
    UnsupportedManagerState,
    KeyInUse,
    CreationFailed,
    RegistrationFailed,
    LookupMismatch,
};

class KatanaEyeResources {
public:
    KatanaEyeResources() = default;
    ~KatanaEyeResources() noexcept;
    KatanaEyeResources(const KatanaEyeResources&) = delete;
    KatanaEyeResources& operator=(const KatanaEyeResources&) = delete;

    // Call in the engine's serialized resource phase. The selected manager
    // and owner must remain live through Reset.
    // Domain 8 selects the active domain. A zero owner name selects the default
    // owner, which must belong to the chosen domain. Ready means the target
    // objects are registered. Their GPU textures are realized by the renderer.
    KatanaEyeResourceStatus Import(HMODULE game, void* manager, void* resourceThread,
                                   std::uint32_t domain, std::span<const std::byte> database,
                                   std::uint32_t ownerNameHash = 0) noexcept;

    // Release the graph's resource references and drain its work before calling
    // Reset in the same resource phase. Use that phase's thread context, if any.
    void Reset(void* resourceThread = nullptr) noexcept;

private:
    struct Resource {
        void* wrapper{};
        void* holder{};
    };

    static constexpr std::size_t kTargetCount = 7;
    static constexpr std::size_t kDatabaseSize = 2072;
    std::array<Resource, kTargetCount> resources_{};
    alignas(16) std::array<std::byte, kDatabaseSize> database_{};
    HMODULE game_{};
    void* manager_{};
};

}  // namespace dwvr
