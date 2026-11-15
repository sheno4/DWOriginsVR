# DWOriginsVR

《真三国无双：起源》的 Windows x64 OpenXR Mod 项目。目标是在原版第三人称跟随镜头上叠加 6DoF 头部观察，让游戏分别绘制左右眼。移动、镜头环绕、锁定、战斗、菜单继续由游戏读取原来的手柄和键鼠。

## 当前进度

首个提交是渲染和相机诊断原型。支持的调查对象为 Steam Build `21711288`，对应 `DWORIGINS.exe` 文件版本 `1.0.1.2`。模块按可执行文件 SHA-256 验证这个构建。

- DXGI 接入用于识别游戏的 Direct3D 12 交换链和实际提交队列。OpenXR 会话复用该设备与队列，读取预测显示时刻的头部姿态、双眼姿态和视场角。
- 已在此构建的后处理中定位原生视投影矩阵的读取点。桌面诊断自动记录可观测的渲染视图及 DXGI 呈现时间线。战场主视图与世界几何绘制的关系、剔除视锥和左右眼独立绘制入口仍在调查。
- 实验版在原生视图构造前合成每眼相机，让游戏在相邻帧轮流绘制左右眼。已通过编译和离线矩阵验证。游戏内实际双眼提交、帧对应关系和战场舒适性仍需头显验证。

相机结构、地址和单次日志采集范围见 [游戏相机静态分析](docs/katana-camera.md)。

## 构建

在 x64 Visual Studio Developer PowerShell 中运行。需要 CMake 3.28 或更新版本和 Windows SDK，首次配置会下载固定版本的依赖。

```powershell
cmake -S . -B build -A x64
cmake --build build --config Release --target DWOriginsVR
```

默认 Visual Studio 生成器输出 `build/Release/DWOriginsVR.asi`。默认构建使用桌面诊断模式，模块入口兼容调用 `InitializeASI` 的 Ultimate ASI Loader。仅在验证 OpenXR 接入时启用配置项 `DWORIGINSVR_ENABLE_OPENXR_DIAGNOSTICS`。桌面诊断也会尝试观测注入前已创建的 DX12 交换链。OpenXR 会话要求捕获该交换链的真实提交队列。

## 实验双眼版本

构建时用 `-DDWORIGINSVR_EXPERIMENTAL_STEREO=ON` 开启交替眼路径。默认世界比例为每米 100 游戏单位，可用 `DWORIGINSVR_KATANA_UNITS_PER_METRE` 调整，比例仍待实机校准。首测可以关闭帧生成，避免桌面镜像对交替的左右眼做插帧。

实验路径只为相机注册和后续取用均匹配的帧提交眼图，并在引擎的 Present 入口使用已验证的游戏 DIRECT 队列和原始渲染缓冲区。AMD 交换链代理的桌面输出由其内部呈现队列处理，实验路径取用代理交给游戏的原始缓冲区。源格式与 OpenXR 交换链不同时，支持将 SDR 游戏画面转换到兼容的 OpenXR 格式。两只眼的有效交替画面齐备后才提交 OpenXR 投影层。游戏继续读取原版手柄和键鼠。[AMD 交换链的游戏缓冲区实现](https://github.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK/blob/v1.1.3/sdk/src/backends/dx12/FrameInterpolationSwapchain/FrameInterpolationSwapchainDX12.cpp#L1520-L1540)

## 桌面相机采样

用显示器正常启动游戏，读档并进入一场战斗。战斗中用原有操作左右转几次镜头。诊断在游戏进程内自动采样，日志 `DWOriginsVR.log` 随运行写在模块旁边。场景判断使用视图索引、矩阵变化和呈现时间线交叉核对。呈现记录给出帧边界，确认战场主视图还要追踪世界几何到最终画面的渲染路径。

## 实现参考

- Khronos 的 D3D12 示例用于核对设备绑定、交换链资源状态和帧生命周期。项目固定 OpenXR SDK 1.1.65，采用静态加载器。[OpenXR SDK](https://github.com/KhronosGroup/OpenXR-SDK/tree/release-1.1.65) · [D3D12 示例](https://github.com/KhronosGroup/OpenXR-SDK-Source/blob/main/src/tests/hello_xr/graphicsplugin_d3d12.cpp)
- 使用 MinHook 1.3.4 处理 Windows x64 函数挂钩。Ultimate ASI Loader 的插件入口，以及同游戏的分辨率修复项目，提供了进程内加载的参考。[MinHook](https://github.com/TsudaKageyu/minhook/tree/v1.3.4) · [Ultimate ASI Loader](https://github.com/ThirteenAG/Ultimate-ASI-Loader#writing-plugins) · [同游戏分辨率 Mod](https://github.com/TLin-Y/SteamAnyAspectRatioMods/tree/main/Dynasty%20Warriors%20Origins)
- 仅实验版通过 SafetyHook 0.7.0 读取已校验的构造调用现场，使用构造器原本收到的帧内相机副本。[SafetyHook](https://github.com/cursey/safetyhook/tree/v0.7.0)
- REFramework 的交替眼实现、Cyberpunk VR Port 的引擎视图，以及 Halo MCC VR 的构建校验，提供了三种可比的实现。各项目的相机入口依赖各自引擎。SpidyVR 的公开开发记录提供了从数值相机观测到独立双眼渲染的调查顺序。[REFramework](https://github.com/praydog/REFramework) · [Cyberpunk VR Port](https://github.com/dariulone/cyberpunk-vr-port) · [Halo MCC VR](https://github.com/RyanCraighead/Halo-MCC-VR-xr) · [SpidyVR](https://github.com/IlyaMez/SpidyVR/blob/main/docs/MILESTONE-1.md)
