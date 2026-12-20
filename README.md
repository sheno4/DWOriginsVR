# DWOriginsVR

《真三国无双：起源》（*DYNASTY WARRIORS: ORIGINS*）的 Windows x64 **原生同帧双眼 OpenXR VR Mod**。

在保留原版第三人称跟随视角及原有手柄/键鼠操作体验的前提下，通过直接对光荣特库摩自研 **Katana Engine（D3D12）** 进行二进制逆向（共 256 处经静态反汇编审计的挂接点）并扩展原生双视图渲染管线，实现同一帧内的真实立体双目渲染、OpenXR 深度层提交（`XR_KHR_composition_layer_depth`）、6DoF 头部自由观察、全链路头显视锥单位剔除、双目 DLSS 立体超分、3D 世界空间单位头顶 UI 以及 4:3 弧面悬浮透明 HUD。

> **完整文档入口：**
> - **[项目架构与开发文档（docs/project-overview.md）](docs/project-overview.md)** — 系统全景、模块地图、构建测试、安装与排障指南
> - **[维护与故障排查指南（docs/maintenance-guide.md）](docs/maintenance-guide.md)** — 模块边界、现象定位矩阵、实机调试、已知边界与发版 Checklist
> - **[Katana 逆向手册与 256 处 Hook 全景清单（docs/reverse-engineering-catalog.md）](docs/reverse-engineering-catalog.md)** — 引擎内存布局、全局符号、单位剔除逆向、256 处完整 RVA 表与游戏更新迁移手册

## 支持版本

- 目标游戏：Steam App `2384580` / Steam Build `21711288`（`DWORIGINS.exe` 文件版本 `1.0.1.2`）
- 校验 SHA-256：`5B8599854143EF7483B272DFA28F7CAE616ADD6B2A8C31550C8A0C8EB1BD63D9`

## 核心特性

- **原生同帧双目渲染与全链路头显剔除**：基于引擎原生双视图包装图（`0x4C54A89C`）在同一帧调度两套完整战场图（左眼 `slot 0`、右眼 `slot 6`），支持 6DoF 头部跟踪，并打通 `cullCtx` 逐单位裁剪、`CharPrio` 同屏优先级预算、群兵视锥、7 层战场物件与 1024 特效可见性管线，转头环顾四周时单位与场景模型完整渲染且不干扰原版逻辑移动方向。
- **OpenXR 分辨率对齐、双目 DLSS 与深度层提交**：按 OpenXR 运行时推荐单眼分辨率驱动 Katana 内部渲染目标，为右眼分配独立 DLSS Streamline 视口与 64 槽命令快照（自动禁用帧生成），修复关闭 DLSS 后的颜色/深度目标视口对齐；并在运行时支持 `XR_KHR_composition_layer_depth` 时自动协商每眼深度交换链（优先 `D32_FLOAT`），在 `EndScene` 抓帧主场景 3D 深度（兼容 DLSS 开/关与 DRS），经点采样裁剪与精确 Reverse-Z 转换后随 `XrCompositionLayerDepthInfoKHR` 提交，且将 4:3 弧面 HUD 实体深度写入深度层以改善 VDXR SSW / Meta ASW 空间异步重投影（不支持时自动回退纯颜色提交）。
- **左右眼视觉与水面一致性修复**：统一双目天空/大气/体积云采样与风速 UV、同步实时 `StaticNature` `OceanSim` 波浪/涟漪/FFT 与水面投影、打通全管线 6 处点/聚光灯与级联阴影、保护私有反射与体积雾历史、同步 `2x1` UAV `EA2OutputExposureScale` 曝光/`4KCB` 泛光/`LensSimulate` 切场重置，并拦截加载跳过帧上的右眼 `DirectOcclusion` 白屏误清。
- **VR 专属 UI 体系**：`#334` 常驻 HUD 通过黑/灰双底差值抠图还原透明通道并投射到水平世界锁定的 4:3 弧面悬浮圆柱；`#328` 单位头顶血条/外功盾/名称/锁定标记与战区指示以 3D 世界空间公告牌锚定在目标位置；菜单、暂停与全屏界面自动切换至头显前方平面 Quad 层。
- **非 VR 零侵入启动**：默认 `auto` 模式自动探测头显状态（防止冷启动 SteamVR），未连头显或传入 `--novr` 时零 Hook 直接退出，不影响原版平面游玩。

## 快速构建与测试

在 x64 MSVC 环境下运行（需要 CMake ≥ 3.28、Ninja 及 Windows SDK）：

```powershell
# 1. 编译原生同帧双眼 Release 插件（直接输出 DWOriginsVR.asi）
cmake -S . -B build/native-stereo -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build/native-stereo

# 2. 编译并运行 9 组离线单元测试（含 D3D12 WARP 验证）
cmake -S tests -B build/tests -G Ninja `
  -DCMAKE_BUILD_TYPE=Release `
  -DOPENXR_INCLUDE_DIR=build/native-stereo/_deps/openxr-src/include
cmake --build build/tests
ctest --test-dir build/tests --output-on-failure

# 3. 对全部 256 处二进制 Hook 执行静态签名、重叠与内部分支审计
python tools/audit_stereo_hooks.py `
  "<游戏目录>\DWORIGINS.exe" `
  "<MSVC路径>\bin\Hostx64\x64\dumpbin.exe"
```

## 安装与卸载（ZIP 直接分发）

1. 下载并解压 [Ultimate ASI Loader (x64)](https://github.com/ThirteenAG/Ultimate-ASI-Loader/releases/download/v10.1.3/Ultimate-ASI-Loader_x64.zip) 中的 `dinput8.dll` 到游戏根目录（与 `DWORIGINS.exe` 同级）。
2. 将发布包中的 `DWOriginsVR.asi`（或本机编译产物 `build/native-stereo/DWOriginsVR.asi`）复制到同一目录。
3. 先启动 OpenXR 运行时并连接头显，然后正常启动游戏即可自动进入 VR；未连头显时默认零 Hook 平面游玩。
4. 卸载时直接删除游戏目录下的 `DWOriginsVR.asi`、`DWOriginsVR.log`（及没有其他 ASI Mod 共用时的 `dinput8.dll`）即可。

生成直接分发的 ZIP 发布包：

```powershell
python tools/package_release.py --version 0.1.0 `
  --asi build/native-stereo/DWOriginsVR.asi
```

## 启动控制

默认行为为 **`auto`**（无需配置文件）。如需临时覆盖，优先级：**命令行参数 > 环境变量 `DWORIGINSVR_MODE` > 默认 `auto`**。

- 命令行：`--vr`（强制开启）、`--novr` / `--flat`（强制关闭）、`--vr-auto`、`--vr-mode=<auto|on|off>`
- 环境变量：`DWORIGINSVR_MODE=auto|on|off`

## 文档索引

- [项目架构与开发文档](docs/project-overview.md) — 系统全景、模块地图、构建测试、安装与维护规范
- [维护与故障排查指南](docs/maintenance-guide.md) — 模块边界、故障定位速查表、实机调试闭环、已知边界与发版流程
- [Katana 逆向手册与 256 处 Hook 全景清单](docs/reverse-engineering-catalog.md) — 引擎核心结构、全局符号、单位剔除逆向、全部 256 处 RVA 附录与版本迁移手册
- [双目 DLSS 与关升频 UI 对齐](docs/stereo-dlss-21711288.md) — 双目 DLSS 视口/历史隔离与关升频视口校正逆向记录
- [游戏相机静态分析](docs/katana-camera.md) — 相机结构体偏移、矩阵约定与资产解包分析
- [Katana 原版渲染管线逆向记录](docs/katana-render-pipeline.md) — 渲染图、通道与资源绑定逆向细节
- [原生渲染入口](docs/native-render-entry.md) — 原生双视图入口与资产分析
- [双眼天空与单位标记](docs/katana-sky-overhead.md) — 天空/体积云、3D 头顶 UI 与日志字段手册
- [贡献规范](CONTRIBUTING.md) · [第三方开源许可声明](THIRD-PARTY-NOTICES.md)
