# DWOriginsVR 项目架构与开发文档

`DWOriginsVR` 是面向《真三国无双：起源》（*DYNASTY WARRIORS: ORIGINS*）的 Windows x64 **原生同帧双眼 OpenXR VR Mod**。

该项目完全基于对光荣特库摩自研 **Katana Engine（Direct3D 12）** 可执行文件 `DWORIGINS.exe` 的深度二进制逆向工程实现——不依赖 UEVR 等外部通用注入框架，而是通过 325 处经静态反汇编校验的二进制挂接点，直接扩展引擎原生双视图渲染管线，实现同一帧内的真实立体双目渲染、OpenXR 深度层（`XR_KHR_composition_layer_depth`）与原生 4:3 圆柱 HUD 合成层（`XR_KHR_composition_layer_cylinder`）、6DoF 头部自由观察、全链路头显视锥单位剔除、太阳定向光 CSM 阴影共享与世界空间静态阴影缓存、天空预计算与水面 GPU FFT 只读共享、双目 DLSS 立体超分、3D 世界空间单位头顶 UI 以及 4:3 弧面悬浮透明 HUD。

> **核心定位与交互方式**
> - 保持原版第三人称跟随视角 + **6DoF 头部自由观察**（头显平移与旋转直接驱动左右眼相机、全场景与全单位视野剔除）。
> - 操作方式完全沿用原版手柄或键鼠（移动、视角环绕、锁定、战斗、菜单），不强行接管体感控制器，逻辑移动方向不受转头干扰。
> - **非 VR 游玩零侵入**：默认 `auto` 启动模式在未连接头显时零 Hook 直接退出，不影响原版平面游玩与 DLSS 帧生成。
> - **免配置 ZIP 一键解压即玩**：Release 压缩包内置 `DWOriginsVR.asi`、`dinput8.dll`（Ultimate ASI Loader x64）与离线安装/许可文档 `README.txt`，直接解压到 `DWORIGINS.exe` 同目录即可，无需额外配置文件或安装器。

---

## 1. 目标游戏版本与依赖基线

| 项目 | 规格 |
| --- | --- |
| 目标游戏 | 《真三国无双：起源》Steam App `2384580` / Steam Build `21711288` |
| 可执行文件 | `DWORIGINS.exe`，文件版本 `1.0.1.2`，大小 `66,051,064` 字节 |
| 校验 SHA-256 | `5B8599854143EF7483B272DFA28F7CAE616ADD6B2A8C31550C8A0C8EB1BD63D9` |
| 编译环境 | Windows x64、MSVC（C++20、`/MT` 静态 CRT）、CMake ≥ 3.28、Ninja |
| 核心插件依赖（固定版本） | OpenXR SDK `1.1.65`（静态加载器）、MinHook `1.3.4`、SafetyHook `0.7.0` |
| 加载方式 | 导出 `InitializeASI()`，配合 ThirteenAG Ultimate ASI Loader x64（`dinput8.dll`）加载游戏目录 `DWOriginsVR.asi` |

入口安全校验位于 `src/game_build.cpp`：模块启动时先校验进程名与 `DWORIGINS.exe` 的精确文件长度与 SHA-256，防止游戏版本更新后向错误 RVA 写入补丁。

---

## 2. 系统总体架构

### 2.1 VR 运行时插件帧数据流

```mermaid
flowchart TD
    A["InitializeASI (src/mod.cpp)"] --> B["Build SHA-256 校验 (game_build.cpp) + 启动模式判定 (vr_launch_mode.cpp)"]
    B -->|未激活 VR / 非目标构建| Z["直接返回（平面游玩零 Hook / 零开销）"]
    B -->|激活 VR| C["安装 325 处校验挂接点（MinHook / SafetyHook）"]
    C --> D["DXGI 与 Present 队列接管<br/>dxgi_hooks.cpp / katana_present_source.cpp"]
    D --> E["OpenXR 会话、推荐单眼分辨率与帧同步<br/>xr_session.cpp / katana_xr_resolution.cpp / native_stereo_session.cpp"]
    E --> F["预测显示时刻采样 6DoF 位姿与双目非对称视锥"]
    F --> G["原生双视图相机生产 + 头显全链路单位剔除<br/>katana_native_views.cpp / katana_scene_registration.cpp / katana_head_culling.cpp / katana_view_handoff.cpp"]
    G --> H["Katana 原生双视图封装图 0x4C54A89C<br/>katana_stock_stereo.cpp / katana_eye_graph.cpp"]
    H --> I["左眼 slot 0 完整渲染管线（DLSS VP0）"]
    H --> J["右眼 slot 6 完整渲染管线<br/>私有 RT / DLSS VP1 / 天空云与 OceanSim 水面同步 / 点光阴影 / EA2 曝光一致"]
    I --> K["纯场景眼图与主深度采集 + 视口/裁剪校验<br/>katana_eye_capture.cpp / katana_ui_viewport.hpp"]
    J --> K
    H --> L["#328 3D 世界空间头顶 UI + #334 黑/灰双底 HUD 抠图<br/>katana_stereo_ui.cpp / katana_stereo_ui_overhead.cpp / katana_stereo_ui_packets.cpp / katana_stereo_ui_ssl.cpp"]
    K --> M["OpenXR 颜色+深度层合成提交<br/>xr_session_transfer.cpp / xr_blit.cpp / xr_depth_blit.cpp / xr_curved_hud.cpp"]
    L --> M
    M --> N["头显显示：立体 Projection+Depth 层 + 4:3 弧面悬浮 HUD（菜单自动切平面 Quad 层）"]
```

### 2.2 逆向与工程硬约束

1. **真·同帧双眼架构**：利用引擎自带的双视图包装图 `0x4C54A89C`，将其子图实例化为两套完整的原版战场渲染图（`slot 0` 左眼、`slot 6` 右眼），在同一游戏帧、同一逻辑快照下完成双眼几何、阴影、光照、体积雾、水面、特效、后处理与合成。
2. **根因级视觉一致性**：不通过暴力关特效或复制单眼画面掩盖问题；逐一逆向并修复副视图槽位门控、共享全局静态缓存、历史矩阵污染、水体模拟双次推进与目标清屏隔离。
3. **静态 Hook 安全门禁**：所有挂接点必须通过 `tools/audit_stereo_hooks.py` 校验——目标 EXE SHA-256 精确匹配、字节签名完全一致、相邻挂接点间距 ≥ 14 字节、`[rva+1, rva+13]` 补丁区间内零直接跳转/调用落地目标。

---

## 3. 核心子系统详解

### 3.1 启动模式与平面游玩零侵入（`vr_launch_mode.cpp`）

在 `InitializeASI()` 最早阶段完成启动判定，优先级由高到低：

1. **命令行参数**：`--vr` / `-vr` / `--enable-vr` / `/vr` / `--vr-mode=on`（强制开启）；`--novr` / `-novr` / `--flat` / `-flat` / `--disable-vr` / `/novr` / `--vr-mode=off`（强制关闭）；`--vr-auto` / `--vr-mode=auto`（自动）。
2. **环境变量**：`DWORIGINSVR_MODE`（`auto` / `on` / `off` 及常见布尔/别名）。
3. **默认值**：`auto`（无需配置文件）。

`auto` 模式下会先读取系统 OpenXR `ActiveRuntime` 并检查 `vrserver.exe` 进程，防止平面启动游戏时意外冷启动 SteamVR；未检测到就绪头显时零 Hook 直接返回。

### 3.2 OpenXR 会话、推荐分辨率与关升频视口对齐

- **设备与队列复用**（`dxgi_hooks.cpp`、`katana_present_source.cpp`、`xr_session.cpp`）：识别游戏真实的 D3D12 DIRECT 队列与 `IDXGISwapChain3`，在同一设备与队列上建立纯同帧立体 OpenXR 会话。
- **推荐分辨率同步**（`katana_xr_resolution.cpp`）：按 OpenXR 运行时推荐单眼分辨率（640～8192）驱动 Katana 内部渲染目标与 `HdrOutput` 离屏尺寸，在 `0xCC337A` 纠正桌面预设覆盖，并在升频适配器输出/输入失配时触发刷新重试。
- **关 DLSS/升频后的 UI 视口一致性**（`katana_ui_viewport.hpp`、`katana_stereo_ui.cpp`）：关闭 DLSS 时引擎深度表面按 `max(desktop, internal)` 分配，可能高于颜色表面；通过显式按当前绑定颜色目标设置完整视口与裁剪矩形、关闭裁剪并复读校验，彻底消除关 DLSS 时的 UI 上下大错位（详见 [docs/stereo-dlss-21711288.md](stereo-dlss-21711288.md)）。
- **场景态自适应提交与 OpenXR 深度层（`XR_KHR_composition_layer_depth`）**（`native_stereo_session.cpp`、`katana_menu_state.cpp`、`xr_session_transfer.cpp`、`xr_blit.cpp`、`xr_depth_blit.cpp`）：战斗与大地图提交双目立体 Projection 层 + 4:3 弧面透明 HUD；当运行时支持 `XR_KHR_composition_layer_depth` 时自动协商每眼深度交换链（优先 `D32_FLOAT`），在 `EndScene::Execute (0x1FD718A)` 退栈前抓帧主 3D 场景深度 `0xE13DDB4F`（DLSS 开/关及 DRS 均适用），通过 `XrDepthBlit` 点采样裁剪并将 Katana 有限 Reverse-Z 精确转换为标准前向深度（`1 - z_rev == z_std`），再由 `XrCurvedHud` Pass 3 将可见 4:3 HUD 圆柱深度写入深度层（全 FOV 淡出与透明间隙保持 3D 场景深度），附带每眼米制 `nearZ`/`farZ` 以 `XrCompositionLayerDepthInfoKHR` 提交供 VDXR SSW / Meta ASW 空间重投影使用（运行时不支持或单帧抓帧失败时无缝回退纯颜色提交）；主菜单、暂停、过场与设置界面自动切为头显前方平面 Quad 层，并仅在显式场景切换或长期停滞后更新锚点（菜单页签切换不重置水平朝向）。

### 3.3 双目相机、时间历史与全链路头显单位剔除

- **双目投影与按眼历史隔离**（`katana_stereo_camera.cpp`、`katana_native_views.cpp`、`katana_view_handoff.cpp`）：
  - 基于 OpenXR 预测位姿构建左右眼对称外接反向深度投影（默认 `100.0` 游戏单位/米），由 `XrBlit` 裁剪至每眼精确非对称 OpenXR 视锥。
  - `KatanaCommittedCameraHistory` 按眼保存上一真正提交帧相机，并在认领和写回阶段同步写入 `package+0x950/+0x3350` 与场景历史槽，保留 `package+0x25E` 丢模拟帧补偿字节供蒙皮使用，避免运动矢量鬼影与转头拖影。
- **全链路头显视锥与单位剔除**（`katana_head_culling.cpp`，完整逆向见 [docs/reverse-engineering-catalog.md](reverse-engineering-catalog.md) 第 3 节）：
  - **逐单位模型剔除上下文 `cullCtx`**：在 `0x1810A94` / `0x1810DD4` 对 `0x141810930` 的栈上无头相机 `[rbp-0x80]` 执行配对临时替换与无条件还原，并同步 `cullCtx+0x50` 眼位，使后台作业对武将与士兵模型的裁剪完全跟随头显视角，同时不影响后续 Katana 主渲染相机。
  - **武将同屏优先级预算、群兵、7 层战场物件与 1024 特效可见性**：覆盖 `0x1E6517`（`CharPrio`）、`0x28AF32`/`0x28AFFE`（群兵主视锥）、`0x3617E0`（28 处视觉视锥拷贝）、`0xFC7C12`（7 层战场可见性/LOD）、`0xFC7F45`/`0x1811345`（Layer-4 遮挡淡出）、`0x42AD1F`（1024 项特效可见性）、`0xD90DBF`（副视锥）与 `0x184FB40`（在屏检测），同时显式排除手柄输入与逻辑移动相机。
- **右眼私有资源与安全清屏隔离**（`katana_eye_graph.cpp`、`katana_eye_resources.cpp`、`katana_eye_bindings.cpp`、`katana_right_slot.cpp`、`katana_stock_stereo.cpp`、`katana_scene_registration.cpp`）：为 `slot 6` 分配私有几何/离屏/反射绑定并镜像 39 处 `Scene::Submit*` 及世界遍历掩码；右眼绘制前清屏 GBuffer/DirectOcclusion/场景色，并在 `BeginScene::Execute (0x1FD6670)` 校验实际压栈离屏目标，彻底防止加载跳过帧上的 `DirectOcclusion` `0xFFFFFFFF` 误涂主颜色引发的右眼闪白/灰屏。

### 3.4 双目 DLSS 多视口立体超分（`katana_dlss_stereo.cpp`）

- 为左眼分配 Streamline `ViewportHandle 0`、右眼分配 `ViewportHandle 1`，按眼切换 3 组内部平面指针并在 VR 下强制禁用 DLSS Frame Generation（`0x189FADF`）。
- 在 `0x189E3B2` / `0x189E700` / `0x189E8FE` / `0x189E933` 通过 64 槽在途快照保护每条命令的 Streamline token 与真实输入尺寸，避免录制与解码线程跨眼错配。
- 按眼维护抖动序列与切镜/跳帧重置传播，并在同帧同代撤销抖动路径严格校验矩阵一致后恢复，彻底解决转动画面发糊、重影与漂移（详见 [docs/stereo-dlss-21711288.md](stereo-dlss-21711288.md)）。

### 3.5 天空、大气与体积云一致性（`katana_stereo_sky.cpp`、`katana_stereo_sky_math.cpp`）

详见 [docs/katana-sky-overhead.md](katana-sky-overhead.md)：
- 双眼共享同一主方向光输入、共享 `#8 SkyAmbient` 预计算贴图（`0x1EE11A9` 校验同目标指针后跳过右眼重复绘制）与天空相机中心/高度偏移（保留各自眼旋转与非对称投影），在 `0x2616E91` 从各眼旋转和投影重建 `NatureSky` 四角光线方向，消除天空与日晕扭曲错位。
- 同步两眼体积云采样相位（模 16）、28 组 `CloudWindTick` 动态风速累加器及 `VCLOUD` 基础/细节/扰动/卷云绝对 UV 坐标，并保护共享云历史 VP 矩阵。

### 3.6 阴影、光照、曝光/泛光与水面一致性

- **阴影、体积雾与特效**（`katana_stereo_shadows_fx.cpp`）：默认仅在双眼间共享太阳定向光 CSM（含世界空间 `Freeze` 静态阴影缓存与 `Normal` 动态阴影）——在右眼进入前通过 `StereoDirectionalShadowSwap` 仅替换右眼 `ShadowWrapper`（`[view+0x3D38]`）中的 `+0x08` 着色器参数指针与 `+0x20` `WorldShadowRenderer**` 持有者指针，并于 `0x1EF10B1` 跳过右眼重复定向光 CSM，从而保持全局静态阴影缓存 `0x143BB8F10` 跨帧热命中、彻底消除栅栏等细长静态几何体因每眼/每帧强制重建导致的子像素闪烁；同时保持右眼私有的子光阴影（`ShadowWrapper +0x30..+0x48`）、三级阴影（`+0x50`）与 `#28 LightPass` 局部点/聚光灯阴影逐眼独立渲染，避免右眼 `slot 6 * 0xB350` 缺失和聚光灯剔除数分歧造成的人物斜向发白闪烁（可用 `--vr-per-eye-shadows` / `DWORIGINSVR_SHARED_SHADOWS=off` 回退全逐眼阴影并启用 `0xCB7450`/`0xCB752C` 每眼静态缓存刷新）；修复大地图阴影级联缓存表（`0x3C171A0`）`slot 6` 越界，打通引擎内全部 6 处 `(slot - 1) <= 0xE` 点/聚光灯阴影门控（含 `DeferredLighting 0x1F90706` 与 `0x1CB7103`）；补齐右眼 VolumetricFog 方向光并阻止体积雾历史串眼；解锁右眼 `OldEffect`、镜像槽位 VFX 透明度、补齐道路/贴花回退；修正 `Apply` 及 4 处 Glare/LensFlare 宽高比并按眼隔离太阳光晕投影历史（`KatanaSunProjBank`）。
- **曝光、泛光与切场重置一致性**（`katana_stereo_exposure_fx.cpp`、`katana_eye_adaptation_parity.hpp`）：左眼完成后校验 `ID3D12Resource` 含 `D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS` 并缓存原生 `2x1` `EA2OutputExposureScale` UAV 纹理，右眼 `Apply (0x1FD2F4D)` 只读复用并在 `plEyeAdaptation2::IsPassEnabled (0x28A34A0)` 跳过 4 个直方图/曝光写入 Pass（保留完整 Bloom 链）；同步 `Apply` `dt`、`4KCB` 全局标记 `[0x143C2A2E4]`、`LensSimulate::Exec` 模式全局量 `[0x143C2A080]` 及加载跳帧后的右眼 `IsFirstExec` 重置（`0x1DE0208`）；切场后右眼 `Apply::ClearResetPlanes` 禁清主眼共享平面（`0x1FD4E04`），并在 `ScenePackage::UpdateViewsPreExposure` 将右眼预曝光对齐主眼（`0x1EC27F4`），根除加载后右眼单帧闪白/黑眼；保护主眼时序反射历史。
- **实时水面与海洋模拟一致性**（`katana_stereo_water_fx.cpp`、`katana_water_parity.hpp`）：保持左/右眼各自的 `StaticNature` `OceanSim`（`[env+0x1300]`）及私有 2 槽 VB/围栏环形缓冲完全隔离（避免跨眼共享导致的同帧映射覆写与多水域串图），同步全部随机/时序分叉源——在 `FFT::Create (0x26B9119)` 统一确定性频谱种子并清除 Box-Muller 缓存字节（`0x3C2A1E4`）、同步左右眼 `StaticNature` `dt`（`0x1FC6DAC`）、在 `OceanSim::Update` 入口（`0x26662B0`）按序号将右眼双生体对齐至左眼更新前时钟/`dt`/FFT 平滑风速参数、在尾点（`0x26664CC`）镜像 UV 滚动/波浪包围盒/泡沫环/计时器与 CPU 涟漪池（配合 `0x1EDAFA6` 保持全局涟漪冷却单次递减）；在 CPU FFT 模式下于 `0x2665EF2 -> 0x2665FE0` 与 `0x2666456 -> 0x2666488` 跳过右眼双生体重复的贴图锁/等待/上传与后台 CPU FFT 线程唤醒，在 GPU FFT/WaveRT 模式下于 `0x266746F -> 0x26676AE` 跳过右眼双生体重复的 `WaveRT` 与 3 次 GPU FFT 计算，于 `OceanSim::Draw`（`0x2668610`/`0x26697A4`）只读绑定左眼已完成的 FFT/`WaveRT` 贴图，在网格投影（`0x2668B13`）保留 VR 非对称视锥（同时兼容 `WaterObjA` 路径）。

### 3.7 UI 与 HUD 体系

1. **常驻 HUD（`#334` 节点）——黑/灰双底差值抠图 + 4:3 弧面悬浮圆柱**（`katana_stereo_ui.cpp`、`xr_curved_hud.cpp`）：
   - 在 `SSL_Dispatch (0x1EEE600)` 将 `#334` 分别渲染到纯黑（`0xFF000000`）与中灰（`0xFF808080`）两张底图上，通过数学差值精确还原预乘 RGB 与 Alpha 通道（并将全屏淡入淡出自动提升至整眼全 FOV，避免暗框接缝），采集后立即将灰底清回纯黑。
   - `XrCurvedHud` 默认在 OpenXR 运行时支持 `XR_KHR_composition_layer_cylinder` 时每帧单次解析透明 HUD 至独立圆柱交换链并以原生 `XrCompositionLayerCylinderKHR` 层提交（非淡出期间全视场淡出三角形在顶点阶段裁剪实现零眼像素着色，且左右眼与 HUD 传输合批为单次 `ExecuteCommandLists(2)` + 单次 GPU Fence 信号）；当运行时不支持或显式开启 `--vr-hud-shader` 时回退至 64 列 4:3 弧面圆柱着色器合成 + 深度盖章。
2. **单位头顶与目标世界 UI（`#328` 节点：血条、外功盾、武将名、锁定准星、LT 战区/武将标）**（`katana_stereo_ui_overhead.cpp`、`katana_stereo_ui_packets.cpp`、`katana_stereo_ui_ssl.cpp`、`katana_stereo_ui_math.cpp`）：
   - 追踪游戏原生布局树、工作线程绘制包克隆与世界投影归属（`KatanaUiPacketMap` + 附着外功盾枢轴），使同一单位的血条、底槽、外功盾、文字与锁定指示器共用同一 3D 世界空间锚点与恒定角尺寸，朝向双眼中点且歪头直立，彻底消除抖动与错位。

---

## 4. 代码目录与模块地图

```text
DWOriginsVR/
├── CMakeLists.txt                       # VR 插件主构建配置（直接输出原生同帧双眼 DWOriginsVR.asi）
├── README.md                            # 仓库首页（简体中文，含中/英/日切换）
├── README.en.md                         # 仓库首页（English）
├── README.ja.md                         # 仓库首页（日本語）
├── THIRD-PARTY-NOTICES.md               # 第三方开源组件许可声明
├── docs/                                # 逆向分析与项目文档
│   ├── project-overview.md              # 本文档：完整架构、子系统、构建、测试与维护手册
│   ├── maintenance-guide.md             # 维护与故障排查指南：模块边界、故障定位表、已知边界与发版流程
│   ├── reverse-engineering-catalog.md   # 325 处完整 Hook RVA 附录、引擎内存布局、单位剔除与版本迁移手册
│   ├── katana-camera.md                 # 游戏相机结构体偏移、矩阵约定与资产解包分析
│   ├── katana-render-pipeline.md        # Katana 原版渲染管线深度逆向记录
│   ├── katana-sky-overhead.md           # 双眼天空、体积云、3D 头顶 UI 与日志字段手册
│   ├── native-render-entry.md           # 原生双视图封装图 0x4C54A89C 入口分析
│   └── stereo-dlss-21711288.md          # 双目 DLSS 隔离、时间历史与关升频 UI 视口对齐逆向记录
├── src/                                 # VR 核心插件 C++20 源码（82 个文件）
│   ├── mod.{hpp,cpp}                    # InitializeASI 入口、会话编排与回调分发
│   ├── version.rc                       # Windows DLL 版本资源（嵌入 DWOriginsVR.asi 文件版本号）
│   ├── game_build.{hpp,cpp}             # DWORIGINS.exe 文件大小与 SHA-256 精确校验
│   ├── vr_launch_mode.{hpp,cpp}         # 启动模式（默认 auto，CLI/Env 覆盖）与防 SteamVR 冷启动
│   ├── log.{hpp,cpp}                    # 线程安全日志输出（启动轮转 DWOriginsVR.prev.log + 单次 8 MiB 上限）
│   ├── stereo_perf.hpp                  # 轻量原子计数与 OpenXR 关键路径微秒耗时统计
│   ├── color_formats.hpp                # DXGI 格式族、TYPELESS 存储映射与直接采样能力判定
│   ├── dxgi_hooks.{hpp,cpp}             # DXGI 交换链与 D3D12 呈现拦截
│   ├── xr_session.{hpp,cpp}             # OpenXR 实例/扩展协商（含深度层）/会话/同帧双目生命周期
│   ├── xr_session_internal.hpp          # OpenXR 内部结构定义
│   ├── xr_session_swapchains.cpp        # OpenXR 颜色/深度/菜单交换链与 D3D12 拷贝命令槽生命周期
│   ├── xr_session_transfer.cpp          # 逐帧 D3D12 眼图、深度层与 HUD 资源转移、校验与层提交
│   ├── xr_blit.{hpp,cpp}                # GPU 缩放/色彩空间转换与非对称 FOV 裁剪管线
│   ├── xr_depth_blit.{hpp,cpp}          # GPU 点采样深度裁剪与 Reverse-Z 到标准 [0,1] 转换管线
│   ├── xr_curved_hud.{hpp,cpp}          # 4:3 弧面圆柱 HUD 的 HLSL 着色器与 D3D12 渲染/深度盖章管线
│   ├── xr_curved_hud_math.cpp           # 纯数学：双底差值抠图、全 FOV 淡出检测与圆柱投影常量计算
│   ├── native_stereo_session.{hpp,cpp}  # 同帧双眼帧配对、锚点更新与健康度统计协调器
│   ├── katana_present_source.{hpp,cpp}  # 游戏提交队列与真实后缓冲识别
│   ├── katana_xr_resolution.{hpp,cpp}   # Katana 内部渲染分辨率与 OpenXR 单眼分辨率同步
│   ├── katana_ui_viewport.hpp           # 颜色目标完整视口/裁剪矩形计算与校验纯逻辑头
│   ├── katana_stereo.hpp                # 双目纯数学层聚合头（引入以下 3 个数学子模块）
│   ├── katana_stereo_internal.hpp       # 相机字段布局与刚体矩阵内部辅助
│   ├── katana_stereo_camera.{hpp,cpp}   # 纯数学：双目相机、头部剔除相机、HUD 对齐特效相机与按眼历史
│   ├── katana_stereo_sky_math.{hpp,cpp} # 纯数学：天空/云对齐、四角光线、非对称视锥与太阳投影库
│   ├── katana_stereo_ui_math.{hpp,cpp}  # 纯数学：3D 公告牌、HUD 平面、布局包映射与深度解码
│   ├── katana_stereo_state.hpp          # 帧内 TLS Recording 状态、Stage 位与 Hook Site 定义
│   ├── katana_stock_stereo.{hpp,cpp}    # 原生双视图封装图驱动、子图实例化、视图观察与 Hook 总装
│   ├── katana_stock_stereo_passes.cpp   # BeginScene 压栈守卫、EndScene 深度抓帧、右眼安全清屏与离开恢复
│   ├── katana_stock_stereo_report.cpp   # 渲染目标采集辅助与周期/变化诊断日志报告
│   ├── katana_native_views.{hpp,cpp}    # 原生双目视图生产、提交匹配与相机写入
│   ├── katana_native_views_internal.hpp # 视图生产内部常量与注册阶段枚举
│   ├── katana_scene_registration.cpp    # 60 处场景提供器、39 处 Scene::Submit* 与世界/灯光掩码镜像
│   ├── katana_head_culling.cpp          # 13 处全链路头显视锥、cullCtx、群兵/特效可见性与 UI 深度剔除
│   ├── katana_view_handoff.cpp          # 逻辑线程到渲染线程的视图交接、无锁热路径与按眼历史回填
│   ├── katana_stereo_hotpath.hpp        # 无锁 seqlock 视图/头显快照与 #328 帧内绘制包锚点缓存
│   ├── katana_right_slot.{hpp,cpp}      # 右眼槽位 6 视图克隆与属性同步
│   ├── katana_eye_graph.{hpp,cpp}       # 右眼渲染图克隆与图结构补丁
│   ├── katana_eye_resources.{hpp,cpp}   # 右眼私有纹理/离屏资源分配与生命周期管理
│   ├── katana_eye_bindings.{hpp,cpp}    # 右眼几何/离屏/反射平面绑定与校验
│   ├── katana_capture_pool.hpp          # 按队列与用途分桶的 D3D12 采集纹理池与时间线栅栏封装
│   ├── katana_eye_capture.{hpp,cpp}     # 左右眼场景图、深度图与 HUD 图的池化 D3D12 拷贝采集
│   ├── katana_eye_output.{hpp,cpp}      # 眼输出缓冲管理与队列同步
│   ├── katana_menu_state.{hpp,cpp}      # 菜单/过场/战斗状态识别（Quad 与 Projection 切换）
│   ├── katana_dlss_stereo.{hpp,cpp}     # DLSS 双视口隔离、64 槽快照、平面切换与 FG 禁用
│   ├── katana_stereo_sky.cpp            # NatureSky / VCLOUD 天空与体积云双眼一致性挂钩
│   ├── katana_stereo_shadows_fx.cpp     # 阴影、点/聚光阴影、体积雾、特效、贴花、Glare 与 Meshlet 挂钩
│   ├── katana_stereo_exposure_fx.cpp    # 曝光、ToneMap、EA2 UAV 共享、4KCB、反射历史与 LensSimulate 挂钩
│   ├── katana_eye_adaptation_parity.hpp # EA2 2x1 UAV、安全清屏、4KCB、点光阴影与 LensSimulate 重置纯逻辑头
│   ├── katana_stereo_water_fx.cpp       # WaterObjA 与实时 StaticNature OceanSim 水面同步挂钩
│   ├── katana_water_parity.hpp          # 水面 UV/dt 与 OceanSim 双生体时钟/参数/涟漪同步纯逻辑头
│   ├── katana_stereo_ui.{hpp,cpp}       # SSL_Dispatch 双底 HUD 抠图、纯眼采集与视口/裁剪守卫
│   ├── katana_stereo_ui_internal.hpp    # UI 挂钩子模块共享状态与安全内存读取接口
│   ├── katana_ui_ownership.hpp          # 无堆分配侵入式单位/布局反向索引表
│   ├── katana_stereo_ui_overhead.cpp    # #328 头顶世界坐标投影、深度标定与锁定/LT 强制 3D 路由
│   ├── katana_stereo_ui_packets.cpp     # 单位布局树绑定与多线程 DrawPacket 归属追踪
│   └── katana_stereo_ui_ssl.cpp         # SSL 渲染通道进入、深度测试关闭、Case 5/6/9 与元素矩阵变换
├── tests/                               # VR 核心插件 10 组离线 CTest 套件（无需启动游戏）
│   ├── CMakeLists.txt
│   ├── xr_mock_runtime.{hpp,cpp}        # D3D12 WARP 与模拟 OpenXR 运行时共享测试夹具
│   ├── xr_stereo_pair_test.cpp          # 同帧双眼提交、6 槽容量、缩放、菜单 Quad、深度层提交与回退测试
│   ├── xr_curved_hud_test.cpp           # D3D12 WARP 弧面 HUD 抠图、全视场淡出与深度盖章像素验证
│   ├── katana_test_helpers.hpp          # Katana 反向深度相机测试辅助头
│   ├── katana_stereo_optics_test.cpp    # 双目投影、天空/云、非对称视锥、抖动与太阳投影库单测
│   ├── katana_stereo_hud_test.cpp       # 曲面 HUD 数学、双底抠图、边缘 VFX 与锁定/LT 3D UI 单测
│   ├── katana_stereo_overhead_test.cpp  # 头顶公告牌、布局包映射、血条对齐、Case 9 与附着外功盾单测
│   ├── katana_stereo_runtime_test.cpp   # 头部剔除、cullCtx 还原、切场状态、全 FOV 淡出与水面同步单测
│   ├── katana_dlss_stereo_test.cpp      # DLSS 双视口、快照队列与重置测试
│   ├── vr_launch_mode_test.cpp          # 启动模式优先级、CLI/Env 与 SteamVR 防冷启动测试
│   ├── katana_eye_adaptation_parity_test.cpp # EA2 2x1 UAV、右眼安全清屏、4KCB 与 LensSimulate 重置单测
│   └── katana_asymmetric_probe_test.cpp # 原生非对称投影/视锥/探针离线回归测试
└── tools/                               # 离线二进制逆向、静态审计与发版打包工具
    ├── audit_stereo_hooks.py            # 325 处 Hook 签名、重叠与内部分支静态审计门禁
    ├── sync_re_catalog.py               # 逆向知识库自动同步、一致性校验与 RVA/症状秒级查询工具
    ├── package_release.py               # 生成直接分发的 dist/<ver>/DWOriginsVR-<ver>.zip
    ├── native_view_pe.py                # PE 解析与代码引用扫描
    ├── audit_native_graph_schema.py     # 原版渲染图节点 Schema 提取
    ├── audit_render_bindings.py         # 渲染资产视图绑定清单审计
    ├── extract_object_dependencies.py   # 按对象 ID 提取资产依赖
    ├── prepare_geometry_eye.py          # 右眼主几何通道补丁准备
    ├── prepare_offscreen_eye.py         # 右眼离屏 Apply 通道补丁准备
    └── prepare_reflection_eye.py        # 右眼私有反射平面补丁准备
```

---

## 5. 构建、审计、测试与发版指南

### 5.1 环境要求

- Windows 10/11 x64、MSVC x64（C++20）与 Windows 10/11 SDK
- CMake ≥ 3.28、Ninja、Python 3.10+（用于静态审计与 ZIP 打包）

### 5.2 编译 VR 核心插件（Release）

```powershell
cmake -S . -B build/native-stereo -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build/native-stereo
```

编译产物直接位于 `build/native-stereo/DWOriginsVR.asi`。可选 CMake 参数：

| 选项 | 默认值 | 说明 |
| --- | --- | --- |
| `DWORIGINSVR_KATANA_UNITS_PER_METRE` | `100.0` | 世界比例（Katana 游戏单位 / 米） |

### 5.3 全套静态审计与离线单元测试

```powershell
# 1. 静态校验全部 325 处二进制 Hook（签名、间距、内部分支）并核验逆向知识库同步
python tools/audit_stereo_hooks.py `
  "<游戏目录>\DWORIGINS.exe" `
  "<MSVC路径>\bin\Hostx64\x64\dumpbin.exe"
python tools/sync_re_catalog.py --check

# 2. 编译并运行 VR 核心插件 10 组 CTest 套件（含 D3D12 WARP）
cmake -S tests -B build/tests -G Ninja `
  -DCMAKE_BUILD_TYPE=Release `
  -DOPENXR_INCLUDE_DIR=build/native-stereo/_deps/openxr-src/include
cmake --build build/tests
ctest --test-dir build/tests --output-on-failure
```

### 5.4 打包发布与用户安装

```powershell
# 生成包含 DWOriginsVR.asi、dinput8.dll 与 README.txt 的发布包 dist/<ver>/DWOriginsVR-<ver>.zip
python tools/package_release.py --version 1.0.0 `
  --asi build/native-stereo/DWOriginsVR.asi `
  --asi-loader "<路径>\dinput8.dll"
```

- **普通玩家安装**：从 GitHub Releases 下载 `DWOriginsVR-<ver>.zip`，将包内的 `DWOriginsVR.asi` 与 `dinput8.dll` 直接解压到游戏根目录（与 `DWORIGINS.exe` 同级）；先启动 OpenXR 运行时并连接头显，再正常启动游戏即可自动进入 VR（升级新版本时直接覆盖同名文件即可）。
- **自行编译安装**：将 `build/native-stereo/DWOriginsVR.asi` 与 Ultimate ASI Loader (x64) 的 `dinput8.dll` 放入游戏根目录。
- **卸载**：删除游戏目录下的 `DWOriginsVR.asi`、`DWOriginsVR.log`、`DWOriginsVR.prev.log`（无其他 ASI Mod 共用时可一并删除 `dinput8.dll`）。

---

## 6. 诊断日志与环境变量

插件运行时日志输出至同目录 `DWOriginsVR.log`。

### 6.1 运行时环境变量

| 环境变量 | 取值 | 作用 |
| --- | --- | --- |
| `DWORIGINSVR_MODE` | `auto` / `on` / `off` | 覆盖默认的 `auto` VR 启动模式 |
| `DWORIGINSVR_DEPTH` | `on` / `off` | 是否采集并提交 OpenXR 深度层（默认 `on`，命令行 `--vr-no-depth` 可关闭） |
| `DWORIGINSVR_HUD_LAYER` | `auto` / `cylinder` / `shader` | 4:3 弧面 HUD 提交方式（默认 `auto` 在支持圆柱层扩展的运行时优先使用原生 OpenXR 圆柱层，不支持时回退着色器；`--vr-hud-shader` 可强制着色器合成） |
| `DWORIGINSVR_SHARED_SHADOWS` | `on` / `off` | 是否双眼共享太阳定向光 CSM 阴影以保持静态阴影缓存热命中、消除细栅栏闪烁（默认 `on`，子光/三级/局部点聚光灯始终逐眼渲染；`--vr-per-eye-shadows` 可回退全逐眼） |
| `DWORIGINSVR_STEREO_TRACE` | `1` | 逐帧输出 `Katana stereo passes` 详细诊断（默认仅在场景变化、首次事件、异常或每 600 帧记录） |

### 6.2 关键日志排查关键字

- **启动与版本**：`DWORIGINS.exe` 校验结果、启动模式决策、`Game DX12 direct queue and swap chain detected`、`OpenXR D3D12 stereo session configured`、`OpenXR enabled XR_KHR_composition_layer_depth`、`OpenXR accepted stereo depth layer`
- **分辨率、DLSS 与视口**：`Katana XR resolution`、`Katana DLSS evaluation viewport left=0 right=1`、`tokenFix`、`extentFix`、`resets`、`post-Apply` / `#328 entry` / `pre-HDR3` / `#334 entry`
- **全链路单位剔除**：`Katana updated per-unit model culling context (cullCtx) to follow VR head pose`、`Katana updated character on-screen display priority`、`Katana updated master soldier/crowd frustum culling`、`Katana updated battlefield VFX/object visibility manager`
- **双目平衡、曝光、清屏与点光**：`Katana stereo scene=... parity (L/R)`、`Katana bound primary native EA2OutputExposureScale`、`Katana blocked right-eye DirectOcclusion white clear`、`Katana synchronized LensSimulate IsFirstExec reset`、`Katana synchronized plEyeAdaptation2 4KCB bloom target`、`Katana enabled DeferredLighting point-light shadow atlas`
- **水面与天空/UI 统计**：`Katana seeded OceanSim FFT spectra deterministically`、`Katana synchronized right-eye OceanSim time and dt`、`Katana stereo passes ... ocean(...)`（完整字段定义见 [docs/katana-sky-overhead.md](katana-sky-overhead.md)）

---

## 7. 逆向开发与维护规范

1. **Hook 修改闭环**：先用 `dumpbin /disasm` 确认真实汇编、寄存器活性与栈帧偏移 → 将纯数学/状态机逻辑抽离到头文件并在 `tests/` 编写回归测试 → 运行 `tools/audit_stereo_hooks.py` 确保 0 告警。
2. **严守非破坏性边界**：不覆盖逻辑相机/手柄输入、不在未验证来源时删除用户第三方 `dinput8.dll`、覆盖游戏目录 `.asi` 前先备份并核对 SHA-256。
3. **实机验证原则**：离线单元测试与日志只能证明代码路径和数值自洽，最终画面表现必须以头显实机游玩为准。
4. **完整文档索引**：
   - [维护与故障排查指南](maintenance-guide.md)
   - [逆向知识库与 325 处 Hook 全景清单](reverse-engineering-catalog.md)
   - [双目 DLSS 与关升频 UI 对齐](stereo-dlss-21711288.md)
   - [游戏相机静态分析](katana-camera.md)
   - [Katana 原版渲染管线逆向记录](katana-render-pipeline.md)
   - [原生渲染入口](native-render-entry.md)
   - [双眼天空与单位标记](katana-sky-overhead.md)
   - [第三方开源许可声明](../THIRD-PARTY-NOTICES.md)
