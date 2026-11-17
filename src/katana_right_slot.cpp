#include "katana_right_slot.hpp"

#include <cstddef>
#include <cstdint>
#include <cstring>

namespace dwvr {
namespace {

constexpr std::uint32_t kRightSlot = 4;
constexpr std::uint32_t kRightBit = 1u << kRightSlot;
constexpr std::uint32_t kSceneLockBit = 0x8000;
constexpr std::size_t kSceneVtable = 0x3525920;
constexpr std::size_t kSceneLock = 0x1985c;
constexpr std::size_t kRegisteredSlots = 0x19860;
constexpr std::size_t kBuiltSlots = 0x19870;
constexpr std::size_t kActivePackage = 0x18610;
constexpr std::size_t kFirstPackage = 0x210;
constexpr std::size_t kPackageStride = 0x60c0;
constexpr std::size_t kPackageCount = 4;
constexpr std::size_t kPackageViews = 0x158;
constexpr std::size_t kViewCameraFar = 0x144;

// The native View E1B6A687 pairs these keys at index 4. Each has a distinct
// stock record in system/0x908ab6e2.kidsobjdb.
constexpr std::uint32_t kRightViewParam = 0x83ccfe4f;
constexpr std::uint32_t kRightCamera = 0x937eea62;
constexpr std::size_t kViewParamProvider = 0x3360fe8;
constexpr std::size_t kPerspectiveProvider = 0x33639c8;

constexpr std::size_t kAcquireLock = 0x00d9320;
constexpr std::size_t kReleaseLock = 0x00d9aa0;
constexpr std::size_t kLookup = 0x1909f20;
constexpr std::size_t kReleaseLookup = 0x18fff80;
constexpr std::size_t kFindScope = 0x1903010;
constexpr std::size_t kRegisterSlot = 0x1d13be0;

constexpr std::uint8_t kAcquireLockBytes[]{
    0x48, 0x89, 0x5c, 0x24, 0x08, 0x48, 0x89, 0x6c, 0x24, 0x10, 0x48, 0x89, 0x74, 0x24, 0x18, 0x57};
constexpr std::uint8_t kReleaseLockBytes[]{
    0x45, 0x33, 0xc0, 0x33, 0xc0, 0xf0, 0x44, 0x0f, 0xb1, 0x01, 0x44, 0x8b, 0xc0, 0xf7, 0xd2, 0x90};
constexpr std::uint8_t kLookupBytes[]{
    0x44, 0x89, 0x44, 0x24, 0x18, 0x55, 0x41, 0x54, 0x41, 0x56, 0x41, 0x57, 0x48, 0x83, 0xec, 0x48};
constexpr std::uint8_t kReleaseLookupBytes[]{
    0x48, 0x89, 0x5c, 0x24, 0x08, 0x57, 0x48, 0x83, 0xec, 0x20, 0x48, 0x8b, 0x41, 0x20, 0x49, 0x8b};
constexpr std::uint8_t kFindScopeBytes[]{
    0x48, 0x8b, 0x81, 0xe8, 0x02, 0x00, 0x00, 0x48, 0x85, 0xc0, 0x74, 0x17, 0x48, 0x8b, 0x08};
constexpr std::uint8_t kRegisterSlotBytes[]{
    0x48, 0x83, 0xec, 0x08, 0x8b, 0xc2, 0x4c, 0x8b, 0xd1, 0x48, 0xff, 0xc0, 0x44, 0x8b, 0xda,
    0x48, 0xc1, 0xe0, 0x04, 0x48, 0x03, 0xc1, 0x48, 0x83, 0x78, 0x08, 0x00};

using LockOperation = void (*)(void*, std::uint32_t);
using Lookup = void* (*)(void*, void*, std::uint32_t);
using ReleaseLookup = void (*)(void*, void*, void*);
using FindScope = const void* (*)(const void*, std::uint32_t);
using RegisterSlot = bool (*)(void*, std::uint32_t, void*, void*);

template <typename Function>
Function At(const std::byte* image, std::size_t offset) noexcept {
    return reinterpret_cast<Function>(image + offset);
}

template <typename Value>
Value Read(const void* base, std::size_t offset) noexcept {
    Value value{};
    std::memcpy(&value, static_cast<const std::byte*>(base) + offset, sizeof(value));
    return value;
}

struct Owners {
    void* viewParam{};
    void* camera{};

    bool operator==(const Owners&) const = default;

    bool Ready() const noexcept {
        return viewParam && camera && Read<void*>(viewParam, 0x20) && Read<void*>(camera, 0x20);
    }
};

Owners ReadOwners(const void* scene, std::uint32_t slot) noexcept {
    return {Read<void*>(scene, 0x10 + 16 * slot), Read<void*>(scene, 0x18 + 16 * slot)};
}

const void* BattlePackage(const void* scene) noexcept {
    const auto package = Read<std::uintptr_t>(scene, kActivePackage);
    const auto first = reinterpret_cast<std::uintptr_t>(scene) + kFirstPackage;
    if (package < first || package - first >= kPackageCount * kPackageStride ||
        (package - first) % kPackageStride != 0 || !(Read<std::uint32_t>(scene, kBuiltSlots) & 1u)) {
        return nullptr;
    }
    const auto* active = reinterpret_cast<const void*>(package);
    const auto* view = Read<const void*>(active, kPackageViews);
    return view && Read<float>(view, kViewCameraFar) == 250000.0f ? active : nullptr;
}

class SceneSlotLock {
public:
    SceneSlotLock(const std::byte* image, void* scene) noexcept
        : release_(At<LockOperation>(image, kReleaseLock)),
          lock_(static_cast<std::byte*>(scene) + kSceneLock) {
        At<LockOperation>(image, kAcquireLock)(lock_, kSceneLockBit);
    }

    ~SceneSlotLock() { release_(lock_, kSceneLockBit); }
    SceneSlotLock(const SceneSlotLock&) = delete;
    SceneSlotLock& operator=(const SceneSlotLock&) = delete;

private:
    LockOperation release_;
    void* lock_;
};

class ResourceLookup {
public:
    ResourceLookup(const std::byte* image, void* manager, void* thread, std::uint32_t key) noexcept
        : release_(At<ReleaseLookup>(image, kReleaseLookup)), manager_(manager), thread_(thread),
          holder_(At<Lookup>(image, kLookup)(manager, thread, key)) {}

    ~ResourceLookup() {
        if (holder_) {
            release_(holder_, thread_, manager_);
        }
    }

    ResourceLookup(const ResourceLookup&) = delete;
    ResourceLookup& operator=(const ResourceLookup&) = delete;

    void* Wrapper(const void* expectedProvider) const noexcept {
        if (!holder_ || !Read<const void*>(holder_, 0x20)) {
            return nullptr;
        }
        auto* wrapper = Read<void*>(holder_, 0x08);
        const auto* provider = wrapper ? Read<const void*>(wrapper, 0x18) : nullptr;
        return provider && Read<const void*>(provider, 0) == expectedProvider ? wrapper : nullptr;
    }

private:
    ReleaseLookup release_;
    void* manager_;
    void* thread_;
    void* holder_;
};

bool HasResourceScopes(const std::byte* image, const void* manager) noexcept {
    const auto domain = Read<std::uint32_t>(manager, 0x2f0);
    if (domain > 7 || !Read<const void*>(manager, 0x2d0)) {
        return false;
    }
    if (domain == 0) {
        return true;
    }
    const auto* scope = At<FindScope>(image, kFindScope)(manager, domain);
    return scope && Read<const void*>(scope, 0);
}

}  // namespace

bool EnsureKatanaRightSlot(HMODULE game, void* scene, void* resourceThread, void* manager) noexcept {
    if (!game || !scene || !manager) {
        return false;
    }
    const auto* image = reinterpret_cast<const std::byte*>(game);
    if (Read<const void*>(scene, 0) != image + kSceneVtable ||
        std::memcmp(image + kAcquireLock, kAcquireLockBytes, sizeof(kAcquireLockBytes)) != 0 ||
        std::memcmp(image + kReleaseLock, kReleaseLockBytes, sizeof(kReleaseLockBytes)) != 0 ||
        std::memcmp(image + kLookup, kLookupBytes, sizeof(kLookupBytes)) != 0 ||
        std::memcmp(image + kReleaseLookup, kReleaseLookupBytes, sizeof(kReleaseLookupBytes)) != 0 ||
        std::memcmp(image + kFindScope, kFindScopeBytes, sizeof(kFindScopeBytes)) != 0 ||
        std::memcmp(image + kRegisterSlot, kRegisterSlotBytes, sizeof(kRegisterSlotBytes)) != 0) {
        return false;
    }

    const void* package{};
    Owners left{};
    {
        const SceneSlotLock lock(image, scene);
        package = BattlePackage(scene);
        left = ReadOwners(scene, 0);
        const auto registered = Read<std::uint32_t>(scene, kRegisteredSlots);
        const auto right = ReadOwners(scene, kRightSlot);
        if (!package || !(registered & 1u) || !left.Ready()) {
            return false;
        }
        if (registered & kRightBit) {
            return right.Ready();
        }
        if (right != Owners{}) {
            return false;
        }
    }

    if (!HasResourceScopes(image, manager)) {
        return false;
    }
    // 0x1909F20 is the native right-camera lookup at 0x1E4DEF0. The two
    // lookup references keep resources live while the scene lock is reacquired.
    const ResourceLookup viewParam(image, manager, resourceThread, kRightViewParam);
    const ResourceLookup camera(image, manager, resourceThread, kRightCamera);
    const Owners right{viewParam.Wrapper(image + kViewParamProvider),
                       camera.Wrapper(image + kPerspectiveProvider)};
    if (!right.Ready() || right.viewParam == left.viewParam || right.camera == left.camera) {
        return false;
    }

    const SceneSlotLock lock(image, scene);
    if (BattlePackage(scene) != package || ReadOwners(scene, 0) != left) {
        return false;
    }
    const auto registered = Read<std::uint32_t>(scene, kRegisteredSlots);
    const auto existing = ReadOwners(scene, kRightSlot);
    if (registered & kRightBit) {
        return (registered & 1u) && existing.Ready();
    }
    if (!(registered & 1u) || existing != Owners{} ||
        Read<void*>(right.viewParam, 0x20) == Read<void*>(left.viewParam, 0x20) ||
        Read<void*>(right.camera, 0x20) == Read<void*>(left.camera, 0x20)) {
        return false;
    }
    // The native insert retains both wrappers. View teardown at 0x1D03EDB
    // releases all 32 slot pairs. The temporary lookups release independently.
    return At<RegisterSlot>(image, kRegisterSlot)(scene, kRightSlot, right.viewParam, right.camera);
}

}  // namespace dwvr
