<div align="center">

# DWOriginsVR

**《真三国无双：起源》(*DYNASTY WARRIORS: ORIGINS*) 原生同帧双眼 OpenXR VR Mod**

**简体中文** · [English](README.en.md) · [日本語](README.ja.md)

<p>
  <img src="https://img.shields.io/badge/Platform-Windows%20x64-0078D6?style=flat-square" alt="Platform" />
  <img src="https://img.shields.io/badge/Graphics-DirectX%2012-107C10?style=flat-square" alt="DirectX 12" />
  <img src="https://img.shields.io/badge/VR-OpenXR%201.1-6F42C1?style=flat-square" alt="OpenXR" />
  <img src="https://img.shields.io/badge/Steam%20Build-21711288-1B2838?style=flat-square" alt="Steam Build 21711288" />
  <img src="https://img.shields.io/badge/C%2B%2B-20-00599C?style=flat-square" alt="C++20" />
  <a href="LICENSE"><img src="https://img.shields.io/badge/License-GPLv3-blue?style=flat-square" alt="License: GPLv3" /></a>
</p>

保留原版第三人称跟随视角与手柄 / 键鼠操控，基于 Katana Engine 原生双视图管线实现同帧真实立体 VR。

</div>

---

## 核心特性

| 维度 | 说明 |
| --- | --- |
| **原生同帧双目 & 6DoF** | 同一帧内渲染真实左右眼立体画面，完整打通头显视锥与单位剔除，自由转头不影响角色移动方向 |
| **高分辨率 / 双目 DLSS / 深度层** | 对齐 OpenXR 推荐单眼分辨率，支持独立双眼 DLSS（自动禁用帧生成），并提交 `XR_KHR_composition_layer_depth` 改善 SSW / ASW 重投影 |
| **双眼画质一致** | 统一左右眼天空、体积云、水面模拟、阴影、点/聚光灯、曝光与切场清屏表现 |
| **VR 适配 UI** | 常驻 HUD（含士气变化特效）映射至世界锁定 4:3 弧面透明层，单位血条/外功盾/锁定标呈 3D 空间显示，菜单与过场切为正前方平面层 |
| **非 VR 零侵入** | 默认 `auto` 模式仅在头显就绪时启用（不冷启动 SteamVR），未连头显时零 Hook 直接以原版平面运行 |

---

## 支持版本

| 项目 | 基线 |
| --- | --- |
| **游戏版本** | Steam App `2384580` / Steam Build `21711288`（`DWORIGINS.exe` `1.0.1.2`） |
| **校验 SHA-256** | `5B8599854143EF7483B272DFA28F7CAE616ADD6B2A8C31550C8A0C8EB1BD63D9` |

> [!NOTE]
> 启动时会对各挂接点逐一校验精确字节签名；若后续官方更新导致二进制签名变化，插件会安全跳过不匹配项或回落原版平面模式，不会盲写内存导致崩溃。

---

## 安装与使用

1. 从 [Releases](https://github.com/sheno4/DWOriginsVR/releases) 下载发布压缩包（`DWOriginsVR-<版本>.zip`，内置 `DWOriginsVR.asi`、`dinput8.dll`、`LICENSE` 与 `README.txt`），直接将 `DWOriginsVR.asi` 与 `dinput8.dll` 解压到游戏根目录（与 `DWORIGINS.exe` 同级）。
2. 先启动 OpenXR 运行时（VDXR / SteamVR / Meta Link 等）并连接头显，然后正常启动游戏即可自动进入 VR。

> [!TIP]
> - **升级**：直接覆盖同名 `DWOriginsVR.asi` 即可；若自行从源码编译，可从 [Ultimate ASI Loader (x64)](https://github.com/ThirteenAG/Ultimate-ASI-Loader/releases/download/v10.1.3/Ultimate-ASI-Loader_x64.zip) 获取 `dinput8.dll`。
> - **卸载**：删除游戏目录下的 `DWOriginsVR.asi`、`DWOriginsVR.log`、`DWOriginsVR.prev.log`（无其他 ASI Mod 共用时可一并删除 `dinput8.dll`）。

---

## 启动选项

无需配置文件，优先级：**命令行参数 > 环境变量 `DWORIGINSVR_MODE` > 默认 `auto`**。

| 方式 | 可选值 | 作用 |
| --- | --- | --- |
| **命令行** | `--vr` / `--vr-mode=on` | 强制开启 VR |
| **命令行** | `--novr` / `--flat` / `--vr-mode=off` | 强制关闭 VR（零 Hook 平面运行） |
| **命令行** | `--vr-auto` / `--vr-mode=auto` | 自动探测头显（默认） |
| **环境变量** | `DWORIGINSVR_MODE=auto\|on\|off` | 与命令行对应 |
| **性能 / 兼容开关** | `--vr-no-depth` / `DWORIGINSVR_DEPTH=off` | 关闭 OpenXR 深度层采集与提交（不需要 SSW/ASW 时可减负） |
| **性能 / 兼容开关** | `--vr-hud-shader` / `DWORIGINSVR_HUD_LAYER=shader` | 强制使用逐眼着色器合成曲面 HUD（默认在运行时支持 `XR_KHR_composition_layer_cylinder` 时优先原生圆柱 HUD 层，不支持时回退着色器） |
| **性能 / 兼容开关** | `--vr-per-eye-shadows` / `DWORIGINSVR_SHARED_SHADOWS=off` | 禁用太阳定向光 CSM 阴影共享，回退为逐眼重建（默认仅共享太阳光 CSM 以保持静态阴影缓存并消除细栅栏阴影闪烁，子光与局部点/聚光灯阴影始终逐眼渲染） |

---

## 构建与测试

<details>
<summary>展开查看开发者构建、单元测试、Hook 审计与打包命令（Windows x64 MSVC / CMake ≥ 3.28 / Ninja）</summary>

```powershell
# 1. 编译 Release 插件（输出 build/native-stereo/DWOriginsVR.asi）
cmake -S . -B build/native-stereo -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build/native-stereo

# 2. 编译并运行 10 组离线测试（含 D3D12 WARP 像素验证）
cmake -S tests -B build/tests -G Ninja -DCMAKE_BUILD_TYPE=Release `
  -DOPENXR_INCLUDE_DIR=build/native-stereo/_deps/openxr-src/include
cmake --build build/tests
ctest --test-dir build/tests --output-on-failure

# 3. 静态审计全部 339 处 Hook（签名、间距、内部分支）
python tools/audit_stereo_hooks.py "<游戏目录>\DWORIGINS.exe" "<MSVC路径>\bin\Hostx64\x64\dumpbin.exe"

# 4. 打包直接分发的 ZIP
python tools/package_release.py --version 1.1.0 --asi build/native-stereo/DWOriginsVR.asi --asi-loader "<路径>\dinput8.dll"
```

</details>

---

## 文档

| 文档 | 内容 |
| --- | --- |
| [项目架构与开发文档](docs/project-overview.md) | 架构图、模块地图、构建与环境变量说明 |
| [维护与故障排查指南](docs/maintenance-guide.md) | 现象定位矩阵、日志指标解读与发版流程 |
| [Katana 逆向手册与 339 处 Hook 清单](docs/reverse-engineering-catalog.md) | 引擎内存布局、全部 339 处 RVA 表与版本迁移手册 |
| 专项记录 | [双目 DLSS 与视口对齐](docs/stereo-dlss-21711288.md) · [天空与头顶 UI](docs/katana-sky-overhead.md) · [相机分析](docs/katana-camera.md) · [渲染管线](docs/katana-render-pipeline.md) · [原生渲染入口](docs/native-render-entry.md) |

---

## 开源协议

本项目基于 **[GNU General Public License v3.0 (GPLv3)](LICENSE)** 开源；衍生作品与分发须遵守 GPLv3 条款并保留源代码开源义务。第三方依赖许可声明见 [THIRD-PARTY-NOTICES.md](THIRD-PARTY-NOTICES.md)。

---

<div align="center">

[GPL-3.0 开源协议](LICENSE) · [第三方开源许可声明](THIRD-PARTY-NOTICES.md)

</div>
