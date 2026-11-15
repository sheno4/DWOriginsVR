# DWOriginsVR

《真三国无双：起源》的 Windows x64 OpenXR Mod 项目。目标是在原版第三人称跟随镜头上叠加 6DoF 头部观察，让游戏分别绘制左右眼。移动、镜头环绕、锁定、战斗、菜单继续由游戏读取原来的手柄和键鼠。

## 当前进度

首个提交是渲染和相机诊断原型。支持的调查对象为 Steam Build `21711288`，对应 `DWORIGINS.exe` 文件版本 `1.0.1.2`。模块按可执行文件 SHA-256 验证这个构建。

- DXGI 接入用于识别游戏的 Direct3D 12 交换链和实际提交队列。OpenXR 会话复用该设备与队列，读取预测显示时刻的头部姿态、双眼姿态和视场角。
- 已在此构建的后处理中定位原生视投影矩阵的读取点。桌面诊断按场景记录视图、投影、视投影、近远裁剪面和视场角。战场主相机的写入点、剔除视锥和左右眼独立渲染入口仍在调查。
- 交替眼原型的提交代码要求两眼各有实际渲染结果，分别保存对应的姿态和投影。接上原生相机后仍需核对画面与姿态是否属于同一帧，以及大军团场景的可用帧率。双眼同帧渲染需要进一步确定引擎允许重复执行的渲染阶段。

相机结构、地址和单次日志采集范围见 [游戏相机静态分析](docs/katana-camera.md)。

## 构建

在 x64 Visual Studio Developer PowerShell 中运行。需要 CMake 3.28 或更新版本和 Windows SDK，首次配置会下载固定版本的依赖。

```powershell
cmake -S . -B build -A x64
cmake --build build --config Release --target DWOriginsVR
```

默认 Visual Studio 生成器输出 `build/Release/DWOriginsVR.asi`。默认构建只运行桌面相机诊断，模块入口兼容调用 `InitializeASI` 的 Ultimate ASI Loader。仅在验证 OpenXR 接入时启用配置项 `DWORIGINSVR_ENABLE_OPENXR_DIAGNOSTICS`。该模式仍需确认加载器在游戏创建第一条 DXGI 交换链前执行了入口。

## 桌面相机采样

游戏窗口位于前台时，按键会启动对应采样窗口。按一次后等该窗口结束，再切换到下个场景。

| 场景 | 按键 | 时间 |
| --- | --- | --- |
| 主菜单完全显示后 | F6 | 4 秒 |
| 大世界可操作时 | F7 | 12 秒 |
| 战斗开场结束后 | F8 | 18 秒 |

主菜单静置。大世界先停几秒，再转一次游戏镜头。战斗里先静置，再把游戏镜头向左、向右各转一次，每次转完停约 5 秒。日志 `DWOriginsVR.log` 写在模块旁边，记录每次采样的场景名、起止和样本数。

## 实现参考

- Khronos 的 D3D12 示例用于核对设备绑定、交换链资源状态和帧生命周期。项目固定 OpenXR SDK 1.1.65，采用静态加载器。[OpenXR SDK](https://github.com/KhronosGroup/OpenXR-SDK/tree/release-1.1.65) · [D3D12 示例](https://github.com/KhronosGroup/OpenXR-SDK-Source/blob/main/src/tests/hello_xr/graphicsplugin_d3d12.cpp)
- 使用 MinHook 1.3.4 处理 Windows x64 函数挂钩。Ultimate ASI Loader 的插件入口，以及同游戏的分辨率修复项目，提供了进程内加载的参考。[MinHook](https://github.com/TsudaKageyu/minhook/tree/v1.3.4) · [Ultimate ASI Loader](https://github.com/ThirteenAG/Ultimate-ASI-Loader#writing-plugins) · [同游戏分辨率 Mod](https://github.com/TLin-Y/SteamAnyAspectRatioMods/tree/main/Dynasty%20Warriors%20Origins)
- REFramework 的交替眼实现、Cyberpunk VR Port 的引擎视图，以及 Halo MCC VR 的构建校验，提供了三种可比的实现。各项目的相机入口依赖各自引擎。SpidyVR 的公开开发记录提供了从数值相机观测到独立双眼渲染的调查顺序。[REFramework](https://github.com/praydog/REFramework) · [Cyberpunk VR Port](https://github.com/dariulone/cyberpunk-vr-port) · [Halo MCC VR](https://github.com/RyanCraighead/Halo-MCC-VR-xr) · [SpidyVR](https://github.com/IlyaMez/SpidyVR/blob/main/docs/MILESTONE-1.md)
