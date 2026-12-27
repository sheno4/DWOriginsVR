"""Package a DWOriginsVR release ZIP for direct distribution.

Usage (from repo root):
    python tools/package_release.py --version 1.0.0 \
        --asi build/native-stereo/DWOriginsVR.asi \
        [--asi-loader "<path>/dinput8.dll"]

Outputs into dist/<version>/:
    DWOriginsVR-<version>.zip      mod package (DWOriginsVR.asi, optional dinput8.dll, LICENSE, README.txt)
"""
import argparse
import hashlib
import zipfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]


def sha256_of(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def build_package_readme(version: str, bundled_loader: bool) -> str:
    install_cn = (
        "1. 将压缩包内的 DWOriginsVR.asi 与 dinput8.dll 解压到游戏根目录（与 DWORIGINS.exe 同级）。"
        if bundled_loader
        else "1. 将 DWOriginsVR.asi 解压到游戏根目录（与 DWORIGINS.exe 同级），并自行放置 Ultimate ASI Loader (x64) 的 dinput8.dll。"
    )
    install_en = (
        "1. Extract DWOriginsVR.asi and dinput8.dll from this archive into the game root folder (next to DWORIGINS.exe)."
        if bundled_loader
        else "1. Extract DWOriginsVR.asi into the game root folder (next to DWORIGINS.exe), together with dinput8.dll from Ultimate ASI Loader (x64)."
    )
    install_ja = (
        "1. 本アーカイブ内の DWOriginsVR.asi と dinput8.dll をゲームルートフォルダ（DWORIGINS.exe と同じ場所）へ展開します。"
        if bundled_loader
        else "1. DWOriginsVR.asi をゲームルートフォルダ（DWORIGINS.exe と同じ場所）へ展開し、Ultimate ASI Loader (x64) の dinput8.dll を配置します。"
    )
    text = f"""DWOriginsVR v{version}

================================================================================
一、安装与使用（中文）
================================================================================
{install_cn}
2. 先启动 OpenXR 运行时（VDXR / SteamVR / Meta Link 等）并连接头显，然后正常启动游戏即可自动进入 VR。
3. 未连接头显时默认零 Hook 以原版平面模式运行，不影响平面游玩。

适用版本：
- 《真三国无双：起源》Steam App 2384580 / Steam Build 21711288（DWORIGINS.exe 1.0.1.2）
- 校验 SHA-256：5B8599854143EF7483B272DFA28F7CAE616ADD6B2A8C31550C8A0C8EB1BD63D9

启动参数（可选，无需配置文件，命令行优先级高于环境变量）：
- 命令行：--vr（强制开启）、--novr / --flat（强制关闭）、--vr-auto（默认自动）
- 环境变量：DWORIGINSVR_MODE=auto|on|off

卸载方式：
- 删除游戏目录下的 DWOriginsVR.asi、DWOriginsVR.log、DWOriginsVR.prev.log（无其他 ASI Mod 共用时可一并删除 dinput8.dll）。

================================================================================
2. Installation (English)
================================================================================
{install_en}
2. Start your OpenXR runtime with the headset connected, then launch the game normally.
3. Without a headset connected, the mod exits with zero hooks in normal flatscreen mode.

Supported Build:
- DYNASTY WARRIORS: ORIGINS Steam App 2384580 / Build 21711288 (DWORIGINS.exe 1.0.1.2)
- Launch options (optional): --vr | --novr | --flat | --vr-auto, or env DWORIGINSVR_MODE=auto|on|off
- Uninstall: remove DWOriginsVR.asi, DWOriginsVR.log, DWOriginsVR.prev.log (and dinput8.dll if unused).

================================================================================
3. インストール手順（日本語）
================================================================================
{install_ja}
2. OpenXR ランタイムを起動して HMD を接続した状態でゲームを起動してください。
3. HMD 未接続時はフックを一切適用せず通常の 2D モードで起動します。

対応ビルド：
- 『真・三國無双 ORIGINS』Steam App 2384580 / Build 21711288（DWORIGINS.exe 1.0.1.2）
- 起動オプション（任意）：--vr / --novr / --flat / --vr-auto、環境変数 DWORIGINSVR_MODE=auto|on|off
- アンインストール：DWOriginsVR.asi、DWOriginsVR.log、DWOriginsVR.prev.log（不要なら dinput8.dll）を削除。

================================================================================
四、开源协议、第三方许可声明与免责声明 / License, Third-Party Notices & Disclaimer
================================================================================
开源协议 / License:
DWOriginsVR 基于 GNU General Public License v3.0 (GPLv3) 开源，完整协议全文见本压缩包内 LICENSE 文件。
DWOriginsVR is licensed under the GNU General Public License v3.0 (GPLv3); see the bundled LICENSE file.
源代码仓库 / Source Code: https://github.com/sheno4/DWOriginsVR

本发行包使用或包含以下第三方开源组件：

1. OpenXR SDK (1.1.65)
   License : Apache-2.0
   Project : https://github.com/KhronosGroup/OpenXR-SDK

2. MinHook (1.3.4)
   License : BSD-2-Clause
   Project : https://github.com/TsudaKageyu/minhook

3. SafetyHook (0.7.0)
   License : BSL-1.0 (Boost Software License 1.0)
   Project : https://github.com/cursey/safetyhook

4. Zydis (v4.1.0, SafetyHook transitive dependency)
   License : MIT
   Project : https://github.com/zyantific/zydis

5. Ultimate ASI Loader (x64, dinput8.dll)
   License : MIT
   Project : https://github.com/ThirteenAG/Ultimate-ASI-Loader

免责声明 / Disclaimer:
本项目为社区非官方逆向开源 Mod，与光荣特库摩（KOEI TECMO GAMES）或 ω-Force 无任何官方关联，
不包含任何原版游戏二进制或美术资产。使用本插件产生的风险由使用者自行承担。
This is an unofficial community VR mod not affiliated with KOEI TECMO GAMES or Omega Force.
No original game binaries or assets are included. Use at your own risk.
"""
    return text.replace("\r\n", "\n").replace("\n", "\r\n")


def main() -> None:
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("--version", required=True, help="Mod version, e.g. 1.0.0")
    p.add_argument("--asi", required=True, type=Path, help="Built DWOriginsVR.asi plugin")
    p.add_argument("--asi-loader", type=Path, help="Optional Ultimate ASI Loader x64 dinput8.dll to bundle")
    args = p.parse_args()

    version = args.version.lstrip("vV")
    if not args.asi.is_file():
        raise SystemExit(f"--asi not found: {args.asi}")
    if args.asi_loader and not args.asi_loader.is_file():
        raise SystemExit(f"--asi-loader not found: {args.asi_loader}")

    out_dir = ROOT / "dist" / version
    out_dir.mkdir(parents=True, exist_ok=True)

    license_path = ROOT / "LICENSE"
    if not license_path.is_file():
        raise SystemExit(f"LICENSE not found: {license_path}")

    zip_name = f"DWOriginsVR-{version}.zip"
    zip_path = out_dir / zip_name
    readme_bytes = build_package_readme(version, args.asi_loader is not None).encode("utf-8")
    with zipfile.ZipFile(zip_path, "w", compression=zipfile.ZIP_DEFLATED, compresslevel=9) as z:
        z.write(args.asi, "DWOriginsVR.asi")
        if args.asi_loader:
            z.write(args.asi_loader, "dinput8.dll")
        z.write(license_path, "LICENSE")
        z.writestr("README.txt", readme_bytes)

    print(f"Package : {zip_path}")
    print(f"  ASI   : {sha256_of(args.asi)}")
    if args.asi_loader:
        print(f"  Loader: {sha256_of(args.asi_loader)}")
    print(f"  ZIP   : {zip_path.stat().st_size} bytes, SHA-256={sha256_of(zip_path)}")


if __name__ == "__main__":
    main()
