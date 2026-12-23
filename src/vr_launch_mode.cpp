#include "vr_launch_mode.hpp"

#include <Windows.h>
#include <TlHelp32.h>

#ifndef DWORIGINSVR_LAUNCH_MODE_PURE_ONLY
#ifndef XR_USE_GRAPHICS_API_D3D12
#define XR_USE_GRAPHICS_API_D3D12
#endif
#include <d3d12.h>
#include <openxr/openxr.h>
#include <openxr/openxr_platform.h>
#endif

#include <atomic>
#include <cstdio>
#include <cwctype>
#include <string>
#include <vector>

namespace dwvr {
namespace {

std::wstring TrimWide(std::wstring_view text) {
    std::size_t begin = 0;
    while (begin < text.size() && std::iswspace(text[begin])) {
        ++begin;
    }
    std::size_t end = text.size();
    while (end > begin && std::iswspace(text[end - 1])) {
        --end;
    }
    return std::wstring{text.substr(begin, end - begin)};
}

std::wstring ToLowerAsciiWide(std::wstring_view text) {
    std::wstring out;
    out.reserve(text.size());
    for (wchar_t ch : text) {
        if (ch >= L'A' && ch <= L'Z') {
            ch = static_cast<wchar_t>(ch - L'A' + L'a');
        }
        out.push_back(ch);
    }
    return out;
}

std::vector<std::wstring> TokenizeCommandLine(std::wstring_view commandLine) {
    std::vector<std::wstring> tokens;
    std::size_t i = 0;
    const std::size_t n = commandLine.size();
    while (i < n) {
        while (i < n && std::iswspace(commandLine[i])) {
            ++i;
        }
        if (i >= n) {
            break;
        }
        std::wstring token;
        bool inQuotes = false;
        while (i < n) {
            const wchar_t ch = commandLine[i];
            if (!inQuotes && std::iswspace(ch)) {
                break;
            }
            if (ch == L'"') {
                inQuotes = !inQuotes;
                ++i;
                continue;
            }
            token.push_back(ch);
            ++i;
        }
        tokens.push_back(std::move(token));
    }
    return tokens;
}

const char* ModeName(VrLaunchMode mode) noexcept {
    switch (mode) {
    case VrLaunchMode::Auto:
        return "auto";
    case VrLaunchMode::On:
        return "on";
    case VrLaunchMode::Off:
        return "off";
    }
    return "auto";
}

const char* SourceName(VrLaunchModeSource source) noexcept {
    switch (source) {
    case VrLaunchModeSource::Default:
        return "default";
    case VrLaunchModeSource::Env:
        return "env";
    case VrLaunchModeSource::CommandLine:
        return "cli";
    }
    return "default";
}

const char* ProbeName(OpenXrProbeStatus probe) noexcept {
    switch (probe) {
    case OpenXrProbeStatus::Skipped:
        return "skipped";
    case OpenXrProbeStatus::NoRuntime:
        return "no-runtime";
    case OpenXrProbeStatus::SteamVrNotRunning:
        return "steamvr-not-running";
    case OpenXrProbeStatus::NoHmd:
        return "no-hmd";
    case OpenXrProbeStatus::HmdReady:
        return "hmd-ready";
    }
    return "unknown";
}

#ifndef DWORIGINSVR_LAUNCH_MODE_PURE_ONLY
std::wstring ReadEnvironmentVar(const wchar_t* name) {
    const DWORD needed = GetEnvironmentVariableW(name, nullptr, 0);
    if (needed == 0 || needed > 32768) {
        return {};
    }
    std::wstring buffer(needed, L'\0');
    const DWORD written = GetEnvironmentVariableW(name, buffer.data(), needed);
    if (written == 0 || written >= needed) {
        return {};
    }
    buffer.resize(written);
    return buffer;
}

std::wstring ReadOpenXrRegistryRuntime(HKEY root) {
    HKEY key{};
    if (RegOpenKeyExW(root, L"SOFTWARE\\Khronos\\OpenXR\\1", 0, KEY_READ | KEY_WOW64_64KEY, &key) != ERROR_SUCCESS) {
        return {};
    }
    DWORD type = 0;
    DWORD bytes = 0;
    std::wstring value;
    if (RegQueryValueExW(key, L"ActiveRuntime", nullptr, &type, nullptr, &bytes) == ERROR_SUCCESS &&
        (type == REG_SZ || type == REG_EXPAND_SZ) && bytes >= sizeof(wchar_t) && bytes <= 65536) {
        value.resize(bytes / sizeof(wchar_t), L'\0');
        if (RegQueryValueExW(key, L"ActiveRuntime", nullptr, &type,
                             reinterpret_cast<LPBYTE>(value.data()), &bytes) == ERROR_SUCCESS) {
            const auto nul = value.find(L'\0');
            if (nul != std::wstring::npos) {
                value.resize(nul);
            }
            if (type == REG_EXPAND_SZ || value.find(L'%') != std::wstring::npos) {
                const DWORD expandedLen = ExpandEnvironmentStringsW(value.c_str(), nullptr, 0);
                if (expandedLen > 0 && expandedLen <= 32768) {
                    std::wstring expanded(expandedLen, L'\0');
                    const DWORD written = ExpandEnvironmentStringsW(value.c_str(), expanded.data(), expandedLen);
                    if (written > 0 && written <= expandedLen) {
                        expanded.resize(written - 1);
                        value = std::move(expanded);
                    }
                }
            }
        } else {
            value.clear();
        }
    }
    RegCloseKey(key);
    return value;
}

std::wstring GetActiveOpenXrRuntimePath() {
    auto path = TrimWide(ReadEnvironmentVar(L"XR_RUNTIME_JSON"));
    if (path.empty()) {
        path = TrimWide(ReadOpenXrRegistryRuntime(HKEY_LOCAL_MACHINE));
    }
    if (path.empty()) {
        path = TrimWide(ReadOpenXrRegistryRuntime(HKEY_CURRENT_USER));
    }
    if (path.size() >= 2 && path.front() == L'"' && path.back() == L'"') {
        path = path.substr(1, path.size() - 2);
    }
    if (path.empty()) {
        return {};
    }
    const DWORD attrs = GetFileAttributesW(path.c_str());
    if (attrs == INVALID_FILE_ATTRIBUTES || (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0) {
        return {};
    }
    return path;
}

bool IsProcessRunning(std::wstring_view targetExeLower) {
    HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snapshot == INVALID_HANDLE_VALUE) {
        return false;
    }
    PROCESSENTRY32W entry{};
    entry.dwSize = sizeof(entry);
    bool found = false;
    if (Process32FirstW(snapshot, &entry)) {
        do {
            if (ToLowerAsciiWide(entry.szExeFile) == targetExeLower) {
                found = true;
                break;
            }
        } while (Process32NextW(snapshot, &entry));
    }
    CloseHandle(snapshot);
    return found;
}

OpenXrProbeStatus ProbeOpenXrHmd() noexcept {
    const auto runtimePath = GetActiveOpenXrRuntimePath();
    if (runtimePath.empty()) {
        return OpenXrProbeStatus::NoRuntime;
    }
    // SteamVR's OpenXR runtime cold-launches vrserver/SteamVR inside xrCreateInstance.
    // Guard against launching SteamVR during flatscreen play when vrserver.exe is closed.
    if (IsSteamVrRuntimePath(runtimePath) && !IsProcessRunning(L"vrserver.exe")) {
        return OpenXrProbeStatus::SteamVrNotRunning;
    }

    const char* extension = XR_KHR_D3D12_ENABLE_EXTENSION_NAME;
    XrInstanceCreateInfo info{XR_TYPE_INSTANCE_CREATE_INFO};
    std::snprintf(info.applicationInfo.applicationName,
                  sizeof(info.applicationInfo.applicationName), "DWOriginsVR");
    info.applicationInfo.applicationVersion = 1;
    info.applicationInfo.apiVersion = XR_MAKE_VERSION(1, 0, 0);
    info.enabledExtensionCount = 1;
    info.enabledExtensionNames = &extension;

    XrInstance instance{XR_NULL_HANDLE};
    if (xrCreateInstance(&info, &instance) != XR_SUCCESS || instance == XR_NULL_HANDLE) {
        return OpenXrProbeStatus::NoHmd;
    }
    XrSystemGetInfo systemInfo{XR_TYPE_SYSTEM_GET_INFO};
    systemInfo.formFactor = XR_FORM_FACTOR_HEAD_MOUNTED_DISPLAY;
    XrSystemId systemId{XR_NULL_SYSTEM_ID};
    const XrResult sysResult = xrGetSystem(instance, &systemInfo, &systemId);
    xrDestroyInstance(instance);
    return (sysResult == XR_SUCCESS && systemId != XR_NULL_SYSTEM_ID)
               ? OpenXrProbeStatus::HmdReady
               : OpenXrProbeStatus::NoHmd;
}
#endif

bool ParseBoolToggleValue(std::wstring_view value, bool& outEnabled) {
    const auto lowered = ToLowerAsciiWide(TrimWide(value));
    if (lowered.empty()) {
        return false;
    }
    if (lowered == L"on" || lowered == L"1" || lowered == L"true" ||
        lowered == L"yes" || lowered == L"enable" || lowered == L"enabled") {
        outEnabled = true;
        return true;
    }
    if (lowered == L"off" || lowered == L"0" || lowered == L"false" ||
        lowered == L"no" || lowered == L"disable" || lowered == L"disabled") {
        outEnabled = false;
        return true;
    }
    return false;
}

bool ParseHudLayerModeValue(std::wstring_view value, VrHudLayerMode& outMode) {
    const auto lowered = ToLowerAsciiWide(TrimWide(value));
    if (lowered.empty()) {
        return false;
    }
    if (lowered == L"auto" || lowered == L"default") {
        outMode = VrHudLayerMode::Auto;
        return true;
    }
    if (lowered == L"cylinder" || lowered == L"native" || lowered == L"layer") {
        outMode = VrHudLayerMode::Cylinder;
        return true;
    }
    if (lowered == L"shader" || lowered == L"inline" || lowered == L"composite") {
        outMode = VrHudLayerMode::Shader;
        return true;
    }
    return false;
}

std::atomic<bool> gDepthEnabled{true};
std::atomic<int> gHudLayerMode{static_cast<int>(VrHudLayerMode::Auto)};
std::atomic<bool> gSharedShadowsEnabled{false};

}  // namespace

bool ParseVrLaunchModeValue(std::wstring_view value, VrLaunchMode& outMode) {
    const auto lowered = ToLowerAsciiWide(TrimWide(value));
    if (lowered.empty()) {
        return false;
    }
    if (lowered == L"auto" || lowered == L"detect") {
        outMode = VrLaunchMode::Auto;
        return true;
    }
    if (lowered == L"on" || lowered == L"1" || lowered == L"true" ||
        lowered == L"yes" || lowered == L"vr" || lowered == L"enable" || lowered == L"enabled") {
        outMode = VrLaunchMode::On;
        return true;
    }
    if (lowered == L"off" || lowered == L"0" || lowered == L"false" ||
        lowered == L"no" || lowered == L"flat" || lowered == L"novr" ||
        lowered == L"disable" || lowered == L"disabled") {
        outMode = VrLaunchMode::Off;
        return true;
    }
    return false;
}

bool ParseVrLaunchModeFromCommandLine(std::wstring_view commandLine, VrLaunchMode& outMode) {
    const auto tokens = TokenizeCommandLine(commandLine);
    bool found = false;
    VrLaunchMode result = VrLaunchMode::Auto;
    // Skip argv[0] (the executable path, which may contain "vr" in its folder name).
    for (std::size_t i = 1; i < tokens.size(); ++i) {
        const auto arg = ToLowerAsciiWide(tokens[i]);
        if (arg == L"--novr" || arg == L"-novr" || arg == L"--flat" || arg == L"-flat" ||
            arg == L"--disable-vr" || arg == L"/novr") {
            result = VrLaunchMode::Off;
            found = true;
        } else if (arg == L"--vr" || arg == L"-vr" || arg == L"--enable-vr" || arg == L"/vr") {
            result = VrLaunchMode::On;
            found = true;
        } else if (arg == L"--vr-auto" || arg == L"-vr-auto") {
            result = VrLaunchMode::Auto;
            found = true;
        } else if (arg.starts_with(L"--vr-mode=")) {
            VrLaunchMode parsed{};
            if (ParseVrLaunchModeValue(std::wstring_view{arg}.substr(10), parsed)) {
                result = parsed;
                found = true;
            }
        }
    }
    if (found) {
        outMode = result;
    }
    return found;
}

ResolvedVrLaunchMode ResolveVrLaunchMode(std::wstring_view commandLine,
                                         std::wstring_view envValue) {
    VrLaunchMode mode{};
    if (ParseVrLaunchModeFromCommandLine(commandLine, mode)) {
        return {mode, VrLaunchModeSource::CommandLine};
    }
    if (ParseVrLaunchModeValue(envValue, mode)) {
        return {mode, VrLaunchModeSource::Env};
    }
    return {VrLaunchMode::Auto, VrLaunchModeSource::Default};
}

VrRuntimeOptions ResolveVrRuntimeOptions(std::wstring_view commandLine,
                                         std::wstring_view depthEnv,
                                         std::wstring_view hudLayerEnv,
                                         std::wstring_view sharedShadowsEnv) {
    VrRuntimeOptions opts{};
    bool parsedBool{};
    if (ParseBoolToggleValue(depthEnv, parsedBool)) {
        opts.depthEnabled = parsedBool;
    }
    VrHudLayerMode parsedHud{};
    if (ParseHudLayerModeValue(hudLayerEnv, parsedHud)) {
        opts.hudLayerMode = parsedHud;
    }
    if (ParseBoolToggleValue(sharedShadowsEnv, parsedBool)) {
        opts.sharedShadowsEnabled = parsedBool;
    }

    const auto tokens = TokenizeCommandLine(commandLine);
    for (std::size_t i = 1; i < tokens.size(); ++i) {
        const auto arg = ToLowerAsciiWide(tokens[i]);
        if (arg == L"--vr-no-depth" || arg == L"-vr-no-depth" || arg == L"--no-vr-depth") {
            opts.depthEnabled = false;
        } else if (arg == L"--vr-depth" || arg == L"-vr-depth") {
            opts.depthEnabled = true;
        } else if (arg.starts_with(L"--vr-depth=")) {
            if (ParseBoolToggleValue(std::wstring_view{arg}.substr(11), parsedBool)) {
                opts.depthEnabled = parsedBool;
            }
        } else if (arg == L"--vr-hud-shader" || arg == L"-vr-hud-shader") {
            opts.hudLayerMode = VrHudLayerMode::Shader;
        } else if (arg == L"--vr-hud-cylinder" || arg == L"-vr-hud-cylinder") {
            opts.hudLayerMode = VrHudLayerMode::Cylinder;
        } else if (arg.starts_with(L"--vr-hud-layer=")) {
            if (ParseHudLayerModeValue(std::wstring_view{arg}.substr(15), parsedHud)) {
                opts.hudLayerMode = parsedHud;
            }
        } else if (arg == L"--vr-per-eye-shadows" || arg == L"-vr-per-eye-shadows" ||
                   arg == L"--vr-no-shared-shadows") {
            opts.sharedShadowsEnabled = false;
        } else if (arg == L"--vr-shared-shadows" || arg == L"-vr-shared-shadows") {
            opts.sharedShadowsEnabled = true;
        } else if (arg.starts_with(L"--vr-shared-shadows=")) {
            if (ParseBoolToggleValue(std::wstring_view{arg}.substr(20), parsedBool)) {
                opts.sharedShadowsEnabled = parsedBool;
            }
        }
    }
    return opts;
}

bool IsSteamVrRuntimePath(std::wstring_view runtimeJsonPath) {
    const auto lowered = ToLowerAsciiWide(runtimeJsonPath);
    return lowered.find(L"steamxr") != std::wstring::npos ||
           lowered.find(L"steamvr") != std::wstring::npos;
}

VrLaunchDecision DecideVrActivation(ResolvedVrLaunchMode resolved, OpenXrProbeStatus probe) {
    VrLaunchDecision decision{};
    decision.mode = resolved.mode;
    decision.source = resolved.source;
    decision.probe = probe;

    char buf[256]{};
    if (resolved.mode == VrLaunchMode::Off) {
        decision.activate = false;
        std::snprintf(buf, sizeof(buf),
                      "DWOriginsVR inactive (mode=%s, source=%s): flatscreen play runs with zero hooks.",
                      ModeName(resolved.mode), SourceName(resolved.source));
    } else if (resolved.mode == VrLaunchMode::On) {
        decision.activate = true;
        std::snprintf(buf, sizeof(buf),
                      "DWOriginsVR forced active (mode=%s, source=%s): skipping startup OpenXR HMD probe.",
                      ModeName(resolved.mode), SourceName(resolved.source));
    } else if (probe == OpenXrProbeStatus::HmdReady) {
        decision.activate = true;
        std::snprintf(buf, sizeof(buf),
                      "DWOriginsVR active (mode=%s, source=%s, probe=%s): OpenXR HMD detected at launch.",
                      ModeName(resolved.mode), SourceName(resolved.source), ProbeName(probe));
    } else {
        decision.activate = false;
        std::snprintf(buf, sizeof(buf),
                      "DWOriginsVR inactive (mode=%s, source=%s, probe=%s): flatscreen play runs with zero hooks. "
                      "Launch with --vr to force VR.",
                      ModeName(resolved.mode), SourceName(resolved.source), ProbeName(probe));
    }
    decision.message = buf;
    return decision;
}

VrLaunchDecision EvaluateVrLaunchOnStartup() {
#ifdef DWORIGINSVR_LAUNCH_MODE_PURE_ONLY
    return DecideVrActivation({VrLaunchMode::Auto, VrLaunchModeSource::Default}, OpenXrProbeStatus::NoRuntime);
#else
    const wchar_t* rawCmd = GetCommandLineW();
    const std::wstring_view cmd = rawCmd ? std::wstring_view{rawCmd} : std::wstring_view{};
    const auto env = ReadEnvironmentVar(L"DWORIGINSVR_MODE");
    const auto resolved = ResolveVrLaunchMode(cmd, env);
    OpenXrProbeStatus probe = OpenXrProbeStatus::Skipped;
    if (resolved.mode == VrLaunchMode::Auto) {
        try {
            probe = ProbeOpenXrHmd();
        } catch (...) {
            probe = OpenXrProbeStatus::NoHmd;
        }
    }
    return DecideVrActivation(resolved, probe);
#endif
}

VrRuntimeOptions EvaluateVrRuntimeOptions() {
#ifdef DWORIGINSVR_LAUNCH_MODE_PURE_ONLY
    return {};
#else
    const wchar_t* rawCmd = GetCommandLineW();
    const std::wstring_view cmd = rawCmd ? std::wstring_view{rawCmd} : std::wstring_view{};
    const auto depthEnv = ReadEnvironmentVar(L"DWORIGINSVR_DEPTH");
    const auto hudEnv = ReadEnvironmentVar(L"DWORIGINSVR_HUD_LAYER");
    const auto shadowsEnv = ReadEnvironmentVar(L"DWORIGINSVR_SHARED_SHADOWS");
    return ResolveVrRuntimeOptions(cmd, depthEnv, hudEnv, shadowsEnv);
#endif
}

const VrRuntimeOptions& ActiveVrRuntimeOptions() noexcept {
    thread_local VrRuntimeOptions snapshot{};
    snapshot.depthEnabled = gDepthEnabled.load(std::memory_order_relaxed);
    snapshot.hudLayerMode = static_cast<VrHudLayerMode>(gHudLayerMode.load(std::memory_order_relaxed));
    snapshot.sharedShadowsEnabled = gSharedShadowsEnabled.load(std::memory_order_relaxed);
    return snapshot;
}

void SetActiveVrRuntimeOptions(const VrRuntimeOptions& options) noexcept {
    gDepthEnabled.store(options.depthEnabled, std::memory_order_relaxed);
    gHudLayerMode.store(static_cast<int>(options.hudLayerMode), std::memory_order_relaxed);
    gSharedShadowsEnabled.store(options.sharedShadowsEnabled, std::memory_order_relaxed);
}

}  // namespace dwvr
