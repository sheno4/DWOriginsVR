# DWOriginsVR

《真三国无双：起源》的 Windows x64 OpenXR Mod 项目。目标是在原版第三人称跟随镜头上叠加 6DoF 头部观察，让游戏分别绘制左右眼。移动、镜头环绕、锁定、战斗、菜单继续由游戏读取原来的手柄和键鼠。

## 当前进度

同帧双眼仍在开发。已从游戏目录移除交替眼开发模块。支持的调查对象为 Steam Build `21711288`，对应 `DWORIGINS.exe` 文件版本 `1.0.1.2`。模块按可执行文件 SHA-256 验证这个构建。

- DXGI 接入用于识别游戏的 Direct3D 12 交换链和实际提交队列。OpenXR 会话复用该设备与队列，读取预测显示时刻的头部姿态、双眼姿态和视场角。
- 已定位战场主视图的构造、剔除视锥和后处理读取位置。桌面诊断自动记录渲染视图及 DXGI 呈现时间线。
- 实验版在原生视图构造前合成每眼相机，让游戏在相邻帧轮流绘制左右眼。已通过编译和离线矩阵验证，也已在实机确认 OpenXR 接受两眼投影层。用户反馈闪烁和双眼错位，同一游戏时刻的双眼绘制尚未实现。
- 同帧开发模块从同一提交包匹配两个原生视图，在各眼场景颜色写入之后记录独立的 D3D12 拷贝。只有两次拷贝都提交到 OpenXR 使用的队列，才会发布这一帧的眼对。
- 同帧开发版利用原生双视图节点调度两个原版战场图实例。左右眼使用主视图槽位 0 和 6，分别捕获战场合成后的颜色。游戏内画面及共享时序资源仍待验证。相关入口见 [原生渲染入口](docs/native-render-entry.md)。

相机结构、地址和单次日志采集范围见 [游戏相机静态分析](docs/katana-camera.md)。

## 构建

在 x64 Visual Studio Developer PowerShell 中运行。需要 CMake 3.28 或更新版本和 Windows SDK，首次配置会下载固定版本的依赖。

```powershell
cmake -S . -B build -A x64
cmake --build build --config Release --target DWOriginsVR
```

默认 Visual Studio 生成器输出 `build/Release/DWOriginsVR.asi`。默认构建使用桌面诊断模式，模块入口兼容调用 `InitializeASI` 的 Ultimate ASI Loader。仅在验证 OpenXR 接入时启用配置项 `DWORIGINSVR_ENABLE_OPENXR_DIAGNOSTICS`。桌面诊断也会尝试观测注入前已创建的 DX12 交换链。OpenXR 会话要求捕获该交换链的真实提交队列。

## 实验双眼版本

构建时用 `-DDWORIGINSVR_NATIVE_STEREO_DEVELOPMENT=ON` 编译同帧开发模块，输出 `DWOriginsVR.native-dev.dll`。模块在原生双视图节点创建子图时选择原版战场图。加上 `-DDWORIGINSVR_SELECT_STOCK_STEREO=ON` 可让战场任务自动进入该双视图节点。也可在开发进程加载渲染图前设置 `DWORIGINSVR_STOCK_STEREO=1`。该路径用于 SDR、原生渲染比例的战斗画面验证。

主菜单、暂停、战前简报和已识别的设置页面会把原版最终画面放在头显正前方，保留游戏画面的宽高比。全屏界面结束后继续使用原生双眼路径。游戏照常读取键鼠或普通手柄，战斗常驻 HUD 的独立合成仍待接入。已安装时，连接头显并启动 OpenXR 运行时，再按平时的方式启动游戏。 [OpenXR 平面合成规范](https://github.com/KhronosGroup/OpenXR-Docs/blob/main/specification/sources/chapters/rendering.adoc#quad-layer-composition)

构建时用 `-DDWORIGINSVR_EXPERIMENTAL_STEREO=ON` 保留交替眼研究路径，输出文件为 `DWOriginsVR.afr-dev.dll`，与 ASI Loader 自动加载的模块区分。默认世界比例为每米 100 游戏单位，可用 `DWORIGINSVR_KATANA_UNITS_PER_METRE` 调整，比例仍待实机校准。

实验路径通过引擎提交的命令列表取得 DIRECT 队列，并在 Present 前核对当前缓冲区与设备。相机注册、矩阵读取和游戏帧一致时复制眼图。每只眼的提交尺寸取自当前 OpenXR 运行时的推荐值，游戏缓冲区仍由原版画质和分辨率设置决定。尺寸或 SDR 像素格式不同时，在 GPU 上进行缩放或转换。[Khronos OpenXR 渲染示例](https://github.com/KhronosGroup/OpenXR-SDK-Source/blob/main/src/tests/hello_xr/openxr_program.cpp)

左右眼取同一次头部采样和相邻的游戏帧，整组完成后才发布。短暂漏帧期间使用上一组有效眼图。实机已跑通提交，但早期交替眼版本出现明显闪烁和左右画面错位，同一游戏时刻的双眼绘制仍待完成。

## 桌面相机采样

用显示器正常启动游戏，读档并进入一场战斗。战斗中用原有操作左右转几次镜头。诊断在游戏进程内自动采样，日志 `DWOriginsVR.log` 随运行写在模块旁边。场景判断使用视图索引、矩阵变化和呈现时间线交叉核对。呈现记录给出帧边界，确认战场主视图还要追踪世界几何到最终画面的渲染路径。

## 实现参考

- Khronos 的 D3D12 示例用于核对设备绑定、交换链资源状态和帧生命周期。项目固定 OpenXR SDK 1.1.65，采用静态加载器。[OpenXR SDK](https://github.com/KhronosGroup/OpenXR-SDK/tree/release-1.1.65) · [D3D12 示例](https://github.com/KhronosGroup/OpenXR-SDK-Source/blob/main/src/tests/hello_xr/graphicsplugin_d3d12.cpp)
- 使用 MinHook 1.3.4 处理 Windows x64 函数挂钩。Ultimate ASI Loader 的插件入口，以及同游戏的分辨率修复项目，提供了进程内加载的参考。[MinHook](https://github.com/TsudaKageyu/minhook/tree/v1.3.4) · [Ultimate ASI Loader](https://github.com/ThirteenAG/Ultimate-ASI-Loader#writing-plugins) · [同游戏分辨率 Mod](https://github.com/TLin-Y/SteamAnyAspectRatioMods/tree/main/Dynasty%20Warriors%20Origins)
- 仅实验版通过 SafetyHook 0.7.0 读取已校验的构造调用现场，使用构造器原本收到的帧内相机副本。[SafetyHook](https://github.com/cursey/safetyhook/tree/v0.7.0)
- REFramework 的交替眼实现、Cyberpunk VR Port 的引擎视图，以及 Halo MCC VR 的构建校验，提供了三种可比的实现。各项目的相机入口依赖各自引擎。SpidyVR 的公开开发记录提供了从数值相机观测到独立双眼渲染的调查顺序。[REFramework](https://github.com/praydog/REFramework) · [Cyberpunk VR Port](https://github.com/dariulone/cyberpunk-vr-port) · [Halo MCC VR](https://github.com/RyanCraighead/Halo-MCC-VR-xr) · [SpidyVR](https://github.com/IlyaMez/SpidyVR/blob/main/docs/MILESTONE-1.md)
