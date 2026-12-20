# DWOriginsVR

[简体中文](README.md) | **English** | [日本語](README.ja.md)

A Windows x64 **native same-frame stereo OpenXR VR mod** for *DYNASTY WARRIORS: ORIGINS*. Keeps the original third-person camera and gamepad / keyboard+mouse controls.

## Supported Version

- Steam App `2384580` / Steam Build `21711288` (`DWORIGINS.exe` `1.0.1.2`)
- SHA-256: `5B8599854143EF7483B272DFA28F7CAE616ADD6B2A8C31550C8A0C8EB1BD63D9`

## Features

- **Native Same-Frame Stereo & 6DoF**: Renders both eyes in the same frame with full HMD frustum and unit culling; looking around never alters movement direction.
- **OpenXR Resolution, Stereo DLSS & Depth Layer**: Matches OpenXR recommended eye resolution, isolates per-eye DLSS (with Frame Generation disabled), and submits `XR_KHR_composition_layer_depth` for SSW / ASW reprojection.
- **Binocular Visual Parity**: Synchronizes sky, volumetric clouds, ocean/water simulation, shadows, point/spot lights, exposure, and transition clears across both eyes.
- **VR-Adapted UI**: Projects the persistent HUD (including morale-change VFX) onto a world-locked 4:3 curved transparent layer, anchors unit health/fortitude/lock-on markers in 3D world space, and switches menus/cutscenes to a straight-ahead flat quad.
- **Zero-Hook Flatscreen Fallback**: Defaults to `auto` mode and only activates when an OpenXR HMD is ready (without cold-starting SteamVR), exiting with zero hooks when playing flat.

## Installation & Uninstall

1. Extract `dinput8.dll` from [Ultimate ASI Loader (x64)](https://github.com/ThirteenAG/Ultimate-ASI-Loader/releases/download/v10.1.3/Ultimate-ASI-Loader_x64.zip) into the game root folder (next to `DWORIGINS.exe`).
2. Copy `DWOriginsVR.asi` from the release package into the same folder.
3. Start your OpenXR runtime with the headset connected, then launch the game normally.
4. Uninstall: delete `DWOriginsVR.asi`, `DWOriginsVR.log`, and `DWOriginsVR.prev.log` from the game folder (plus `dinput8.dll` if unused by other ASI mods).

## Launch Options

Precedence: **CLI arguments > `DWORIGINSVR_MODE` env var > default `auto`** (no config file needed).

- CLI: `--vr` (force on), `--novr` / `--flat` (force off), `--vr-auto`, `--vr-mode=<auto|on|off>`
- Environment variable: `DWORIGINSVR_MODE=auto|on|off`

## Build & Test

Requires Windows x64 MSVC, CMake ≥ 3.28, Ninja, and Windows SDK.

```powershell
# Build Release plugin (outputs build/native-stereo/DWOriginsVR.asi)
cmake -S . -B build/native-stereo -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build/native-stereo

# Build and run all 9 offline test suites (including D3D12 WARP checks)
cmake -S tests -B build/tests -G Ninja -DCMAKE_BUILD_TYPE=Release `
  -DOPENXR_INCLUDE_DIR=build/native-stereo/_deps/openxr-src/include
cmake --build build/tests
ctest --test-dir build/tests --output-on-failure

# Run static binary audit across all 257 hooks
python tools/audit_stereo_hooks.py "<game_dir>\DWORIGINS.exe" "<msvc_dir>\bin\Hostx64\x64\dumpbin.exe"

# Package release ZIP
python tools/package_release.py --version 0.1.0 --asi build/native-stereo/DWOriginsVR.asi
```

## Documentation

*(Technical documentation under `docs/` is currently written in Chinese.)*

- [Architecture & Developer Guide](docs/project-overview.md)
- [Maintenance & Troubleshooting](docs/maintenance-guide.md)
- [Katana Engine Reverse-Engineering Catalog (257 Hooks)](docs/reverse-engineering-catalog.md)
- [Stereo DLSS & Viewport Parity](docs/stereo-dlss-21711288.md) · [Sky & Overhead UI](docs/katana-sky-overhead.md) · [Camera Analysis](docs/katana-camera.md) · [Render Pipeline](docs/katana-render-pipeline.md) · [Native Render Entry](docs/native-render-entry.md)
- [Contributing](CONTRIBUTING.md) · [Third-Party Notices](THIRD-PARTY-NOTICES.md)
