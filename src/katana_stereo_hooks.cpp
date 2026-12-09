#include "katana_stereo_hooks.hpp"

#include "katana_stereo.hpp"
#include "log.hpp"

#include <safetyhook.hpp>

#include <array>
#include <cmath>
#include <cstring>
#include <optional>
#include <span>

namespace dwvr {
namespace {

constexpr std::size_t cameraCallRva = 0x1cfff06;
constexpr std::size_t cameraExtent = 0x162;
constexpr std::size_t viewMatrixOffset = 0x80;
constexpr std::size_t projectionOffset = 0xc0;
constexpr std::size_t cameraFarOffset = 0x144;
constexpr float unitsPerMetre = static_cast<float>(DWORIGINSVR_KATANA_UNITS_PER_METRE);
static_assert(unitsPerMetre > 0.0f);

constexpr std::array<std::uint8_t, 5> callBytes{0xe8, 0xe5, 0x34, 0x01, 0x00};
constexpr std::array<std::uint8_t, 17> cameraArgumentBytes{
    0x48, 0x8d, 0x85, 0xd0, 0x00, 0x00, 0x00, 0x4c, 0x89, 0x6c, 0x24, 0x50,
    0x4c, 0x89, 0x64, 0x24, 0x48,
};
constexpr std::array<std::uint8_t, 5> cameraStackArgumentBytes{0x48, 0x89, 0x44, 0x24, 0x28};
constexpr std::array<std::uint8_t, 8> slotBytes{0x44, 0x8b, 0x6d, 0x88, 0x44, 0x8b, 0x65, 0x80};

enum class Phase { Unarmed, Armed, Prepared, Registered, ReadByRenderer };

struct CameraRequest {
    Phase phase = Phase::Unarmed;
    EyeFrame frame{};
    XrPosef anchor{};
    std::uint64_t present = 0;
    ULONGLONG deadline = 0;
    DWORD assemblyThread = 0;
    const void* collection = nullptr;
    const std::byte* source = nullptr;
    std::array<std::byte, 16 * sizeof(float)> viewMatrix{};
    std::array<float, 16> projection{};
    KatanaCameraBasis basis{};
};

struct MatchedLeftEye {
    KatanaCameraBasis basis;
    std::uint64_t present;
    std::uint64_t trackingOrigin;
};

SRWLOCK requestLock = SRWLOCK_INIT;
CameraRequest request{};
std::optional<MatchedLeftEye> matchedLeftEye;
bool installed = false;
bool loggedPrepared = false;
bool loggedSharedBasis = false;
bool loggedIndexedConsumption = false;
bool loggedDirectConsumption = false;
bool loggedCameraRejected = false;
bool loggedUnmatchedEye = false;

bool MatchesView(const std::byte* view, bool allowProjectionJitter) noexcept {
    if (view == nullptr ||
        std::memcmp(view + viewMatrixOffset, request.viewMatrix.data(), request.viewMatrix.size()) != 0) {
        return false;
    }

    std::array<float, 16> projection{};
    std::memcpy(projection.data(), view + projectionOffset, sizeof(projection));
    for (std::size_t i = 0; i < projection.size(); ++i) {
        // Katana's temporal jitter only shifts the two optical-center terms.
        const float tolerance = allowProjectionJitter && (i == 8 || i == 9) ? 0.003f : 0.0f;
        if (!(std::fabs(projection[i] - request.projection[i]) <= tolerance)) {
            return false;
        }
    }
    return true;
}

void ObserveConsumption(const void* collection, const std::byte* source, const std::byte* view) noexcept {
    if (!TryAcquireSRWLockExclusive(&requestLock)) {
        return;
    }
    // The direct path passes a source pointer instead of a collection and slot.
    // Registration already associated that exact pointer with slot zero.
    if (request.phase == Phase::Registered && source == request.source &&
        (collection == nullptr || collection == request.collection) && MatchesView(view, true)) {
        request.phase = Phase::ReadByRenderer;
        bool& logged = collection != nullptr ? loggedIndexedConsumption : loggedDirectConsumption;
        if (!logged) {
            logged = true;
            Log(collection != nullptr
                    ? "The indexed Katana render path read the registered OpenXR eye view."
                    : "The direct Katana render path read the registered OpenXR eye view.");
        }
    }
    ReleaseSRWLockExclusive(&requestLock);
}

void PrepareCamera(SafetyHookContext& context) noexcept {
    const auto* collection = reinterpret_cast<const void*>(context.rsi);
    if (context.rbp == 0 || context.rsp == 0 || collection == nullptr) {
        return;
    }

    std::uint32_t slot = 0;
    std::byte* camera = nullptr;
    std::memcpy(&slot, reinterpret_cast<const void*>(context.rbp - 0x80), sizeof(slot));
    std::memcpy(&camera, reinterpret_cast<const void*>(context.rsp + 0x28), sizeof(camera));
    if (slot != 0 || camera != reinterpret_cast<std::byte*>(context.rbp + 0xd0) ||
        !TryAcquireSRWLockExclusive(&requestLock)) {
        return;
    }

    if (request.phase == Phase::Armed && GetTickCount64() <= request.deadline) {
        // The recorded gameplay family uses this far plane. The menu and the
        // fixed auxiliary cameras in the same run used different values.
        float nearPlane = 0.0f;
        float farPlane = 0.0f;
        std::memcpy(&nearPlane, camera + (cameraFarOffset - sizeof(float)), sizeof(nearPlane));
        std::memcpy(&farPlane, camera + cameraFarOffset, sizeof(farPlane));
        if (IsKatanaGameplayDepthRange(nearPlane, farPlane)) {
            const bool isLeft = request.frame.eye == 0;
            if (isLeft) {
                std::memcpy(request.basis.data(), camera, request.basis.size());
            }
            if (ApplyKatanaEye({camera, cameraExtent}, request.anchor,
                               request.frame.views[request.frame.eye], unitsPerMetre,
                               isLeft ? nullptr : &request.basis)) {
                request.collection = collection;
                request.assemblyThread = GetCurrentThreadId();
                std::memcpy(request.viewMatrix.data(), camera + viewMatrixOffset, request.viewMatrix.size());
                std::memcpy(request.projection.data(), camera + projectionOffset, sizeof(request.projection));
                request.phase = Phase::Prepared;
                if (!loggedPrepared) {
                    loggedPrepared = true;
                    Log("Prepared an OpenXR eye in Katana's unpublished slot 0 camera.");
                }
                if (!isLeft && !loggedSharedBasis) {
                    loggedSharedBasis = true;
                    Log("Prepared a right eye from the preceding verified left eye's native camera.");
                }
            } else if (!loggedCameraRejected) {
                loggedCameraRejected = true;
                Log("Katana slot 0 camera did not satisfy the view or projection checks for the OpenXR eye.");
            }
        }
    }
    ReleaseSRWLockExclusive(&requestLock);
}

}

bool InstallKatanaStereo(HMODULE game) noexcept {
    if (game == nullptr) {
        return false;
    }
    auto* image = reinterpret_cast<std::byte*>(game);
    if (std::memcmp(image + cameraCallRva, callBytes.data(), callBytes.size()) != 0 ||
        std::memcmp(image + 0x1cffed1, cameraArgumentBytes.data(), cameraArgumentBytes.size()) != 0 ||
        std::memcmp(image + 0x1cffef8, cameraStackArgumentBytes.data(), cameraStackArgumentBytes.size()) != 0 ||
        std::memcmp(image + 0x1cfff0b, slotBytes.data(), slotBytes.size()) != 0) {
        Log("Experimental stereo skipped because Katana's camera call site differs from build 21711288.");
        return false;
    }

    try {
        // The plugin is pinned. Keep the hook alive for the process lifetime,
        // avoiding hook removal while the game loader tears down other DLLs.
        auto* hook = new SafetyHookMid(safetyhook::create_mid(image + cameraCallRva, &PrepareCamera));
        if (!*hook) {
            delete hook;
            Log("Unable to hook the Katana view construction call for experimental stereo.");
            return false;
        }
        installed = true;
        Log("Experimental Katana alternating-eye camera hook installed.");
        return true;
    } catch (...) {
        Log("Unable to allocate the Katana view construction hook.");
        return false;
    }
}

void ArmKatanaStereo(const EyeFrame& frame, const XrPosef& anchor, std::uint64_t present) noexcept {
    if (!installed || frame.eye >= frame.views.size()) {
        return;
    }
    AcquireSRWLockExclusive(&requestLock);
    request = {};
    if (frame.eye != 0) {
        if (!matchedLeftEye || matchedLeftEye->present + 1 != present ||
            matchedLeftEye->trackingOrigin != frame.trackingOrigin) {
            matchedLeftEye.reset();
            ReleaseSRWLockExclusive(&requestLock);
            return;
        }
        request.basis = matchedLeftEye->basis;
    }
    matchedLeftEye.reset();
    request.phase = Phase::Armed;
    request.frame = frame;
    request.anchor = anchor;
    request.present = present;
    request.deadline = GetTickCount64() + 250;
    ReleaseSRWLockExclusive(&requestLock);
}

bool FinishKatanaStereo(std::uint64_t present) noexcept {
    AcquireSRWLockExclusive(&requestLock);
    const bool matched = request.phase == Phase::ReadByRenderer && request.present == present &&
                         GetTickCount64() <= request.deadline;
    if (matched && request.frame.eye == 0) {
        matchedLeftEye = MatchedLeftEye{request.basis, present, request.frame.trackingOrigin};
    }
    if (!matched && request.phase >= Phase::Prepared && !loggedUnmatchedEye) {
        loggedUnmatchedEye = true;
        Log(request.phase == Phase::Prepared
                ? "An OpenXR eye was skipped because no matching game view was registered."
                : "An OpenXR eye was skipped because its registered view did not match the current game frame.");
    }
    request = {};
    ReleaseSRWLockExclusive(&requestLock);
    return matched;
}

void ClearKatanaStereo() noexcept {
    AcquireSRWLockExclusive(&requestLock);
    request = {};
    matchedLeftEye.reset();
    ReleaseSRWLockExclusive(&requestLock);
}

void ObserveStereoRegistration(const void* collection, std::uint32_t index,
                               const std::byte* view) noexcept {
    if (index != 0 || !TryAcquireSRWLockExclusive(&requestLock)) {
        return;
    }
    if (collection == request.collection) {
        if (request.phase == Phase::Prepared &&
            GetCurrentThreadId() == request.assemblyThread && MatchesView(view, false)) {
            request.source = view;
            request.phase = Phase::Registered;
        } else if (request.phase >= Phase::Registered &&
                   (request.source != view || !MatchesView(view, false))) {
            request = {};
        }
    }
    ReleaseSRWLockExclusive(&requestLock);
}

void ObserveStereoConsumption(const void* collection, std::uint32_t index, const std::byte* source,
                              const std::byte* view) noexcept {
    if (index == 0 && collection != nullptr) {
        ObserveConsumption(collection, source, view);
    }
}

void ObserveStereoDirectCopy(const std::byte* source, const std::byte* view) noexcept {
    ObserveConsumption(nullptr, source, view);
}

}
