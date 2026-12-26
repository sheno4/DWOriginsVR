# 维护与故障排查指南（Maintenance & Troubleshooting Guide）

本文档面向参与维护、二次开发或向新版本游戏移植 `DWOriginsVR` 的开发者，重点回答三个问题：
1. **核心模块边界与线程分工是什么？**
2. **玩家反馈某个画面/崩溃问题时，第一步看哪个文件、查哪条日志、跑哪个测试？**
3. **如何安全调试、如何向新 Steam Build 移植、以及如何走通完整的 GitHub Release 发版？**

---

## 1. 15 分钟代码边界摸底：模块分工与线程模型

`CMakeLists.txt` 单一构建目标直接输出原生同帧双眼插件 `DWOriginsVR.asi`，仓库内全部源码均为现役模块：

| 子系统 | 核心文件 | 职责 |
| --- | --- | --- |
| **入口与启动判定** | `src/mod.*`、`src/game_build.*`、`src/vr_launch_mode.*`、`src/log.*` | `DWORIGINS.exe` SHA-256 校验、默认 `auto` 头显探测、非 VR 零 Hook 退出与会话编排 |
| **OpenXR 与 D3D12 传输** | `src/dxgi_hooks.*`、`src/katana_present_source.*`、`src/xr_session*`、`src/xr_blit.*`、`src/xr_depth_blit.*`、`src/xr_curved_hud*`、`src/native_stereo_session.*` | D3D12 队列捕获、同帧双眼颜色/深度交换链与命令槽生命周期、非对称视锥裁剪、Reverse-Z 转换、菜单 Quad 切换与 4:3 弧面 HUD 渲染/数学/深度盖章 |
| **纯双目数学层** | `src/katana_stereo_camera.*`、`src/katana_stereo_sky_math.*`、`src/katana_stereo_ui_math.*`、`src/katana_ui_viewport.hpp`、`src/katana_eye_adaptation_parity.hpp`、`src/katana_water_parity.hpp` | 无 Hook 依赖的光学投影、历史跟踪、天空/云同步、UI 公告牌与状态机（全部由离线单测直接覆盖） |
| **逻辑线程视图与剔除** | `src/katana_native_views*`、`src/katana_scene_registration.cpp`、`src/katana_head_culling.cpp`、`src/katana_view_handoff.cpp`、`src/katana_stereo_hotpath.hpp`、`src/katana_right_slot.*` | 左右眼视图槽位（`0`/`6`）生产、View 1 士气特效 HUD 对齐、39 处 `Scene::Submit*` 与世界掩码镜像、全链路头显视锥单位剔除与无锁热路径缓存 |
| **渲染图与私有资源** | `src/katana_stock_stereo*`、`src/katana_eye_graph.*`、`src/katana_eye_resources.*`、`src/katana_eye_bindings.*`、`src/katana_eye_capture.*`、`src/katana_eye_output.*`、`src/katana_menu_state.*` | 双视图封装图 `0x4C54A89C` 调度、通道安全清屏与主深度抓帧、右眼私有目标分配、场景色采集与诊断报告 |
| **分辨率与双目 DLSS** | `src/katana_xr_resolution.*`、`src/katana_dlss_stereo.*` | OpenXR 推荐分辨率同步、Streamline 双视口隔离、64 槽快照与帧生成禁用 |
| **特效、曝光、天空与水面** | `src/katana_stereo_sky.cpp`、`src/katana_stereo_shadows_fx.cpp`、`src/katana_stereo_exposure_fx.cpp`、`src/katana_stereo_water_fx.cpp` | 天空/体积云、阴影/点光/体积雾/Glare、EA2 曝光/`4KCB`/`LensSimulate`、实时 `OceanSim` 水面同步 |
| **3D 头顶 UI 与双底 HUD** | `src/katana_stereo_ui.*`、`src/katana_stereo_ui_overhead.cpp`、`src/katana_stereo_ui_packets.cpp`、`src/katana_stereo_ui_ssl.cpp` | `#334` 黑/灰双底 HUD 抠图与视口校验、`#328` 布局树与绘制包追踪、3D 世界空间单位/锁定/LT UI |
| **审计与发版工具** | `tools/audit_stereo_hooks.py`、`tools/sync_re_catalog.py`、`tools/package_release.py` | 330 处 Hook 静态安全审计、逆向知识库自动同步/速查与 ZIP 发布包生成 |

### 核心运行线程模型

Katana Engine 存在明确的多线程分工，改动任何 Hook 前必须先确认所处线程：
1. **逻辑/主线程**：更新游戏相机、`cullCtx`（`0x1810A94` / `0x1810DD4`）、`CharPrio`（`0x1E6517`）、全链路头显剔除（`katana_head_culling.cpp`）、场景提供器与世界遍历掩码（`katana_scene_registration.cpp`）、组装 `Package` 与双目视图相机（`katana_native_views.cpp`），并通过 `katana_view_handoff.cpp`（`SRWLOCK`）交接给渲染线程。
2. **渲染录制线程**：执行原生双视图封装图 `0x4C54A89C`（`katana_stock_stereo.cpp`），依次录制左眼（`slot 0`）与右眼（`slot 6`）命令列表、DLSS 评估快照、天空/阴影/曝光/水面/UI 绘制。帧内录制状态保存在 `thread_local` 的 `Recording` 结构（`katana_stereo_state.hpp`）中。
3. **Present / OpenXR 提交路径**：`katana_present_source.cpp` + `dxgi_hooks.cpp` 捕获提交队列与后缓冲，`native_stereo_session.cpp` + `xr_session_transfer.cpp` 完成左右眼投影层与 4:3 弧面 HUD（或菜单 Quad 层）的 OpenXR 提交。

### 双眼传输的资源复用与耗时

采集池按 DIRECT 队列和左右眼颜色、深度、黑灰 HUD 六种用途分别管理。相同尺寸和格式的纹理按需分配，每种用途最多缓存六张。采集命令完成、待提交帧与暂存 HUD 释放引用、OpenXR 传输命令完成后，纹理才能复用。池满时可临时分配。切换场景会清空空闲缓存，已提交的命令继续持有资源。

查看 `DWOriginsVR.log` 中同一场景相邻两条 `Katana stereo health (total)` 的差值。计数从进程启动起累积，跨线程采样可能相差一帧。

| 字段 | 读法 |
| --- | --- |
| `published`、`superseded`、`submitted`、`accepted` | 分别统计发布的完整眼图对、被更新帧替换的眼图对、提交尝试和成功结束的新双眼帧。头显实际显示帧率需另测。 |
| `alloc/acquire`、`signals` | 前两项统计新建采集纹理和成功取得纹理的次数。稳定场景预热后应以复用为主。正常队列上同一命令列表的多个采集标记共用一次栅栏信号。 |
| `sampleDirect/staged`、`depthDirect/staged` | 颜色与深度着色器直接采样与经暂存纹理采样的次数。深度采集纹理为 `TYPELESS`，正常场景下 `depthStaged` 应保持为 0。 |
| `hud(cyl/shader)` | 通过 OpenXR 原生圆柱合成层（`XR_KHR_composition_layer_cylinder`）单次提交的 HUD 帧数与逐眼着色器合成帧数；默认所有支持圆柱层扩展的运行时优先使用原生圆柱层，亦可用 `--vr-hud-shader` / `DWORIGINSVR_HUD_LAYER=shader` 强制回退着色器合成。 |
| `shadow(shared/perEye)` | 右眼复用左眼太阳定向光 CSM 阴影图（仅替换 `ShadowWrapper +0x08/+0x20` 并保持静态 `Freeze` 阴影缓存热命中，消除细栅栏闪烁）与逐眼阴影回退计数；子光阴影（`+0x30..+0x48`）、三级阴影（`+0x50`）和 `#28 LightPass` 局部点/聚光灯阴影始终逐眼独立渲染。可用 `--vr-per-eye-shadows` / `DWORIGINSVR_SHARED_SHADOWS=off` 退回全逐眼阴影。 |
| `skyAmb`、`oceanFft`、`uiCache` | 分别统计右眼复用左眼 `#8 SkyAmbient` 预计算贴图、只读复用左眼 `OceanSim` GPU FFT/`WaveRT` 贴图，以及 `#328` 头顶 UI 帧内无锁绘制包缓存命中次数。 |
| `xrBatch` | 将左右眼 OpenXR 传输命令列表（含单次 HUD 抠图）合并为单次 `ExecuteCommandLists(2)` + 单次 GPU Fence 信号的批次计数。 |
| `slotsBusy`、`timeoutColor/depth` | 分别检查可用传输槽不足两个，以及颜色、深度交换链图像等待超时；需要极限帧率且不依赖 SSW/ASW 时可用 `--vr-no-depth` / `DWORIGINSVR_DEPTH=off` 关闭深度层采集与提交。 |
| `xrUs(waitFrame/waitImage/endFrame)` | 三个 OpenXR 调用的累计 CPU 耗时，单位为微秒，包含菜单。`waitFrame` 含运行时的帧节奏等待，不能直接当作 GPU 渲染耗时。 |

---

## 2. 玩家现象 → 代码定位 → 日志与测试速查表

当玩家或自己实测遇到异常时，直接按此表定位第一现场：

| 玩家现象 | 第一排查源码 | 关键日志关键字（`DWOriginsVR.log`） | 对应离线测试 |
| --- | --- | --- | --- |
| 游戏更新后未进入 VR / 直接回落平面 | `src/game_build.cpp`、`src/vr_launch_mode.cpp` | `Unsupported DWORIGINS.exe`、`DWOriginsVR inactive` | `vr_launch_mode` |
| 平面游玩时意外拉起 SteamVR | `src/vr_launch_mode.cpp` | `probe=steamvr-not-running` | `vr_launch_mode` |
| 游戏启动闪退 | `src/katana_stock_stereo.cpp`、`src/katana_xr_resolution.cpp`、`src/mod.cpp` + 先跑 `audit_stereo_hooks.py` | 崩溃前最后一条 `Katana ...` 日志 | `audit_stereo_hooks.py` + 全部 10 组 CTest |
| 加载场景/过场时右眼闪白或纯灰底 | `src/katana_stock_stereo.cpp`、`src/katana_stereo_exposure_fx.cpp`、`src/katana_eye_adaptation_parity.hpp` | `blocked right-eye DirectOcclusion white clear`、`EA2OutputExposureScale`、`LensSimulate IsFirstExec` | `katana_stereo_runtime`、`katana_eye_adaptation_parity` |
| 左右眼水面贴图/波浪/涟漪不同步或闪烁 | `src/katana_stereo_water_fx.cpp`、`src/katana_water_parity.hpp` | `seeded OceanSim FFT spectra`、`synchronized right-eye OceanSim time and dt`、`ocean(` | `katana_stereo_runtime` |
| 转头看侧方/身后时武将、士兵或战场特效消失 | `src/katana_head_culling.cpp`、`src/katana_stereo_camera.cpp` | `per-unit model culling context (cullCtx)`、`character on-screen display priority`、`master soldier/crowd frustum` | `katana_stereo_runtime` |
| 开启 DLSS 转动画面发糊、重影、漂移 | `src/katana_dlss_stereo.cpp`、`src/katana_view_handoff.cpp` | `Katana DLSS evaluation viewport`、`tokenFix`、`extentFix`、`resets`、`pkg+25E` | `katana_dlss_stereo` |
| 关闭 DLSS 后 UI 与画面上下大错位 | `src/katana_ui_viewport.hpp`、`src/katana_stereo_ui.cpp`、`src/katana_xr_resolution.cpp` | `post-Apply`、`#328 entry`、`pre-HDR3`、`#334 entry`（检查 `RT`/`DS`/`vp`/`sc`） | `katana_stereo_hud`、`katana_stereo_runtime` |
| 右眼火把、武器反光、高光严重过曝 | `src/katana_stereo_exposure_fx.cpp`、`src/katana_stereo_shadows_fx.cpp`、`src/katana_eye_adaptation_parity.hpp` | `EA2OutputExposureScale`、`4KCB bloom target`、`DeferredLighting point-light shadow atlas` | `katana_eye_adaptation_parity` |
| 左右眼天空/体积云不对齐或随转头扭曲 | `src/katana_stereo_sky.cpp`、`src/katana_stereo_sky_math.cpp` | `Katana stereo passes`（`rayErr`、`cloudIn`、`windSync`、`cloudUV`） | `katana_stereo_optics` |
| 右眼残留左眼重影或多余模型/缺少道路特效 | `src/katana_stock_stereo.cpp`、`src/katana_scene_registration.cpp`、`src/katana_eye_bindings.cpp` | `Katana stereo scene=... parity (L/R)`、`cleared hidden-from-primary` | `xr_stereo_pair` |
| 单位头顶血条/外功盾/锁定点/名字错位或闪烁 | `src/katana_stereo_ui_overhead.cpp`、`src/katana_stereo_ui_packets.cpp`、`src/katana_stereo_ui_ssl.cpp` | `layouts`、`worldUI`、`pivotUI`、`Katana stereo passes` | `katana_stereo_overhead`、`katana_stereo_hud` |
| 常驻 HUD 人物立绘发白、裁剪或底框漏出 | `src/katana_stereo_ui.cpp`、`src/xr_curved_hud.cpp` | `SSL_Dispatch`、`dual-background`、`#334`、`HudMatteClearedAfterCapture` | `xr_curved_hud` |
| 单眼分辨率发糊、未应用 OpenXR 推荐分辨率 | `src/katana_xr_resolution.cpp`、`src/xr_session.cpp` | `Katana XR resolution`、`OpenXR recommended eye resolution` | `katana_dlss_stereo` |
| SSW / ASW 空间重投影晃动或深度层未生效 | `src/xr_session.cpp`、`src/xr_session_transfer.cpp`、`src/xr_depth_blit.cpp`、`src/katana_stock_stereo.cpp` | `XR_KHR_composition_layer_depth`、`OpenXR accepted stereo depth layer`、`Katana captured per-eye 3D scene depth`、`depths=` | `xr_stereo_pair`、`xr_curved_hud`、`katana_stereo_optics` |

---

## 3. 安全逆向与实机调试闭环

### 3.1 新增或修改二进制 Hook 的标准步骤

1. **反汇编核验**：使用 MSVC `dumpbin /disasm /range:<start>,<end> DWORIGINS.exe`（或 IDA / Ghidra / Binary Ninja）完整查看目标函数上下文，确认：
   - 寄存器活性与调用约定（Windows x64 ABI）；
   - 栈帧偏移（`rsp` / `rbp`）在所有前置分支下是否恒定；
   - 是否存在从函数其他位置跳转到 `[hook_va + 1, hook_va + 13]` 内部的分支；
   - 是否处于多线程并发读写区（若是，采用 TLS / 原子 / 只读环形缓冲 / 写入前主线程同步守卫）。
2. **采 16 字节签名并注册到 `Site` 表**：将准确字节数组写入对应 `src/*.cpp`，使 `tools/audit_stereo_hooks.py` 自动纳管。
3. **抽离纯逻辑单测**：把新增的矩阵数学、状态机或配置解析逻辑抽到无 Hook 依赖的 `.hpp`/`.cpp`，并在 `tests/` 补充离线用例。
4. **过全部静态与离线门禁**：
   ```powershell
   # A. 静态审计（必须 0 findings）与逆向知识库同步校验
   python tools/audit_stereo_hooks.py "<游戏目录>\DWORIGINS.exe" "<dumpbin.exe>"
   python tools/sync_re_catalog.py --check
   # B. 编译并运行 10 组核心测试
   cmake --build build/tests
   ctest --test-dir build/tests --output-on-failure
   # C. 零警告编译 Release 插件
   cmake --build build/native-stereo
   ```
5. **备份 + 哈希核对部署**：覆盖游戏目录 `DWOriginsVR.asi` 前先备份旧版，并核对编译产物与游戏目录中 `.asi` 的 SHA-256 完全一致。
6. **实机排查日志**：必要时在启动游戏前设置环境变量 `DWORIGINSVR_STEREO_TRACE=1`，复现场景后检查游戏目录 `DWOriginsVR.log`（测试完毕记得取消该变量以减小日志体积）。

---

## 4. 已知边界与推荐演进方向

1. **强绑定单一游戏构建（Steam Build `21711288`）**
   - 目前 330 处挂接点均为精确 RVA + 特征码校验；官方若更新 `DWORIGINS.exe`，模组会安全停用而不是盲写内存崩溃。
   - **演进方向**：可按 [docs/reverse-engineering-catalog.md](reverse-engineering-catalog.md) 第 5–6 节逐项迁移 RVA，长期可考虑为高频变动函数引入受控的 AOB/调用图重定位层（仍保留启动期签名与内部分支安全校验）。
2. **多场景头显长期实测覆盖**
   - 离线测试覆盖全部数学模型、D3D12 WARP 抠图/传输、DLSS 状态机、曝光/清屏策略与水面同步逻辑，但无法替代真实头显在全章节（昼/夜/雨雾/水面/大地图/过场特写/不同 OpenXR 运行时 VDXR·SteamVR·Meta Link）的视觉验收。
3. **后续演进方向**
   - **GitHub Actions CI**：配置 `windows-latest` 自动构建运行 `tests/`（10 组），并在打 tag 时自动执行 `tools/package_release.py` 发布 ZIP 资产。
   - **头显内快捷重置视角 / 世界比例热键**：例如手柄组合键或键盘快捷键触发水平锚点回正（Recenter）与 `DWORIGINSVR_KATANA_UNITS_PER_METRE` 动态微调。

---

## 5. 正式发版 Checklist

发布新版本（例如 `v1.0.0`）时按顺序执行：

1. **全量验证通过**：
   - 同步 `CMakeLists.txt` 中的 `project(DWOriginsVR VERSION <ver>)`（自动写入 `src/version.rc` 文件版本）；
   - `python tools/audit_stereo_hooks.py <DWORIGINS.exe> <dumpbin.exe>` → `330 sites in 20 files, 0 findings`
   - `python tools/sync_re_catalog.py --check` → `OK: docs/reverse-engineering-catalog.md is in sync`
   - `ctest --test-dir build/tests --output-on-failure` → `10/10 Passed`
   - Release 编译 `build/native-stereo` **0 错误、0 警告**，产出 `build/native-stereo/DWOriginsVR.asi`。
2. **生成 ZIP 发布包**（自动包含 `DWOriginsVR.asi`、`dinput8.dll` 与 `README.txt`）：
   ```powershell
   python tools/package_release.py --version 1.0.0 `
     --asi build/native-stereo/DWOriginsVR.asi `
     --asi-loader "<路径>\dinput8.dll"
   ```
3. **上传 GitHub Release**：
   - 在 GitHub 创建 Tag `v1.0.0` 的 Release，上传 `dist/1.0.0/DWOriginsVR-1.0.0.zip`，并在发布说明附上适用游戏 Build `21711288` 与文件 SHA-256。
