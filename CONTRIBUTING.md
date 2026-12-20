# Contributing to DWOriginsVR

感谢你关注并参与维护 `DWOriginsVR`！本项目基于对《真三国无双：起源》Katana Engine（D3D12）的二进制逆向工程，代码改动直接涉及运行时内存补丁与 D3D12 资源生命周期，请务必遵守以下工程规范。

## 1. 环境准备

- **操作系统**：Windows 10 / 11 x64
- **编译工具**：Visual Studio / MSVC x64（C++20）、Windows 10/11 SDK、CMake ≥ 3.28、Ninja
- **辅助工具**：Python 3.10+（静态 Hook 审计与发版 ZIP 打包）
- **目标游戏**：正版 Steam《真三国无双：起源》（Build `21711288`，`DWORIGINS.exe` SHA-256 `5b8599854143ef7483b272dfa28f7cae616add6b2a8c31550c8a0c8eb1bd63d9`）

参与开发前，请先阅读：
- [项目架构与开发文档](docs/project-overview.md)
- [维护与故障排查指南](docs/maintenance-guide.md)
- [Katana 逆向手册与 256 处 Hook 全景清单](docs/reverse-engineering-catalog.md)

## 2. 提交 Pull Request 前的必过门禁

所有涉及 `src/` 或 `tests/` 的改动在提交前必须通过以下检查：

1. **零警告 Release 编译**：
   ```powershell
   cmake -S . -B build/native-stereo -G Ninja -DCMAKE_BUILD_TYPE=Release
   cmake --build build/native-stereo
   ```
2. **静态 Hook 审计（必须 `0 findings`）**：
   ```powershell
   python tools/audit_stereo_hooks.py `
     "<游戏目录>\DWORIGINS.exe" `
     "<MSVC路径>\bin\Hostx64\x64\dumpbin.exe"
   ```
   - 新增或迁移的每个 Hook 站点都必须带至少 8～16 字节目标特征签名；
   - `[rva + 1, rva + 13]` 区间内不得存在任何直接分支/调用落地目标，且与其它挂接点间距 ≥ 14 字节。
3. **离线单元测试全部通过（9/9 套件）**：
   ```powershell
   cmake -S tests -B build/tests -G Ninja -DCMAKE_BUILD_TYPE=Release `
     -DOPENXR_INCLUDE_DIR=build/native-stereo/_deps/openxr-src/include
   cmake --build build/tests
   ctest --test-dir build/tests --output-on-failure
   ```

## 3. 代码与逆向纪律

- **纯逻辑与 Hook 解耦**：将新的光学数学、视口计算、状态机或参数解析逻辑写入独立头文件并配套单元测试，不要把复杂逻辑直接堆砌在 `SafetyHookContext` 回调中。
- **不破坏原版平面游玩**：任何新功能不得影响 `--novr` / 默认 `auto`（未连头显）零 Hook 直通退出的约束。
- **严禁提交游戏原版受版权保护文件**：不得将 `DWORIGINS.exe`、游戏解包资源、第三方闭源 DLL 或用户本地构建产物（`build/`、`dist/`、`*.log`、`*.bak`）提交到 Git。
- **如实描述验证范围**：在 PR / Issue 中明确区分「已完成离线单测与静态审计」与「已完成头显实机验证（注明头显型号、OpenXR 运行时与 DLSS 开关状态）」。
