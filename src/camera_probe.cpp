#include "camera_probe.hpp"

#include "log.hpp"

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

struct ViewRefresh {
    const std::byte* output;
    ULONGLONG time;
    std::uint32_t index;
    Matrix viewProjection;
};

struct CaptureSettings {
    const char* name;
    unsigned durationSeconds;
    unsigned maxSamples;
};

constexpr CaptureSettings SettingsForScene(CaptureScene scene) noexcept {
    switch (scene) {
    case CaptureScene::World:
        return {"World", 12, 7};
    case CaptureScene::Battle:
        return {"Battle", 18, 10};
    case CaptureScene::Menu:
        return {"Menu", 4, 4};
    }
    return {};
}

struct CameraCapture {
    CaptureSettings settings{};
    ULONGLONG deadline = 0;
    ULONGLONG nextSampleTime = 0;
    ViewSample previous{};
    std::uint32_t previousFlags = 0;
    std::uint32_t previousIndex = 32;
    unsigned samplesLogged = 0;
};

std::atomic<PopulateParameters> original{};
std::atomic<RefreshView> originalRefresh{};
const void* cameraReturnAddress{};
const void* refreshReturnAddress{};
thread_local ViewRefresh latestRefresh{};
SRWLOCK captureLock = SRWLOCK_INIT;
std::atomic<bool> captureActive{};
CameraCapture capture{};

void FinishCaptureLocked() noexcept {
    if (!captureActive.exchange(false, std::memory_order_relaxed)) {
        return;
    }

    char message[120]{};
    sprintf_s(message, "Camera capture [%s] finished with %u samples.",
              capture.settings.name, capture.samplesLogged);
    Log(message);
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

void ObserveView(const std::byte* view, const ViewRefresh& refresh) noexcept {
    constexpr ULONGLONG sampleIntervalMs = 2000;
    if (view == nullptr || !captureActive.load(std::memory_order_relaxed) ||
        !TryAcquireSRWLockExclusive(&captureLock)) {
        return;
    }

    const ULONGLONG now = GetTickCount64();
    if (!captureActive.load(std::memory_order_relaxed) || now >= capture.deadline ||
        capture.samplesLogged == capture.settings.maxSamples || now < capture.nextSampleTime) {
        ReleaseSRWLockExclusive(&captureLock);
        return;
    }

    ViewSample sample{};
    std::uint32_t flags{};
    std::memcpy(&sample, view + viewMatrixOffset, sizeof(sample));
    std::memcpy(&flags, view + viewFlagsOffset, sizeof(flags));
    const bool valid = std::isfinite(sample.nearPlane) && std::isfinite(sample.farPlane) &&
                       std::isfinite(sample.fov) && IsFinite(sample.view) &&
                       IsFinite(sample.projection) && IsFinite(sample.viewProjection);
    const bool matchedRefresh = refresh.output == view && now - refresh.time <= 500 &&
                                refresh.viewProjection == sample.viewProjection;
    const auto refreshIndex = matchedRefresh ? refresh.index : 32u;
    const bool unchanged = capture.samplesLogged != 0 && flags == capture.previousFlags &&
                           refreshIndex == capture.previousIndex &&
                           std::memcmp(&sample, &capture.previous, sizeof(sample)) == 0;
    if (!valid || unchanged) {
        ReleaseSRWLockExclusive(&captureLock);
        return;
    }

    capture.previous = sample;
    capture.previousFlags = flags;
    capture.previousIndex = refreshIndex;
    capture.nextSampleTime = now + sampleIntervalMs;
    const unsigned sampleNumber = ++capture.samplesLogged;

    char viewText[250]{};
    char projectionText[250]{};
    char viewProjectionText[250]{};
    FormatMatrix(viewText, sample.view);
    FormatMatrix(projectionText, sample.projection);
    FormatMatrix(viewProjectionText, sample.viewProjection);
    char indexText[8] = "none";
    if (matchedRefresh) {
        sprintf_s(indexText, "%u", refreshIndex);
    }
    char message[900]{};
    sprintf_s(message,
              "Postprocess view [%s] %u, thread %lu: refresh_index=%s flags=0x%08X "
              "near=%.8g far=%.8g fov=%.8g, View=%s Projection=%s ViewProj=%s",
              capture.settings.name, sampleNumber, GetCurrentThreadId(), indexText, flags,
              sample.nearPlane, sample.farPlane, sample.fov, viewText, projectionText, viewProjectionText);
    Log(message);
    ReleaseSRWLockExclusive(&captureLock);
}

std::uint8_t ObserveParameters(void* settings, void* context, void* parameters,
                               const std::byte* view, float brightness, float scale,
                               std::uint32_t mode, float value, std::uint32_t flags,
                               const void* extra) noexcept {
    const auto populate = original.load(std::memory_order_acquire);
    if (_ReturnAddress() == cameraReturnAddress) {
        ObserveView(view, latestRefresh);
        latestRefresh.output = nullptr;
    }
    return populate(settings, context, parameters, view, brightness, scale, mode, value,
                    flags, extra);
}

std::uint8_t ObserveRefresh(void* collection, std::uint32_t index, std::byte* output) noexcept {
    const auto refresh = originalRefresh.load(std::memory_order_acquire);
    const bool fromRenderPass = _ReturnAddress() == refreshReturnAddress;
    const auto result = refresh(collection, index, output);
    if (fromRenderPass) {
        latestRefresh.output = nullptr;
        if (result && output != nullptr && captureActive.load(std::memory_order_relaxed)) {
            latestRefresh.output = output;
            latestRefresh.index = index;
            latestRefresh.time = GetTickCount64();
            std::memcpy(latestRefresh.viewProjection.data(), output + viewProjectionOffset,
                        sizeof(latestRefresh.viewProjection));
        }
    }
    return result;
}

void InstallRefreshProbe(std::byte* image) noexcept {
    auto* target = image + refreshViewRva;
    const auto* caller = image + refreshCallerRva;
    if (std::memcmp(target, refreshEntry.data(), refreshEntry.size()) != 0 ||
        std::memcmp(caller, refreshCall.data(), refreshCall.size()) != 0) {
        Log("Indexed camera probe skipped because its entry or call site differs from build 21711288.");
        return;
    }

    void* trampoline{};
    refreshReturnAddress = caller + refreshCall.size();
    if (MH_CreateHook(target, reinterpret_cast<void*>(&ObserveRefresh), &trampoline) != MH_OK) {
        Log("Unable to create the indexed camera probe.");
        return;
    }
    originalRefresh.store(reinterpret_cast<RefreshView>(trampoline), std::memory_order_release);
    if (MH_EnableHook(target) != MH_OK) {
        MH_RemoveHook(target);
        originalRefresh.store(nullptr, std::memory_order_release);
        Log("Unable to enable the indexed camera probe.");
        return;
    }
    Log("Indexed camera probe installed.");
}

}

void StartCameraCapture(CaptureScene scene) noexcept {
    const CaptureSettings settings = SettingsForScene(scene);
    if (settings.name == nullptr) {
        return;
    }

    AcquireSRWLockExclusive(&captureLock);
    FinishCaptureLocked();
    capture = {};
    capture.settings = settings;

    char message[120]{};
    sprintf_s(message, "Camera capture [%s] started (%u seconds).", settings.name,
              settings.durationSeconds);
    Log(message);
    capture.deadline = GetTickCount64() + settings.durationSeconds * 1000ULL;
    captureActive.store(true, std::memory_order_relaxed);
    ReleaseSRWLockExclusive(&captureLock);
}

void PollCameraCapture() noexcept {
    if (!captureActive.load(std::memory_order_relaxed) ||
        !TryAcquireSRWLockExclusive(&captureLock)) {
        return;
    }
    if (GetTickCount64() >= capture.deadline) {
        FinishCaptureLocked();
    }
    ReleaseSRWLockExclusive(&captureLock);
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
    original.store(reinterpret_cast<PopulateParameters>(trampoline), std::memory_order_release);
    if (MH_EnableHook(target) != MH_OK) {
        MH_RemoveHook(target);
        original.store(nullptr, std::memory_order_release);
        Log("Unable to enable the postprocess camera probe.");
        return false;
    }

    Log("Postprocess camera probe installed.");
    InstallRefreshProbe(image);
    return true;
}

}
