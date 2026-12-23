#include "vr_launch_mode.hpp"

#include <cstdio>
#include <string>

namespace {

using namespace dwvr;

bool TestValueParsing() {
    VrLaunchMode mode{};
    if (!ParseVrLaunchModeValue(L"auto", mode) || mode != VrLaunchMode::Auto) return false;
    if (!ParseVrLaunchModeValue(L"  AUTO \t", mode) || mode != VrLaunchMode::Auto) return false;
    if (!ParseVrLaunchModeValue(L"on", mode) || mode != VrLaunchMode::On) return false;
    if (!ParseVrLaunchModeValue(L"1", mode) || mode != VrLaunchMode::On) return false;
    if (!ParseVrLaunchModeValue(L"true", mode) || mode != VrLaunchMode::On) return false;
    if (!ParseVrLaunchModeValue(L"VR", mode) || mode != VrLaunchMode::On) return false;
    if (!ParseVrLaunchModeValue(L"off", mode) || mode != VrLaunchMode::Off) return false;
    if (!ParseVrLaunchModeValue(L"0", mode) || mode != VrLaunchMode::Off) return false;
    if (!ParseVrLaunchModeValue(L"FALSE", mode) || mode != VrLaunchMode::Off) return false;
    if (!ParseVrLaunchModeValue(L"flat", mode) || mode != VrLaunchMode::Off) return false;
    if (ParseVrLaunchModeValue(L"", mode)) return false;
    if (ParseVrLaunchModeValue(L"maybe", mode)) return false;
    return true;
}

bool TestCommandLineParsing() {
    VrLaunchMode mode{};
    // Directory/exe name containing "vr" or "-vr" must NEVER trigger a VR flag.
    if (ParseVrLaunchModeFromCommandLine(L"\"D:\\Games\\DWOriginsVR-vr\\DWORIGINS.exe\" -fullscreen", mode)) {
        std::fprintf(stderr, "FAIL: argv[0] path falsely triggered VR mode\n");
        return false;
    }
    if (!ParseVrLaunchModeFromCommandLine(L"\"D:\\SteamLibrary\\DWORIGINS.exe\" --vr", mode) ||
        mode != VrLaunchMode::On) {
        std::fprintf(stderr, "FAIL: --vr not parsed\n");
        return false;
    }
    if (!ParseVrLaunchModeFromCommandLine(L"DWORIGINS.exe -novr", mode) || mode != VrLaunchMode::Off) {
        std::fprintf(stderr, "FAIL: -novr not parsed\n");
        return false;
    }
    if (!ParseVrLaunchModeFromCommandLine(L"DWORIGINS.exe --flat", mode) || mode != VrLaunchMode::Off) {
        std::fprintf(stderr, "FAIL: --flat not parsed\n");
        return false;
    }
    if (!ParseVrLaunchModeFromCommandLine(L"DWORIGINS.exe --vr --novr", mode) || mode != VrLaunchMode::Off) {
        std::fprintf(stderr, "FAIL: later --novr did not override earlier --vr\n");
        return false;
    }
    if (!ParseVrLaunchModeFromCommandLine(L"DWORIGINS.exe --vr-mode=auto", mode) || mode != VrLaunchMode::Auto) {
        std::fprintf(stderr, "FAIL: --vr-mode=auto not parsed\n");
        return false;
    }
    if (!ParseVrLaunchModeFromCommandLine(L"DWORIGINS.exe --VR-MODE=OFF", mode) || mode != VrLaunchMode::Off) {
        std::fprintf(stderr, "FAIL: --VR-MODE=OFF not parsed\n");
        return false;
    }
    return true;
}

bool TestPrecedence() {
    // CLI > Env > Default(Auto)
    {
        const auto r = ResolveVrLaunchMode(L"DWORIGINS.exe --novr", L"on");
        if (r.mode != VrLaunchMode::Off || r.source != VrLaunchModeSource::CommandLine) return false;
    }
    {
        const auto r = ResolveVrLaunchMode(L"DWORIGINS.exe", L"on");
        if (r.mode != VrLaunchMode::On || r.source != VrLaunchModeSource::Env) return false;
    }
    {
        const auto r = ResolveVrLaunchMode(L"DWORIGINS.exe", L"off");
        if (r.mode != VrLaunchMode::Off || r.source != VrLaunchModeSource::Env) return false;
    }
    {
        const auto r = ResolveVrLaunchMode(L"DWORIGINS.exe", L"");
        if (r.mode != VrLaunchMode::Auto || r.source != VrLaunchModeSource::Default) return false;
    }
    return true;
}

bool TestSteamVrPathDetection() {
    if (!IsSteamVrRuntimePath(L"C:\\Program Files (x86)\\Steam\\steamapps\\common\\SteamVR\\steamxr_win64.json")) {
        return false;
    }
    if (!IsSteamVrRuntimePath(L"D:\\VR\\STEAMVR\\runtime.json")) {
        return false;
    }
    if (IsSteamVrRuntimePath(L"C:\\Program Files\\Virtual Desktop Streamer\\OpenXR\\virtualdesktop-openxr.json")) {
        return false;
    }
    if (IsSteamVrRuntimePath(L"C:\\Program Files\\Oculus\\Support\\oculus-runtime\\oculus_openxr_64.json")) {
        return false;
    }
    if (IsSteamVrRuntimePath(L"")) {
        return false;
    }
    return true;
}

bool TestDecisionMatrix() {
    // Off -> always inactive regardless of probe.
    if (DecideVrActivation({VrLaunchMode::Off, VrLaunchModeSource::Env}, OpenXrProbeStatus::HmdReady).activate) {
        return false;
    }
    // On -> always active regardless of probe.
    if (!DecideVrActivation({VrLaunchMode::On, VrLaunchModeSource::CommandLine}, OpenXrProbeStatus::NoRuntime).activate) {
        return false;
    }
    // Auto -> active ONLY when HmdReady.
    if (DecideVrActivation({VrLaunchMode::Auto, VrLaunchModeSource::Default}, OpenXrProbeStatus::NoRuntime).activate) {
        return false;
    }
    if (DecideVrActivation({VrLaunchMode::Auto, VrLaunchModeSource::Default}, OpenXrProbeStatus::SteamVrNotRunning).activate) {
        return false;
    }
    if (DecideVrActivation({VrLaunchMode::Auto, VrLaunchModeSource::Default}, OpenXrProbeStatus::NoHmd).activate) {
        return false;
    }
    const auto ready = DecideVrActivation({VrLaunchMode::Auto, VrLaunchModeSource::Default}, OpenXrProbeStatus::HmdReady);
    if (!ready.activate || ready.message.find("hmd-ready") == std::string::npos) {
        return false;
    }
    return true;
}

bool TestRuntimeOptions() {
    // Defaults: depth ON, hudLayer Auto, sharedShadows OFF (per-eye shadows for stereo parity).
    {
        const auto o = ResolveVrRuntimeOptions(L"DWORIGINS.exe", L"", L"", L"");
        if (!o.depthEnabled || o.hudLayerMode != VrHudLayerMode::Auto || o.sharedShadowsEnabled) return false;
    }
    // Env overrides.
    {
        const auto o = ResolveVrRuntimeOptions(L"DWORIGINS.exe", L"0", L"shader", L"on");
        if (o.depthEnabled || o.hudLayerMode != VrHudLayerMode::Shader || !o.sharedShadowsEnabled) return false;
    }
    // CLI overrides Env.
    {
        const auto o = ResolveVrRuntimeOptions(
            L"DWORIGINS.exe --vr-depth --vr-hud-cylinder --vr-shared-shadows",
            L"off", L"shader", L"0");
        if (!o.depthEnabled || o.hudLayerMode != VrHudLayerMode::Cylinder || !o.sharedShadowsEnabled) return false;
    }
    // Short CLI disable flags.
    {
        const auto o = ResolveVrRuntimeOptions(
            L"\"D:\\DWOriginsVR-no-depth\\DWORIGINS.exe\" --vr-no-depth --vr-hud-shader --vr-per-eye-shadows",
            L"on", L"cylinder", L"on");
        if (o.depthEnabled || o.hudLayerMode != VrHudLayerMode::Shader || o.sharedShadowsEnabled) return false;
    }
    // Explicit key=value CLI flags.
    {
        const auto o = ResolveVrRuntimeOptions(
            L"DWORIGINS.exe --vr-depth=false --vr-hud-layer=auto --vr-shared-shadows=true",
            L"", L"shader", L"off");
        if (o.depthEnabled || o.hudLayerMode != VrHudLayerMode::Auto || !o.sharedShadowsEnabled) return false;
    }
    return true;
}

}  // namespace

int main() {
    if (!TestValueParsing()) {
        std::fprintf(stderr, "FAIL: TestValueParsing\n");
        return 1;
    }
    if (!TestCommandLineParsing()) return 1;
    if (!TestPrecedence()) {
        std::fprintf(stderr, "FAIL: TestPrecedence\n");
        return 1;
    }
    if (!TestSteamVrPathDetection()) {
        std::fprintf(stderr, "FAIL: TestSteamVrPathDetection\n");
        return 1;
    }
    if (!TestDecisionMatrix()) {
        std::fprintf(stderr, "FAIL: TestDecisionMatrix\n");
        return 1;
    }
    if (!TestRuntimeOptions()) {
        std::fprintf(stderr, "FAIL: TestRuntimeOptions\n");
        return 1;
    }
    std::printf("vr_launch_mode_test: all assertions passed\n");
    return 0;
}
