# DWOriginsVR

**简体中文** | [English](README.en.md) | [日本語](README.ja.md)

《真三国无双：起源》（*DYNASTY WARRIORS: ORIGINS*）的 Windows x64 **原生同帧双眼 OpenXR VR Mod**。保留原版第三人称跟随视角及手柄/键鼠操控。

## 支持版本

- Steam App `2384580` / Steam Build `21711288`（`DWORIGINS.exe` `1.0.1.2`）
- SHA-256：`5B8599854143EF7483B272DFA28F7CAE616ADD6B2A8C31550C8A0C8EB1BD63D9`

## 核心特性

- **原生同帧双目与 6DoF 观察**：同帧渲染真实左右眼立体画面，完整打通头显视锥与单位剔除，自由转头不影响角色移动方向。
- **高分辨率、双目 DLSS 与深度层**：对齐 OpenXR 推荐单眼分辨率，支持独立双眼 DLSS（自动禁用帧生成），并提交 `XR_KHR_composition_layer_depth` 改善 SSW / ASW 空间重投影。
- **双眼画质一致**：修复左右眼天空、体积云、水面模拟、阴影、点/聚光灯、曝光与切场清屏差异。
- **VR 适配 UI**：常驻 HUD（含士气变化特效）映射至水平世界锁定的 4:3 弧面透明层，单位血条/外功盾/锁定标呈 3D 世界空间显示，菜单与过场自动切为正前方平面层。
- **非 VR 零侵入**：默认 `auto` 模式仅在头显就绪时启用（不会冷启动 SteamVR），未连头显时零 Hook 直接以原版平面运行。

## 安装与卸载

1. 从 [Ultimate ASI Loader (x64)](https://github.com/ThirteenAG/Ultimate-ASI-Loader/releases/download/v10.1.3/Ultimate-ASI-Loader_x64.zip) 解压 `dinput8.dll` 到游戏根目录（`DWORIGINS.exe` 同级）。
2. 将发布的 `DWOriginsVR.asi` 复制到同一目录。
3. 先启动 OpenXR 运行时并连接头显，再正常启动游戏。
4. 卸载：删除游戏目录下的 `DWOriginsVR.asi`、`DWOriginsVR.log`、`DWOriginsVR.prev.log`（无其他 ASI Mod 共用时可一并删除 `dinput8.dll`）。

## 启动选项

优先级：**命令行参数 > 环境变量 `DWORIGINSVR_MODE` > 默认 `auto`**（无需配置文件）。

- 命令行：`--vr`（强制开启）、`--novr` / `--flat`（强制关闭）、`--vr-auto`、`--vr-mode=<auto|on|off>`
- 环境变量：`DWORIGINSVR_MODE=auto|on|off`

## 构建与测试

环境要求：Windows x64 MSVC、CMake ≥ 3.28、Ninja、Windows SDK。

```powershell
# 编译 Release 插件（输出 build/native-stereo/DWOriginsVR.asi）
cmake -S . -B build/native-stereo -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build/native-stereo

# 编译并运行 9 组离线测试（含 D3D12 WARP 验证）
cmake -S tests -B build/tests -G Ninja -DCMAKE_BUILD_TYPE=Release `
  -DOPENXR_INCLUDE_DIR=build/native-stereo/_deps/openxr-src/include
cmake --build build/tests
ctest --test-dir build/tests --output-on-failure

# 静态审计全部 257 处 Hook
python tools/audit_stereo_hooks.py "<游戏目录>\DWORIGINS.exe" "<MSVC路径>\bin\Hostx64\x64\dumpbin.exe"

# 打包发布 ZIP
python tools/package_release.py --version 0.1.0 --asi build/native-stereo/DWOriginsVR.asi
```

## 文档

- [项目架构与开发文档](docs/project-overview.md)
- [维护与故障排查指南](docs/maintenance-guide.md)
- [Katana 逆向手册与 257 处 Hook 清单](docs/reverse-engineering-catalog.md)
- [双目 DLSS 与视口对齐](docs/stereo-dlss-21711288.md) · [天空与头顶 UI](docs/katana-sky-overhead.md) · [相机分析](docs/katana-camera.md) · [渲染管线](docs/katana-render-pipeline.md) · [原生渲染入口](docs/native-render-entry.md)
- [贡献规范](CONTRIBUTING.md) · [第三方开源许可声明](THIRD-PARTY-NOTICES.md)
