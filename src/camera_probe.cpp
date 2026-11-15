#include "camera_probe.hpp"

#include "log.hpp"

#ifdef DWORIGINSVR_EXPERIMENTAL_STEREO
#include "katana_stereo_hooks.hpp"
#endif

#include <MinHook.h>
#include <intrin.h>

#include <array>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>

namespace dwvr {
namespace {

// Steam build 21711288. The postprocessing caller constructs a view snapshot on
// its stack and passes it in R9. This probe reads it before the parameter copy.
constexpr std::size_t populateParametersRva = 0x1cb2ae0;
constexpr std::size_t callerRva = 0x1fd3757;
constexpr std::size_t refreshViewRva = 0x9d7610;
constexpr std::size_t refreshCallerRva = 0x1fd0598;
constexpr std::size_t copyViewRva = 0x9d05a0;
constexpr std::size_t directCopyCallerRva = 0x1fcf6f2;
constexpr std::size_t refreshCopyCallerRva = 0x9d762b;
constexpr std::size_t registerViewRva = 0x1d133c0;
constexpr std::size_t registerCallerRva = 0x1cfff29;
constexpr std::size_t viewMatrixOffset = 0x80;
constexpr std::size_t viewProjectionOffset = 0x100;
constexpr std::size_t viewFlagsOffset = 0x158;
constexpr std::array<std::uint8_t, 17> cameraEntry{
    0x48, 0x8b, 0xc4, 0x55, 0x53, 0x57, 0x48, 0x8d, 0x68,
    0xb8, 0x48, 0x81, 0xec, 0x30, 0x01, 0x00, 0x00,
};
constexpr std::array<std::uint8_t, 5> cameraCall{0xe8, 0x84, 0xf3, 0xcd, 0xff};
constexpr std::array<std::uint8_t, 11> refreshEntry{
    0x48, 0x83, 0xec, 0x28, 0x83, 0xfa, 0x20, 0x73, 0x1e, 0x8b, 0xc2,
};
constexpr std::array<std::uint8_t, 5> refreshCall{0xe8, 0x73, 0x70, 0xa0, 0xfe};
constexpr std::array<std::uint8_t, 10> copyEntry{
    0x48, 0x89, 0x5c, 0x24, 0x08, 0x57, 0x48, 0x83, 0xec, 0x20,
};
constexpr std::array<std::uint8_t, 5> directCopyCall{0xe8, 0xa9, 0x0e, 0xa0, 0xfe};
constexpr std::array<std::uint8_t, 5> refreshCopyCall{0xe8, 0x70, 0x8f, 0xff, 0xff};
constexpr std::array<std::uint8_t, 11> registerEntry{
    0x8b, 0xc2, 0x4c, 0x89, 0x84, 0xc1, 0x58, 0x01, 0x00, 0x00, 0xc3,
};
constexpr std::array<std::uint8_t, 5> registerCall{0xe8, 0x92, 0x34, 0x01, 0x00};
constexpr std::uint32_t unknownIndex = 32;

using Matrix = std::array<float, 16>;

struct ViewSample {
    Matrix view;
    Matrix projection;
    Matrix viewProjection;
    float nearPlane;
    float farPlane;
    float fov;
};
static_assert(sizeof(ViewSample) == 0xcc);
static_assert(offsetof(ViewSample, projection) == 0x40);
static_assert(offsetof(ViewSample, viewProjection) == 0x80);
static_assert(offsetof(ViewSample, nearPlane) == 0xc0);

using PopulateParameters = std::uint8_t (*)(void* settings, void* context, void* parameters,
                                            const std::byte* view, float brightness, float scale,
                                            std::uint32_t mode, float value, std::uint32_t flags,
                                            const void* extra);
using RefreshView = std::uint8_t (*)(void* collection, std::uint32_t index, std::byte* output);
using CopyView = std::byte* (*)(std::byte* output, const std::byte* source);
using RegisterView = std::uint32_t (*)(void* collection, std::uint32_t index, const std::byte* view);

enum class ViewPath { DirectCopy, IndexedRefresh, Registered, PostprocessOnly };

struct ViewKey {
    ViewPath path = ViewPath::PostprocessOnly;
    const void* collection = nullptr;
    const std::byte* source = nullptr;
    std::uint32_t index = unknownIndex;

    bool operator==(const ViewKey&) const = default;
};

struct ViewOrigin {
    ViewKey key;
    const std::byte* output = nullptr;
    ULONGLONG time = 0;
    Matrix viewProjection{};
};

struct RefreshCopy {
    const std::byte* output;
    const std::byte* source = nullptr;
};

struct ViewCandidate {
    ViewKey key;
    unsigned long long id = 0;
    unsigned long long upstreamCalls = 0;
    unsigned long long postprocessCalls = 0;
    unsigned long long observedPresent = 0;
    unsigned long long samplePresent = 0;
    ULONGLONG lastObserved = 0;
    ULONGLONG lastReported = 0;
    ULONGLONG sampleTime = 0;
    DWORD thread = 0;
    std::uint32_t flags = 0;
    ViewSample sample{};
    bool hasFiniteSample = false;
    bool newObservation = false;
    bool changed = false;
};

std::atomic<PopulateParameters> originalParameters{};
std::atomic<RefreshView> originalRefresh{};
std::atomic<CopyView> originalCopy{};
std::atomic<RegisterView> originalRegister{};
const void* cameraReturnAddress{};
const void* refreshReturnAddress{};
const void* directCopyReturnAddress{};
const void* refreshCopyReturnAddress{};
const void* registerReturnAddress{};
thread_local ViewOrigin latestOrigin{};
thread_local RefreshCopy* pendingRefresh{};

SRWLOCK traceLock = SRWLOCK_INIT;
std::array<ViewCandidate, 48> candidates{};
std::atomic<ULONGLONG> traceStart{};
std::atomic<unsigned long long> presentCount{};
ULONGLONG nextReportTime = 0;
ULONGLONG nextPresentReport = 0;
unsigned long long nextCandidateId = 1;

const char* NameForPath(ViewPath path) noexcept {
    switch (path) {
    case ViewPath::DirectCopy:
        return "direct_copy";
    case ViewPath::IndexedRefresh:
        return "indexed_refresh";
    case ViewPath::Registered:
        return "registered";
    case ViewPath::PostprocessOnly:
        return "postprocess_only";
    }
    return "unknown";
}

bool IsFinite(const Matrix& matrix) noexcept {
    for (float value : matrix) {
        if (!std::isfinite(value)) {
            return false;
        }
    }
    return true;
}

void FormatMatrix(char (&output)[250], const Matrix& m) noexcept {
    sprintf_s(output,
              "[%.8g %.8g %.8g %.8g / %.8g %.8g %.8g %.8g / "
              "%.8g %.8g %.8g %.8g / %.8g %.8g %.8g %.8g]",
              m[0], m[1], m[2], m[3], m[4], m[5], m[6], m[7], m[8], m[9], m[10], m[11],
              m[12], m[13], m[14], m[15]);
}

ViewCandidate& FindCandidateLocked(const ViewKey& key) noexcept {
    auto* oldest = &candidates.front();
    for (auto& candidate : candidates) {
        if (candidate.id != 0 && candidate.key == key) {
            return candidate;
        }
        if (candidate.id == 0 || candidate.lastObserved < oldest->lastObserved) {
            oldest = &candidate;
        }
    }
    *oldest = {};
    oldest->key = key;
    oldest->id = nextCandidateId++;
    return *oldest;
}

void ReportCandidateLocked(const ViewCandidate& candidate, ULONGLONG start, ULONGLONG now) noexcept {
    char indexText[8] = "none";
    if (candidate.key.index != unknownIndex) {
        sprintf_s(indexText, "%u", candidate.key.index);
    }
    char message[384]{};
    sprintf_s(message,
              "Camera t=%llums seen=%llums id=%llu path=%s index=%s collection=%p "
              "source=%p thread=%lu upstream=%llu postprocess=%llu prior_present=%llu",
              now - start, candidate.lastObserved - start, candidate.id, NameForPath(candidate.key.path),
              indexText, candidate.key.collection, static_cast<const void*>(candidate.key.source),
              candidate.thread, candidate.upstreamCalls, candidate.postprocessCalls,
              candidate.observedPresent);
    Log(message);
    if (!candidate.hasFiniteSample) {
        return;
    }

    const auto& sample = candidate.sample;
    char viewText[250]{};
    char projectionText[250]{};
    char viewProjectionText[250]{};
    FormatMatrix(viewText, sample.view);
    FormatMatrix(projectionText, sample.projection);
    FormatMatrix(viewProjectionText, sample.viewProjection);
    char matrices[940]{};
    sprintf_s(matrices,
              "Camera matrices t=%llums id=%llu prior_present=%llu flags=0x%08X near=%.8g far=%.8g "
              "fov=%.8g View=%s Projection=%s ViewProj=%s",
              candidate.sampleTime - start, candidate.id, candidate.samplePresent, candidate.flags,
              sample.nearPlane, sample.farPlane, sample.fov, viewText, projectionText, viewProjectionText);
    Log(matrices);
}

void ReportDueLocked(ULONGLONG start, ULONGLONG now) noexcept {
    constexpr ULONGLONG reportIntervalMs = 250;
    constexpr ULONGLONG changedIntervalMs = 1500;
    constexpr ULONGLONG unchangedIntervalMs = 5000;
    if (now < nextReportTime) {
        return;
    }
    ViewCandidate* due = nullptr;
    for (auto& candidate : candidates) {
        if (!candidate.newObservation) {
            continue;
        }
        const auto interval = candidate.changed ? changedIntervalMs : unchangedIntervalMs;
        if (candidate.lastReported != 0 && now - candidate.lastReported < interval) {
            continue;
        }
        if (due == nullptr || candidate.lastReported < due->lastReported) {
            due = &candidate;
        }
    }

    if (due != nullptr) {
        ReportCandidateLocked(*due, start, now);
        due->lastReported = now;
        due->newObservation = false;
        due->changed = false;
        nextReportTime = now + reportIntervalMs;
    }
}

void RecordObservation(const ViewKey& key, const std::byte* view, bool isPostprocess) noexcept {
    const auto start = traceStart.load(std::memory_order_acquire);
    if (start == 0 || view == nullptr || !TryAcquireSRWLockExclusive(&traceLock)) {
        return;
    }

    const ULONGLONG now = GetTickCount64();
    auto& candidate = FindCandidateLocked(key);
    if (isPostprocess) {
        ++candidate.postprocessCalls;
    } else {
        ++candidate.upstreamCalls;
    }
    candidate.lastObserved = now;
    candidate.observedPresent = presentCount.load(std::memory_order_acquire);
    candidate.thread = GetCurrentThreadId();
    candidate.newObservation = true;

    ViewSample sample{};
    std::uint32_t flags{};
    std::memcpy(&sample, view + viewMatrixOffset, sizeof(sample));
    std::memcpy(&flags, view + viewFlagsOffset, sizeof(flags));
    const bool changed = !candidate.hasFiniteSample || flags != candidate.flags ||
                         std::memcmp(&sample, &candidate.sample, sizeof(sample)) != 0;
    if (!changed || (std::isfinite(sample.nearPlane) && std::isfinite(sample.farPlane) &&
                     std::isfinite(sample.fov) && IsFinite(sample.view) &&
                     IsFinite(sample.projection) && IsFinite(sample.viewProjection))) {
        candidate.sample = sample;
        candidate.flags = flags;
        candidate.sampleTime = now;
        candidate.samplePresent = candidate.observedPresent;
        candidate.hasFiniteSample = true;
        candidate.changed = candidate.changed || changed;
    }
    ReportDueLocked(start, now);
    ReleaseSRWLockExclusive(&traceLock);
}

void RecordOrigin(const ViewKey& key, const std::byte* view) noexcept {
    latestOrigin.key = key;
    latestOrigin.output = view;
    latestOrigin.time = GetTickCount64();
    std::memcpy(latestOrigin.viewProjection.data(), view + viewProjectionOffset,
                sizeof(latestOrigin.viewProjection));
    RecordObservation(key, view, false);
}

std::uint8_t ObserveParameters(void* settings, void* context, void* parameters,
                               const std::byte* view, float brightness, float scale,
                               std::uint32_t mode, float value, std::uint32_t flags,
                               const void* extra) noexcept {
    const auto populate = originalParameters.load(std::memory_order_acquire);
    if (_ReturnAddress() == cameraReturnAddress && view != nullptr) {
        const bool matched = latestOrigin.output == view &&
                             GetTickCount64() - latestOrigin.time <= 500 &&
                             std::memcmp(latestOrigin.viewProjection.data(), view + viewProjectionOffset,
                                         sizeof(latestOrigin.viewProjection)) == 0;
        RecordObservation(matched ? latestOrigin.key : ViewKey{}, view, true);
        latestOrigin.output = nullptr;
    }
    return populate(settings, context, parameters, view, brightness, scale, mode, value,
                    flags, extra);
}

std::uint8_t ObserveRefresh(void* collection, std::uint32_t index, std::byte* output) noexcept {
    const auto refresh = originalRefresh.load(std::memory_order_acquire);
    if (_ReturnAddress() != refreshReturnAddress) {
        return refresh(collection, index, output);
    }

    RefreshCopy copy{output};
    auto* previous = pendingRefresh;
    pendingRefresh = &copy;
    const auto result = refresh(collection, index, output);
    pendingRefresh = previous;
    if (result && output != nullptr) {
#ifdef DWORIGINSVR_EXPERIMENTAL_STEREO
        ObserveStereoConsumption(collection, index, copy.source, output);
#endif
        RecordOrigin({ViewPath::IndexedRefresh, collection, copy.source, index}, output);
    }
    return result;
}

std::byte* ObserveCopy(std::byte* output, const std::byte* source) noexcept {
    const auto copy = originalCopy.load(std::memory_order_acquire);
    const auto* from = _ReturnAddress();
    auto* result = copy(output, source);
    if (from == directCopyReturnAddress) {
#ifdef DWORIGINSVR_EXPERIMENTAL_STEREO
        if (result == output && output != nullptr) {
            ObserveStereoDirectCopy(source, output);
        }
#endif
        RecordOrigin({ViewPath::DirectCopy, nullptr, source, unknownIndex}, output);
    } else if (from == refreshCopyReturnAddress && pendingRefresh != nullptr &&
               pendingRefresh->output == output) {
        pendingRefresh->source = source;
    }
    return result;
}

std::uint32_t ObserveRegistration(void* collection, std::uint32_t index,
                                  const std::byte* view) noexcept {
    const auto original = originalRegister.load(std::memory_order_acquire);
    const bool fromRenderAssembly = _ReturnAddress() == registerReturnAddress;
    // The native setter leaves the 32-bit view index in EAX.
    const auto result = original(collection, index, view);
    if (fromRenderAssembly && index < unknownIndex && view != nullptr) {
#ifdef DWORIGINSVR_EXPERIMENTAL_STEREO
        ObserveStereoRegistration(collection, index, view);
#endif
        RecordObservation({ViewPath::Registered, collection, view, index}, view, false);
    }
    return result;
}

bool InstallRegistrationProbe(std::byte* image) noexcept {
    auto* target = image + registerViewRva;
    const auto* caller = image + registerCallerRva;
    if (std::memcmp(target, registerEntry.data(), registerEntry.size()) != 0 ||
        std::memcmp(caller, registerCall.data(), registerCall.size()) != 0) {
        Log("View registration probe skipped because its entry or call site differs from build 21711288.");
        return false;
    }

    void* trampoline{};
    registerReturnAddress = caller + registerCall.size();
    if (MH_CreateHook(target, reinterpret_cast<void*>(&ObserveRegistration), &trampoline) != MH_OK) {
        Log("Unable to create the view registration probe.");
        return false;
    }
    originalRegister.store(reinterpret_cast<RegisterView>(trampoline), std::memory_order_release);
    if (MH_EnableHook(target) != MH_OK) {
        MH_RemoveHook(target);
        originalRegister.store(nullptr, std::memory_order_release);
        Log("Unable to enable the view registration probe.");
        return false;
    }
    Log("Native view registration probe installed.");
    return true;
}

bool InstallCopyProbe(std::byte* image) noexcept {
    auto* target = image + copyViewRva;
    const auto* caller = image + directCopyCallerRva;
    const auto* indexedCaller = image + refreshCopyCallerRva;
    if (std::memcmp(target, copyEntry.data(), copyEntry.size()) != 0 ||
        std::memcmp(caller, directCopyCall.data(), directCopyCall.size()) != 0 ||
        std::memcmp(indexedCaller, refreshCopyCall.data(), refreshCopyCall.size()) != 0) {
        Log("Camera copy probe skipped because its entry or call sites differ from build 21711288.");
        return false;
    }

    void* trampoline{};
    directCopyReturnAddress = caller + directCopyCall.size();
    refreshCopyReturnAddress = indexedCaller + refreshCopyCall.size();
    if (MH_CreateHook(target, reinterpret_cast<void*>(&ObserveCopy), &trampoline) != MH_OK) {
        Log("Unable to create the camera copy probe.");
        return false;
    }
    originalCopy.store(reinterpret_cast<CopyView>(trampoline), std::memory_order_release);
    if (MH_EnableHook(target) != MH_OK) {
        MH_RemoveHook(target);
        originalCopy.store(nullptr, std::memory_order_release);
        Log("Unable to enable the camera copy probe.");
        return false;
    }
    Log("Camera copy probe installed.");
    return true;
}

bool InstallRefreshProbe(std::byte* image) noexcept {
    auto* target = image + refreshViewRva;
    const auto* caller = image + refreshCallerRva;
    if (std::memcmp(target, refreshEntry.data(), refreshEntry.size()) != 0 ||
        std::memcmp(caller, refreshCall.data(), refreshCall.size()) != 0) {
        Log("Indexed camera probe skipped because its entry or call site differs from build 21711288.");
        return false;
    }

    void* trampoline{};
    refreshReturnAddress = caller + refreshCall.size();
    if (MH_CreateHook(target, reinterpret_cast<void*>(&ObserveRefresh), &trampoline) != MH_OK) {
        Log("Unable to create the indexed camera probe.");
        return false;
    }
    originalRefresh.store(reinterpret_cast<RefreshView>(trampoline), std::memory_order_release);
    if (MH_EnableHook(target) != MH_OK) {
        MH_RemoveHook(target);
        originalRefresh.store(nullptr, std::memory_order_release);
        Log("Unable to enable the indexed camera probe.");
        return false;
    }
    Log("Indexed camera probe installed.");
    return true;
}

}

void ObserveCameraPresent(std::uint64_t width, std::uint32_t height) noexcept {
    const auto start = traceStart.load(std::memory_order_acquire);
    if (start == 0) {
        return;
    }
    const auto sequence = presentCount.fetch_add(1, std::memory_order_release) + 1;
    if (TryAcquireSRWLockExclusive(&traceLock)) {
        const auto now = GetTickCount64();
        if (now >= nextPresentReport) {
            nextPresentReport = now + 2000;
            char message[120]{};
            sprintf_s(message, "Present t=%llums sequence=%llu backbuffer=%llux%u",
                      now - start, sequence, static_cast<unsigned long long>(width), height);
            Log(message);
        }
        ReportDueLocked(start, now);
        ReleaseSRWLockExclusive(&traceLock);
    }
}

bool InstallCameraProbe(HMODULE game) noexcept {
    if (game == nullptr) {
        return false;
    }

    auto* image = reinterpret_cast<std::byte*>(game);
    auto* target = image + populateParametersRva;
    const auto* caller = image + callerRva;
    if (std::memcmp(target, cameraEntry.data(), cameraEntry.size()) != 0 ||
        std::memcmp(caller, cameraCall.data(), cameraCall.size()) != 0) {
        Log("Game camera probe skipped because its entry or call site differs from build 21711288.");
        return false;
    }

    void* trampoline{};
    cameraReturnAddress = caller + cameraCall.size();
    if (MH_CreateHook(target, reinterpret_cast<void*>(&ObserveParameters), &trampoline) != MH_OK) {
        Log("Unable to create the postprocess camera probe.");
        return false;
    }
    originalParameters.store(reinterpret_cast<PopulateParameters>(trampoline),
                             std::memory_order_release);
    traceStart.store(GetTickCount64(), std::memory_order_release);
    if (MH_EnableHook(target) != MH_OK) {
        MH_RemoveHook(target);
        originalParameters.store(nullptr, std::memory_order_release);
        traceStart.store(0, std::memory_order_release);
        Log("Unable to enable the postprocess camera probe.");
        return false;
    }

    char message[144]{};
    sprintf_s(message, "Automatic camera trace started. PID=%lu. Time values are ms since hook installation.",
              GetCurrentProcessId());
    Log(message);
    [[maybe_unused]] const bool registration = InstallRegistrationProbe(image);
    [[maybe_unused]] const bool copy = InstallCopyProbe(image);
    [[maybe_unused]] const bool refresh = InstallRefreshProbe(image);
#ifdef DWORIGINSVR_EXPERIMENTAL_STEREO
    return registration && copy && refresh;
#else
    return true;
#endif
}

}
