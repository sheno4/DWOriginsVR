# Third-Party Notices

`DWOriginsVR` 本身基于 **[GNU General Public License v3.0 (GPLv3)](LICENSE)** 开源。本项目在构建或运行时使用了以下与 GPLv3 兼容的第三方开源组件，特此致谢并列出其许可协议：

## VR 核心插件依赖（`CMakeLists.txt`）

| 组件 | 固定版本 / 提交 | 许可协议 | 项目主页 |
| --- | --- | --- | --- |
| **OpenXR SDK** | `1.1.65` (`24a1f2b9`) | Apache-2.0 | https://github.com/KhronosGroup/OpenXR-SDK |
| **MinHook** | `1.3.4` (`c3fcafdc`) | BSD-2-Clause | https://github.com/TsudaKageyu/minhook |
| **SafetyHook** | `0.7.0` (`19223663`) | BSL-1.0 (Boost Software License 1.0) | https://github.com/cursey/safetyhook |
| **Zydis** *(SafetyHook 传递依赖)* | 由 SafetyHook 固定拉取 | MIT | https://github.com/zyantific/zydis |

## 运行时配合加载器

| 组件 | 推荐版本 | 许可协议 | 项目主页 |
| --- | --- | --- | --- |
| **ThirteenAG Ultimate ASI Loader (x64)** | `v10.x`（发行包内置 `dinput8.dll`） | MIT | https://github.com/ThirteenAG/Ultimate-ASI-Loader |

---

> **免责声明**：本项目为社区非官方逆向开源项目，与光荣特库摩（KOEI TECMO GAMES）或 ω-Force 无任何官方关联，不包含任何原版游戏二进制或美术资产。
