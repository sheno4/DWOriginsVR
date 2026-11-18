#include "katana_right_slot.hpp"

#include "katana_native_views.hpp"
#include "log.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>

namespace dwvr {
namespace {

enum class SlotStatus : std::uint32_t {
    Ready,
    Registered,
    SceneType,
    Instructions,
    LeftOwners,
    ExistingOwners,
    ResourceScopes,
    ResourceLookup,
    LeftOwnersChanged,
    SharedOwners,
    RegistrationRejected,
};

enum class LookupStatus {
    Unchecked,
    Ready,
    Missing,
    EmptyHolder,
    EmptyWrapper,
    DifferentProvider,
    EmptyInstance,
};

struct SlotCheck {
    SlotStatus status;
    std::uint32_t domain{};
    LookupStatus viewParam{};
    LookupStatus camera{};
};

const char* LookupStatusName(LookupStatus status) noexcept {
    switch (status) {
        case LookupStatus::Ready: return "ready";
        case LookupStatus::Missing: return "missing";
        case LookupStatus::EmptyHolder: return "empty holder";
        case LookupStatus::EmptyWrapper: return "empty wrapper";
        case LookupStatus::DifferentProvider: return "different provider";
        case LookupStatus::EmptyInstance: return "empty instance";
        default: return "unchecked";
    }
}

const char* SlotStatusName(SlotStatus status) noexcept {
    switch (status) {
        case SlotStatus::Ready: return "native owners already registered";
        case SlotStatus::Registered: return "native owners registered";
        case SlotStatus::SceneType: return "unexpected scene type";
        case SlotStatus::Instructions: return "native instruction check failed";
        case SlotStatus::LeftOwners: return "left owners unavailable";
        case SlotStatus::ExistingOwners: return "right slot occupied without usable registered owners";
        case SlotStatus::ResourceScopes: return "resource scope unavailable";
        case SlotStatus::ResourceLookup: return "native lookup did not return both owners";
        case SlotStatus::LeftOwnersChanged: return "left owners changed during lookup";
        case SlotStatus::SharedOwners: return "right and left share resource owners or instances";
        case SlotStatus::RegistrationRejected: return "native registration rejected the right slot";
    }
    return "unknown";
}

void ReportSlotCheck(const SlotCheck& check) noexcept {
    static std::atomic<std::uint32_t> reported{};
    const auto bit = 1u << static_cast<std::uint32_t>(check.status);
    if (reported.fetch_or(bit, std::memory_order_relaxed) & bit) {
        return;
    }
    char message[224]{};
    if (check.status == SlotStatus::ResourceScopes || check.status == SlotStatus::ResourceLookup) {
        std::snprintf(message, sizeof(message), "Katana right slot: %s (domain=%u, viewParam=%s, camera=%s).",
                      SlotStatusName(check.status), check.domain, LookupStatusName(check.viewParam),
                      LookupStatusName(check.camera));
    } else {
        std::snprintf(message, sizeof(message), "Katana right slot: %s.", SlotStatusName(check.status));
    }
    Log(message);
}

constexpr std::uint32_t kRightBit = 1u << kKatanaStereoRightSlot;
constexpr std::uint32_t kSceneLockBit = 0x8000;
constexpr std::size_t kSceneVtable = 0x3525920;
constexpr std::size_t kSceneLock = 0x1985c;
constexpr std::size_t kRegisteredSlots = 0x19860;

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

    LookupStatus Status(const void* wrapper) const noexcept {
        if (wrapper) {
            return Read<const void*>(wrapper, 0x20) ? LookupStatus::Ready : LookupStatus::EmptyInstance;
        }
        if (!holder_) {
            return LookupStatus::Missing;
        }
        if (!Read<const void*>(holder_, 0x20)) {
            return LookupStatus::EmptyHolder;
        }
        return Read<const void*>(holder_, 0x08) ? LookupStatus::DifferentProvider : LookupStatus::EmptyWrapper;
    }

private:
    ReleaseLookup release_;
    void* manager_;
    void* thread_;
    void* holder_;
};

bool HasResourceScopes(const std::byte* image, const void* manager, std::uint32_t domain) noexcept {
    if (domain > 7 || !Read<const void*>(manager, 0x2d0)) {
        return false;
    }
    if (domain == 0) {
        return true;
    }
    const auto* scope = At<FindScope>(image, kFindScope)(manager, domain);
    return scope && Read<const void*>(scope, 0);
}

SlotCheck CheckRightSlot(const std::byte* image, void* scene, void* resourceThread, void* manager) noexcept {
    if (Read<const void*>(scene, 0) != image + kSceneVtable) {
        return {SlotStatus::SceneType};
    }
    if (std::memcmp(image + kAcquireLock, kAcquireLockBytes, sizeof(kAcquireLockBytes)) != 0 ||
        std::memcmp(image + kReleaseLock, kReleaseLockBytes, sizeof(kReleaseLockBytes)) != 0 ||
        std::memcmp(image + kLookup, kLookupBytes, sizeof(kLookupBytes)) != 0 ||
        std::memcmp(image + kReleaseLookup, kReleaseLookupBytes, sizeof(kReleaseLookupBytes)) != 0 ||
        std::memcmp(image + kFindScope, kFindScopeBytes, sizeof(kFindScopeBytes)) != 0 ||
        std::memcmp(image + kRegisterSlot, kRegisterSlotBytes, sizeof(kRegisterSlotBytes)) != 0) {
        return {SlotStatus::Instructions};
    }

    // The renderer identified this battle scene from its submitted package.
    // Native publication clears scene+0x18610 before the next view build.
    Owners left{};
    {
        const SceneSlotLock lock(image, scene);
        left = ReadOwners(scene, 0);
        const auto registered = Read<std::uint32_t>(scene, kRegisteredSlots);
        const auto right = ReadOwners(scene, kKatanaStereoRightSlot);
        if (!(registered & 1u) || !left.Ready()) {
            return {SlotStatus::LeftOwners};
        }
        if (registered & kRightBit) {
            return {right.Ready() ? SlotStatus::Ready : SlotStatus::ExistingOwners};
        }
        if (right != Owners{}) {
            return {SlotStatus::ExistingOwners};
        }
    }

    const auto domain = Read<std::uint32_t>(manager, 0x2f0);
    if (!HasResourceScopes(image, manager, domain)) {
        return {SlotStatus::ResourceScopes, domain};
    }
    // 0x1909F20 is the native right-camera lookup at 0x1E4DEF0. The two
    // lookup references keep resources live while the scene lock is reacquired.
    const ResourceLookup viewParam(image, manager, resourceThread, kRightViewParam);
    const ResourceLookup camera(image, manager, resourceThread, kRightCamera);
    const Owners right{viewParam.Wrapper(image + kViewParamProvider),
                       camera.Wrapper(image + kPerspectiveProvider)};
    if (!right.Ready()) {
        return {SlotStatus::ResourceLookup, domain, viewParam.Status(right.viewParam), camera.Status(right.camera)};
    }
    if (right.viewParam == left.viewParam || right.camera == left.camera) {
        return {SlotStatus::SharedOwners};
    }

    const SceneSlotLock lock(image, scene);
    if (ReadOwners(scene, 0) != left || !left.Ready()) {
        return {SlotStatus::LeftOwnersChanged};
    }
    const auto registered = Read<std::uint32_t>(scene, kRegisteredSlots);
    const auto existing = ReadOwners(scene, kKatanaStereoRightSlot);
    if (registered & kRightBit) {
        return {(registered & 1u) && existing.Ready() ? SlotStatus::Ready : SlotStatus::ExistingOwners};
    }
    if (!(registered & 1u) || existing != Owners{}) {
        return {SlotStatus::ExistingOwners};
    }
    if (Read<void*>(right.viewParam, 0x20) == Read<void*>(left.viewParam, 0x20) ||
        Read<void*>(right.camera, 0x20) == Read<void*>(left.camera, 0x20)) {
        return {SlotStatus::SharedOwners};
    }
    // The native insert retains both wrappers. View teardown at 0x1D03EDB
    // releases all 32 slot pairs. The temporary lookups release independently.
    return {At<RegisterSlot>(image, kRegisterSlot)(scene, kKatanaStereoRightSlot, right.viewParam, right.camera)
                ? SlotStatus::Registered : SlotStatus::RegistrationRejected};
}

}  // namespace

bool EnsureKatanaRightSlot(HMODULE game, void* scene, void* resourceThread, void* manager) noexcept {
    if (!game || !scene || !manager) {
        return false;
    }
    const auto check = CheckRightSlot(reinterpret_cast<const std::byte*>(game), scene, resourceThread, manager);
    ReportSlotCheck(check);
    return check.status == SlotStatus::Ready || check.status == SlotStatus::Registered;
}

}  // namespace dwvr
