# 双目 DLSS 与关闭升频后的 UI 对齐

适用于 Steam 21711288。下文地址均为 DWORIGINS.exe 的十六进制 RVA。分析依据为既有 DLSS 反汇编结论、本次针对边界与显示路径的静态核对、改动前日志和本地测试。未启动游戏。

## 关闭 DLSS 后的显示路径

| 阶段 | 定位 | 结论 |
| --- | --- | --- |
| 显示刷新 | 21EC0E0、21EC102–21EC12B、21EC3BF–21EC443 | 桌面宽高来自 3BF3304/3308。分配深度表面时逐轴取桌面和内部渲染尺寸的较大值。 |
| 目标绑定 | 21FD3E4–21FD4C1 | 深度表面可以大于颜色表面。目标栈记录 +08 为深度，+10 为颜色。初始视口按颜色设置。 |
| 几何和光照 | 1C3D4AB、1C3D4B2 | 内部表面尺寸受 renderCtx+778/77C 与视图缩放影响。关闭升频、单位缩放时预期 3072×3264。 |
| HDR Mode 1 | 1CAE1CE、1CAE2C6、1CAE312、1CAE481 | 模组使 renderCtx+B8 的离屏颜色目标为 XR 尺寸。允许较大深度，过小则走无深度分支。 |
| 原生 Apply | 1FCF648、1FCF684、1C9FE20、1C9FEC2 | 这条路径显式使用颜色目标的完整视口。1CA3815 缓存视图设置。未发现这里强制采用 16:9 信箱画幅的证据。 |
| SSL 与视口恢复 | 1FE3A04、1C9FF21、1C9FF80、1CB8710、1C7DBB0 | 部分路径优先选择深度表面。归一化视图矩形来自 view+1E9C，乘选中表面的 +48/+4C 后写入视口。恢复时也可能使用该表面。 |
| #328 头顶标记 | 1EEE600、1EEE9B9 | 在眼图上绘制。仅对匹配当前眼、当前包且颜色尺寸等于 XR 的深度 UI 调度校正。 |
| 眼图捕获 | 1CADD8C、1CADDD5 | 在弹出离屏目标之前标记当前颜色表面，包含 #328。桌面 #334 不在这张图内。 |
| HDR Mode 3 | 1CADEC2、1CAE5F0、1CAE8A9、1C7DAD0、1C7D900、1CAE8FA–1CAE914 | 非升频分支可临时调整裁剪，再恢复。这里没有保证下一次 SSL 调度使用完整桌面视口。 |
| #334 桌面 HUD | 1FE3723、1FE3AF1、1FE3AFE、1EEE600、27F318A–27F3253 | 跳过常规视口设置，沿用 writer 的状态。画布缩放路径读绑定颜色目标，未发现把渲染全局宽高直接当成桌面画布的依据。 |

以 3840×2160 桌面为例，若刷新时内部尺寸为 2048×2176，则深度分配公式得到 3840×2176。若内部尺寸为 3072×3264，则得到 3840×3264。实际值取决于重建时序和绑定。颜色与深度可以相差 1104 像素高，这个差值不能直接当作 UI 位移量。

**确定的代码缺陷**是旧版在清屏后、调用实际 HUD 绘制前就恢复了入口视口和裁剪。日志中的双次修正位 0x3 表示旧代码两次触发保护，无法区分具体的视口偏差和裁剪开关。旧日志没有保存入口矩形，也没有记录每次绑定的深度尺寸。尚不能证明哪次写入造成了玩家所见的全部偏移。

`katana_stereo_ui.cpp`、`katana_ui_viewport.hpp` 和 `katana_stock_stereo.cpp` 现在按当前颜色目标设置完整视口和裁剪矩形，关闭裁剪并复读验证。黑底和灰底分别在清屏后、绘制前检查。离开作用域时仅在原绑定仍有效时恢复入口状态。保留原深度范围。新增 post-Apply、#328 entry、pre-HDR3、#334 entry 诊断，记录 mode、ctx、XR、RT、DS、vp、sc、full。entry 显示的是校正前状态。

在 `mod.cpp` 与 `xr_session.cpp` 的重建路径中，旧捕获和传输会失效，同设备和队列可复用 XR 会话，单纯重建桌面交换链不要求重置锚点。`xr_curved_hud.cpp` 的水平锚点和 `xr_session_transfer.cpp` 基于 FOV 的裁剪没有独立 DLSS 分支。所查日志的 vOffset=0.1619、vScale=0.8381 一致。

## 时间历史与升频

1. `katana_view_handoff.cpp` 和 `katana_stereo_camera.cpp` 在认领及写回两个阶段，给包 +950、+3350 同时写入上一已渲染眼相机。场景旧槽同样使用上一帧，场景当前槽保留当前帧。189FE99、18A25B0 根据 +25E 选槽时不再多回退一帧。保留 190B52D 写入的丢包字节供 1E975FD、1E978CE 使用。首次、换场景和 trackingOrigin 改变通知两个视口重置。
2. `katana_dlss_stereo.hpp/.cpp` 在 189E3B2 为命令保存 adapter+80 的 token 指针和由 +20/+24、+1C0/+1C4 算出的输入尺寸。189E700 取出快照，18A0752 修改 RBP+100/+140，18A09FB 仅修改 RBP+110，保留输出标签。189E8FE 在原生加载后覆盖 RDX。64 个槽在 189E933 释放，不能覆盖在途命令。耗尽时记录一次并退回原生命令。快照不延长 Streamline token 自身的生命周期。
3. 189DEAB 把上下文存入 R13。189DFC9 使用 R13+844，189E0B4 使用同一计数器选择抖动序列。首次、重复帧、跳帧、历史代次变化按眼重置，同时保留原生左眼重置向右眼传播。正常 Apply 的 1FD0517、1FD0572、1FD0587 有撤销抖动路径。仅当同帧同代、同包同视图且三个矩阵与 189E1DD 记录的抖动后内容完全一致时才恢复原矩阵。未证实实际存在频繁重复调用。
4. `katana_xr_resolution.hpp/.cpp` 在 CC337A 纠正 CC32FB/CC3308 的桌面预置覆盖。升频时检查管理器 +4000078 的适配器，输出 +18/+1C 必须匹配 XR，输入 +20/+24 必须有效。核对全局 3BF32FC/3BF3300 与上下文 +778/+77C。失配时请求刷新，必要时使 CC3481、CC34E8 的配置重新生效。连续失败后降低重试频率。
5. `native_stereo_session.cpp` 的漏网分支改用 UpdateLeveledAnchor。日志增加 pkg+25E 样本与累计计数、DLSS 输入输出、比例、锐度、tokenFix、extentFix、resets、jitterReuse。

### 其他边界

- 1F9F8D5、1FA4117 写 3B84D20。2288C80 的 vmPrevW2P 提供器在 2288C91–2288CB9 复制到材质数据。3566918+48 对应该提供器。219844D、1EAF47D 的材质调用先于 2198464、1EAF48A 的命令写入。351CA30+C0 指向 1C781E0，1C78229 经虚表 +48 调用提供器。所查链路支持录制期取值，没有依据改写该全局量。静态分析无法排除所有其他虚调用路径。
- nvngx_dlss.dll 3.7.10.0、sl.dlss.dll 2.4.10.0。189E048 初始化预设字段，189E068 传入锐度，189E09E 调用 SetOptions。未找到可证实的 VR 专属锐度、mip bias 或预设错误，保留游戏参数。

## 挂钩迁移和验证

| 源文件 | 旧 RVA → 新 RVA |
| --- | --- |
| katana_dlss_stereo.cpp | 189E8F7 → 189E8FE，189DD90 → 189DD98 |
| katana_xr_resolution.cpp | CC3498 → CC3481，1CAE09B → 1CAE08E |
| katana_stereo_ui_packets.cpp / katana_stereo_ui_ssl.cpp | 17E3976 → 11CD2F0，27F745B → 27F7460 |
| katana_native_views.cpp | 1AD865B → 1AD862C |
| katana_stereo_sky.cpp | 1EE119B → 1EE11A9，1EF7306 → 1EF72FA |
| katana_stock_stereo.cpp | 18E76CF → 18E76C0，1FCF6F2 → 1FCF6EB |

`tools/audit_stereo_hooks.py` 对 EXE SHA-256 `5b8599854143ef7483b272dfa28f7cae616add6b2a8c31550c8a0c8eb1bd63d9` 执行校验，确保全部固定站点签名一致、零内部分支进入 +1 至 +13、零 14 字节区间重叠（最新全量清单见 [reverse-engineering-catalog.md](reverse-engineering-catalog.md)）。动态 DXGI 地址、间接跳转和运行时挂钩安装不在静态审计范围。

离线测试覆盖相机历史、保留丢包字节、双眼重置与回绕、矩阵复用、输入标签和 token、乱序释放与满队列、分辨率重试、独立 UI 矩形等核心回归断言。

实机核对应包括战斗中转头、单眼恢复双眼、重定位、同一场景 DLSS 开关往返。检查 #328 与 pre-HDR3 颜色尺寸是否一致、#334 的 RT 与 DS 是否不同、两次 HUD 绘制前是否通过校正，以及 tokenFix、extentFix、resets 是否与切换和转头对应。尚未验证实际视觉效果。
