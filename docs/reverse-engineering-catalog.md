# Katana Engine 二进制逆向知识库与 339 处 Hook 全景清单

本文档是 `DWOriginsVR` 针对《真三国无双：起源》（*DYNASTY WARRIORS: ORIGINS*）光荣特库摩自研 **Katana Engine（Direct3D 12）** 的**持久化逆向主索引**。所有新逆向结论、结构体偏移、函数签名、渲染图通道、寄存器约定与已排除假说统一沉淀于此，后续排查问题应**先查本表，再决定是否需要局部反汇编**，避免重复反编译。

> **目标二进制基线**
> - 可执行文件：`DWORIGINS.exe`（Steam App `2384580` / Steam Build `21711288` / 文件版本 `1.0.1.2`）
> - 镜像基址：`0x140000000`（下文地址如无特殊说明均为相对镜像基址的十六进制 RVA）
> - 文件大小：`66,051,064` 字节
> - SHA-256：`5b8599854143ef7483b272dfa28f7cae616add6b2a8c31550c8a0c8eb1bd63d9`
<!-- AUTO:HEADER_SUMMARY_START -->
> - 静态审计结论：当前分支：`asymmetric-rendering`（`tools/audit_stereo_hooks.py` 校验 **20 个现役文件 / 339 处挂接点 / 0 项异常**；`main` 稳定基线为 18 个文件 / 279 处，`asymmetric-rendering` 在其上增量扩展原生非对称渲染与按需开启的自动 A/B 探针挂接点）
<!-- AUTO:HEADER_SUMMARY_END -->

---

## 0. 故障排查速查导航与主渲染图流水线

遇到视觉或性能问题时，直接按现象定位对应渲染节点、视图槽位、核心函数与源码文件：

### 0.1 症状 → 通道 → 函数 → 源码速查表

| 现象 / 问题类型 | 对应渲染节点 / 槽位 | 引擎关键函数 RVA | 模组实现文件 |
| --- | --- | --- | --- |
| **阴影/光照随头显转动变化或消失** | 任务阶段 `PostBuildLight` + `#026` 阴影（`slot 0/6`） | `0x1EA47F9`/`0x1EA4ADA`、`ShadowMaster 0x1E9B9EF`/`0x1E9C782`、`Csm1..3 0x1EBB827..0x1F267B2` | `katana_native_views.cpp`、`katana_stereo_shadows_fx.cpp`、`katana_stereo_camera.cpp` |
| **栅栏/细影闪烁、人物斜向泛白闪烁** | `#026` 主太阳 CSM（`slot 0/6`） | `0x1EF10B1`（仅共享主太阳 CSM + `ShadowWrapper +0x08/+0x20`）、`0xCB7450`/`0xCB752C` | `katana_stereo_shadows_fx.cpp` |
| **雪地冰霜/冲刺速度线/士气等屏幕边 VFX** | `#322 OldEffect`（`View 1`：`slot 1/7`） | `0x1F9BC10` 分发、`0x1EEB0B0` 执行、`0x2416590` `OldEffectFrustum`（`0x24166F1` 扩宽）、`0x42B57C` 槽位提交 | `katana_native_views.cpp`、`katana_stereo_asymmetric_fx.cpp`、`katana_stereo_internal.hpp` |
| **冲刺径向模糊中心偏移 / 暗角 / 太阳光晕双目错位** | `#319 Apply`（`Composite2` / `plLensFlare` / `Legacy`）与 `#318 HdrOutput` | `Composite2 0x28A5AF0`（`0x28A675A`/`0x28A6B4E`）、`plLensFlare 0x28948C1`/`0x2893D53`、`Legacy 0x289F864`、`Apply 0x1E8C62A`、`HDR 0x1CB2229` | `katana_stereo_asymmetric_fx.cpp` |
| **右眼最外侧边缘模型/墙面/人物被裁剪消失** | 视图构建 `View+0x3980` 裁剪平面、软件遮挡 `OcclUpdateAll` & 逻辑剔除 | `Frustum::SetFromViewProj 0x24D2740`、`OcclUpdateAll 0x1EB8B80 -> 0x23FEF00`、`cullCtx 0x1810A94`/`0x1810DD4`、`CharPrio 0x1E6517` | `katana_native_views.cpp`（`views[0/6]+0x3980` & `OcclUpdateAll` 双目并集）、`katana_head_culling.cpp` |
| **天空/体积云左右眼错位、重影或拉扯** | `#004 NatureSky`、`#008 SkyAmbient`、`#223 NatureSky` | `0x1EE1FB4`、`0x2616BBC`/`0x2616E91`/`0x2617FBE`、地平线 `0x267C908`/`0x267CB5D` | `katana_stereo_sky.cpp`、`katana_stereo_sky_math.cpp` |
| **海面/河流左右眼波浪不同步或性能高** | `#205 StaticNature`（`OceanSim`） | `0x26B9119` 种子、`0x2665EF2`/`0x2666456`/`0x266746F` 跳过右眼 FFT、`0x2668610`/`0x26697A4` 只读共享 | `katana_stereo_water_fx.cpp`、`katana_water_parity.hpp` |
| **右眼闪白 / 左右眼亮度与曝光不一致** | `#319 Apply`（`plEyeAdaptation2` + `LensSimulate`） | `0x1FD2F4D`/`0x1FD305E`/`0x28A34A0` 共享 `2x1` EA2、`0x1FD4E04` 禁清、`0x1EC27F4` 预曝光同步 | `katana_stereo_exposure_fx.cpp`、`katana_scene_registration.cpp` |
| **3D 头顶血条/锁定框/大地图城镇 UI/战场信标归属与倾角** | `#328 StaticScreenLayout`（`Flag & 0xF != 0`） | `0x1FE3556`、`0x1EEE9B9`、`0x2261983`、`0x184FDF0`、`0x15E6270`（大地图城镇）、`0x17E8980`、`0x11CD2F0`（含 7 路 `SetRootPos` 归属提交） | `katana_stereo_ui_ssl.cpp`、`katana_stereo_ui_overhead.cpp`、`katana_stereo_ui_packets.cpp` |
| **大地图/战场（如赤壁之战）云雾公告牌随头显转动** | `#079`/`#313 OldEffect` 与 Katana `Billboard` 材质（全 3D 场景统一锁死） | `0x2465546`（CPU `invView`）、`0x246A88B`（GPU CS `matLookAt`）、`0x22703BD`/`0x22706A1`/`0x2270999`（Katana `Billboard`） | `katana_stereo_asymmetric_fx.cpp`、`katana_stereo_camera.cpp`、`katana_native_views.cpp` |
| **常驻 2D HUD / 菜单透明与弧面显示** | `#334 StaticScreenLayout`（`Flag & 0xF == 0`） | `SSL_Dispatch 0x1EEE600`（黑/灰双底无损差值抠图）→ `XrCompositionLayerCylinderKHR` | `katana_stereo_ui.cpp`、`xr_curved_hud.cpp` |
| **DLSS 抖动/糊屏/分辨率不匹配** | `#001 ViewSetting`、`#319 Apply`、Decode Worker | `0x189DE70..0x189E933`、`0x189FADF` 禁 FG、`0xCC337A..0xCC34E8` 分辨率覆盖 | `katana_dlss_stereo.cpp`、`katana_xr_resolution.cpp` |

### 0.2 主渲染图 `0x8698A511` 关键节点执行顺序（双视图封装图 `0x4C54A89C` 内按左眼 `slot 0` → 右眼 `slot 6` 各跑一遍）

| 节点段 | 典型类与目标格式 | 视槽 | 作用与关键说明 |
| --- | --- | :---: | --- |
| `#001` | `ViewSetting`（`BGRA8 3840x2160`） | 0 / 6 | 初始化本眼视图参数与 DLSS 视口（左 `VP0` / 右 `VP1`） |
| `#004` / `#008` | `NatureSky` / `SkyAmbient` | 0 / 6 | 大气散射与天空环境光预计算（`#008` 右眼共享左眼结果） |
| `#012` / `#013` | `ComputeSkinning` / `SimulationMeshUpdate` | 0 / 6 | 骨骼蒙皮与布料/物理网格更新 |
| `#024..#028` | `View(Type=2)` / `LightPass` | 0 / 6 | 主太阳 CSM（`0xEA36C27D`，右眼共享主太阳静态缓存）与局部点/聚光灯阴影（每眼独立） |
| `#036..#053` | `View` / `StaticTerrain` / GBuffer | 0 / 6 | 折射深度 `0xB6169FDB`、主深度 `0xE13DDB4F`、7 目标 GBuffer（`0x521C7DED`/`0x58D0A6F2`） |
| `#079` | `OldEffect` | 0 / 6 | 早期 3D 特效（走 `OldEffect::SetCamera 0x246A670`） |
| `#117` | `SSAO`（`BGRA8t 3072x3264`） | 0 / 6 | 屏幕空间环境光遮蔽（需要非对称射线 `0x1CF5AD8` + 半径对称 `0x236ECE7`） |
| `#125` / `#129` / `#131` | `DeferredIndirectPass` / `ClusterLightCulling` / `VolumetricFogScatter` | 0 / 6 | 间接光、分簇光源剔除（`0x2372DF4`/`0x2382A26`）、体积雾散射（禁跨眼时序混合 + `View^-1` 剪切） |
| `#134..#158` | `ClearScene` / `ClusteredDeferredShading2Pass` / `SSSS`（`R11G11B10F`） | 0 / 6 | 主颜色 `0x064B746B` 延迟着色与次表面散射 |
| `#205` / `#218` | `StaticNature`（水面 `OceanSim`）/ `ClusteredDeferredShading2Pass` | 0 / 6 | 海面/河面 GBuffer 与折射着色（右眼跳过重复 FFT 并只读绑定左眼位移/`WaveRT` 贴图） |
| `#221..#238` | `StaticNature`（雾）/ `#223 NatureSky`（云） | 0 / 6 | 高程雾、大气雾、体积云光线步进与合成（24 张右眼私有云缓冲） |
| `#240` / `#241` | `RealtimeLocalReflectionPass` / `MergeRLR2Pass` | 0 / 6 | 屏幕空间局部反射（右眼独立生产与合并，保护主眼时序历史） |
| `#307` / `#313` | `View`（速度 `RG16Ft`）/ `OldEffect`（`R11G11B10F`） | 0 / 6 | 速度缓冲与主场景 3D 透明特效（走 `OldEffect::SetCamera 0x246A670`） |
| `#318` | `HdrOutput`（`BGRA8t 3072x3264`） | 0 / 6 | HDR 色调映射输出至离屏 OpenXR 眼图目标 |
| `#319` | `Apply`（`BGRA8t 3072x3264`） | 0 / 6 | DLSS/TAA3 + `plEyeAdaptation2` + `Composite2`（Bloom、径向模糊、暗角、色差、镜头光晕、LUT） |
| `#322` | `OldEffect`（`BGRA8t 3072x3264`） | **1 / 7** | **View 1 屏幕前景特效**（雪地冰霜 `0x1B77`、冲刺速度线 `0x2CC`/`0x2CD`/`0x2DB`、士气特效 `0x280`/`0x281`） |
| `#328` | `StaticScreenLayout`（`Flag & 0xF != 0`，`BGRA8t 3072x3264`） | 0 / 6 | 3D 世界锚定头顶 UI（血条、锁定框、LT 武将名；已禁场景深度裁剪并投影至真实 3D 深度） |
| `#331` | `HdrOutput Mode=3`（`BGRA8 3840x2160`） | 0 / 6 | **此处之前于 `0x1CADD8C` 采集纯净 5K 立体眼图**；随后输出桌面镜像 |
| `#334` | `StaticScreenLayout`（`Flag & 0xF == 0`，`BGRA8 3840x2160`） | 0 | 全部常驻 2D HUD 与菜单；`SSL_Dispatch 0x1EEE600` 黑/灰双底抠图后提交 4:3 弧面 OpenXR 柱面层 |

---

## 1. Katana Engine 核心内存布局与全局符号

### 1.1 关键结构体偏移（100% 二进制实测）

| 结构体 | 大小 / 关键偏移 | 用途与注意事项 |
| --- | --- | --- |
| `Scene` | `+0x10 + 16*slot` 槽位相机/所有者注册对；`+0xB0` 相机管理器；`+0xAA0` 副裁剪视锥；`+0x18610` 活跃 `Package*`；`+0x19860` 已注册槽位掩码；`+0x19864/+0x19868/+0x1986C` 任务槽掩码；`+0x19870` 已构建槽位掩码；`+0x198A0` 当前相机历史表（步长 `0x150`）；`+0x1C2A0` 旧帧历史表 | 战场与大地图顶层场景对象；槽位 `0/6` 为左/右主眼，槽位 `1/7` 为左/右特效辅眼 |
| `Package` | `+0x158` `View*[16]`（左主 `0`、左特效 `1`、右主 `6`、右特效 `7`）；`+0x25E` 丢帧补偿字节；`+0x288` 环境设置指针；`+0x2C0` 资源域描述；`+0x950` / `+0x3350` 当前/旧相机历史库 | 逻辑线程→渲染线程帧包，场景构造 `0x1CFAFA0` 分配 4 槽环形池（单槽 `0x60C0` 字节） |
| `View` | `+0x10` `CameraFields` 载荷（`0x140` 字节）；`+0x150` roll；`+0x160/+0x161` view/proj 脏标记；`+0x3D0` 方向阴影启用位（bit 31）；`+0xDCC` `ShadowLightGroupID`；`+0xE10` `ShadowmapType`；`+0x1988/+0x198C` 径向模糊中心 NDC；`+0x1E88` DRS 矩形；`+0x1E9C` 归一化视图矩形；`+0x1EA4/+0x1EA8` 视图缩放；`+0x23E0/+0x23E8` 云材质；`+0x2400/+0x2408` 大气/天空材质源；`+0x3980..+0x39FF` **128B 6 平面 CPU 裁剪视锥**；`+0x3A6C/+0x3A70` 光照索引/计数；`+0x3A7C` HDRI 雾掩码；`+0x3C68/+0x3C70` 方向光/天空光条目；`+0x3CF0` `StaticNature` 环境；`+0x3D38` `ShadowWrapper*` | 单个视口完整运行时状态。`View+0x3980` 布局：`+0x00..+0x5F` 为 6 个单位外法线平面（L/R/B/T/Near/Far），`+0x60..+0x77` 为 `6×4` 符号索引字节（`n < 0 ? 1 : 0`），由 `Frustum::SetFromViewProj (0x24D2740)` 生成 |
| `SceneCamera`（带头） | 总长 `0x1C0`：`+0x10` eye、`+0x20` at、`+0x30` up、`+0x40` baseView、`+0x80` view、`+0xC0` proj（右手反向深度，`_34 = -1`，前向 `-Z`）、`+0x100` viewProj、`+0x140` near、`+0x144` far、`+0x148` vfov（弧度）、`+0x14C` aspect、`+0x150` roll、`+0x160/+0x161` 脏标记 | 引擎标准完整相机块，行向量乘法 `View × Proj = ViewProj` |
| `CameraFields`（无头） | 总长 `0x140`：`+0x00` eye、`+0x10` at、`+0x20` up、`+0x30` baseView、`+0x70` view、`+0xB0` proj、`+0xF0` viewProj、`+0x130` near、`+0x134` far、`+0x138` vfov、`+0x13C` aspect | 比 `SceneCamera` 少 `0x10` 字节头；用于 `OldEffectFrustum`、`OldEffect::SetCamera`、栈上临时相机与 `cullCtx` |
| `ShadowWrapper` | `+0x08` 阴影参数指针；`+0x20` 主方向光阴影持有者指针 | 位于 `View+0x3D38`，`0x1EF10B1` 精准镜像这两个字段实现主太阳 CSM 共享而不影响局部点/聚光灯阴影 |
| `OldEffect` 节点 & 渲染器 | 节点 `+0x130` `DrawTiming`、`+0x134` `RenderingType`、`+0x137 & 0x7F` 相对视槽（`#322` 为 `1`，加 `ctx+0x788` 得 `views[1]/views[7]`）；渲染器虚表 `0x3340B18`（`vt[2]=0x245BB70`、`vt[9]=0x24593E0`）、`+0x38` RenderState、`+0x1390` `CameraFields` 副本、`+0x1580` 相机指针；`EffectInstance` `+0x180` bit 1 = View 1 路由、`+0x1C8` Effect ID | 实测 View 1 Effect ID：`0x1B77` 雪地冰霜边缘、`0x280`/`0x281` 士气升/降 HUD 特效、`0x2CC`/`0x2CD`/`0x2DB` 冲刺速度线、`0x1F40`/`0x1F41` 战场前景特效 |
| `Composite2` / `cbComposite` | 对象 `r8`：`+0x138` `LensFlareProjPosFovScale`、`+0x1D0` `RadialBlurCenter`、`+0x230` 视口矩形（`r12`）、`+0x238` `CompositeLastViewport`（`rbp`）、`+0x358` version、`+0x35C` subVersion；常量缓冲 `rbx`：`+0x20/+0x24` LensFlare UV（`+0x28` 启用）、`+0x80/+0x84` `g_vRadialBlurCenter`、`+0xB0..+0xDC` 视口重映射与 UV 钳位 | `#319 Apply (0x1FD2300)` 内部调用 `Composite2 (0x28A5AF0)`；Uniform 注册位于 `0x28A7A00..0x28A9620`（含 `LimbDarkenningInfo`、`VerticalLimbDarkenningTop/BottomInfo`） |
| `StaticScreenLayout` (`#328`/`#334`) | 节点 `+0x134 & 0xF`：`!= 0` 为 `#328` 3D 头顶 UI，`== 0` 为 `#334` 2D 常驻 HUD；`ssl+0x4A8` 离屏子 RT 嵌套深度（`> 0` 时禁止 3D 变换）；`DrawItem` 虚表 `0x3594728`、`DrawPacket` 虚表 `0x35995D0` | `#328` 走世界空间真深度公告牌并禁硬件场景深度测试（`0x1EEE9B9`）；`#334` 走黑/灰双底无损抠图至 4:3 弧面柱面层 |
| `StaticNature` Env / `OceanSim` | `Env+0x1300` `OceanSim*`、`Env+0x1B38` 云风速状态；`OceanSim+0x20` 时间、`+0x9D` GPU FFT 标志、`+0x140/+0x144` 2 槽环、`+0x160` FFT 位移贴图、`+0x1F0/+0x1F4` UV 滚动、`+0x2C0` `WaveRT*`、`+0x3E8` `FFT*`（`+0xDC` 种子、`+0x20/+0x30..+0x50` 风浪参数、`+0x150` 脏标志、`+0x154` FFT 时间、`+0x180/+0x19C` CPU 任务数）、`+0x3F0..+0x40F` 波浪包围盒、`+0x490/+0x520..+0x71F` 泡沫环、`+0x7C1` `WaveRT` 标志、`+0x7C8` `OceanRipple*` | 左右眼双生体同步参数后，右眼跳过重复 CPU/GPU FFT 与 `WaveRT` 计算，于 `OceanSim::Draw` 只读绑定左眼位移/`WaveRT` 贴图 |
| `cullCtx` & `WorldTraversal` | `cullCtx`（`[worldViewObj+0x10]`，槽步长 `0xC0`）：`+0x00` viewProj、`+0x40` flags、`+0x50` eye、`+0x60` 玩家世界坐标、`+0x70` 玩家 NDC、`+0x80` 锁定 NDC；`WorldTraversal`：`[rbp+0x3B88..0x3BB8]` 7 组视图掩码、`[rbx+0xA8 + slot*4]` 16 槽淡出透明度 | 逐单位模型可见性（后台作业 `0x180E420`/`0x180E5C0` 消费）与场景几何遍历 |
| `SL DLSS` 适配器 | `+0x08` 输出平面、`+0x10` 深度平面、`+0x18/+0x1C` 输出尺寸、`+0x20/+0x24` 输入尺寸、`+0x40` 回调载荷、`+0x80` FrameToken、`+0x88` 视口、`+0x1B0` 深度复制平面、`+0x1C0/+0x1C4` 动态输入尺寸；上下文 `+0x844` 抖动计数 | Katana 封装的 NVIDIA Streamline DLSS 3.7；双视口（`VP0`/`VP1`）与 64 槽在途快照隔离 |
| `RenderContext` / `Writer` | `context+0x780` 跳过标志（`< 0` 早退）、`context+0x788` 当前视槽；`context+0x330/+0x648/+0x6C8` 每槽 3 帧 EA2 曝光读回环；`writer+0x2990/+0x2998/+0x299C` RT 栈；`+0x2A6C/+0x2AAC` Min/MaxZ、`+0x2AEF` 深度测试开关、`+0x2B09` 裁剪开关、`+0x4070/+0x4078/+0x4080` 命令环 | 录制期 RT 栈、渲染状态与 Katana 命令字节流写入器 |

### 1.2 关键全局变量与虚表 RVA

| RVA（相对 `0x140000000`） | 符号 / 含义 | 模组处理方式 |
| --- | --- | --- |
| `0x3BF4B08` / `0x3BF4B20` | EffectManager View 0 / View 1 路由目标指针 | `0x42B57C` 监测 View 1 特效 ID（`0x1B77`/`0x280`/`0x281` 等） |
| `0x3BF4B10` / `0x3BF4B40` | Katana 主渲染相机指针（槽 0 / 槽 1） | 保留原 2D 写入，防与 `PrepareView` 头显姿态双倍叠加 |
| `0x3BF32FC` / `0x3BF3300` / `0x3BF331A` | 内部渲染宽高与脏标志 | `0xCC337A` 等点与 OpenXR 推荐单眼分辨率对齐 |
| `0x3BF3304` / `0x3BF3308` | 桌面输出宽高 | 决定深度表面 `max(desktop, internal)`，由视口校正 Hook 保护 |
| `0x3BF5630` / `0x3BBB838` | `UpscalerManager*` / 全局 `Writer*` | 分辨率切换与命令写入器定位 |
| `0x3BBBCAE` | `OceanSim` `WaveRT` 全局启用字节 | `0x266746F` 判断左眼是否实际生成 `WaveRT` 供右眼共享 |
| `0x3C171A0` | 大地图级联阴影缓存表（原生按 `slot 6` 索引越界） | `0x1EF1433` 重映射至安全缓冲 |
| `0x3C17178` | `StaticNature` 水面全局涟漪冷却数组 | `0x1EDAFA6` 右眼跳过重复递减，尾点镜像左眼涟漪池 |
| `0x3C2A1E4` | `OceanSim` `FFT::Create` 高斯缓存标志字节 | `0x26B9119` 清零以保证左右眼确定性同波谱 |
| `0x3C42744` | 静态阴影失效 Key 全局变量 | `0xCB752C` 按眼隔离，防止左右眼互刷静态阴影缓存 |
| `0x3C2A2E4` | `plEyeAdaptation2` `4KCB` 全局标记字节 | `0x28A468A` 按实例 Bloom 尺寸同步 |
| `0x3C2A080` | `LensSimulate::Exec` 模式全局变量 | `0x1DE01EF` 按眼隔离 + `0x1DE0208` 同步 `IsFirstExec` |
| `0x3C2A088..0x3C2A094` | `StaticNature` 全局 UV 累加器（两组 float2） | `0x1EDACF1` / `0x1EDB83E` 跨眼锁步 |
| `0x3C16290` / `0x3C162A8` / `0x3C16370` | `App*` / `EventManager*` / `SystemTransitionMgr*` | 菜单、加载黑屏与标题状态检测（`katana_menu_state.cpp`） |
| `0x3B84D20` | `vmPrevW2P` 录制期全局矩阵 | 仅通过 `0x2288C80` 安全读取，不强改写 |

---

<!-- AUTO:SUBSYSTEM_TABLE_START -->
## 2. 全部 339 处二进制挂接点按子系统分布总览

| 源文件 | 挂接数 | 逆向职责与关键 RVA |
| --- | ---: | --- |
| `src/katana_scene_registration.cpp` | 61 | 9 处场景提供器分发、39 处 `Scene::Submit*`、世界遍历掩码/透明度镜像、灯光/阴影掩码与 OldEffect 合并镜像、右眼预曝光读回同步（`0x1EC27F4`） |
| `src/katana_stereo_shadows_fx.cpp` | 49 | 太阳定向光 CSM 共享与 `ShadowWrapper +0x08/+0x20` 替换（`0x1EF10B1`）、静态阴影脏标记与 `slot 6` 越界修复（`0xCB7450`/`0xCB752C`/`0x1EF1433`）、`ShadowMaster`（`0x1E9B9EF`/`0x1E9C782`）与 `Csm1..3` 7 处阴影相机稳定化（`0x1EBB827..0x1F267B2`）、点/聚光阴影槽位门控、体积雾、OldEffect 槽位、`Glare`/太阳投影历史、Meshlet 与（非对称分支）SSAO 射线/ClusterFrustum/CSM 扩宽/MotionBlur 历史隔离 |
| `src/katana_stereo_asymmetric_fx.cpp` | 40 | 【仅 `asymmetric-rendering`】原生非对称视锥 7 大类引擎修正：SSAO 半径/射线（`0x236ECE7`/`0x236F85D`）、OldEffect 主/远平面投影与视锥扩宽（`0x246A744`/`0x246A877`/`0x24166F1`）、Shadow-caster `tanY` 与 7 处 FrustumCornerTwins、13 处 `View^-1` 第 2 行剪切、ClusterLight v2（`0x2382A26`/`0x2382EE7`）、StaticNature `0x264DB68`、RadialBlur 4 路径光学中心校准 |
| `src/katana_stereo_sky.cpp` | 26 | `NatureSky` 四角光线方向重建（`0x2616E91`）、双眼共享 `#8 SkyAmbient` 预计算贴图（`0x1EE11A9`）、统一太阳光照输入与地平线裁剪（含非对称 Y 修正 `0x267CB5D`）、天空穹顶偏移、体积云采样相位、28 组风速累加器与 `VCLOUD` UV 同步（`0x2617FBE`） |
| `src/katana_stereo_water_fx.cpp` | 18 | `WaterObjA` 与 `OceanSim` 双生体同步及 CPU/GPU FFT/`WaveRT` 只读共享：`FFT::Create` 种子（`0x26B9119`）、`dt` 同步（`0x1FC6DAC`）、涟漪冷却单次推进（`0x1EDAFA6`）、`OceanSim::Update` 入口/尾点同步与跳过右眼重复 CPU/GPU FFT、`OceanSim::Draw` 只读绑定左眼贴图、水面主/次投影保护（`0x2668B13`/`0x266B4B2`） |
| `src/katana_dlss_stereo.cpp` | 17 | Streamline DLSS 双视口隔离（左 `VP0`/右 `VP1`）、3 组内部平面切换、64 槽在途命令 token/extent 快照（`0x189E3B2`/`0x189E700`/`0x189E8FE`/`0x189E933`）、每眼抖动与切镜重置传播、强制关闭 DLSS FG（`0x189FADF`） |
| `src/katana_head_culling.cpp` | 17 | 全链路头显视锥与单位剔除：`cullCtx` 逐单位裁剪守卫（`0x1810A94`/`0x1810DD4`）、`CharPrio`（`0x1E6517`）、群兵主视锥（`0x28AF32`/`0x28AFFE`）、28 处视觉视锥拷贝（`0x3617E0`）、7 层物件/淡出/1024 特效与 UI 深度投影 |
| `src/katana_stereo_ui_ssl.cpp` | 17 | SSL 渲染通道进入与右眼重映射（`0x1FE3556`）、`#328` 硬件深度禁用（`0x1EEE9B9`）、VP 替换（`0x2261983`）、Case 5/6/9 文字归属与元素世界矩阵变换 |
| `src/katana_native_views.cpp` | 16 | 原生双目视图生命周期（`0x1AD8530..0x1AD8682`）、主/副槽位构建、相机历史读写（`0x1CFF569`）、右眼跳过全局场景更新（`0x1CFF699`）、每眼相机注入（`0x1CFFD77`）、View 1 特效相机与士气特效 HUD 锚定（`0x42B57C`/`0x1CFDE94`）、后构建光照相机稳定化与去重（`0x1EA47F9`/`0x1EA4ADA`）、（非对称分支）双目并集裁剪视锥写入 `[View+0x3980]` |
| `src/katana_stereo_exposure_fx.cpp` | 15 | 场景亮度与 ToneMap 同步、主眼时序反射历史保护、`2x1` UAV `EA2OutputExposureScale` 跨眼共享（`0x1FD2F4D`/`0x1FD305E`/`0x28A34A0`）、右眼切场重置禁清主眼平面（`0x1FD4E04`）、`4KCB` 同步（`0x28A468A`）与 `LensSimulate` 模式/`IsFirstExec` 同步（`0x1DE01EF`/`0x1DE0208`） |
| `src/katana_stereo_ui_overhead.cpp` | 13 | `#328` 头顶世界坐标投影（`0x184FDF0`）、深度标定（`0x17B24A9`）、锁定标记/LT 战区武将强制 3D 路由（`0x17E8980`）与各场景投影归属提交 |
| `src/katana_xr_resolution.cpp` | 11 | OpenXR 推荐单眼分辨率同步、阻止桌面预设覆盖（`0xCC337A`/`0xCC3481`/`0xCC34E8`）、HDR Mode 1 离屏推送与深度尺寸校验、视口/裁剪按颜色目标校正（`0x1C7D900`/`0x1C9FE20`/`0x1C9FF9E`/`0x1CB8710`） |
| `src/katana_stereo_ui_packets.cpp` | 10 | 单位根布局与附着外功盾枢轴绑定（`0x11CD2F0`/`0x17E59A0`）、串行/多线程绘制包克隆与节点归属追踪（`0x218F7C7`/`0x218F7F1`/`0x280BB22`/`0x283E2E5`/`0x2846EB6`/`0x2848E76`） |
| `src/katana_stock_stereo.cpp` | 9 | 原生双视图封装图 `0x4C54A89C` 自动选择（`0xD8F909`/`0x18E76C0`）、右眼战场子图实例化（`0x7ADD8C`/`0x7ADE2E`）、子图进入/视角/DLSS 观察与 Hook 总装 |
| `src/katana_present_source.cpp` | 5 | 游戏呈现流程（`0x21FCD70`/`0x21FD069`/`0x21FD235`）与 D3D12 DIRECT 队列执行信号采集（`0x22554E8`/`0x225550A`） |
| `src/katana_asymmetric_probe.cpp` | 4 | 【仅 `asymmetric-rendering`】自动化 Sym vs Asym 锁定姿态 A/B 诊断探针：渲染图节点抓帧（`0x1C54A51`）、`Camera::Update`（`0x23BF030`）、`BuildProjection`（`0x23BFCF0`）与 `PerspFovRh`（`0x197B160`）调用者审计 |
| `src/katana_eye_bindings.cpp` | 4 | 右眼几何/离屏/反射槽位绑定记录与替换（`0x4DAB0F`/`0x4DAB99`/`0x9185F0`/`0x1922F9F`） |
| `src/katana_stock_stereo_passes.cpp` | 4 | `BeginScene` 压栈守卫（`0x1FD6670`）、`EndScene` 主场景深度抓帧（`0x1FD718A`）、右眼 GBuffer/DirectOcclusion/场景色安全清屏（`0x1C54C07`）与封装图离开恢复（`0x1CA1009`） |
| `src/katana_stereo_ui.cpp` | 2 | `#334` 常驻 HUD 黑/灰双底差值抠图（inline hook `SSL_Dispatch 0x1EEE600`）与 `HdrOutput Mode=3` 前纯眼图采集（`0x1CADD8C`） |
| `src/katana_eye_output.cpp` | 1 | 眼输出队列刷新点（`0x22509A0`） |
| **合计** | **339** | **覆盖 20 个现役源文件，0 处签名不匹配、0 处内部分支落入补丁区、0 处区间重叠** |
<!-- AUTO:SUBSYSTEM_TABLE_END -->

> 专项深度逆向文档：
> - 渲染图节点与资源绑定：[katana-render-pipeline.md](katana-render-pipeline.md)、[native-render-entry.md](native-render-entry.md)
> - 游戏相机结构：[katana-camera.md](katana-camera.md)
> - 双眼天空、体积云与 3D 头顶 UI：[katana-sky-overhead.md](katana-sky-overhead.md)
> - 双目 DLSS 与关升频 UI 对齐：[stereo-dlss-21711288.md](stereo-dlss-21711288.md)

---

## 3. 核心专项逆向档案（含最新验证成果）

### 3.1 阴影与相机相对定向光稳定化（双分支通用）

VR 下自由抬头/低头/歪头时，若把头显实时眼相机直接喂给 Katana 级联阴影和光照构建器，会导致阴影级联分割范围、太阳投影正交盒和相机相对定向光随头部姿态剧烈跳变（表现为阴影随转头忽明忽暗或消失）。已完整逆向全部 3 条阴影/光照相机消费链：

1. **后构建光照相机（`0x1EA47F9` & `0x1EA4ADA -> 0x1EA4C0E`，`katana_native_views.cpp`）**
   - `View` 发布后的光照/定向光构建阶段（`0x1EA47F9`）从栈相机推导相机相对定向光与阴影参数；随后 `0x1EA4ADA` 会再次原地修改同一组全局光照数据（若右眼再跑一遍会导致双倍/覆盖）。
   - 修复：`StabilizePostBuildLightCamera` 用游戏逻辑相机姿态稳定光照相机，`DeduplicatePostBuildLightMutation` 在右眼跳过 `0x1EA4ADA..0x1EA4C0E` 的重复修改。
2. **`ShadowMaster`（`0x1E9B9EF` 偏移 `+0x190`、`0x1E9C782` 偏移 `+0x3C80`，`katana_stereo_shadows_fx.cpp`）**
   - 直接读取栈上相机矩阵，**不再重新触发脏标记重建**；因此调用 `StabilizeKatanaShadowCamera(..., markDirty=false)` 直接稳定 `eye/at/up/view/proj/viewProj` 并清零 `roll (+0x150)`，且通过 `KatanaPostBuildLightCameraCache::TryLookupViewOrMatrix` 防止已被稳定化的栈副本二次匹配导致重复 1.15× 扩宽。
3. **`Csm1..Csm3` 全部 7 处级联构建点（`0x1EBB827`、`0x1EFEC24`、`0x1F09EC0`、`0x1F0A41C`、`0x1F0A986`、`0x1F0B162`、`0x1F267B2`）**
   - 调用 `StabilizeKatanaShadowCamera(..., markDirty=true)`：水平航向跟踪大角度转身、**俯仰严格锁定原游戏相机俯仰、横滚强制归零**、房间尺度平移在 1m 死区内锁死超出后平滑跟随、投影统一为 **1.15× 对称宽视锥（`P._31 = P._32 = 0`）**，保证对称与非对称渲染下阴影级联完全一致且不随抬头低头漂移。
   - **关键约束**：绝对禁止把左眼非对称 `P._31`/`P._32` 重新写回 CSM/ShadowReg 相机。

### 3.2 原生非对称视锥渲染逆向（`asymmetric-rendering` 专属）

为消除对称外接视锥 + OpenXR UV 裁剪带来的约 35% 冗余像素浪费，原生非对称模式直接将 OpenXR 真实非对称投影（`P._11, P._22, P._31, P._32`）写入 Katana 主眼相机（`SetProjection`）并以 1:1 零裁剪直拷提交交换链。针对 Katana 内部所有隐含假设“投影对称（`P._31 = P._32 = 0`）”的子系统，已完成 7 大类 + 双目并集裁剪的全覆盖逆向：

| 类别 | 引擎问题根因 | 关键 RVA 与修复方式 |
| --- | --- | --- |
| **1. 双目并集 CPU 裁剪视锥与软件遮挡** | 引擎裁剪器硬编码读取 `views[0]+0x3980`，`OcclUpdateAll (0x1EB8B80 -> 0x23FEF00)` 用左眼窄视锥建软件遮挡体，且 `views[1]/views[7]+0x3980`（士气 UI）和 `views[6]+0x3980` 未扩宽导致边缘/快速转头消失 | `katana_native_views.cpp` 在 `0x1EB8B80` 注入 1.25× 双目并集 `CameraFields`，并在 `VerifyConstructedView` 对 `views[0/6]`（1.20×）与 `views[1/7]`（1.25×）同步写入 `WriteBinocularCullingFrustum` |
| **2. SSAO 射线与半径对称** | SSAO 重建深度射线未含 `P._31/_32`，且 `0x236ECDF` 用 `(-1+P._31)/P._11` 替代 `-1/P._11` 导致左右眼半径不对称 | `0x1CF5AD8`/`0x1CF6F96`/`0x236F85D` 写入非对称 UV→View 射线；`0x236ECE7` 恢复对称半径 `-1/P._11` |
| **3. `View^-1` 第 2 行剪切（13 处）** | 体积雾、高程雾、大气渐变、HDR、后处理等 13 处着色器用对称 `(tanX, tanY)` 生成视空间射线再乘 `View^-1`，丢弃了 `P._31/_32` | 将 `View^-1` 第 2 行（后向轴）剪切为 `R2' = R2 - (P._31/P._11)*R0 - (P._32/P._22)*R1`（`R0/R1/R3` 原样不动），使对称射线乘 `View^-1'` 精确往返原非对称 NDC（覆盖 `0x1CB2876`、`0x1E8C9F7`、`0x2661B5E`/`0x2662143`、`0x236B2A0`/`0x236C3AA`、`0x238327D`、`0x1ADC709`/`0x1ADE173`/`0x1ADF7A2`/`0x1AE0859`/`0x1AE9BDB`、`0x1DE3D63`） |
| **4. 非 CSM 视锥四角扩宽（7 处）** | 7 处 `FrustumCornerTwins` 仅从对称 `(vfov, aspect)` 推角点（6 处 CSM `tanf` 与 `0x23A9612` 因 `StabilizeShadowBuilderCamera` 已将阴影相机转为对称宽视锥、实测 79 万次 0 命中，已清理） | 用 `ComputeKatanaAsymmetricMaxTan` 扩宽至完整外包络 |
| **5. 投影重建防覆盖** | `OldEffect::SetCamera`（`0x246A744`/`0x246A877`）、`ClusterLight` v1/v2（`0x2372DF4`/`0x2373286`/`0x2382A26`/`0x2382EE7`）、`StaticNature`（`0x1ED85FC`/`0x264DB68`）、`OceanSim`（`0x2668B13`/`0x266B4B2`）、`HorizonClipA`（`0x267CB5D`）内部重调 `BuildProjection (0x23BFCF0)` 把 `_31/_32` 清零 | 全部在重算后恢复非对称 `_11/_22/_31/_32`（`OldEffectProj2` 按 `_34 = -1/far` 缩放） |
| **6. 径向模糊光学中心与暗角（Vignette）修复** | 冲刺径向模糊中心默认在 `(0.5, 0.5)` 导致左右眼模糊方向打架；`Composite2` 径向暗角 `g_vLimbDarkenningInfo`（`cb2[5]`）无中心偏移 Uniform 且硬编码 `(0.5, 0.5)` 导致非对称鼻侧边缘左右眼亮度差，垂直暗角 `VerticalLimbDarkenningTop/BottomInfo`（`cb2[25..26]`）在非对称垂直视场下上缘提前下压约 11° | 径向模糊覆盖 4 路径（`0x28A675A`/`0x289F864`/`0x1E8C62A`/`0x1CB2229`）；在无条件汇合点 `0x28A675A` 清零 `cb2[5].w`（`+0x5C`）跳过径向暗角分支，并在 `0x28A6B4E` 将 `cb2[25..26]` 精确重映射至对称外包络 3D 仰角空间 |
| **7. View 1 屏幕边缘 VFX 与 `OldEffectFrustum`** | `SetPreservedProjection` 将 View 1 投影等效映射至非对称裁剪窗口，导致对称 `vfov`（`56.1°→48.1°`）与 `aspect`（`1.778→1.707`）收缩，被 `OldEffectFrustum` 误裁边缘特效 | 详见 3.3 节，`0x24166F1` 扩宽 `OldEffectFrustum` 视锥 |

### 3.3 `OldEffect` 与 `View 1`（`#322`）完整逆向档案

- **执行入口与视槽解析**：虚表 `0x3540D58+8 -> 0x1F9BC10`。在 `0x1F9BC57..0x1F9BC7A` 读取 `node+0x137 & 0x7F` 加 `ctx+0x788`：`#079`/`#313` 为相对槽 `0`（`views[0]/views[6]`），`#322` 为相对槽 `1`（`views[1]/views[7]`）。
- **两条不同的内部渲染路径**：
  - **`#079` / `#313`（3D 场景特效）**：经 `OldEffect::SetCamera (0x246A670)` 调 `BuildProj (0x23BFCF0)` 构造主投影（`[rbx+0xC0]`）与远平面归一化投影（`[rbx+0x170]`），由 `0x246A744` / `0x246A877` 保护。
  - **`#322`（View 1 粒子/屏幕边缘特效，如雪地冰霜 `id=0x1B77`）**：经 `0x1F9CC59 -> OldEffect_Exec (0x1EEB0B0) -> 0x2457290`（拷贝整块 `CameraFields` 到 `[rbx+0x1390]`，调 `0x2261840` 直接上传 `[cam+0xF0]` `viewProjection` 与 `[cam+0x70]` `view`，并以 `0x14357F5A0` 单位阵上传 World slot 0）→ `0x249A5F0 -> 0x249A900` 粒子批次循环（调渲染器虚表 `0x3340B18` 的 `vt[9]=0x24593E0`、`vt[2]=0x245BB70` 及绘制分支 `0x245CD90`/`0x245DED0`/`0x245E530`）。**注意：`#322` 不会调用 `OldEffect::SetCamera (0x246A670)`**。
- **`OldEffect` 模块内所有读取 `CameraFields.aspect (+0x13C)` 的位置（全模块 0x2400000..0x24A5000 仅 2 处）**：
  1. `0x246A7CA`（`OldEffect::SetCamera`，已 Hook）
  2. `0x24166C7`（`OldEffectFrustum 0x2416590`，共 **10 处调用者**：`0x24066FC`、`0x240741A`、`0x240752A`、`0x24076A1`、`0x2407851`、`0x240CD86`、`0x240E71E`、`0x240E84E`、`0x240E9E0`、`0x240EB80`）。该函数从 `rbx`（`CameraFields*`）读 `vfov (+0x138)` 与 `aspect (+0x13C)` 计算 `xmm8 = tan(vfov/2)`、`xmm6 = |aspect| * xmm8`，忽略 `P._31/_32`；在 `0x24166F1` 由 `WidenOldEffectFrustum` 扩宽至 `ComputeKatanaAsymmetricMaxTan`。
- **View 1 已知 Effect ID（通过 `EffectManager::SubmitEffects 0x42B57C` 记录，现已统一经 `BuildHudAligned` 路由至世界锁定 4:3 弧面 HUD）**：
  - `0x1B77`：冬雪场景屏幕边缘冰霜特效（居中 `(0.5, 0.5)` 对齐 4:3 弧面 HUD）
  - `0x280` / `0x281`：士气上升 / 下降特效（单独触发时右下角 `(0.85, 0.85)` 精确贴合士气条；与全屏边缘特效并发时维持居中 `(0.5, 0.5)` 避免边框跳动）
  - `0x2CC` / `0x2CD` / `0x2DB`：骑马/冲刺速度线（居中 `(0.5, 0.5)` 对齐 4:3 弧面 HUD）
  - `0x1F40` / `0x1F41`：战场前景/眩晕状态边缘特效（居中 `(0.5, 0.5)` 对齐 4:3 弧面 HUD）

### 3.4 `#319 Apply` 与 `Composite2` 逆向档案

- **执行链**：`#319 Apply (0x1FD2300)` → `0x1DE37F0`/`0x1DE3BC0`/`0x1DE3DF0` → 4+2 次资源绑定 `0x1FD5AF0` → `Composite2 (0x28A5AF0)`。
- **`Composite2 (0x28A5AF0)` 关键常量缓冲 `cbComposite`（`rbx`）布局**：
  - `+0x20/+0x24`（`+0x28` 启用）：`LensFlareProjPosFovScale`（来自 `[r8+0x138]`，`0x28A6020` 按 `u=0.5*X+0.5, v=0.5-0.5*Y` 转 UV 并乘视口宽高，注意源坐标本身由带非对称的 `viewProj` 投影得出，不应额外二次偏移）。
  - `+0x50..+0x5C`（`cb2[5]` = `g_vLimbDarkenningInfo`，写入点 `0x28A6247..0x28A626E`，由 `Apply` `0x1DDE964..0x1DDEAD3` / `0x1DE07B0` / `0x1DE1390` 填充）：`x = (aspect/(2*tan(vfov/2)))^2`（`cos⁴θ` 焦距项）、`y = R_start`、`z = 1/(R_end - R_start)`、`w = LimbDarkenningLinFade`（`pow(LimbDarkeningWeight, 1/2.2)`，引擎关闭时写 `-1.0f`）。经 `b1_n319_Apply_PS_aa75fdeffc279112.dxbc` 实测反汇编核实：像素着色器以 `if (0.0f < cb2[5].w)` 门控整段以硬编码 `(0.5, 0.5)` 为中心的 `cos⁴θ * mech(r)` 径向暗角（`L102, L193-L211`），无中心偏移 Uniform。由于 `0x28A626E..0x28A675A` 无提前返回或绕过路径，`FixComposite2RadialBlurCenter (0x28A675A)` 在 VR 立体下直接将 `[rbx+0x5C]` 置 `0.0f`，干净跳过整段径向暗角分支（`factor = 1.0f`，零额外 Hook、零鼻侧左右眼亮度差）。
  - `+0x80/+0x84`：`g_vRadialBlurCenter`（`version < 4` 写于 `0x28A633D..0x28A6359`，`version >= 4` 视口重映射覆写于 `0x28A6704..0x28A6752`，按 `((rawX + 1) * uScale + 2*uOff) - 1` 直接落在 **NDC `[-1, +1]` 空间**；`FixComposite2RadialBlurCenter` 挂于汇合点 `0x28A675A`，按 `(-P._31*uScale, +P._32*vScale)` 校准，**切勿错当 UV `[0,1]` 空间减半**）。
  - `+0xB0..+0xDC`：`g_vCompositeLastViewport`（`+0xB4 = vOffset`, `+0xBC = vScale`，`version >= 4` 在 `0x28A64A3..0x28A64BF` 无条件写入）与采样 UV 钳位边界。
  - `+0x190..+0x1AF`（`cb2[25..26]` = `g_vVerticalLimbDarkenningTopInfo` / `BottomInfo`，`version >= 0xB` 写于 `0x28A6A3E..0x28A6B5C`）：每组 `(weight, start, invSpan, exp)` 在 DXBC `L212-L252` 中仅按垂直 UV `r2.z = vOffset + vScale * v` 评估上下边渐变。`FixComposite2VerticalLimbDarkenning` 挂于 `0x28A6B4E`（`divss xmm9, xmm11`，距后续跳转落点 `0x28A6B5C` 恰 14B 且必满足 `version >= 0xB`），按 `K = 1 + |P._32|` 将 `topStart/topInvSpan` 与 `botStart/botInvSpan` 重映射至对称外包络 3D 仰角空间（`topStart' = topStart*K - |P._32|*(1-vOffset) + vScale*max(0,-P._32)`，`botStart' = botStart*K - |P._32|*vOffset - vScale*max(0,-P._32)`，`invSpan' = invSpan/K`），既保留原画上下氛围渐变又消除非对称上缘提前压暗。
  - **已登记其余后处理 Uniform（`0x28A7A00..0x28A9620`）**：`TinyChromaAberraAmount`、`DistortionStrength0/1`、`RadialBlur*`、`Bloom*`、`Tonemap*`、`DramaticColorGrading*`。
- **`plLensFlare`（`LensFlare2`，虚表 `0x359E0A8`，11-Pass 表 `0x3317DA0`）立体光学对齐**：
  - 实机日志证实《起源》太阳镜头光晕走主通道 A（`#319 Apply -> LensSimulate -> plLensFlare`），其中 `pass[5/8]`（`0x20/0x100` `DrawStarBurst*`）以精确非对称 `(sunNdcX, sunNdcY)` 为中心绘制太阳星芒（双目对齐误差 `0°`），而 `pass[6/9]`（`0x40/0x200` `ScatterLensGhostFromFunc*`，含 `LensHaloInfo0` 圆形光环）与 `pass[7/10]`（`0x80/0x400` `ScatterLensGhostFromImage*`）硬编码以屏幕中心 `(0, 0)` 而非各眼非对称光轴 `(-P._31, -P._32)` 散射鬼影和光环，导致左右眼光环水平错开 `(1-k)*(P._31_R - P._31_L) ≈ 16°..32°`（一左一右重影）。
  - 同时 `FixGlareHardcodedAspect (0x28942A4)` 仅在构造期运行（早于 OpenXR 激活），导致 `cbFlare2[2].xy`（`FlareScreenWhAspect`）在竖屏单眼目标上锁死 `16/9 = 1.778`。
  - 修复：`0x28948C1`（`SuppressStereoLensFlareGhosts`）在 VR 立体下清零 `r9d`（`GhostSpriteNum`）原生跳过 `0x40|0x80|0x200|0x400` 屏幕中心鬼影/光环而保留太阳中心星芒；`0x2893D53`（`FixStereoLensFlareCb`）将 `cbFlare2[2].xy` 更新为当前眼精确角纵横比 `P._22 / P._11` 并清零 `cbFlare2[3]`（`LensHaloInfo0`，`[rcx+0x30..+0x3C]`）；2D 平面态完全不介入。

### 3.5 全链路单位与特效头显视锥剔除逆向详解

打通了全部 7 条独立于主渲染相机的单位/弹道/特效可见性管线（实现位于 `src/katana_head_culling.cpp`）：

1. **逐单位模型视锥与遮挡剔除上下文 `cullCtx`（主因）**：`0x1810930`（唯一写入者）通过 `0x1810A94` / `0x1810DD4` 配对守卫临时替换栈上无头相机 `[rbp-0x80]`（1.35× 并集视野），离开后无条件还原原 2D 相机并把 `headEye` 写回 `cullCtx+0x50`，避免污染主相机 `[0x3BF4B10]`。
2. **场景裁剪管理器双槽拷贝 `[cullMgr+0x30 / +0x1F0]`（`0x3617E0`）**：28 处直接 `call 0x3617E0` 返回点外，其中 6 处核心场景相机更新器（`0x36BFA0`/`0x3E84E0`/`0x3EE8B0`/`0x9E3640`/`0x9E5C30`/`0x108AE90`）在写完 `[cullMgr+0x30]` 后立刻用**尾调用 `jmp 0x3617E0`** 写入 `[cullMgr+0x1F0]`（栈顶为祖父返回地址）。现通过线程局部 `(dst+0x1C0, origSrc)` 锁存一并接管 `[cullMgr+0x1F0]`，零新增 Hook。
3. **武将/单位同屏优先级与显示预算（`0x1E6380`）**：在 `0x1E6517` 重定向 `GetCamera_9EE0D0` 返回指针，防止视野外单位被写 `0x4B0`（离屏）。
4. **障碍物相机-主角间淡出层（`BattleObjVis` Layer-4）**：`0xFC7F45` 与 `0x1811345` 重定向至头显眼位。
5. **1024 项战场特效/物件可见性管理器（`0x42AD10`）**：`0x42AD1F` 重定向至头显剔除相机。
6. **`EffectInstance` 视角淡出/裁剪（`0x431790 -> 0x431A20`）**：`0x4317EF` 重定向 `[scene+0xB0]->vfunc(+0x38)` 至头显剔除相机，防止脱离 2D 视角后调用 `0x4411A0` 将特效透明度淡出隐藏。
7. **战场弹道/箭雨 VFX 视锥与距离裁剪及缩放（`0x51DB2` & `0x57AA8`）**：`0x51DB2` 在 `0x52025` 取 2D 相机 `[scene+0xB0]->vfunc(+0x40)(0)`，用相机前向与 `vfov (+0x148)` 做圆锥夹角判定（`0x521EC: ja 0x525AB`），一旦箭雨/弹道飞出 2D 游戏视角即跳过生成并主动销毁其 `EffectInstance`（表现为“飞到一半突然消失”）；随后在 `0x52637 -> 0x52644` 按相机眼距缩放特效矩阵，`0x57AA8 (0x57AD9)` 判定弹道距离与高度可见门限。现挂接 `0x52028`、`0x52644`（避开 `0x52630 -> 0x52644` 分支落点）与 `0x57ADC` 全部切至头显 1.35× 宽视野剔除相机。

**显式排除的调用点（禁止挂接）**：
- `0x80FA1` / `0xFF51E` / `0xFC9E6`：手柄摇杆朝向、移动方向与技能向量（必须保持原 2D 逻辑相机）。
- `0x3EE332` / `0x3EE56B` / `0x108A4D0` / `0x108AACD`：将 `[cullMgr+0x40/+0x50]` 写回逻辑相机 `eye`/`at`。
- `0x45BA66`（`0x3BEE4B0`）：旧级联阴影视锥（已由专门的阴影稳定化链路接管）。
- `0x184FDF0`（`ProjTwin`）：头顶 UI 多调用方共用，由 `katana_stereo_ui_overhead.cpp` 按返回地址精细区分。
- `0x1CFFDA1 -> 0x1EB8B80`（`OcclUpdateAll -> 0x23FEF00`）：在 `PrepareView` 之后按 `[scene + slot*8 + 0x18828]` 索引软件遮挡器（`slot 0` 有效、`slot 6` 为 `NULL`），以 `[rdx+0x00]`（`eye`）建 `[occl+0x30]` 遮挡块、以 `[rdx+0xF0]`（`viewProj`）+ `[rdx+0x148]` bit 1（反向深度）建 `[occl+0x40]` 6 平面视锥。**避坑**：`0x1CFFDAE`（`0x1CFFDA1 + 13B`）是条件跳转目标，禁止直接在 `0x1CFFDA1` 打 14B Hook；现挂函数入口 `0x1EB8B80` 替换为 1.25× 双目并集 `CameraFields`。

### 3.6 已核实固定结论与避坑清单（不再重复反汇编）

1. **`#328 StaticScreenLayout` 在整个雪地战斗中 `fallback=0/0`**：没有任何未绑定世界坐标的屏幕边 UI 走 `#328`；`#334 StaticScreenLayout` 永远在世界锁定 4:3 弧面柱面层上且 `asym=0`。任何“跟着头显在眼前的屏幕边缘特效”都在 `#319 Apply` 或 `#322 OldEffect (View 1)`，不要再查 `#328`/`#334`。
2. **`SetPreservedProjection` 数学已逐像素验算等价**：对通过 `views[1]/views[7]` 的 `viewProj` 投影的任意 3D 顶点，非对称下 `SetPreservedProjection` 落点与 `main` 的“对称投影 + OpenXR UV 裁剪”逐像素一致；若 `#322` 仍有异常，优先检查裁剪（如 `OldEffectFrustum`）或 2D/屏幕 UV 特效，不必怀疑投影符号。
3. **禁止按运行时（如 SteamVR vs VirtualDesktop）分叉 HUD 或渲染策略**：统一走标准 OpenXR 柱面层与共享投影逻辑。
4. **主太阳 CSM + `#28 LightPass` 局部灯阴影安全共享规则**：
   - 主方向光 CSM 仅共享 `ShadowWrapper +0x08/+0x20`，**绝不跳过**右眼 `SubLightShadow (+0x30..+0x48)` 与 `TertiaryShadow (+0x50)`；
   - `#28 LightPass`（`0x1FA629D` / `0x1FAA3BA` / `0x1FAD9A2`）在 `0x1EA3435 -> 0x1EFEE30/0x1EF9C70/0x1EFA680` 中生成的 `view+0x3C78`（点光）、`+0x3C80`（聚光）、`+0x3D50`（投影灯链表）、`+0x3D58`（体积灯链表）均为纯世界空间数据；右眼必须先由 `StereoLocalLightListSwap` 临时指向左眼的 4 份列表（确保灯光下标与共享图集 slice、`renderContext+0xB0` 阴影矩阵 100% 一一对应，彻底根除人物斜向白斑），方可安全跳过右眼重复绘制，离开封装图时无条件还原。
5. **非对称下 `BuildProj (0x23BFCF0)` 与 `PerspFovRh (0x197B160)` 的已知合法调用者**：`#334 StaticScreenLayout`（`0x27F1A8E`/`0x27F1D09`/`0x27F1D97`）与 `#008 SkyAmbient` 均为 `asym=0` 正常对称调用，无需拦截；带 `[CLOBBER!]` 的调用者（`#079`/`#313 OldEffect 0x246A744`、`#205 StaticNature 0x2668B13`、`#223 NatureSky 0x2616BBC`）均已有对应还原 Hook。
6. **`Composite2` 径向模糊中心 `0x28A6704..0x28A6752` 已核实为 NDC `[-1, +1]` 空间**：公式精确匹配 `(-P._31*uScale, +P._32*vScale)`，无 2× 系数错位，排查技能模糊/重影时无需重拆该段。
7. **软件遮挡器槽位共享与 `0x1CFFDA1` 禁挂规则**：`[scene + slot*8 + 0x18828]` 仅 `slot 0` 有遮挡器（`slot 6 == NULL`），`0x1CFFDA1` 后 `+13B`（`0x1CFFDAE`）为分支落点不可打 14B Hook，必须挂入口 `0x1EB8B80` 喂双眼并集 `CameraFields`。
8. **`VolumetricFog`（`0x2661C2F`/`0x2662214`）每眼独立 `VolFogState` 与运动自适应时序超采样**：两条路径入口 `r9 -> rsi` 为无头 `CameraFields*`（`+0x00` eye、`+0x70` view、`+0xF0` viewProj）、`r8 -> r14` 为 `VolFogState*`（`+0x20` `gPrevW2P`、`+0x60/+0x68/+0x70` 3D 乒乓历史体纹理）、`rcx -> rbx` 为 `VolFogRenderer*`（`+0x38` LCG 抖动种子），分别在 `0x2661DB1`/`0x2662396` 将 `ebp`（`cvtdq2ps`）写入 `[rbx+0x1E0]`（`cb1[11].x` 4×4 抖动种子，并由 `0x26629E2` 控制多轮 `bpl`），在 `0x2661DD6`/`0x26623BB` 将 `xmm12` 写入 `[rbx+0x1E4]`（`cb1[11].y` `TemporalFactor`）。经 `0x1CAA078 -> 0x265F880` / `0x1CAA230 -> 0x2660800` 与 `0xA9910DB8.g1s` 核实：**左右子图的 `#131 VolumetricFogScatter` 节点各自拥有完全独立的 `VolFogState` 与 `VolFogRenderer`（零跨眼历史共享）**；经 `ShearCameraFieldsRsiInvView (0x2661B5E/0x2662143)` 后 `L1624..L1651` 的非对称重投影代数精确。此外 `OldEffect_Exec (0x1EEB361..0x1EEB387 -> 0x1F31C60 -> 0x3BBBA78)` 直接将 `sVolumetricFogMap` 绑定到 `#313 OldEffect` 火焰/火光粒子，且 `L1227` 对所有点光源阴影（`sPointShadwoMapArray t13`，赤壁之战 52 盏火光点光）仅做 **1 次未滤波二值阴影采样**；若长期硬关 `xmm12 = -1.0f`，会直接把粗糙的头显锁定 3D 体素格（~19×19 px）与单点阴影网格暴露在远处火光光晕上随转头移动。现由 `KatanaVolumetricFogTemporalController`（`ControlVolumetricFogStereoTemporal`）按每眼 `(eye, r14)` 独立跟踪帧间旋转角与位移：常规注视与较快转头（`≤ 4.5°/帧`，72–90 Hz 下约 320–400°/s）完整保留引擎原生 16 帧 4×4 时序超采样彻底抹平火光阴影网格，`4.5°..9.5°/帧` 线性衰减并在有效权重 `< 0.35` 时同步置 `ebp = 0xFFFFFFFF` 禁抖动，急甩头（`≥ 9.5°/帧`）、切镜位移（`≥ 4.5 m/帧`）或检测到跨眼共享 `r14` 时瞬间回退 `-1.0f` 防止窗光等 `s9` clamp-to-edge 边缘拖影。另经 `0x189E3CC..0x189E3E0`、`0x189FDD0`、`0x1ED54FA` 与 `0x2F95AE0` 核实：DLSS/DLAA 的非对称投影、抖动与天空/几何速度均数学精确，但引擎将 `#313 OldEffect` 透明加色特效（火光、大地图光圈）画在 `#319 Apply`（DLSS/DLAA）之前且未向 Streamline 提交 Reactive/Transparency Mask，故开启 DLSS/DLAA 时透明粒子随急转头借背景运动矢量重投影产生的轻微残影属引擎原生 DLSS 管线特性。
9. **View 1 士气 UI / 箭雨单眼裁剪根治与世界/士兵阴影密度约束（`OldEffect::IsEmitterCulled 0x241F23C`、`VfxSlotOpacity 0x2190F0A/0x2191463`、`Csm2a_1 0x1F09FDA`）**：`OldEffectFrustum (0x24166F1)` 保持 `1.65×` 余量，`views[1/7]+0x3980` 扩宽至 `1.60×` 双目并集，`MirrorOldEffectMergeMask (0x1A1BD1C)` 对 View 1 位（`slot 1 | slot 7`）做并集保留。此外实测发现两处导致赤壁之战部分箭雨“仅单眼可见或提前被裁”的引擎裁剪缺陷：① `OldEffect::IsEmitterCulled (0x241F100`，被 `0x21902EA`/`0x2190CE4`/`0x24656B3` 逐眼调用) 在 `0x241F23C` 直接以单眼紧致非对称 `CameraFields.viewProj ([rsp+0x110])` 调 `Frustum::SetFromViewProj (0x24D2740)` 裁发射器 OBB，使跨越单眼鼻侧/外缘的箭雨群或宽幅特效仅在一只眼通过裁剪，现通过 `KatanaBinocularCullVpCache` 按 64B `view` 矩阵匹配将 `[rsp+0x110]` 替换为双眼完全一致的 `1.60×`（View 1 为 `1.65×`）双目并集 `viewProj`；② `VfxSlotOpacityA/B (0x2190F0A/0x2191463)` 运行在后台视图作业线程（`0x1EA5D14`/`0x1EA63D8`），此前用渲染线程 `thread_local recording.pair` 门控导致 100% 空转，现改为跨线程原子状态 `!IsKatanaFlat2dPresentation()` 真正恢复 `slot 0 -> slot 6` 与 `slot 1/7` 逐槽透明度镜像。阴影方面，经反汇编核实：`Csm2a_1 (0x1F09FDA..0x1F0A0E6)` 与 `Csm2c (0x1F0AA83..0x1F0AB8A)` 为 `WorldShadowRenderer (+0x20)`（士兵/马匹/建筑/地形，且 `OldEffect_Exec 0x1EEB23E` 与 `VolumetricFog 0x1ED198D` 亦采样此阴影）构造**非锥形全宽矩形包围盒** `[-far*tanX-1, +far*tanX+1] × [-far*tanY-1, +far*tanY+1] × [-far, -near]`（仅主角 `CharaShadow` 传非空 `[rbp+0x238]` AABB 在 `0x1F0A0EC` 覆写为 ~2m 紧致包围盒，故主角阴影不受相机 FOV 影响）。此前 `StabilizeKatanaShadowCamera` 的 `1.80×/1.45×` 放大（且 `ShadowMaster` 稳定 `[rbp+0x190]` 后进入 `Csm*` 可能二次放大至 `2.95×2.95`）使包围盒面积膨胀至平面 16:9（`0.736×0.414`）的 **17×–28.5×**、纹素宽 **4×–5×**，导致 `WorldShadowRenderer (0x1EF16E0..0x1EF1766)` 的 `SlopeScaledDepthBias` 把士兵阴影从两侧严重侵蚀成异常细线。现由 `ShadowMaster` 记录已稳定栈地址与视图矩阵供 `StabilizeShadowBuilderCamera` 跳过杜绝二次稳定/二次缓坡回弹，并将 `StabilizeKatanaShadowCamera` 收敛为紧凑 `5°..25°` C¹ Hermite 缓坡（最大斜率 `1.68×`、最大滞后仅 `7.1°`）+ 严格幂等包围盒（`shadowTanX ∈ [1.35, 1.45]`、`shadowTanY ≤ 0.78`，面积较旧版骤降 **5×–8×**、纹素密度提升 **2.1×–2.7×**），既完整覆盖左右眼外缘与高大建筑又恢复士兵与场景物体正常阴影粗细。
10. **自动 A/B 诊断探针（`katana_asymmetric_probe.cpp`）默认关闭**：日常游玩不安装 4 处探针 Hook、不触发 120 帧锁姿态回读；仅在设置环境变量 `DWORIGINS_VR_ASYM_PROBE=1` 时启用（静态审计仍覆盖全部 4 处签名）。
11. **2D 平面场景 16:9 比例归一化（零新增 Hook、不触碰游戏内 4:3 弧面 HUD）**：`katana_xr_resolution.cpp` 全局将 3D 离屏目标与 DLSS 锁定为头显竖屏单眼分辨率（如 `3072×3264`，比例 `0.9412`）；在 2D 平面展示期间（标题、简报、暂停、结算、据点菜单、加载、过场回退等 `UseMenuQuad()` / 单眼态），`NativeStereoCoordinator` 设置 `SetKatanaFlat2dPresentation(true)`，复用现有 `PrepareView (0x1CFFd77)` 与 `FixApplyAspect (0x1FD2757)`，跳过旧跟踪态泄露并将对称 3D 相机（`slot 0` / `slot 1`）的 `P._11`、`aspect` 及 `Apply` 纵横比平滑归回 `16:9`（经 `HdrOutput Mode=3` 全屏贴回 `3840×2160` 桌面/2D 平面层后像素严格 1:1）；游戏内 3D 立体时的 `#334` 4:3 弧面 HUD（`3.36m × 2.52m`）完全保持原样。
12. **大地图悬浮城镇 UI 与战场任务信标引擎级真实归属 + 方案 A 世界锁轴（`0x15E6270` + `0x11CD2F0` 7 路 `SetRootPos` 归属）**：
    - **已排除的错误方案**：禁止对未归属（`group == nullptr`）的 `#328` 图元用合成 `sortZ` 聚类缓存（曾试验 `KatanaUnownedSortZAnchorCache`，已彻底删除）做二次锚点提升。原因：① `WorldMapTownWidget::UpdatePos (0x15E6270)` 对同一城镇控件的子槽位（`0x21..0x33`，含图标/文字/底影）逐层叠加 `+0.00219..+0.00819` 的 `sortZ` 偏移；② `0x1605E96` 在同一世界坐标用 `sortZ` 偏移绘制一对兄弟控件 `[rbx+0x88]`/`[rbx+0x90]`（如战场任务信标上下两段）。合成聚类会把同一控件的组件、阴影与信标上下节拆成独立 `0.38×` 缩放碎片，且各层反算深度微小差异会造成左右眼分离程度不同。
    - **根治方案**：① 挂接 `WorldMapTownWidget::UpdatePos (0x15E6270)`（验 `[rcx+0x4A9] != 0` 仅限 `#328`，读 `[rdx+0x10..+0x18]` + `[rdx+0x20]` 高度偏移与 `[rdx+0x38]` `sortZ`，用 `TrackWorldToScreenOverheadUi` 缓存的当前场景 `headVp` 登记为 `owner = rcx` 的真实锚点，10 ns 后于 `0x15E633D` 经 `SetRootPos(slot=0) -> BindUnitLayout` 自动将整张 `Layout*` 下全部子槽 `0x21..0x33` 与阴影统一绑定至同一世界锚点与 `rootCanvas`）；② 在现有 `BindUnitLayout (0x11CD2F0)` 内校验 `SetRootPos (0x17E3890)` 调用栈 `[rsp+0x70]`，直接为其余全部 6 路 `#328` `MiscA`（`0x1289615`/`0x1289761`/`0x1289D5B`）与 `MiscB`（`0x1605E96` 双兄弟控件 / `0x1608E72` / `0x1609382`）调用方提交 `UiWidget*` 真实归属（0 新增 Hook）；③ 全部已归属锚点通过 `BuildKatanaOverheadRayElement` 方案 A 世界锁轴渲染（仰角 `≤ 30°` 时 `up = (0, 1, 0)` 严格竖直不前倾且上下两段零缝衔接，大地图俯视 `≥ 45°` 锁定固定 `22°` 世界倾角不随头显晃动），未归属回退保持 `1.0×` 原生射线比例绝不拆散。
13. **`plLensFlare`（`LensFlare2`）太阳光晕双目错位根治（`0x28948C1` & `0x2893D53`）**：详见 3.4 节；在 VR 立体下抑制以屏幕中心 `(0, 0)` 对称散射的 `ScatterLensGhostFromFunc*` / `ScatterLensGhostFromImage*` 鬼影与 `LensHaloInfo0` 圆形光环，保留精确锁在各眼太阳投影位置上的 `DrawStarBurstPS` 星芒并将 `cbFlare2[2].xy` 校正为单眼角纵横比 `P._22 / P._11`。
14. **大地图“按 A 进入城镇 / 进入小战斗”及战场互动提示防反向跟随头显（`0x15F1E4D` & `0x128ADFA`）**：两处提示共用同一 `#334` 2D HUD 控件类（`0x14E2E60`，其 `0x14E389B`/`0x14E3977` 无条件清零 `SslInstance+0x194` bit 1，始终绘制在世界锁定的正前方 4:3 弧面 HUD 上而非 `#328`）。此前 `TrackWorldToScreenOverheadUi (0x184FDF0)` 将这两路 `WorldToScreen` 替换为头显追踪相机，导致头向右转时角色投影向左移，使固定 `#334` 面板上的提示随头显反方向移动/旋转。现对 `0x15F1E4D` 与 `0x128ADFA` 保留原生无头显旋转的 2D 游戏相机（仅用 `NormalizeKatanaFlat2dAspect` 归一化至 16:9 画布比例）并移除失效的 `0x15F1EB9` `#328` 挂接点，使提示稳稳固定在正前方 4:3 弧面 HUD 上。
15. **DLC 旅店任务标识及大地图/旅店靠近展开大 UI 保留在 `#328` 3D 立体世界空间（`0x15CF327` & `0x15E6270`）**：平面版为了防止被墙体/人物深度遮挡，有两套世界投影控件会在特定状态下清除 `SslInstance+0x194` bit 1（把原本在 `#328` 的世界图标强制切到固定 `#334` 2D HUD，同时 `MiscB` 仍持续喂入头显追踪坐标，导致图标瞬间跳到 HUD 上并随头显反向滑动）：① `Helper_15cf2d0 (0x15CF2D0)`（由 `0x1608E83`/`0x16094A7` 为旅店与大地图 NPC/任务/靠近展开标识调用）在 `[rdi+0x20D] != 0`（任务/展开态）或 `[rdi+0x210] != 0`（`0x1609494` 选中的最近交互目标）时清 `bl = 0`、清零 `xmm7 (sortZ)` 并在 `0x15CF38C` 切 `#334`；② `WorldMapTownWidget::UpdatePos (0x15E6270)` 在靠近或聚焦城镇/设施（`[TownData+0x98] & 0x180`）时由 `0x15E54ED` 清零 `[rcx+0x4A9]` 并在 `0x15E62B7` 切 `#334`。由于 VR 立体下 `#328` 已在 `0x1EEE9B9` 关闭场景硬件深度遮挡（`depthOff=1/1`），现通过 `KeepMiscBHelperWorldSpace (0x15CF327 -> 0x15CF342)` 保留 `bl = 1` 与真实 `sortZ`，并在 `RecordWorldMapTownMarker (0x15E6270)` 中对未居中缩放（`[rcx+0x490] <= 1e-4f`）且拥有合法前方 3D 投影与 `sortZ` 的控件恢复 `[rcx+0x4A9] = 1`，使旅店任务标识与靠近展开的大号交互 UI 均留在物体正上方的 `#328` 3D 立体空间中平滑展开，不再跳到 HUD 或随头显反向移动。
16. **全场景 3D 云雾/烟尘/火光公告牌世界朝向稳定化（全场景统一与大地图一致全锁）与转头火光暗影扫动根因**：
    - **已排除假说**：`StaticNature::CloudParticle`（`Flag & 0x10-4`，`0x25E4210`）通过实测解码 `SYS DB 0x908AB6E2`（全 73 套环境预设）确认 `0/73` 的 `CloudParticleNum (0xE56E804B)` 非零，且为曲面 XZ 网格而非面朝相机公告牌；`OldEffect` 的 `0x245A287`（`[r8+0x100]`）与 `OE_DepthColl (0x2445BB4)` 读取 `[EffectMgr+0x3CF0/+0x3D30]` / `[CameraFields+0x70]` 而非 `[OldEffectCamera+0x80]`；`#28 LightPass`（`0x1FAA2C0`）渲染世界对齐 6 面立方体贴图且不读 `View+0x3980`；`VolumetricFog`（`#131`）与 `ClusteredDeferredShading2Pass`（`sSslShadow`）均已核实无转头裁剪缺陷。
    - **全引擎公告牌链路与火光暗影扫动根因**：`S080_CONTINENTMAP` 含 237 处 `Stage Effect (0xE736B039)`（64.5 MB `2FTK0000` `OldEffect` 包 `0x9E367C8C`），赤壁之战等全部战场与大地图共用同一套引擎公告牌管线，且朝向矩阵与 `ViewProj`（`mW2P`/`matW2C`）完全解耦：① `OldEffect` CPU 帧构建（`0x2465541 -> 0xD89A40` 写 `invView` 至 `[rbx+0x60]`，再经 `PackBillboard 0x246B8C0` 打包法线/切线）与 GPU Compute Shader（`OldEffect::SetCamera 0x246A670` 先用真实立体 `view` 与非对称 `proj`/`proj2` 算完 `[rbx+0x100]` `viewProj` 与 `[rbx+0x1B0]` `viewProj2`，随后 `0x2422878..0x2424A4B` 共 20 处对 `[rbx+0x80]` 调 `Mat4_InvertRigid 0xD89A40` 上传 `matLookAt` 与相机轴）；② Katana `Billboard` 网格材质三处理器：`0x2270330`（全向公告牌）、`0x22705B0`（LookAt 公告牌）、`0x2270900`（Y 轴公告牌）。此前战场模式采用的“35°..75° 2.8× 甩头偏航死区”会让宽幅加色火光卡片在转头时猛然甩转并斜插进船身/甲板/火盆深度后方，触发硬件深度裁剪与 `sDepth` 淡出形成“黑影扫过火光闪烁”，叠加上游阴影相机 `15°..30°`（2.75×）急促追随共同导致转头火光闪烁。
    - **全场景统一实现**：5 处挂接点（`0x2465546`、`0x246A88B`、`0x22703BD`、`0x22706A1`、`0x2270999`）在命中主 3D 立体眼时统一以 `fullLock = true` 调用 `BuildKatanaStabilizedBillboardViewPair`，大地图、赤壁之战等全部战场与旅店均 100% 锁定原 2D 游戏逻辑相机朝向（转头 0° 旋转、零甩头插穿），同时保留每眼真实立体 `ViewProj`，并配合 `StabilizeKatanaShadowCamera` 的 `5°..25°` C¹ Hermite 缓坡、防二次稳定守卫与紧凑幂等包围盒（见第 9 条）及 `ControlVolumetricFogStereoTemporal`（见第 8 条）彻底根除转头火光阴影移动与士兵阴影过细问题。
17. **运行期取消 EXE 固定版本/SHA-256 强拦截（`src/game_build.cpp`）**：`GetSupportedGame()` 仍核对当前进程名为 `DWORIGINS.exe`，不再按固定文件大小（`66,051,064`）与 SHA-256 硬拦截启动；各 Hook 安装器继续严格校验每处指令字节签名（`memcmp`），确保游戏微调/无偏移小更新可直接生效，同时若大更新移动了函数偏移仍会安全跳过而不崩溃。
18. **第一梯队零画损右眼世界空间 GPU 去重（`#012`、`#013`、`#023 A`，附 `#023 B` / `#026 SubLight` 留单眼实证）**：
    - **`#012 ComputeSkinning`（`0x1E8F57A` & `0x1EF6F60`）**：实测 `0x1EF6F21` 主相机循环向 `0x1E8F560` 传 `arg5 = 0`（关闭引擎内置的 `0x1E963D4` 每部件 `lastSkinnedFrame[frame&1][part] == [renderCtx+0x844]` 去重，而阴影循环 `0x1EF6FDF`/`0x1EF703F` 传 `1`；`[renderCtx+0x844]` 仅在帧首 `0x1C50B90` 自增 1 次，双眼同帧号）。现于 `0x1E8F57A` 在右眼将 `[rsp+0xB0]` 置 `1`，复用 Katana 原生逐部件帧号去重——左眼已蒙皮的共享世界空间顶点缓冲（`[renderCtx+0x1000+(frame&1)*8]`）直接跳过重复 GPU CS 派发，同时仅出现在右眼极外缘的士兵仍正常蒙皮（零 T-Pose 风险）；主方向光 CSM 已共享时于 `0x1EF6F60` 同步跳过右眼 4 级联太阳阴影投射者蒙皮循环。
    - **`#013 SimulationMeshUpdate`（`0x1E9682A`）**：`0x1E96770 -> 0x25BDB90` 仅校验本帧已蒙皮（双眼均为真）且完全无帧号去重，此前右眼会对同一共享蒙皮缓冲二次派发布料/头发物理计算着色器（既浪费 GPU 又导致披风/头发 2× 步进）。现以 `(rcx = 角色实例蒙皮绑定, r13 = SimulationMesh 对象)` 组合键通过零分配 `StereoSimMeshDedupSet` 逐实例去重，左眼已模拟实例在右眼经 `0x1E9682A -> je 0x1E96A28` 干净返回 `1`，右眼独有边缘角色仍正常执行 1× 模拟。
    - **`#023 TerrainA`（`0x1EE9A92`）与 `#023 B` 实证**：`0x1CFC249` 为各槽位克隆 `[View+0x3D28]` 容器及 `0x78B` 矩形数组（`0x1E27CE0`），但指向相同的 5 张世界空间地形目标纹理（`+0x00..+0x20`），且 `0x21A43E0` 不读任何眼相机矩阵也不清空绘制计数；现用 `ComputeTerrainAtlasSignature` 校验 5 张目标指针与矩形内容完全一致后于 `0x1EE9A92` 跳过右眼重复贴图。`#023 B`（`[View+0x3D30] -> 0x21A0BA0`）已在左眼末尾 `0x21A0D87` 将队列计数 `[rbp+0x430]` 清零且涉及瓦片引用锁释放（`0x21A0DE3`/`0x21A0E25`），故保留原生不跳过。
    - **`#026 SubLightShadow (+0x30..+0x48)` 与 `TertiaryShadow (+0x50)` 留单眼实证**：`0x1EA31E6` 按各眼独立阴影投射列表 `[View+0x3A60]` 索引 `6..9` 计算 `[View+0x3D64]` 掩码，由 `0x1F2DD80`（5 处着色读取）与 `0x1FA00BE`（体积雾 `TertiaryShadow`）消费；主太阳 CSM 与 `#28 LightPass` 局部灯阴影已完全共享，保留 `SubLightShadow`/`TertiaryShadow` 每眼私有确保零画质回退。

---

## 4. 离线静态审计与逆向工具链

| 工具脚本 | 功能 |
| --- | --- |
| `tools/audit_stereo_hooks.py` | **核心安全门禁**：解析全部 `src/*.cpp` 中的 Hook 站点，对照 `DWORIGINS.exe` 校验：① EXE SHA-256 一致；② 每个挂接点字节签名完全匹配；③ 任意两站点间距 ≥ 14 字节（零重叠）；④ 扫描全 `.text` 确认无直接跳转/调用落入 `[rva+1, rva+13]` 补丁窗口 |
| `tools/native_view_pe.py` | PE 节映射、RVA/文件偏移互转、`.pdata` 函数边界查询与代码引用扫描基类 |
| `tools/audit_native_graph_schema.py` | 提取 Katana 原生渲染图节点 Schema 与依赖边 |
| `tools/audit_render_bindings.py` | 审计渲染图资产的视图槽位资源绑定清单 |
| `tools/extract_object_dependencies.py` | 按对象 ID 递归提取 Katana 资产依赖图 |
| `tools/prepare_geometry_eye.py` / `prepare_offscreen_eye.py` / `prepare_reflection_eye.py` | 辅助推导右眼几何、离屏 Apply 与私有反射通道的补丁偏移 |
| `tools/sync_re_catalog.py` | **逆向知识库自动化引擎**：`--sync` 从源码自动同步本文档挂接统计与全量 RVA 附录、`--check` 校验零漂移与零异常字符、`--query <RVA/VA/通道/症状>` 秒级检索全部逆向文档与邻近 Hook（自动换算 `0x14xxxxxxx` 虚拟地址） |
| `tools/package_release.py` | 打包分发 zip 并输出 SHA-256 |

```powershell
# 1. 静态安全审计
python tools/audit_stereo_hooks.py "<游戏目录>\DWORIGINS.exe" "<MSVC路径>\bin\Hostx64\x64\dumpbin.exe"
# 2. 逆向知识库秒级检索（支持 VA 自动转 RVA 及邻近 Hook 查找）
python tools/sync_re_catalog.py --query 0x1424166c7
python tools/sync_re_catalog.py --query OldEffectFrustum
# 3. 修改 Hook 或逆向笔记后同步并校验零漂移
python tools/sync_re_catalog.py --sync
python tools/sync_re_catalog.py --check
```

---

## 5. 游戏版本升级时的 RVA 迁移手册

1. **基线锁定**：计算新版 `DWORIGINS.exe` 的文件字节数与 SHA-256，更新 `src/game_build.cpp` 与 `tools/audit_stereo_hooks.py`。
2. **定位核心锚点**：利用字符串常量、虚表（`kStaticTerrainVtable`、`plEyeAdaptation2`、`NatureSky`/`VCLOUD`/`SSL`/`OceanSim`/`Composite2` 调试名）及调用图重定位函数入口。
3. **逐文件迁移并重采签名**：按 `audit_stereo_hooks.py` 报错核对寄存器与栈帧偏移，更新 `Site` 的 RVA 与特征数组。
4. **门禁验证**：① `audit_stereo_hooks.py` 报 **0 findings**；② `sync_re_catalog.py --sync` 与 `--check` 通过；③ Release 编译与全部 CTest 单元测试 100% 通过；④ 实机核验战斗、大地图、雪地、水面、阴影、菜单、DLSS 开/关与转头剔除。

---

<!-- AUTO:APPENDIX_START -->
## 6. 附录：全部 339 处静态审计挂接点完整 RVA 清单（Build 21711288 / `asymmetric-rendering`）

下表由 `tools/sync_re_catalog.py --sync` 按源码与 `tools/audit_stereo_hooks.py` 规则自动提取，按源文件和 RVA 升序排列，与代码 100% 同步。

### `katana_asymmetric_probe.cpp`（4 处）

| RVA | 签名符号 | 回调 / 挂接点 | 签名字节数 |
| --- | --- | --- | ---: |
| `0x197B160` | `kMatrixPerspectiveFovRhBytes` | `ObservePerspectiveFovRhHook` | 16 |
| `0x1C54A51` | `kBeforeWorldNodeBytes` | `BeforeWorldNodeHook` | 16 |
| `0x23BF030` | `kCameraUpdateBytes` | `ObserveCameraUpdateHook` | 16 |
| `0x23BFCF0` | `kBuildProjectionBytes` | `ObserveBuildProjectionHook` | 16 |

### `katana_dlss_stereo.cpp`（17 处）

| RVA | 签名符号 | 回调 / 挂接点 | 签名字节数 |
| --- | --- | --- | ---: |
| `0x189DCCE` | `kFreeResourcesCallBytes` | `FreeRightDlssResources` | 10 |
| `0x189DD98` | `kCleanupPlanesBytes` | `CleanupRightDlssPlanes` | 14 |
| `0x189DE70` | `kViewSettingEntryBytes` | `EnterDlssViewSetting` | 12 |
| `0x189DFC9` | `kViewSettingResetBytes` | `PropagateDlssReset` | 11 |
| `0x189E09E` | `kDlssSetOptionsCallBytes` | `RedirectDlssSetOptions` | 10 |
| `0x189E1DD` | `kViewSettingExitBytes` | `LeaveDlssViewSetting` | 12 |
| `0x189E210` | `kApplyEntryBytes` | `EnterDlssApply` | 11 |
| `0x189E3B2` | `kApplyPayloadFillBytes` | `AllocateDlssEvalPayload` | 11 |
| `0x189E69F` | `kApplyDrsClearBytes` | `ClearRightEffectsDrsRect` | 12 |
| `0x189E700` | `kDecodeEntryBytes` | `EnterDlssDecode` | 10 |
| `0x189E87F` | `kDecodeTag3CallBytes` | `RedirectDlssTag3` | 10 |
| `0x189E8FE` | `kDecodeEvaluateCallBytes` | `RedirectDlssEvaluate` | 15 |
| `0x189E933` | `kDecodeExitBytes` | `LeaveDlssDecode` | 12 |
| `0x189FADF` | `kDlssgForceOffBytes` | `ForceDlssFrameGenOff` | 12 |
| `0x18A043B` | `kDlssSetConstantsCallBytes` | `RedirectDlssSetConstants` | 14 |
| `0x18A0752` | `kDecodeTag1CallBytes` | `RedirectDlssTag1` | 11 |
| `0x18A09FB` | `kDecodeTag2CallBytes` | `RedirectDlssTag2` | 11 |

### `katana_eye_bindings.cpp`（4 处）

| RVA | 签名符号 | 回调 / 挂接点 | 签名字节数 |
| --- | --- | --- | ---: |
| `0x4DAB0F` | `kReserve` | `ReserveArchive` | 12 |
| `0x4DAB99` | `kAppend` | `AppendEyePlanes` | 12 |
| `0x9185F0` | `kForget` | `ForgetGraph` | 15 |
| `0x1922F9F` | `kBind` | `BindEyeNode` | 11 |

### `katana_eye_output.cpp`（1 处）

| RVA | 签名符号 | 回调 / 挂接点 | 签名字节数 |
| --- | --- | --- | ---: |
| `0x22509A0` | `drawFlush` | `EyeOutputDrawFlush` | 18 |

### `katana_head_culling.cpp`（17 处）

| RVA | 签名符号 | 回调 / 挂接点 | 签名字节数 |
| --- | --- | --- | ---: |
| `0x52028` | `kProjectileVfxConeCamBytes` | `ApplyHeadTrackedProjectileVfxCull` | 16 |
| `0x52644` | `kProjectileVfxScaleCamBytes` | `ApplyHeadTrackedProjectileVfxScale` | 16 |
| `0x57ADC` | `kProjectileVfxRangeCamBytes` | `ApplyHeadTrackedProjectileVfxCull` | 16 |
| `0x1E6517` | `kCharPrioGetCamBytes` | `ApplyHeadTrackedCharPriority` | 16 |
| `0x28AF32` | `kMasterFrustumPrimaryBytes` | `ApplyHeadTrackedMasterSoldierFrustum` | 16 |
| `0x28AFFE` | `kMasterFrustumSecondaryBytes` | `ApplyHeadTrackedMasterSoldierFrustum` | 16 |
| `0x3617E0` | `kFrustumCopyEntryBytes` | `ApplyHeadTrackedCullingFrustum` | 16 |
| `0x42AD1F` | `kEffectsVisGetCamBytes` | `ApplyHeadTrackedEffectsVisibility` | 16 |
| `0x4317EF` | `kEffectInstanceFadeCamBytes` | `ApplyHeadTrackedEffectInstanceFade` | 16 |
| `0xD90DBF` | `kSceneSecondaryFrustumBytes` | `ApplyHeadTrackedSceneSecondaryFrustum` | 16 |
| `0xFC7C12` | `kBattleObjVisGetCamBytes` | `ApplyHeadTrackedBattleObjectVis` | 16 |
| `0xFC7F45` | `kBattleObjFadeABytes` | `ApplyHeadTrackedBattleObjFade` | 16 |
| `0x17B2463` | `kProjectWorldPtPostBytes` | `ApplyHeadTrackedUiDepthProjection` | 16 |
| `0x1810A94` | `kUnitCullCtxBeforeBytes` | `BeforeUnitCullCtxWrite` | 16 |
| `0x1810DD4` | `kUnitCullCtxAfterBytes` | `AfterUnitCullCtxWrite` | 16 |
| `0x1811345` | `kBattleObjFadeBBytes` | `ApplyHeadTrackedBattleObjFade` | 16 |
| `0x184FB40` | `kProjIntEntryBytes` | `ApplyHeadTrackedScreenChecks` | 16 |

### `katana_native_views.cpp`（16 处）

| RVA | 签名符号 | 回调 / 挂接点 | 签名字节数 |
| --- | --- | --- | ---: |
| `0x42B57C` | `kEffectSubmitViewSelectBytes` | `ObserveEffectViewSubmit` | 16 |
| `0x1AD8530` | `kBeginBytes` | `BeginJob` | 8 |
| `0x1AD85A7` | `kCullMaskBytes` | `IncludeRightInCull` | 11 |
| `0x1AD862C` | `kCulledBytes` | `ObserveCulledView` | 15 |
| `0x1AD8682` | `kFinishBytes` | `FinishJob` | 11 |
| `0x1CFDDA7` | `kCameraHdriBytes` | `PrepareCameraHdri` | 8 |
| `0x1CFDE94` | `kPrimarySlotsBytes` | `PrepareEffectsCamera` | 11 |
| `0x1CFF569` | `kSavedCameraHistoryBytes` | `ObserveNativeCameraHistoryWrite` | 9 |
| `0x1CFF699` | `kGlobalSceneUpdateBytes` | `SkipRightGlobalSceneUpdate` | 11 |
| `0x1CFFD77` | `kCameraBytes` | `PrepareView` | 8 |
| `0x1CFFF29` | `kPublishViewBytes` | `VerifyConstructedView` | 9 |
| `0x1CFFF6C` | `kWrite3A7CAfterBytes` | `SyncRightViewHdriFogMask` | 14 |
| `0x1D00E01` | `kPostBuildViewParamBytes` | `SyncRightPostBuildViewParam` | 9 |
| `0x1EA47F9` | `kPostBuildLightCameraBytes` | `StabilizePostBuildLightCamera` | 16 |
| `0x1EA4ADA` | `kPostBuildLightMutateBytes` | `DeduplicatePostBuildLightMutation` | 16 |
| `0x1EB8B80` | `kOcclUpdateAllBytes` | `WidenOcclUpdateAllCamera` | 16 |

### `katana_present_source.cpp`（5 处）

| RVA | 签名符号 | 回调 / 挂接点 | 签名字节数 |
| --- | --- | --- | ---: |
| `0x21FCD70` | `kEntryBytes` | `PresentEntry` | 23 |
| `0x21FD069` | `kRecordBytes` | `TargetRecord` | 19 |
| `0x21FD235` | `kPresentBytes` | `DxgiPresentCall` | 17 |
| `0x22554E8` | `kExecuteBytes` | `ExecuteCommandLists` | 21 |
| `0x225550A` | `kPostSignalBytes` | `PostSignal` | 11 |

### `katana_scene_registration.cpp`（61 处）

| RVA | 签名符号 | 回调 / 挂接点 | 签名字节数 |
| --- | --- | --- | ---: |
| `0x19C7042` | `kWorldRegBytes` | `RegisterRightWorld` | 12 |
| `0x19C70A8` | `kWorldOpacityBytes` | `MirrorRightWorldOpacity` | 15 |
| `0x19C7252` | `kPostHiddenCullBytes` | `RegisterRightWorldPostHidden` | 16 |
| `0x19EB99C` | `kCameraFxRegBytes` | `RegisterRightPlaceables` | 12 |
| `0x1A012EF` | `kDynRegBytes` | `RegisterRightPlaceables` | 10 |
| `0x1A1BD1C` | `kOldEffectMergeBytes` | `MirrorOldEffectMergeMask` | 16 |
| `0x1AD7A05` | `kWorkerReg1Bytes` | `RegisterRightPlaceables` | 10 |
| `0x1AD7B18` | `kWorkerReg2Bytes` | `RegisterRightPlaceables` | 10 |
| `0x1ADA255` | `kListReg1Bytes` | `RegisterRightPlaceables` | 10 |
| `0x1ADA389` | `kListReg2Bytes` | `RegisterRightPlaceables` | 10 |
| `0x1CFB910` | `kSub_1cfb910` | `ExtendSubmitR8` | 8 |
| `0x1CFBA20` | `kSub_1cfba20` | `ExtendSubmitR8` | 8 |
| `0x1CFBB70` | `kSub_1cfbb70` | `ExtendSubmitR8` | 8 |
| `0x1CFBDC0` | `kSub_1cfbdc0` | `ExtendSubmitR8` | 8 |
| `0x1CFBEC0` | `kSub_1cfbec0` | `ExtendSubmitR8` | 8 |
| `0x1CFC0B0` | `kSub_1cfc0b0` | `ExtendSubmitR8` | 8 |
| `0x1CFC1B0` | `kSub_1cfc1b0` | `ExtendSubmitR8` | 8 |
| `0x1CFC3D0` | `kSub_1cfc3d0` | `ExtendSubmitR8` | 8 |
| `0x1CFC5A0` | `kSub_1cfc5a0` | `ExtendSubmitR8` | 8 |
| `0x1CFC6E0` | `kSub_1cfc6e0` | `ExtendSubmitR9` | 8 |
| `0x1CFC840` | `kSub_1cfc840` | `ExtendSubmitR9` | 8 |
| `0x1CFCA40` | `kSub_1cfca40` | `ExtendSubmitR9` | 8 |
| `0x1D00E54` | `kViewLightBuildPostBytes` | `SyncRightViewLightBuildPost` | 16 |
| `0x1D04B30` | `kSceneLightMaskBytes` | `RegisterRightLightsRcx` | 10 |
| `0x1D04CE0` | `kSub_1d04ce0` | `ExtendSubmitR8` | 8 |
| `0x1D052A0` | `kSub_1d052a0` | `ExtendSubmitR8` | 8 |
| `0x1D058A0` | `kSub_1d058a0` | `ExtendSubmitR8` | 8 |
| `0x1D05C20` | `kSub_1d05c20` | `ExtendSubmitR8` | 8 |
| `0x1D05F40` | `kSub_1d05f40` | `ExtendSubmitR8` | 8 |
| `0x1D06020` | `kSub_1d06020` | `ExtendSubmitR8` | 8 |
| `0x1D060A0` | `kSub_1d060a0` | `ExtendSubmitR8` | 8 |
| `0x1D06490` | `kSub_1d06490` | `ExtendSubmitR8` | 8 |
| `0x1D068B0` | `kSub_1d068b0` | `ExtendSubmitR8` | 8 |
| `0x1D06950` | `kSub_1d06950` | `ExtendSubmitR8` | 8 |
| `0x1D06CA0` | `kSub_1d06ca0` | `ExtendSubmitR8` | 8 |
| `0x1D07050` | `kSub_1d07050` | `ExtendSubmitR8` | 8 |
| `0x1D07420` | `kSub_1d07420` | `ExtendSubmitR8` | 8 |
| `0x1D07760` | `kSub_1d07760` | `ExtendSubmitR8` | 8 |
| `0x1D079B0` | `kSub_1d079b0` | `ExtendSubmitR8` | 8 |
| `0x1D07BE0` | `kSub_1d07be0` | `ExtendSubmitR8` | 8 |
| `0x1D07D00` | `kSub_1d07d00` | `ExtendSubmitR8` | 8 |
| `0x1D07E10` | `kSub_1d07e10` | `ExtendSubmitR8` | 8 |
| `0x1D08260` | `kSub_1d08260` | `ExtendSubmitR8` | 8 |
| `0x1D084B0` | `kSub_1d084b0` | `ExtendSubmitR8` | 8 |
| `0x1D08660` | `kSub_1d08660` | `ExtendSubmitR8` | 8 |
| `0x1D09A30` | `kSub_1d09a30` | `ExtendSubmitRsp28` | 8 |
| `0x1D09B80` | `kSub_1d09b80` | `ExtendSubmitRsp30` | 8 |
| `0x1D09CE0` | `kSub_1d09ce0` | `ExtendSubmitR8` | 8 |
| `0x1D09EA0` | `kSub_1d09ea0` | `ExtendSubmitR8` | 8 |
| `0x1D09F40` | `kSub_1d09f40` | `ExtendSubmitR8` | 8 |
| `0x1D0A0F0` | `kSub_1d0a0f0` | `ExtendSubmitR8` | 8 |
| `0x1D1E41D` | `kSpatialRegBytes` | `RegisterRightPlaceables` | 10 |
| `0x1D1F043` | `kGroupRegBytes` | `RegisterRightPlaceables` | 10 |
| `0x1D236AF` | `kFrustumEaxBytes` | `ExtendFrustumCheckEax` | 12 |
| `0x1D2FF62` | `kFilteredRegBytes` | `RegisterRightPlaceables` | 10 |
| `0x1DFE097` | `kDirectionalMaskBytes` | `RegisterRightLightsRbx` | 10 |
| `0x1DFE225` | `kDirectionalAltMaskBytes` | `RegisterRightLightsRax` | 13 |
| `0x1E08D30` | `kShadowMaskLoopBytes` | `ExtendShadowMaskLoop` | 16 |
| `0x1EC27F4` | `kPreExposureLightTableBytes` | `SyncRightPreExposure` | 15 |
| `0x1F554DE` | `kStaticTerrainMaskBytes` | `RegisterRightStaticTerrain` | 9 |
| `0x1F56A81` | `kFrustumR15Bytes` | `ExtendFrustumCheckR15` | 12 |

### `katana_stereo_asymmetric_fx.cpp`（40 处）

| RVA | 签名符号 | 回调 / 挂接点 | 签名字节数 |
| --- | --- | --- | ---: |
| `0x1ADC709` | `kPostInvView1adc709Bytes` | `ShearPostInvView1adc` | 16 |
| `0x1ADE173` | `kPostInvView1ade173Bytes` | `ShearPostInvViewR14` | 16 |
| `0x1ADF7A2` | `kPostInvView1adf7a2Bytes` | `ShearPostInvViewR14` | 16 |
| `0x1AE0859` | `kPostInvView1ae0859Bytes` | `ShearPostInvView1ae0` | 16 |
| `0x1AE9BDB` | `kPostInvView1ae9bdbBytes` | `ShearPostInvView1ae9` | 16 |
| `0x1CB2229` | `kHdrVRadialBlurBytes` | `FixHdrVRadialBlurCenter` | 16 |
| `0x1CB2876` | `kHdrOutputInvViewBytes` | `ShearHdrOutputInvView` | 16 |
| `0x1DE3D63` | `kApplySubInvView1de3d63Bytes` | `ShearApplySubInvView` | 16 |
| `0x1E8C62A` | `kApplyVRadialBlurBytes` | `FixApplyVRadialBlurCenter` | 16 |
| `0x1E8C9F7` | `kAtmosRampInvViewBytes` | `ShearAtmosRampInvView` | 16 |
| `0x22703BD` | `kKatanaBillboardFullBytes` | `LockWorldMapKatanaBillboardFull` | 16 |
| `0x22706A1` | `kKatanaBillboardLookAtBytes` | `LockWorldMapKatanaBillboardLookAt` | 16 |
| `0x2270999` | `kKatanaBillboardYAxisBytes` | `LockWorldMapKatanaBillboardYAxis` | 16 |
| `0x236B2A0` | `kHeightFogInvViewBytes` | `ShearCameraFieldsRsiInvView<asym_probe::AsymHookId::HeightFogInvView>` | 16 |
| `0x236C3AA` | `kFog2InvViewBytes` | `ShearCameraFieldsRsiInvView<asym_probe::AsymHookId::HeightFogInvView>` | 16 |
| `0x236ECE7` | `kSsaoRadiusScaleBytes` | `FixSsaoRadiusScale` | 16 |
| `0x236F85D` | `kSsao2RayParamBytes` | `FixSsao2RayParam` | 16 |
| `0x2382A26` | `kClusterLightV2ABytes` | `FixClusterLightV2Frustum` | 16 |
| `0x2382EE7` | `kClusterLightV2BBytes` | `FixClusterLightV2Frustum` | 16 |
| `0x238327D` | `kVolScatterInvViewBytes` | `ShearCameraFieldsRsiInvView<asym_probe::AsymHookId::VolScatterInvView>` | 16 |
| `0x2391585` | `kFrustumWiden2391585Bytes` | `WidenFrustumCornerTwin<CamReg::Rdi` | 16 |
| `0x23A5F63` | `kFrustumWiden23a5f63Bytes` | `WidenFrustumCornerTwin<CamReg::Rdi` | 16 |
| `0x23A9A53` | `kFrustumWiden23a9a53Bytes` | `WidenFrustumCornerTwin<CamReg::Rsi` | 16 |
| `0x23A9F7E` | `kFrustumWiden23a9f7eBytes` | `WidenFrustumCornerTwin<CamReg::Rdi` | 16 |
| `0x23AD751` | `kFrustumWiden23ad751Bytes` | `WidenFrustumCornerTwin<CamReg::Rbx` | 16 |
| `0x23AE36C` | `kFrustumWiden23ae36cBytes` | `WidenFrustumCornerTwin<CamReg::Rbx` | 16 |
| `0x23AFF0B` | `kFrustumWiden23aff0bBytes` | `WidenFrustumClampRegs` | 16 |
| `0x24166F1` | `kOldEffectFrustumBytes` | `WidenOldEffectFrustum` | 16 |
| `0x2465546` | `kOldEffectCpuBillboardBytes` | `LockWorldMapOldEffectCpuBillboard` | 16 |
| `0x246A744` | `kOldEffectProj1Bytes` | `PreserveOldEffectProj1` | 16 |
| `0x246A877` | `kOldEffectProj2Bytes` | `PreserveOldEffectProj2` | 16 |
| `0x246A88B` | `kOldEffectGpuBillboardBytes` | `LockWorldMapOldEffectGpuBillboard` | 16 |
| `0x264DB68` | `kStaticNature264ProjBytes` | `PreserveStaticNature264Proj` | 16 |
| `0x2661B5E` | `kVolFogAInvViewBytes` | `ShearCameraFieldsRsiInvView<asym_probe::AsymHookId::VolFogInvView>` | 16 |
| `0x2662143` | `kVolFogBInvViewBytes` | `ShearCameraFieldsRsiInvView<asym_probe::AsymHookId::VolFogInvView>` | 16 |
| `0x2893D53` | `kLensFlareCbAspectBytes` | `FixStereoLensFlareCb` | 16 |
| `0x28948C1` | `kLensFlareGhostGateBytes` | `SuppressStereoLensFlareGhosts` | 16 |
| `0x289F864` | `kLegacyRadialBlurBytes` | `FixLegacyRadialBlurCenter` | 16 |
| `0x28A675A` | `kComposite2RadialBlurBytes` | `FixComposite2RadialBlurCenter` | 16 |
| `0x28A6B4E` | `kComposite2VertLimbBytes` | `FixComposite2VerticalLimbDarkenning` | 16 |

### `katana_stereo_exposure_fx.cpp`（15 处）

| RVA | 签名符号 | 回调 / 挂接点 | 签名字节数 |
| --- | --- | --- | ---: |
| `0x1CA3187` | `kSceneLuminance` | `MatchSceneLuminance` | 8 |
| `0x1CA33EC` | `kExposureScale` | `MatchExposureScale` | 12 |
| `0x1CA3728` | `kPublishExposure` | `MatchPublishedExposure` | 16 |
| `0x1DE01EF` | `kLensSimulateModeGlobalBytes` | `IsolateLensSimulateModeGlobal` | 16 |
| `0x1DE0208` | `kLensSimulateFirstExecBytes` | `SyncRightLensFirstExec` | 14 |
| `0x1FB7314` | `kTemporalReflection` | `ProtectPrimaryReflectionHistory` | 9 |
| `0x1FBBF3A` | `kTemporalReflectionMerge` | `SkipRightTemporalReflectionMerge` | 10 |
| `0x1FCDF29` | `kToneMapScale` | `MatchToneMapScale` | 8 |
| `0x1FCF75F` | `kApplyExposure` | `MatchApplyExposure` | 10 |
| `0x1FD2F4D` | `kApplyEa2SwapGateBytes` | `GuardRightApplyEa2Swap` | 16 |
| `0x1FD2F90` | `kApplyEa2SwapAfterGetBytes` | `SubstituteRightApplyEa2Texture` | 16 |
| `0x1FD305E` | `kApplyEa2FinalizeBytes` | `FinalizeApplyEa2Texture` | 16 |
| `0x1FD4E04` | `kApplyResetPlaneClearBytes` | `ProtectPrimaryEa2ResetClear` | 16 |
| `0x28A34A0` | `kEa2IsPassEnabledBytes` | `SkipRightEa2ComputePass` | 16 |
| `0x28A468A` | `kEa2LastWant4kBytes` | `SyncEyeAdaptation4KCB` | 16 |

### `katana_stereo_shadows_fx.cpp`（49 处）

| RVA | 签名符号 | 回调 / 挂接点 | 签名字节数 |
| --- | --- | --- | ---: |
| `0xCB7450` | `kWorldShadowUpdateBytes` | `InvalidateSharedStaticShadowCache` | 16 |
| `0xCB752C` | `kWorldShadowKeyBytes` | `IsolateWorldShadowKey` | 14 |
| `0xCBB5C0` | `kShadowGlobalObjBytes` | `RearmShadowGlobalReset` | 15 |
| `0x1A6AC70` | `kPointShadowSlot` | `EnableRightSubLightShadow` | 13 |
| `0x1A6ACD0` | `kSpotShadowSlot` | `EnableRightSubLightShadow` | 14 |
| `0x1CA0911` | `kCheckSkip10Bytes` | `ClearCheckSkip10` | 16 |
| `0x1CA096C` | `kCheckSkip12Bytes` | `BypassCheckSkip12` | 16 |
| `0x1CAB78B` | `kVolFogHelperSlotBytes` | `EnableVolFogRightPointShadow` | 14 |
| `0x1CAC166` | `kMeshletResolveLodSlotBytes` | `MaskMeshletResolveLodSlot` | 16 |
| `0x1CAC6C1` | `kMeshletHiZSlotBytes` | `MaskMeshletHiZSlot` | 16 |
| `0x1CB7103` | `kHelperPointShadowGateBytes` | `EnableHelperRightPointShadow` | 16 |
| `0x1CF5AD8` | `kSsaoRayParam1Bytes` | `FixSsaoRayParam1` | 16 |
| `0x1CF6F96` | `kSsaoRayParam2Bytes` | `FixSsaoRayParam2` | 16 |
| `0x1E8F57A` | `kComputeSkinningDedupBytes` | `DedupRightComputeSkinning` | 16 |
| `0x1E9682A` | `kSimMeshDedupBytes` | `DedupRightSimulationMesh` | 16 |
| `0x1E9B9EF` | `kShadowMasterCopy1Bytes` | `StabilizeShadowMasterCamera<0x190>` | 16 |
| `0x1E9C782` | `kShadowMasterCopy2Bytes` | `StabilizeShadowMasterCamera<0x3c80>` | 16 |
| `0x1EBB827` | `kShadowBuilderCsm1CopyBytes` | `StabilizeShadowBuilderCamera<-0x50` | 16 |
| `0x1EC7C00` | `kDecalRoadBytes` | `FallbackRightDecalRoad` | 16 |
| `0x1ED182D` | `kVolFogSkyLightBytes` | `SupplyVolFogRightSkyLight` | 16 |
| `0x1EE9A92` | `kTerrainAtlasAGateBytes` | `ShareStereoTerrainAtlasA` | 16 |
| `0x1EF10B1` | `kWorldShadowMainGateBytes` | `ShareStereoDirectionalShadow` | 15 |
| `0x1EF1433` | `kShadowCascadeCacheOob` | `FixRightShadowCascadeCache` | 14 |
| `0x1EF6F60` | `kComputeSkinningShadowGateBytes` | `SkipRightShadowComputeSkinning` | 16 |
| `0x1EFEC24` | `kShadowBuilderRegBCopyBytes` | `StabilizeShadowBuilderCamera<-0xd0` | 16 |
| `0x1F09EC0` | `kShadowBuilderCsm2aCopyBytes` | `StabilizeShadowBuilderCamera<-0x30` | 16 |
| `0x1F0A41C` | `kShadowBuilderCsm2aCopyBytes` | `StabilizeShadowBuilderCamera<-0x30` | 16 |
| `0x1F0A986` | `kShadowBuilderCsm2cCopyBytes` | `StabilizeShadowBuilderCamera<-0x50` | 16 |
| `0x1F0B162` | `kShadowBuilderCsm2aCopyBytes` | `StabilizeShadowBuilderCamera<-0x30` | 16 |
| `0x1F267B2` | `kShadowBuilderCsm2aCopyBytes` | `StabilizeShadowBuilderCamera<-0x30` | 16 |
| `0x1F90706` | `kDeferredPointShadowGateBytes` | `EnableDeferredRightPointShadow` | 16 |
| `0x1F9C415` | `kOldEffectSlot0Bytes` | `EnableRightOldEffectPass` | 15 |
| `0x1FA629D` | `kLocalLightShadowGateBytes` | `ShareStereoLocalLightShadows` | 16 |
| `0x1FAA3BA` | `kLocalLightShadowDx12GateBytes` | `ShareStereoLocalLightShadowsDx12` | 16 |
| `0x1FAD9A2` | `kLocalLightShadowDx12TailBytes` | `RecordLeftLocalLightShadowFlagsDx12` | 16 |
| `0x1FD2757` | `kApplyAspectBytes` | `FixApplyAspect` | 14 |
| `0x2190F0A` | `kVfxSlotOpacityABytes` | `MirrorVfxSlotOpacityA` | 16 |
| `0x2191463` | `kVfxSlotOpacityBBytes` | `MirrorVfxSlotOpacityB` | 16 |
| `0x2372DF4` | `kClusterCullFrustum1Bytes` | `FixClusterLightFrustum<asym_probe::AsymHookId::ClusterFrustum1>` | 16 |
| `0x2373286` | `kClusterCullFrustum2Bytes` | `FixClusterLightFrustum<asym_probe::AsymHookId::ClusterFrustum2>` | 16 |
| `0x241F23C` | `kOldEffectEmitterCullFrustumBytes` | `WidenOldEffectEmitterCullFrustum` | 16 |
| `0x2661C2F` | `kVolumetricFogHistory1Bytes` | `ControlVolumetricFogStereoTemporal` | 16 |
| `0x2662214` | `kVolumetricFogHistory2Bytes` | `ControlVolumetricFogStereoTemporal` | 16 |
| `0x28942A4` | `kLensFlareAspectBytes` | `FixGlareHardcodedAspect` | 17 |
| `0x28969D9` | `kSunProjPosEnterBytes` | `IsolateSunProjPosHistory` | 14 |
| `0x289BDAA` | `kMotionBlurHistoryBytes` | `IsolateMotionBlurHistory` | 16 |
| `0x28A0E31` | `kGlare2AspectBytes` | `FixGlareHardcodedAspect` | 16 |
| `0x28A79D7` | `kGlare3AspectBytes` | `FixGlareHardcodedAspect` | 15 |
| `0x28AF574` | `kGlare4AspectBytes` | `FixGlareHardcodedAspect` | 17 |

### `katana_stereo_sky.cpp`（26 处）

| RVA | 签名符号 | 回调 / 挂接点 | 签名字节数 |
| --- | --- | --- | ---: |
| `0x1CB1D1B` | `kApplyLightShaftSunListBytes` | `FallbackApplyLightShaftSunList` | 16 |
| `0x1CB30D9` | `kApplySunGlareListPath1Bytes` | `FallbackApplySunGlareList` | 16 |
| `0x1CB4731` | `kApplySunGlareListPath2Bytes` | `FallbackApplySunGlareList` | 16 |
| `0x1EA5360` | `kGetSkyLightByMaskBytes` | `FallbackGetSkyLightByMask` | 16 |
| `0x1ED85FC` | `kStaticNatureFlag4ProjBytes` | `PreserveStaticNatureFlag4Projection` | 14 |
| `0x1EDACF1` | `kStaticNatureGlobalUv1Bytes` | `LockStaticNatureGlobalUv<0x3c2a090` | 11 |
| `0x1EDB83E` | `kStaticNatureGlobalUv2Bytes` | `LockStaticNatureGlobalUv<0x3c2a088` | 12 |
| `0x1EDC140` | `kBattleSkyDomeZeroBytes` | `PreserveBattleSkyDomeZeroOrigin` | 12 |
| `0x1EDC4A9` | `kBattleSkyDomeShiftBytes` | `PreserveBattleSkyDomeShifted` | 12 |
| `0x1EE00BB` | `kSkyUpdate` | `ResolveRightSkyUpdate` | 9 |
| `0x1EE04A7` | `kNatureSkyUpdateProj` | `PreserveNatureSkyUpdateProjection` | 14 |
| `0x1EE11A9` | `kSkyAmbient` | `ResolveRightSkyAmbient` | 14 |
| `0x1EE1FB4` | `kSkyProjection` | `PreserveSkyProjection` | 10 |
| `0x1EE2BA9` | `kCloudSample` | `MatchCloudSample` | 13 |
| `0x1EE4515` | `kSkySplitComposite` | `ObserveSkyComposite` | 9 |
| `0x1EE4568` | `kSkySingleComposite` | `ObserveSkyComposite` | 9 |
| `0x1EF72FA` | `kLightingInput` | `ResolveRightLightingInput` | 15 |
| `0x1FC941A` | `kSkyDraw` | `ResolveRightSkyDraw` | 9 |
| `0x1FC95BA` | `kSkyDrawResult` | `ObserveSkyDrawResult` | 10 |
| `0x2616BBC` | `kSkyRayOptics` | `PreserveSkyRayOptics<1>` | 14 |
| `0x2616E91` | `kSkyRayCorners` | `AlignSkyRayCorners` | 15 |
| `0x261701A` | `kSkyRayOptics` | `PreserveSkyRayOptics<4>` | 14 |
| `0x2617FBE` | `kCloudCoordinates` | `AlignCloudCoordinates` | 16 |
| `0x267C908` | `kHorizonClipUpABytes` | `PreserveHorizonClipUpA` | 16 |
| `0x267CB5D` | `kHorizonClipAExitBytes` | `FixHorizonClipAAsymmetricY` | 16 |
| `0x267CCB6` | `kHorizonClipUpBBytes` | `PreserveHorizonClipUpB` | 15 |

### `katana_stereo_ui.cpp`（2 处）

| RVA | 签名符号 | 回调 / 挂接点 | 签名字节数 |
| --- | --- | --- | ---: |
| `0x1CADD8C` | `kHdrOutputMode3Bytes` | `CaptureEyeBeforeHdrOutputMode3` | 16 |
| `0x1EEE600` | `kSslDispatchBytes` | `SSL_Dispatch inline hook` | 16 |

### `katana_stereo_ui_overhead.cpp`（13 处）

| RVA | 签名符号 | 回调 / 挂接点 | 签名字节数 |
| --- | --- | --- | ---: |
| `0x10B3747` | `kOverworldDoneBytes` | `FinishOverworldProjection` | 9 |
| `0x128B8F3` | `kMiscACommit1Bytes` | `CommitPendingOwnerMarker<kMiscACall1RetRva>` | 12 |
| `0x128D6B2` | `kMiscACommit2Bytes` | `CommitPendingOwnerMarker<kMiscACall2RetRva>` | 12 |
| `0x128E2F0` | `kMiscADoneBytes` | `FinishMiscProjection<kMiscDepthAReturnRva>` | 12 |
| `0x1385435` | `kOverworldMapCommitBytes` | `CommitPendingOwnerMarker<kOverworldMapCall1RetRva>` | 12 |
| `0x1385548` | `kOverworldMapCommitBytes` | `CommitPendingOwnerMarker<kOverworldMapCall2RetRva>` | 12 |
| `0x15CF327` | `kMiscBHelperWorldGateBytes` | `KeepMiscBHelperWorldSpace` | 16 |
| `0x15E6270` | `kWorldMapTownUpdateBytes` | `RecordWorldMapTownMarker` | 16 |
| `0x17B24A9` | `kUnitDepthMapBytes` | `ReadUnitDepthMap` | 12 |
| `0x17C5360` | `kMiscBDoneBytes` | `FinishMiscProjection<kMiscDepthBReturnRva>` | 12 |
| `0x17E8914` | `kUnitDoneBytes` | `FinishUnitProjection` | 15 |
| `0x17E8980` | `kUnitApplyScreenPosBytes` | `ForceUnitUiWorldSpace` | 16 |
| `0x184FDF0` | `kWorldToScreenBytes` | `TrackWorldToScreenOverheadUi` | 16 |

### `katana_stereo_ui_packets.cpp`（10 处）

| RVA | 签名符号 | 回调 / 挂接点 | 签名字节数 |
| --- | --- | --- | ---: |
| `0x11CD2F0` | `kUnitRootBytes` | `BindUnitLayout` | 15 |
| `0x17E59A0` | `kAttachedUnitRootBytes` | `BindAttachedUnitLayout` | 16 |
| `0x218F7C7` | `kWorkerCloneBeginBytes` | `TrackWorkerCloneBegin` | 12 |
| `0x218F7F1` | `kWorkerPushPacketBytes` | `TrackWorkerPushPacket` | 12 |
| `0x280BB22` | `kQueuePushDrawPacketBytes` | `TrackQueuePushDrawPacket` | 16 |
| `0x283E2E5` | `kDrawPacketCloneBytes` | `TrackDrawPacketClone` | 11 |
| `0x2846EB6` | `kDrawPacketNodeBytes` | `TrackDrawPacketNode` | 13 |
| `0x2847A3E` | `kTextClone1Bytes` | `TrackTextClone` | 13 |
| `0x2848E76` | `kDrawPacketSubBytes` | `TrackDrawPacketSub` | 13 |
| `0x2849416` | `kTextClone2Bytes` | `TrackTextClone` | 13 |

### `katana_stereo_ui_ssl.cpp`（17 处）

| RVA | 签名符号 | 回调 / 挂接点 | 签名字节数 |
| --- | --- | --- | ---: |
| `0x1EEE9B9` | `kSslDepthDisableBytes` | `DisableOverheadDepthTest` | 12 |
| `0x1FE3556` | `kSslViewIdBytes` | `EnterStaticScreenLayout` | 16 |
| `0x2261983` | `kSslUploadVpBytes` | `OverrideStaticScreenLayoutViewProj` | 16 |
| `0x27F3B8C` | `kSslDrawListEmptyBytes` | `ObserveSslDrawListEmpty` | 11 |
| `0x27F6FA4` | `kRawMainZ` | `ReadSslElementZ<0>` | 10 |
| `0x27F6FEC` | `kSslDrawBatchMainBytes` | `TransformSslDrawBatchMainMatrix` | 16 |
| `0x27F7460` | `kCase9DirectBytes` | `RecordCase9TextOwner<false>` | 16 |
| `0x27F759D` | `kCase9IndirectBytes` | `RecordCase9TextOwner<true>` | 12 |
| `0x27F7697` | `kCase9ThirdPathBytes` | `RecordCase9TextThirdPath` | 13 |
| `0x27F8350` | `kSslBlurCompositeBytes` | `RestoreSslBlurCompositeMatrix` | 16 |
| `0x27F9330` | `kHudCase5EntryBytes` | `ObserveHudCase5` | 12 |
| `0x27F9F8F` | `kRawSingleItemBytes` | `RecordSslSingleUploadItem` | 13 |
| `0x27FA034` | `kRawBatchZ` | `ReadSslElementZ<1>` | 10 |
| `0x27FA07C` | `kSslDrawBatchBytes` | `TransformSslDrawBatchMatrix` | 16 |
| `0x27FB7AA` | `kRawSingleZ` | `ReadSslElementZ<2>` | 12 |
| `0x27FB802` | `kSslUploadMat1Bytes` | `TransformSslSingleMatrix` | 16 |
| `0x28504F0` | `kHudCase6EntryBytes` | `ObserveHudCase6` | 12 |

### `katana_stereo_water_fx.cpp`（18 处）

| RVA | 签名符号 | 回调 / 挂接点 | 签名字节数 |
| --- | --- | --- | ---: |
| `0x1EDAFA6` | `kStaticNatureOceanRippleBytes` | `SyncOceanSimRipples` | 16 |
| `0x1FC6DAC` | `kStaticNatureExecDtBytes` | `SyncStaticNatureDeltaTime` | 19 |
| `0x21A6716` | `kWaterRendererAInlineUpdateBytes` | `SkipRightWaterObjAInlineUpdate` | 16 |
| `0x25E2EE0` | `kStaticNatureReflectionUvBytes` | `SyncStaticNatureReflectionUv` | 16 |
| `0x25E7D10` | `kStaticNatureSecondaryUvBytes` | `SyncStaticNatureSecondaryUv` | 16 |
| `0x25FA630` | `kWaterObjAVirtualUpdateBytes` | `SkipRightWaterObjAVirtualUpdate` | 16 |
| `0x25FB37A` | `kWaterObjADrawAUploadGateBytes` | `SkipRightWaterObjADrawUpload` | 16 |
| `0x25FB42F` | `kWaterObjADrawAGpuBuildBytes` | `SkipRightWaterObjADrawGpuBuild` | 16 |
| `0x2665EF2` | `kOceanSimFftUploadGateBytes` | `SkipRightOceanSimFftUpload` | 16 |
| `0x26662B0` | `kOceanSimVirtualUpdateBytes` | `SyncOceanSimUpdate` | 15 |
| `0x2666456` | `kOceanSimCpuFftDispatchBytes` | `SkipRightOceanSimCpuFftDispatch` | 16 |
| `0x26664CC` | `kOceanSimUpdateTailBytes` | `CopyOceanSimUpdateTail` | 12 |
| `0x266746F` | `kOceanSimGpuBuildGateBytes` | `SkipRightOceanSimGpuBuild` | 16 |
| `0x2668610` | `kOceanSimDrawFftBindBytes` | `BindLeftOceanFftTexture` | 16 |
| `0x2668B13` | `kOceanSimMeshProjBytes` | `PreserveOceanSimMeshProjection` | 14 |
| `0x26697A4` | `kOceanSimDrawWaveRtBindBytes` | `BindLeftOceanWaveRtTexture` | 16 |
| `0x266B4B2` | `kOceanSimSecondaryProjBytes` | `PreserveOceanSimSecondaryProjection` | 16 |
| `0x26B9119` | `kOceanFftCreateSeedBytes` | `SeedStereoOceanFft` | 17 |

### `katana_stock_stereo.cpp`（9 处）

| RVA | 签名符号 | 回调 / 挂接点 | 签名字节数 |
| --- | --- | --- | ---: |
| `0x7ADD8C` | `kLoadChildren` | `LoadBattleChildren` | 10 |
| `0x7ADE2E` | `kRightBattleChild` | `TrackRightBattleChild` | 7 |
| `0xD8F909` | `kSelectB` | `SelectGraph` | 9 |
| `0x18A0C5D` | `kDlssEvaluation` | `ObserveDlssEvaluation` | 7 |
| `0x18E76C0` | `kSelectA` | `SelectGraph` | 15 |
| `0x1CA0ED3` | `kGuardRight` | `GuardRightChild` | 9 |
| `0x1CA0FB7` | `kEnter` | `EnterChild` | 10 |
| `0x1F9F135` | `kWorldView` | `ObserveWorldView` | 10 |
| `0x1FCF6EB` | `kApplyView` | `ObserveApplyView` | 16 |

### `katana_stock_stereo_passes.cpp`（4 处）

| RVA | 签名符号 | 回调 / 挂接点 | 签名字节数 |
| --- | --- | --- | ---: |
| `0x1C54C07` | `kAfterApply` | `AfterWorldNode` | 12 |
| `0x1CA1009` | `kLeave` | `LeaveWrapper` | 10 |
| `0x1FD6670` | `kBeginSceneExecuteBytes` | `BeforeBeginScene` | 18 |
| `0x1FD718A` | `kEndSceneExecuteBytes` | `BeforeEndScene` | 14 |

### `katana_xr_resolution.cpp`（11 处）

| RVA | 签名符号 | 回调 / 挂接点 | 签名字节数 |
| --- | --- | --- | ---: |
| `0xCC337A` | `kRenderCtxResLoopBytes` | `OverrideRenderCtxResolution` | 16 |
| `0xCC3481` | `kUpscalerDirtyCheckBytes` | `TriggerUpscalerXrReconfigure` | 15 |
| `0xCC34E8` | `kUpscalerConfigureTargetBytes` | `OverrideUpscalerTargetResolution` | 16 |
| `0x1C7D900` | `kSetScissorFromSurfaceBytes` | `ClampSetScissorSurfaceToColor` | 16 |
| `0x1C9FE20` | `kApplyViewportColorOnlyBytes` | `ClampApplyViewportPreferColor` | 16 |
| `0x1C9FF9E` | `kRestoreViewportFromPtrBytes` | `ClampRestoreViewportSurfaceToColor` | 16 |
| `0x1CAE071` | `kHdrOutputForcePushBytes` | `ForceOffscreenHdrOutputForXr` | 16 |
| `0x1CAE08E` | `kHdrOutputSdrCheckBytes` | `BypassHdrOutputSdrGateForXr` | 16 |
| `0x1CAE1CE` | `kHdrOutputPushExtentBytes` | `OverrideOffscreenHdrOutputExtent` | 16 |
| `0x1CAE312` | `kHdrOutputDepthCheckBytes` | `AllowSupersampledHdrOutput` | 16 |
| `0x1CB8710` | `kSetViewportFromSurfaceBytes` | `ClampSetViewportSurfaceToColor` | 16 |
<!-- AUTO:APPENDIX_END -->
