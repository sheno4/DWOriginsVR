# Katana Engine 二进制逆向手册与 268 处 Hook 全景清单

本文档记录 `DWOriginsVR` 针对《真三国无双：起源》（*DYNASTY WARRIORS: ORIGINS*）光荣特库摩自研 **Katana Engine（Direct3D 12）** 进行纯二进制逆向分析得到的引擎内部结构、全局符号、268 处静态校验挂接点、全链路单位头显视锥剔除逆向结论，以及未来游戏版本升级时的 RVA 迁移手册。

> **目标二进制基线**
> - 可执行文件：`DWORIGINS.exe`（Steam App `2384580` / Steam Build `21711288` / 文件版本 `1.0.1.2`）
> - 镜像基址：`0x140000000`（下文地址如无特殊说明均为相对镜像基址的十六进制 RVA）
> - 文件大小：`66,051,064` 字节
> - SHA-256：`5b8599854143ef7483b272dfa28f7cae616add6b2a8c31550c8a0c8eb1bd63d9`
> - 静态审计结论：`tools/audit_stereo_hooks.py` 校验 **18 个现役文件 / 268 处挂接点 / 0 项异常**

---

## 1. Katana Engine 核心内存布局与全局符号

### 1.1 关键结构体偏移（逆向实测）

| 结构体 | 大小 / 关键偏移 | 用途说明 |
| --- | --- | --- |
| `Scene` | `+0xB0` 相机管理器接口；`+0x18610` 活跃 `Package*`；`+0x19870` 已构建视图槽位掩码；`+0x198A0` 当前相机历史表（步长 `0x150`）；`+0x1C2A0` 旧帧相机历史表；`+0xAA0` 副裁剪视锥平面 | 战场与大地图的顶层场景对象，驱动全部视图槽位（`0..15`）构建与提交 |
| `Package` | `+0x158` 视图指针数组 `View*[16]`（左眼 `slot 0`、右眼 `slot 6`、左/右特效辅槽 `slot 1/7`）；`+0x25E` 丢模拟帧补偿字节；`+0x950` 当前历史相机库；`+0x3350` 旧历史相机库 | 逻辑线程到渲染线程的帧数据包 |
| `View` | `+0x10` 相机载荷（`0x150` 字节）；`+0x3D0` 方向阴影启用位（bit 31）；`+0x1E9C` 归一化视图矩形；`+0x3A6C/+0x3A70` 光照缓存索引/计数；`+0x3C68/+0x3C70` 方向光/天空光条目指针；`+0x3CF0` `StaticNature` 环境指针 | 单个渲染视口的运行时状态、光照表与环境对象 |
| `StaticNature` Env / `OceanSim` | `Env+0x1300` 实时 `OceanSim*`、`Env+0x1B38` 体积云风速状态；`OceanSim+0x20` 模拟时间、`+0x9D` GPU FFT 启用标志、`+0x140/+0x144` 2 槽环形容量/索引、`+0x160` FFT 位移贴图数组、`+0x1F0/+0x1F4` UV 滚动、`+0x2C0` `WaveRT*`、`+0x3E8` `FFT*`（`+0xDC` 随机种子、`+0x20/+0x30..+0x50` 风浪参数、`+0x150` 脏标志、`+0x154` FFT 时间、`+0x180/+0x19C` CPU FFT 后台任务数/完成数）、`+0x3F0..+0x40F` 波浪包围盒、`+0x428/+0x440/+0x448/+0x458` 私有 VB/围栏环、`+0x490/+0x520..+0x71F` 泡沫环、`+0x7C1` `WaveRT` 启用标志、`+0x7C8` `OceanRipple*` | 左右眼各自持有独立 `OceanSim` 双生体及其 VB/围栏环形缓冲，同步种子、时钟、`dt`、风浪参数与 CPU 包围盒/泡沫/涟漪结果；在 CPU FFT 模式下于 `0x2665EF2 -> 0x2665FE0` 与 `0x2666456 -> 0x2666488` 跳过右眼贴图锁/等待/上传与后台 CPU FFT 线程唤醒，在 GPU FFT/`WaveRT` 模式下于 `0x266746F -> 0x26676AE` 跳过右眼重复计算，并于 `OceanSim::Draw` 只读绑定左眼贴图 |
| `SceneCamera` | 总长 `0x1C0`：`+0x10` eye、`+0x20` at、`+0x30` up、`+0x40` baseView、`+0x80` view、`+0xC0` proj（反向深度 RH，`_34 = -1`）、`+0x100` viewProj、`+0x140` near/far/vfov/aspect、`+0x150` roll | 引擎标准带 16 字节头的完整相机结构 |
| `CameraFields`（无头） | 总长 `0x140`：`+0x00` eye、`+0x10` at、`+0x20` up、`+0x30` baseView、`+0x70` view、`+0xB0` proj、`+0xF0` viewProj、`+0x130` near/far/vfov/aspect | 栈上临时相机块（见 `0xD90DBF` 与 `0x1810A94`），偏移比 `SceneCamera` 少 `0x10` |
| `cullCtx` | 槽位步长 `0xC0`：`+0x00..+0x3F` viewProj、`+0x40` flags、`+0x50` eye、`+0x60` 玩家世界坐标、`+0x70` 玩家 NDC、`+0x80` 锁定目标 NDC、`+0xB0` 锁定标记 | 逐单位模型视锥与遮挡淡出剔除上下文，位于 `[worldViewObj + 0x10]` |
| `WorldTraversal` 节点 | `[rbp+0x3B88..0x3BB8]` 7 组入站/过滤视图掩码；`[rbx+0xA8 + slot*4]` 16 槽位对象淡出透明度浮点数组 | 世界几何遍历、道路/建筑与隐藏标志过滤 |
| `SL DLSS` 适配器 | `+0x18/+0x1C` 输出尺寸、`+0x20/+0x24` 输入尺寸、`+0x80` Streamline FrameToken 指针、`+0x1C0/+0x1C4` 动态输入尺寸；上下文 `+0x844` 抖动计数器 | Katana 封装的 NVIDIA Streamline DLSS 3.7 适配器 |
| `RenderContext` / `Writer` | `context+0x780` 跳过标志（`< 0` 时 `BeginScene::Execute` 早退不压栈）、`context+0x788` 当前视槽；`writer+0x2990/+0x2998/+0x299C` 渲染目标栈与当前深度 | 录制期渲染目标栈、清屏与跳过帧判定 |

### 1.2 关键全局变量 RVA

| RVA（相对 `0x140000000`） | 类型 / 含义 | 模组处理方式 |
| --- | --- | --- |
| `0x3BF4B10` / `0x3BF4B40` | Katana 主渲染相机对象指针（槽位 0 / 槽位 1） | 保留原 2D 相机写入，避免与 `PrepareView` 头显姿态双倍叠加 |
| `0x3BF32FC` / `0x3BF3300` | 渲染全局宽高（受预设覆盖影响） | 在 `0xCC337A` 等点与 OpenXR 推荐单眼分辨率对齐 |
| `0x3BF3304` / `0x3BF3308` | 桌面输出宽高（影响深度表面 `max(desktop, internal)` 分配） | 参见 [stereo-dlss-21711288.md](stereo-dlss-21711288.md) 视口校正 |
| `0x3BBBCAE` | `OceanSim` `WaveRT` 全局启用字节 | `0x266746F` 判定左眼是否实际生成 `WaveRT`，决定右眼是否跳过并只读绑定左眼 `[left+0x2C0]` |
| `0x3C171A0` | 大地图级联阴影缓存表（原生按槽位索引时 `slot 6` 会越界） | `0x1EF1433` 拦截重映射到安全缓冲 |
| `0x3C17178` | `StaticNature` 水面全局涟漪冷却数组 | `0x1EDAFA6` 右眼双生体跳过重复递减与生成，改为在 `0x26664CC` 镜像左眼 CPU 涟漪池 |
| `0x3C2A1E4` | `OceanSim` `FFT::Create` Box-Muller 极坐标高斯缓存标志字节 | `0x26B9119` 统一 FFT 随机种子时清零，保证左右眼双生体生成完全一致的高斯波谱 |
| `0x3C42744` | 静态阴影失效 Key 全局变量 | `0xCB752C` 按眼隔离，防止双眼互刷缓存 |
| `0x3C2A2E4` | `plEyeAdaptation2` `4KCB` 全局标记字节 | `0x28A468A` 按当前实例持有的 Bloom 纹理尺寸同步，防右眼泛光/曝光错位 |
| `0x3C2A080` | `LensSimulate::Exec` 模式全局变量 | `0x1DE01EF` 按眼隔离，并配合 `0x1DE0208` 跨 `monoSkipped` 断层同步右眼 `IsFirstExec` |
| `RenderContext+0x330` / `+0x648` / `+0x6C8` | 每视槽 3 帧 EA2 曝光 GPU→CPU 读回环（步长 `0x18`）及读回曝光/平均亮度 | 切场后右眼 `Apply::ClearResetPlanes`（`0x1FD4D50`）曾清零共享 `EA2OutputExposureScale`，3 帧后 `0x1EC27F0` 得 `1/1e-7` 致右眼全白；现由 `0x1FD4E04` 禁清主眼平面、`0x1EC27F4` 将槽 6 预曝光对齐槽 0 |
| `0x3B84D20` | `vmPrevW2P` 录制期全局矩阵 | 经 `0x2288C80` 提供器在录制期安全读取，不强改写 |

---

## 2. 268 处二进制挂接点按子系统分布总览

| 源文件 | 挂接数 | 逆向职责与关键 RVA |
| --- | ---: | --- |
| `src/katana_scene_registration.cpp` | 61 | 9 处场景提供器分发、39 处 `Scene::Submit*`、世界遍历掩码/透明度镜像、灯光/阴影掩码与旧特效合并镜像、右眼预曝光读回同步（`0x1EC27F4`） |
| `src/katana_stereo_shadows_fx.cpp` | 32 | 双眼共享主方向太阳/子光/三级阴影图（`0x1EF10B1`/`0x1EF1BC3`/`0x1EF2A47`）与 `#28 LightPass` 局部点/聚光灯阴影图（DX12 分支 `0x1FAA3BA`/`0x1FAD9A2` 与旧分支 `0x1FA629D`）并恢复跨帧静态阴影缓存、静态阴影与 `slot 6` 越界修复（`0xCB7450`/`0xCB752C`/`0x1EF1433`）、全部 6 处点/聚光阴影槽位门控、`CheckSkip10/12` 解锁、体积雾、OldEffect、Glare/LensFlare 宽高比、太阳投影历史与 Meshlet |
| `src/katana_stereo_sky.cpp` | 25 | `NatureSky` 四角光线方向重建（`0x2616E91`）、双眼共享 `#8 SkyAmbient` 预计算贴图（`0x1EE11A9`）、统一太阳光照输入与地平线裁剪、天空穹顶偏移、体积云采样相位（模 16）、28 组风速累加器与 `VCLOUD` UV 坐标同步（`0x2617FBE`） |
| `src/katana_dlss_stereo.cpp` | 17 | Streamline DLSS 双视口隔离（左 `VP0`/右 `VP1`）、3 组内部平面切换、64 槽在途命令 token/extent 快照（`0x189E3B2`/`0x189E700`/`0x189E8FE`/`0x189E933`）、每眼抖动序列与切镜重置传播、强制关闭 DLSS FG（`0x189FADF`） |
| `src/katana_stereo_ui_ssl.cpp` | 17 | SSL 渲染通道进入与右眼重映射（`0x1FE3556`）、`#328` 深度测试禁用（`0x1EEE9B9`）、VP 替换（`0x2261983`）、Case 5/6/9 文字归属与元素世界矩阵变换 |
| `src/katana_stereo_water_fx.cpp` | 17 | `WaterObjA` 与实时 `StaticNature` `OceanSim` 双生体水面同步与 CPU/GPU FFT/`WaveRT` 只读共享：`FFT::Create` 确定性种子（`0x26B9119`）、`dt` 同步（`0x1FC6DAC`）、涟漪冷却单次推进（`0x1EDAFA6`）、`OceanSim::Update` 入口时钟/风浪对齐（`0x26662B0`）与尾点包围盒/泡沫/UV/涟漪池镜像（`0x26664CC`）、右眼跳过重复 CPU FFT 上传与后台任务唤醒（`0x2665EF2`/`0x2666456`）及重复 `WaveRT`/GPU FFT（`0x266746F`）并于 `OceanSim::Draw` 只读绑定左眼贴图（`0x2668610`/`0x26697A4`）、水面网格非对称投影保护（`0x2668B13`） |
| `src/katana_stereo_exposure_fx.cpp` | 15 | 场景亮度与 ToneMap 同步、主眼时序反射历史保护、`2x1` UAV `EA2OutputExposureScale` 跨眼共享（`0x1FD2F4D`/`0x1FD305E`/`0x28A34A0`）、右眼切场重置禁清主眼平面（`0x1FD4E04`）、`4KCB` 同步（`0x28A468A`）与 `LensSimulate` 模式/`IsFirstExec` 同步（`0x1DE01EF`/`0x1DE0208`） |
| `src/katana_head_culling.cpp` | 13 | 全链路头显视锥与单位剔除：`cullCtx` 逐单位裁剪守卫（`0x1810A94`/`0x1810DD4`）、`CharPrio`（`0x1E6517`）、群兵主视锥（`0x28AF32`/`0x28AFFE`）、28 处视觉视锥拷贝（`0x3617E0`）、7 层物件/淡出/1024 特效与 UI 深度投影 |
| `src/katana_native_views.cpp` | 13 | 原生双目视图生命周期（`0x1AD8530..0x1AD8682`）、主/副槽位构建、相机历史读写（`0x1CFF569`）、右眼跳过重复全局场景更新（`0x1CFF699`）、每眼相机注入（`0x1CFFD77`）、View 1 士气特效（`0x280`/`0x281`）提交检测与 4:3 弧面 HUD 锚定（`0x42B57C`） |
| `src/katana_stereo_ui_overhead.cpp` | 12 | `#328` 头顶世界坐标投影（`0x184FDF0`）、深度标定（`0x17B24A9`）、锁定标记/LT 战区武将强制 3D 路由（`0x17E8980`）与各场景投影归属提交 |
| `src/katana_stock_stereo.cpp` | 9 | 原生双视图封装图 `0x4C54A89C` 自动选择（`0xD8F909`/`0x18E76C0`）、右眼战场子图实例化（`0x7ADD8C`/`0x7ADE2E`）、子图进入/视角/DLSS 观察与 Hook 总装 |
| `src/katana_stock_stereo_passes.cpp` | 4 | `BeginScene` 压栈守卫（`0x1FD6670`）、`EndScene` 主场景深度抓帧（`0x1FD718A`）、右眼 GBuffer/DirectOcclusion/场景色安全清屏（`0x1C54C07`）与封装图离开恢复（`0x1CA1009`） |
| `src/katana_xr_resolution.cpp` | 11 | 推荐单眼分辨率同步、阻止桌面预设覆盖（`0xCC337A`/`0xCC3481`/`0xCC34E8`）、HDR Mode 1 离屏推送与深度尺寸校验、视口/裁剪按颜色目标校正（`0x1C7D900`/`0x1C9FE20`/`0x1C9FF9E`/`0x1CB8710`） |
| `src/katana_stereo_ui_packets.cpp` | 10 | 单位根布局与附着外功盾枢轴绑定（`0x11CD2F0`/`0x17E59A0`）、串行/多线程绘制包克隆与节点归属追踪（`0x218F7C7`/`0x218F7F1`/`0x280BB22`/`0x283E2E5`/`0x2846EB6`/`0x2848E76`） |
| `src/katana_present_source.cpp` | 5 | 游戏呈现流程（`0x21FCD70`/`0x21FD069`/`0x21FD235`）与 D3D12 DIRECT 队列执行信号采集（`0x22554E8`/`0x225550A`） |
| `src/katana_eye_bindings.cpp` | 4 | 右眼几何/离屏/反射槽位绑定记录与替换（`0x4DAB0F`/`0x4DAB99`/`0x9185F0`/`0x1922F9F`） |
| `src/katana_stereo_ui.cpp` | 2 | `#334` 常驻 HUD 黑/灰双底差值抠图（inline hook `SSL_Dispatch 0x1EEE600`）与 `HdrOutput Mode=3` 前纯眼图采集（`0x1CADD8C`） |
| `src/katana_eye_output.cpp` | 1 | 眼输出队列刷新点（`0x22509A0`） |
| **合计** | **268** | **覆盖 18 个现役源文件，0 处签名不匹配、0 处内部分支落入补丁区、0 处区间重叠** |

> 专项深度逆向文档：
> - 渲染图节点与资源绑定：[docs/katana-render-pipeline.md](katana-render-pipeline.md)、[docs/native-render-entry.md](native-render-entry.md)
> - 游戏相机结构：[docs/katana-camera.md](katana-camera.md)
> - 双眼天空、体积云与 3D 头顶 UI：[docs/katana-sky-overhead.md](katana-sky-overhead.md)
> - 双目 DLSS 与关升频 UI 对齐：[docs/stereo-dlss-21711288.md](stereo-dlss-21711288.md)

---

## 3. 全链路单位头显视锥剔除逆向详解

早期仅挂接了群兵主视锥（`0x28AF32`/`0x28AFFE`）和通用视锥拷贝（`0x3617E0`），导致 VR 下向左右或身后转头时，原 2D 平面相机视野外的武将/士兵模型与特效仍被引擎剔除。经完整逆向，定位并打通了全部 4 条独立于主渲染相机的单位可见性管线（实现位于 `src/katana_head_culling.cpp`）：

### 3.1 四条核心剔除管线与挂接机制

1. **逐单位模型视锥与遮挡剔除上下文 `cullCtx`（主因）**
   - **调用链**：`0x141810930`（`Scene_UpdateCamAndCullCtx`，唯一写入者，通过 `0x141812DE0` 获取 `[worldViewObj + 0x10]`）→ 后台作业 `Job_180E420`/`Job_180E5C0` → `0x140D0E050` → `0x140D02D70` & `0x140D02A50` → `SetModelCullBit_19C710`（写 `[modelVis + 0x4C]` 裁剪位与 `[unitModel + 0x4D0]` 裁剪坐标）。
   - **关键约束**：`0x141810930` 在 `0x141810DD4` 之后会把同一个栈上无头相机块 `[rbp-0x80]`（`0x140` 字节）传给 `[rbx+0x538]`（`0x141810F2C`）以更新 Katana 主渲染相机 `[0x143BF4B10]`。若直接改写不还原，会导致主相机重复叠加头显位姿。
   - **配对守卫方案**（`BeforeUnitCullCtxWrite` `0x1810A94` + `AfterUnitCullCtxWrite` `0x1810DD4`）：
     - 静态验证 `0x141810A94..0x141810DD4` 内所有前向分支均严格收敛至 `0x141810DD4`；
     - 在 `0x1810A94`（槽位 `esi == 0` 且 `cullCtx != 0`）将 `[rbp-0x80]` 备份至线程本地守卫，调用 `ApplyKatanaHeadCullingCameraNoHeader`（1.35× 并集视野扩展）；
     - 在 `0x1810DD4` 无条件将 `[rbp-0x80]` 还原为原 2D 相机，同时把 `headEye` 同步写入 `cullCtx + 0x50`（覆盖 `0x141810B0F` 从 2D 相机复制的旧 `eye`），保证 `cullCtx` 内 `viewProj`、`eye`、玩家 NDC、锁定目标 NDC 完全自洽，且在后台作业线程读取前同步完成、零数据竞争。
2. **武将/单位同屏优先级与显示预算（`0x1401E6380` → `0x1401E6B10`）**
   - 除读取 `[modelVis + 0x4C]` 外，`0x1401E6380` 在 `0x1401E6512` 单独调用 `GetCamera_9EE0D0` 投影所有单位；位于 2D 视口外的单位会被写入 `[unitVis + 0x160] = 0x4B0`（1200 = 离屏）并移出同屏渲染配额。
   - 在 `0x1E6517` 挂接 `ApplyHeadTrackedCharPriority`，将只读相机指针重定向至 16 字节对齐的 4 槽线程本地环形缓冲中的头显剔除相机。
3. **障碍物相机-主角间淡出层（`BattleObjVis` Layer-4，`0x140FA3690`）**
   - `0x140FC7F42` 与 `0x141811342` 均读取 2D 相机眼位传给 `0x1418B75E0` 计算遮挡淡出；在 `0xFC7F45` 与 `0x1811345` 重定向至头显眼位。
4. **1024 项战场特效/物件可见性管理器（`0x14042AD10` → `0x14042D950`）**
   - 按 2D 相机视空间 Z 清除 `[r8+0x68]` bit 31 隐藏相机后方物件；在 `0x42AD1F` 重定向至头显剔除相机。

### 3.2 显式排除的调用点（禁止挂接）

为防止破坏原版操控、镜头逻辑或阴影/UI 管线，逆向审计已明确排除以下相机调用点：

| RVA / 模块 | 用途 | 排除原因 |
| --- | --- | --- |
| `0x80FA1` / `0xFF51E` / `0xFC9E6` | 手柄摇杆朝向、角色移动方向、技能向量 | 必须严格保持 2D 逻辑相机，避免转头导致走路跑偏 |
| `0x3EE332` / `0x3EE56B` / `0x108A4D0` / `0x108AACD` | 将 `[cullMgr+0x40/+0x50]` 写回逻辑相机 `eye`/`at` | 不可纳入 `kCullingCopyReturns`，否则污染游戏相机 |
| `0x45BA66`（`0x143BEE4B0`） | 级联阴影（CSM）视锥构建 | Katana 双目渲染图已独立构建各眼阴影 |
| `0x184FDF0`（`ProjTwin`） | 多个头顶 UI 深度投影调用方共用 | 不可全局重定向，头顶 UI 由 `katana_stereo_ui_overhead.cpp` 精细接管 |
| `0x1CFFDA1`（`OcclUpdateAll_1EB8B80`） | 遮挡剔除更新 | 执行时机紧接 `PrepareView` 之后，已原生使用头显相机 |

---

## 4. 离线静态审计与逆向工具链

仓库 `tools/` 目录下提供了完整的离线二进制分析与安全校验工具（无需运行游戏）：

| 工具脚本 | 功能 |
| --- | --- |
| `tools/audit_stereo_hooks.py` | **核心安全门禁**：解析全部 18 个 `src/*.cpp` 中的 Hook 站点，对照 `DWORIGINS.exe` 校验：① EXE SHA-256 一致；② 每个挂接点字节签名完全匹配；③ 任意两站点间距 ≥ 14 字节（零重叠）；④ 调用 `dumpbin /disasm` 扫描全 `.text` 段，确认没有任何直接跳转/调用落地在 `[rva+1, rva+13]` 补丁窗口内部 |
| `tools/native_view_pe.py` | PE 节映射、RVA/文件偏移互转、`.pdata` 函数边界查询与代码引用扫描基类 |
| `tools/audit_native_graph_schema.py` | 从解包/二进制中提取 Katana 原生渲染图节点 Schema 与依赖边（需 Capstone/Unicorn） |
| `tools/audit_render_bindings.py` | 审计渲染图资产的视图槽位资源绑定清单 |
| `tools/extract_object_dependencies.py` | 按对象 ID 递归提取 Katana 资产依赖图 |
| `tools/prepare_geometry_eye.py` / `prepare_offscreen_eye.py` / `prepare_reflection_eye.py` | 辅助推导右眼几何、离屏 Apply 与私有反射通道的补丁偏移 |
| `tools/package_release.py` | 打包直接分发的 `dist/<ver>/DWOriginsVR-<ver>.zip` 并输出 SHA-256 |

运行静态 Hook 审计命令：

```powershell
python tools/audit_stereo_hooks.py `
  "<游戏目录>\DWORIGINS.exe" `
  "<MSVC路径>\bin\Hostx64\x64\dumpbin.exe"
```

---

## 5. 游戏版本升级时的 RVA 迁移手册

当官方发布新的 Steam Build 导致 `DWORIGINS.exe` 哈希变化时，按以下标准流程完成迁移：

1. **基线锁定**：计算新版 `DWORIGINS.exe` 的精确文件字节数与 SHA-256，更新 `src/game_build.cpp` 与 `tools/audit_stereo_hooks.py`。
2. **定位核心锚点**：利用字符串常量、虚表（如静态地形虚表 `kStaticTerrainVtable`、`plEyeAdaptation2` 通道名、`NatureSky` / `VCLOUD` / `SSL` / `OceanSim` 调试名）以及调用图关系重新定位关键函数入口。
3. **逐文件迁移并重采 16 字节签名**：按 `audit_stereo_hooks.py` 报错逐个核对汇编指令、寄存器分配与栈帧偏移（特别注意编译器重排导致的寄存器变化与栈位移变化），更新对应 `Site` 的 RVA 与特征数组。
4. **门禁验证**：
   - 运行 `tools/audit_stereo_hooks.py`，确保 **0 findings**（全部签名匹配、零重叠、零内部分支冲突）；
   - 编译 Release 插件（`DWOriginsVR.asi`）与全部 9 组离线单元测试（`build/tests`）；
   - 备份旧版 `.asi`，在头显实机验证战斗、大地图、水面、菜单、DLSS 开/关、转头剔除与夜战光源。

---

## 6. 附录：全部 268 处静态审计挂接点完整 RVA 清单（Build 21711288）

下表由源码与 `tools/audit_stereo_hooks.py` 直接提取，按源文件和 RVA 升序排列，供后续游戏补丁迁移时逐项核对。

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
| `0x22509A0` | `drawFlush` | *(inline/manual hook)* | 18 |

### `katana_head_culling.cpp`（13 处）

| RVA | 签名符号 | 回调 / 挂接点 | 签名字节数 |
| --- | --- | --- | ---: |
| `0x1E6517` | `kCharPrioGetCamBytes` | `ApplyHeadTrackedCharPriority` | 16 |
| `0x28AF32` | `kMasterFrustumPrimaryBytes` | `ApplyHeadTrackedMasterSoldierFrustum` | 16 |
| `0x28AFFE` | `kMasterFrustumSecondaryBytes` | `ApplyHeadTrackedMasterSoldierFrustum` | 16 |
| `0x3617E0` | `kFrustumCopyEntryBytes` | `ApplyHeadTrackedCullingFrustum` | 16 |
| `0x42AD1F` | `kEffectsVisGetCamBytes` | `ApplyHeadTrackedEffectsVisibility` | 16 |
| `0xD90DBF` | `kSceneSecondaryFrustumBytes` | `ApplyHeadTrackedSceneSecondaryFrustum` | 16 |
| `0xFC7C12` | `kBattleObjVisGetCamBytes` | `ApplyHeadTrackedBattleObjectVis` | 16 |
| `0xFC7F45` | `kBattleObjFadeABytes` | `ApplyHeadTrackedBattleObjFade` | 16 |
| `0x17B2463` | `kProjectWorldPtPostBytes` | `ApplyHeadTrackedUiDepthProjection` | 16 |
| `0x1810A94` | `kUnitCullCtxBeforeBytes` | `BeforeUnitCullCtxWrite` | 16 |
| `0x1810DD4` | `kUnitCullCtxAfterBytes` | `AfterUnitCullCtxWrite` | 16 |
| `0x1811345` | `kBattleObjFadeBBytes` | `ApplyHeadTrackedBattleObjFade` | 16 |
| `0x184FB40` | `kProjIntEntryBytes` | `ApplyHeadTrackedScreenChecks` | 16 |

### `katana_native_views.cpp`（13 处）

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

### `katana_present_source.cpp`（5 处）

| RVA | 签名符号 | 回调 / 挂接点 | 签名字节数 |
| --- | --- | --- | ---: |
| `0x21FCD70` | `kEntryBytes` | *(inline/manual hook)* | 23 |
| `0x21FD069` | `kRecordBytes` | *(inline/manual hook)* | 19 |
| `0x21FD235` | `kPresentBytes` | *(inline/manual hook)* | 17 |
| `0x22554E8` | `kExecuteBytes` | *(inline/manual hook)* | 21 |
| `0x225550A` | `kPostSignalBytes` | *(inline/manual hook)* | 11 |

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

### `katana_stereo_shadows_fx.cpp`（32 处）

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
| `0x1EC7C00` | `kDecalRoadBytes` | `FallbackRightDecalRoad` | 16 |
| `0x1ED182D` | `kVolFogSkyLightBytes` | `SupplyVolFogRightSkyLight` | 16 |
| `0x1EF10B1` | `kWorldShadowMainGateBytes` | `ShareStereoDirectionalShadow` | 16 |
| `0x1EF1433` | `kShadowCascadeCacheOob` | `FixRightShadowCascadeCache` | 14 |
| `0x1EF1BC3` | `kWorldShadowSubLightGateBytes` | `SkipRightSharedSubLightShadows` | 16 |
| `0x1EF2A47` | `kWorldShadowTertiaryGateBytes` | `ShareStereoTertiaryShadow` | 16 |
| `0x1F90706` | `kDeferredPointShadowGateBytes` | `EnableDeferredRightPointShadow` | 16 |
| `0x1F9C415` | `kOldEffectSlot0Bytes` | `EnableRightOldEffectPass` | 15 |
| `0x1FA629D` | `kLocalLightShadowGateBytes` | `ShareStereoLocalLightShadows` | 16 |
| `0x1FAA3BA` | `kLocalLightShadowDx12GateBytes` | `ShareStereoLocalLightShadowsDx12` | 16 |
| `0x1FAD9A2` | `kLocalLightShadowDx12TailBytes` | `RecordLeftLocalLightShadowFlagsDx12` | 16 |
| `0x1FD2757` | `kApplyAspectBytes` | `FixApplyAspect` | 14 |
| `0x2190F0A` | `kVfxSlotOpacityABytes` | `MirrorVfxSlotOpacityA` | 16 |
| `0x2191463` | `kVfxSlotOpacityBBytes` | `MirrorVfxSlotOpacityB` | 16 |
| `0x2661C2F` | `kVolumetricFogHistory1Bytes` | `DisableVolumetricFogCrossEyeHistory` | 16 |
| `0x2662214` | `kVolumetricFogHistory2Bytes` | `DisableVolumetricFogCrossEyeHistory` | 16 |
| `0x28942A4` | `kLensFlareAspectBytes` | `FixGlareHardcodedAspect` | 17 |
| `0x28969D9` | `kSunProjPosEnterBytes` | `IsolateSunProjPosHistory` | 14 |
| `0x28A0E31` | `kGlare2AspectBytes` | `FixGlareHardcodedAspect` | 16 |
| `0x28A79D7` | `kGlare3AspectBytes` | `FixGlareHardcodedAspect` | 15 |
| `0x28AF574` | `kGlare4AspectBytes` | `FixGlareHardcodedAspect` | 17 |

### `katana_stereo_sky.cpp`（25 处）

| RVA | 签名符号 | 回调 / 挂接点 | 签名字节数 |
| --- | --- | --- | ---: |
| `0x1CB1D1B` | `kApplyLightShaftSunListBytes` | `FallbackApplyLightShaftSunList` | 16 |
| `0x1CB30D9` | `kApplySunGlareListPath1Bytes` | `FallbackApplySunGlareList` | 16 |
| `0x1CB4731` | `kApplySunGlareListPath2Bytes` | `FallbackApplySunGlareList` | 16 |
| `0x1EA5360` | `kGetSkyLightByMaskBytes` | `FallbackGetSkyLightByMask` | 16 |
| `0x1ED85FC` | `kStaticNatureFlag4ProjBytes` | `PreserveStaticNatureFlag4Projection` | 14 |
| `0x1EDACF1` | `kStaticNatureGlobalUv1Bytes` | `LockStaticNatureGlobalUv<0x3c2a090, 0x3c2a094, 1>` | 11 |
| `0x1EDB83E` | `kStaticNatureGlobalUv2Bytes` | `LockStaticNatureGlobalUv<0x3c2a088, 0x3c2a08c, 2>` | 12 |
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
| `0x267CCB6` | `kHorizonClipUpBBytes` | `PreserveHorizonClipUpB` | 15 |

### `katana_stereo_ui.cpp`（2 处）

| RVA | 签名符号 | 回调 / 挂接点 | 签名字节数 |
| --- | --- | --- | ---: |
| `0x1CADD8C` | `kHdrOutputMode3Bytes` | `CaptureEyeBeforeHdrOutputMode3` | 16 |
| `0x1EEE600` | `kSslDispatchBytes` | *(inline/manual hook)* | 16 |

### `katana_stereo_ui_overhead.cpp`（12 处）

| RVA | 签名符号 | 回调 / 挂接点 | 签名字节数 |
| --- | --- | --- | ---: |
| `0x10B3747` | `kOverworldDoneBytes` | `FinishOverworldProjection` | 9 |
| `0x128B8F3` | `kMiscACommit1Bytes` | `CommitPendingOwnerMarker<kMiscACall1RetRva>` | 12 |
| `0x128D6B2` | `kMiscACommit2Bytes` | `CommitPendingOwnerMarker<kMiscACall2RetRva>` | 12 |
| `0x128E2F0` | `kMiscADoneBytes` | `FinishMiscProjection<kMiscDepthAReturnRva>` | 12 |
| `0x1385435` | `kOverworldMapCommitBytes` | `CommitPendingOwnerMarker<kOverworldMapCall1RetRva>` | 12 |
| `0x1385548` | `kOverworldMapCommitBytes` | `CommitPendingOwnerMarker<kOverworldMapCall2RetRva>` | 12 |
| `0x15F1EB9` | `kMiscBCommit1Bytes` | `CommitPendingOwnerMarker<kMiscBCall1RetRva>` | 12 |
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

### `katana_stereo_water_fx.cpp`（17 处）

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
