#pragma once

#include <string>
#include <string_view>

namespace dwvr {

enum class VrLaunchMode {
    Auto,
    On,
    Off,
};

enum class VrLaunchModeSource {
    Default,
    Env,
    CommandLine,
};

enum class OpenXrProbeStatus {
    Skipped,
    NoRuntime,
    SteamVrNotRunning,
    NoHmd,
    HmdReady,
};

struct ResolvedVrLaunchMode {
    VrLaunchMode mode{VrLaunchMode::Auto};
    VrLaunchModeSource source{VrLaunchModeSource::Default};
};

struct VrLaunchDecision {
    bool activate{};
    VrLaunchMode mode{VrLaunchMode::Auto};
    VrLaunchModeSource source{VrLaunchModeSource::Default};
    OpenXrProbeStatus probe{OpenXrProbeStatus::Skipped};
    std::string message;
};

enum class VrHudLayerMode {
    Auto,
    Cylinder,
    Shader,
};

struct VrRuntimeOptions {
    bool depthEnabled{true};
    VrHudLayerMode hudLayerMode{VrHudLayerMode::Auto};
    bool sharedShadowsEnabled{false};
};

// Pure helpers (unit-tested without touching Windows registry or OpenXR runtimes).
bool ParseVrLaunchModeValue(std::wstring_view value, VrLaunchMode& outMode);
bool ParseVrLaunchModeFromCommandLine(std::wstring_view commandLine, VrLaunchMode& outMode);
ResolvedVrLaunchMode ResolveVrLaunchMode(std::wstring_view commandLine,
                                         std::wstring_view envValue);
VrRuntimeOptions ResolveVrRuntimeOptions(std::wstring_view commandLine,
                                         std::wstring_view depthEnv,
                                         std::wstring_view hudLayerEnv,
                                         std::wstring_view sharedShadowsEnv);
bool IsSteamVrRuntimePath(std::wstring_view runtimeJsonPath);
VrLaunchDecision DecideVrActivation(ResolvedVrLaunchMode resolved, OpenXrProbeStatus probe);

// Runtime startup check: defaults to Auto (with optional command-line or
// DWORIGINSVR_MODE env override), performing a single non-intrusive OpenXR HMD
// probe (guarding against SteamVR cold-launch).
VrLaunchDecision EvaluateVrLaunchOnStartup();
VrRuntimeOptions EvaluateVrRuntimeOptions();
const VrRuntimeOptions& ActiveVrRuntimeOptions() noexcept;
void SetActiveVrRuntimeOptions(const VrRuntimeOptions& options) noexcept;

}  // namespace dwvr
