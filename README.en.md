<div align="center">

# DWOriginsVR

**Native Same-Frame Stereo OpenXR VR Mod for *DYNASTY WARRIORS: ORIGINS***

[简体中文](README.md) · **English** · [日本語](README.ja.md)

<p>
  <img src="https://img.shields.io/badge/Platform-Windows%20x64-0078D6?style=flat-square" alt="Platform" />
  <img src="https://img.shields.io/badge/Graphics-DirectX%2012-107C10?style=flat-square" alt="DirectX 12" />
  <img src="https://img.shields.io/badge/VR-OpenXR%201.1-6F42C1?style=flat-square" alt="OpenXR" />
  <img src="https://img.shields.io/badge/Steam%20Build-21711288-1B2838?style=flat-square" alt="Steam Build 21711288" />
  <img src="https://img.shields.io/badge/C%2B%2B-20-00599C?style=flat-square" alt="C++20" />
  <a href="LICENSE"><img src="https://img.shields.io/badge/License-GPLv3-blue?style=flat-square" alt="License: GPLv3" /></a>
</p>

True same-frame stereoscopic VR built on Katana Engine's native dual-view pipeline, keeping the original third-person camera and gamepad / keyboard+mouse controls.

</div>

---

## Features

| Area | Highlights |
| --- | --- |
| **Same-Frame Stereo & 6DoF** | True per-eye rendering in the same frame with full HMD frustum & unit culling; looking around never alters movement direction |
| **OpenXR Resolution, DLSS & Depth** | Matches OpenXR recommended eye resolution, isolates per-eye DLSS (Frame Generation auto-disabled), and submits `XR_KHR_composition_layer_depth` for SSW / ASW |
| **Binocular Visual Parity** | Synchronizes sky, volumetric clouds, ocean/water simulation, shadows, point/spot lights, exposure, and transition clears across both eyes |
| **VR-Adapted UI** | World-locked 4:3 curved transparent HUD (including morale-change VFX), 3D world-space overhead unit markers, and straight-ahead flat quad for menus/cutscenes |
| **Zero-Hook Flatscreen Fallback** | Defaults to `auto` mode and only activates when an OpenXR HMD is ready (without cold-starting SteamVR), exiting cleanly with zero hooks when playing flat |

---

## Supported Version

| Item | Baseline |
| --- | --- |
| **Game Build** | Steam App `2384580` / Steam Build `21711288` (`DWORIGINS.exe` `1.0.1.2`) |
| **Expected SHA-256** | `5B8599854143EF7483B272DFA28F7CAE616ADD6B2A8C31550C8A0C8EB1BD63D9` |

> [!NOTE]
> The mod validates exact byte signatures at every hook site on startup. If a future game update changes the binary, mismatched sites fail safely instead of blindly patching memory.

---

## Installation

1. Download the latest release ZIP (`DWOriginsVR-<version>.zip`, which includes `DWOriginsVR.asi`, `dinput8.dll`, `LICENSE`, and `README.txt`) from [Releases](https://github.com/sheno4/DWOriginsVR/releases), and extract `DWOriginsVR.asi` and `dinput8.dll` directly into the game root folder (next to `DWORIGINS.exe`).
2. Start your OpenXR runtime (VDXR / SteamVR / Meta Link, etc.) with the headset connected, then launch the game normally.

> [!TIP]
> - **Upgrade / Source build**: overwrite `DWOriginsVR.asi` directly when updating; if building from source, obtain `dinput8.dll` from [Ultimate ASI Loader (x64)](https://github.com/ThirteenAG/Ultimate-ASI-Loader/releases/download/v10.1.3/Ultimate-ASI-Loader_x64.zip).
> - **Uninstall**: delete `DWOriginsVR.asi`, `DWOriginsVR.log`, and `DWOriginsVR.prev.log` from the game folder (and `dinput8.dll` if unused by other ASI mods).

---

## Launch Options

No config file required. Precedence: **CLI arguments > `DWORIGINSVR_MODE` env var > default `auto`**.

| Method | Values | Behavior |
| --- | --- | --- |
| **CLI** | `--vr` / `--vr-mode=on` | Force VR on |
| **CLI** | `--novr` / `--flat` / `--vr-mode=off` | Force VR off (zero-hook flatscreen) |
| **CLI** | `--vr-auto` / `--vr-mode=auto` | Auto-detect HMD (default) |
| **Env Var** | `DWORIGINSVR_MODE=auto\|on\|off` | Same as CLI |
| **Perf / Compat** | `--vr-no-depth` / `DWORIGINSVR_DEPTH=off` | Disable OpenXR depth layer capture & submission |
| **Perf / Compat** | `--vr-hud-shader` / `DWORIGINSVR_HUD_LAYER=shader` | Force per-eye shader curved HUD composite (default uses native OpenXR cylinder layer whenever advertised, falling back to shader otherwise) |
| **Perf / Compat** | `--vr-per-eye-shadows` / `DWORIGINSVR_SHARED_SHADOWS=off` | Disable directional sun CSM sharing and rebuild per eye (default shares directional sun CSM only to preserve the static shadow cache and eliminate thin-geometry flicker, while sub-light and local point/spot shadows always render per eye) |

---

## Build & Test

<details>
<summary>Show developer build, unit tests, static hook audit, and packaging commands (Windows x64 MSVC / CMake ≥ 3.28 / Ninja)</summary>

```powershell
# 1. Build Release plugin (outputs build/native-stereo/DWOriginsVR.asi)
cmake -S . -B build/native-stereo -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build/native-stereo

# 2. Build and run all 10 offline test suites (including D3D12 WARP pixel checks)
cmake -S tests -B build/tests -G Ninja -DCMAKE_BUILD_TYPE=Release `
  -DOPENXR_INCLUDE_DIR=build/native-stereo/_deps/openxr-src/include
cmake --build build/tests
ctest --test-dir build/tests --output-on-failure

# 3. Static binary audit across all 339 hooks (signatures, spacing, interior branches)
python tools/audit_stereo_hooks.py "<game_dir>\DWORIGINS.exe" "<msvc_dir>\bin\Hostx64\x64\dumpbin.exe"

# 4. Package release ZIP
python tools/package_release.py --version 1.1.0 --asi build/native-stereo/DWOriginsVR.asi --asi-loader "<path>\dinput8.dll"
```

</details>

---

## Documentation

*(Technical documentation under `docs/` is currently written in Chinese.)*

| Document | Scope |
| --- | --- |
| [Architecture & Developer Guide](docs/project-overview.md) | System architecture, module map, build & env vars |
| [Maintenance & Troubleshooting](docs/maintenance-guide.md) | Issue lookup matrix, log telemetry & release checklist |
| [Katana RE Catalog (339 Hooks)](docs/reverse-engineering-catalog.md) | Engine memory layout, full 339-RVA table & porting guide |
| Deep Dives | [Stereo DLSS & Viewport](docs/stereo-dlss-21711288.md) · [Sky & Overhead UI](docs/katana-sky-overhead.md) · [Camera](docs/katana-camera.md) · [Render Pipeline](docs/katana-render-pipeline.md) · [Native Entry](docs/native-render-entry.md) |

---

## License

This project is licensed under the **[GNU General Public License v3.0 (GPLv3)](LICENSE)**. See [THIRD-PARTY-NOTICES.md](THIRD-PARTY-NOTICES.md) for third-party component licenses.

---

<div align="center">

[GPL-3.0 License](LICENSE) · [Third-Party Notices](THIRD-PARTY-NOTICES.md)

</div>
