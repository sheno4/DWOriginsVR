# 游戏相机静态分析

适用版本为 Steam 应用 `2384580`、构建 `21711288`、文件版本 `1.0.1.2`。`DWORIGINS.exe` 的 SHA-256 为 `5B8599854143EF7483B272DFA28F7CAE616ADD6B2A8C31550C8A0C8EB1BD63D9`。下文代码地址均为相对模块基址的 RVA，字段偏移相对于对应对象起始处。

本文汇总 Katana Engine 的相机结构体偏移、矩阵约定、DXGI/Present 捕获入口以及解包渲染图与对象库的基础静态证据；完整挂接点清单见 [Katana 逆向知识库与 330 处 Hook 全景清单](reverse-engineering-catalog.md)，渲染图与原生双视图入口见 [原生渲染入口](native-render-entry.md) 与 [Katana 原版渲染管线逆向记录](katana-render-pipeline.md)。

## 渲染视图与矩阵

后处理例程 `0x1FCF590` 使用 `INPUT_SCENE`、`INPUT_DEPTH` 与 `INPUT_NORMAL`，在场景颜色、深度和法线已生成后运行。它从渲染上下文推导视图索引：低 7 位取自参数 1 的 `+0x3A7`，加上参数 2 经 `+0xF0` 解引用后 `+0x788` 的 32 位值（清除最高位）。索引范围为 0 至 31，源视图指针在参数 4 的 `+0x158 + index * 8`。`0x1FCF6F2` 调用 `0x9D05A0`，将它复制到当前栈帧 `[rbp+0x280]`；后续 `0x1FD0598` 通过 `0x9D7610` 按索引重新获取同一视图。`0x9D7610` 接收视图集合、索引、输出视图指针，在索引有效且源存在时调用 `0x9D05A0` 做复制。

`0x1FD0572` 把选中的源视图与两个浮点偏移传给 `0x189AFB0`。该函数通过 `0x41D100` 用每行的 W 分量调整投影的 X/Y 两列，再通过 `0xE7B00` 做行向量矩阵乘法。它读取 `+0x80` 的 View 和 `+0xC0` 的 Projection，将 `View × Projection` 写入 `+0x100`。另一处直接调用在 `0x1CA4904`。这证实了三组矩阵的地址、乘法顺序（行向量 `View × Projection = ViewProj`）以及右手反向深度投影约定（视图空间前方为 `-Z`，近平面深度 1、远平面深度 0，垂直 FOV 与 `2 atan(1 / Projection[1][1])` 一致）。

| 源视图偏移 | 静态证据 |
| --- | --- |
| `+0x10`、`+0x20`、`+0x30` | `Eye`、`At`、`Up`（`float4`） |
| `+0x40` | `BaseView`（基础世界到视图矩阵） |
| `+0x80` | `View`（16 个 `float`，矩阵乘法左操作数） |
| `+0xC0` | `Projection`（16 个 `float`，可加 X/Y 抖动偏移的反向深度投影矩阵） |
| `+0x100` | `ViewProj`（16 个 `float`，乘积 `View × Projection`） |
| `+0x140`、`+0x144`、`+0x148`、`+0x14C` | `CameraNear`、`CameraFar`、`CameraFov`、`Aspect` |
| `+0x150` | `Roll`（滚转角；写入头显视图后需清零并清 `+0x160/+0x161` 脏标记） |
| `+0x158` 的位 1 | `0x1DE3BC0` 根据该位选择近远平面顺序，再计算深度参数 |

## 相机更新与立体矩阵合成

- `0x23BF030` 根据脏标记和参数刷新视图与投影并更新视投影。`0x23BFC70` 读取 `+0x10` 的 Eye、`+0x20` 的 At、`+0x30` 的 Up，构造 `+0x40` 的基础世界到视图矩阵，再写 `+0x80` 的有效视图。`0x23BFCF0` 依据近远面、垂直视场角、宽高因子和投影标记生成 `+0xC0`。
- `0x1CFDB20` 在 `0x1CFDD86` 调用相机对象的虚方法，将本次相机写入栈副本；副本经 `0x1D133F0`、`0x1EA3E20` 和 `0x1E9D910` 构造独立的渲染视图，随后 `0x1CFFF29` 调用 `0x1D133C0` 将其发布到视图集合的对应槽位（左眼 `slot 0`、右眼 `slot 6`）。
- 构造过程中，`0x1EA43C0` 将相机副本的视投影矩阵交给 `0x24D2740`，生成存于视图 `+0x3980` 的六个裁剪平面。发布后，`0x1AD864D` 调用 `0x1EADD70` 用同一组平面筛选物体包围盒，通过的对象进入对应视图的列表。
- `kids::view::GetViewCamera*` 仅用于脚本事件注册和参数处理，内置 DXBC `CameraConstBuf` 只含 `vViewZ`、`fFadeParam` 和 `fAlphaScaleParam`，均不作为主视图替换入口。

每眼视图按 `Veye = V × H0 × inverse(EyePose)` 合成，其中 `V` 是当帧原版视图，`H0` 是水平锚点头部姿态，OpenXR 平移按 `DWORIGINSVR_KATANA_UNITS_PER_METRE`（默认 `100.0`）换算到游戏世界尺度。投影采用严格对称外接视锥（`_31 == 0`、`_32 == 0`）使延迟光照、阴影、天空、体积雾、SSAO 和后处理与几何通道像素级一致，最终在 `XrBlit` 传输到 OpenXR 交换链时按各眼真实非对称 FOV 精确裁剪。[OpenXR 坐标约定](https://registry.khronos.org/OpenXR/specs/1.1/html/xrspec.html#spaces-reference-spaces) · [DirectXMath 矩阵约定](https://learn.microsoft.com/en-us/windows/win32/api/directxmath/ns-directxmath-xmmatrix)

## DXGI 呈现源与 OpenXR 格式协商

- 原生 DXGI 创建路径支持由渲染器 `+0x66E8` 回调表接管工厂和交换链创建，原始队列位于 `+0x4448`，交换链接口在 `0x21ECA28` 写入 `+0x4450`，主线程在 `0x21FD235` 调用 Present。
- 为兼容 AMD 帧生成与 NVIDIA Streamline 队列代理（`0x1897DA0` 等替换路径），`katana_present_source.cpp` 在 `0x21FD069` 读取引擎选中的渲染目标记录、在 `0x22554E8` 捕获本次提交的命令列表与 DIRECT 队列、在 `0x225550A` 观察引擎提交信号，并在 `0x21FD235` 校验目标处于 `PRESENT` 状态且与当前交换链图像及 D3D12 设备完全一致；识别到 Streamline 队列代理时经公开接口 `kStreamlineNative` 解析底层原生 DIRECT 队列。[Streamline 2.4.10 代理接口说明](https://github.com/NVIDIA-RTX/Streamline/blob/v2.4.10/docs/ProgrammingGuide.md#53-how-to-check-if-sl-proxies-are-used)
- 游戏原生桌面后缓冲常为 `DXGI_FORMAT_B8G8R8A8_UNORM (87)`，若 OpenXR 运行时不直接提供该精确格式，`xr_session_transfer.cpp` 会自动协商同布局或着色器可转换的交换链格式（如 `87 -> 91` 或 `XrBlit` 转换路径），并在相同设备/队列下支持游戏分辨率与画质切换后无损重建拷贝资源。

## 场景任务、环境对象与 D3D12 目标绑定

- 场景任务 `0x1ADA550` 在 `0x1ADA5D8` 调用 `0x1D01240`，从 `scene+0x18610` 读取原生视图，发布各视图可见性列表后按 `(scene+0x19860)&0x41 | (package+0x60B8)` 更新环境对象，最终在 `0x1D02FBB` 将 `StaticNature`（天空、云、海面、雾）写入视图 `+0x3CF0`。
- 原生视图插入函数 `0x1CFD5F0` 将两个持有引用的对象注册到视图槽位，`0x1CFD740` 配对释放并清理掩码；`katana_right_slot.cpp` 与 `katana_eye_resources.cpp` 基于该机制为右眼 `slot 6` 分配与主槽位完全隔离的渲染目标与时序历史。
- 实际 D3D12 目标绑定位于 `0x221F1B6`：渲染目标描述在 `RSI` 中，`+0x08` 为深度记录，`+0x10 + 8*i` 为各颜色记录，记录 `+0x10` 为底层 `ID3D12Resource*`，资源屏障位于 `0x221E479`。

## 解包渲染图与任务图

从原版 `system.rdb`、`root.rdb` 及对应 RDX 中解包 `RenderGraphFile`（`0xB1630F51`），获得 14 份 `_RGK0000` 渲染图与 1 份 `_TGK0000` 任务图（1,587 个 `INGK0000` 节点、9,128 条视图与目标字段），并解析 82 个节点类 ID 中的 77 个原生类名（含 `ViewSetting`、`View`、`BeginScene`、`EndScene`、`CopyColorRenderTarget`）。

- 系统图 `0x102DD706`（366 节点）与战场图 `0x8698A511`（338 节点）均引用视图对象 `0xE1B6A687`、场景颜色 `0x064B746B`、HDR 颜色 `0x087260E1`、深度 `0x104D2A22` 与运动向量 `0x62590470`；系统对象库 `0x93FB3280` 定义了上述 `Plane` 与 `FlexibleDepth` 资源及上一帧深度 `0x2FBBC100`。
- 结合双视图封装图 `0x4C54A89C` 与右眼私有资源绑定，`katana_stock_stereo.cpp` 与 `katana_eye_bindings.cpp` 在同一游戏帧内驱动左右眼两套完整战场图并保持各自独立的颜色、深度、阴影、反射与 DLSS 历史。
