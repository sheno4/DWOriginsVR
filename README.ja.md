<div align="center">

# DWOriginsVR

**『真・三國無双 ORIGINS』ネイティブ同一フレーム両眼 OpenXR VR Mod**

[简体中文](README.md) · [English](README.en.md) · **日本語**

<p>
  <img src="https://img.shields.io/badge/Platform-Windows%20x64-0078D6?style=flat-square" alt="Platform" />
  <img src="https://img.shields.io/badge/Graphics-DirectX%2012-107C10?style=flat-square" alt="DirectX 12" />
  <img src="https://img.shields.io/badge/VR-OpenXR%201.1-6F42C1?style=flat-square" alt="OpenXR" />
  <img src="https://img.shields.io/badge/Steam%20Build-21711288-1B2838?style=flat-square" alt="Steam Build 21711288" />
  <img src="https://img.shields.io/badge/C%2B%2B-20-00599C?style=flat-square" alt="C++20" />
  <a href="LICENSE"><img src="https://img.shields.io/badge/License-GPLv3-blue?style=flat-square" alt="License: GPLv3" /></a>
</p>

オリジナルの三人称視点およびゲームパッド／キーボード・マウス操作を維持したまま、Katana Engine のネイティブ 2 ビュー経路で同一フレーム両眼 VR を実現します。

</div>

---

## 主な特徴

| 項目 | 内容 |
| --- | --- |
| **同一フレーム両眼 & 6DoF** | 1 フレーム内で左右両眼を独立描画し、HMD 視錐台とユニットカリングを完全対応。頭を動かしても移動方向に干渉しません |
| **推奨解像度・両眼 DLSS・深度層** | OpenXR 推奨片眼解像度に同期し、左右独立 DLSS（フレーム生成は自動無効化）および `XR_KHR_composition_layer_depth` 提出で SSW / ASW を改善 |
| **両眼の描画整合性** | 空・ボリュメトリック雲・水面シミュレーション・シャドウ・ポイント／スポットライト・露出・シーン遷移時のクリア処理を左右眼で統一 |
| **VR 向け UI 最適化** | 常駐 HUD（士気変化エフェクト含む）をワールド固定 4:3 曲面透過層へ投影、頭上ゲージ／ロックオンを 3D 空間配置、メニュー・カットシーンは正面平面パネルへ切替 |
| **非 VR 時はゼロフック** | デフォルト `auto` モードは HMD 準備完了時のみ有効化（SteamVR の不要な自動起動を防止）、未接続時はフック無しで通常起動 |

---

## 対応バージョン

| 項目 | 対象ベースライン |
| --- | --- |
| **ゲームビルド** | Steam App `2384580` / Steam Build `21711288`（`DWORIGINS.exe` `1.0.1.2`） |
| **検証 SHA-256** | `5B8599854143EF7483B272DFA28F7CAE616ADD6B2A8C31550C8A0C8EB1BD63D9` |

> [!NOTE]
> 起動時に `DWORIGINS.exe` の SHA-256 を検証します。今後の公式アップデートでバイナリが変わった場合は安全に無効化され、クラッシュせず通常の 2D モードで起動します。

---

## インストールと使い方

1. [Releases](https://github.com/sheno4/DWOriginsVR/releases) からリリース ZIP（`DWOriginsVR-<バージョン>.zip`：`DWOriginsVR.asi`・`dinput8.dll`・`README.txt` 同梱）をダウンロードし、`DWOriginsVR.asi` と `dinput8.dll` をゲームルートフォルダ（`DWORIGINS.exe` と同じ場所）へそのまま展開します。
2. OpenXR ランタイム（VDXR / SteamVR / Meta Link など）を起動し、HMD を接続した状態でゲームを起動してください。

> [!TIP]
> - **アップデート／ソースビルド**：更新時は `DWOriginsVR.asi` を上書きするだけです。ソースからビルドする場合は [Ultimate ASI Loader (x64)](https://github.com/ThirteenAG/Ultimate-ASI-Loader/releases/download/v10.1.3/Ultimate-ASI-Loader_x64.zip) から `dinput8.dll` を入手してください。
> - **アンインストール**：ゲームフォルダ内の `DWOriginsVR.asi`、`DWOriginsVR.log`、`DWOriginsVR.prev.log` を削除します（他の ASI Mod で使用していなければ `dinput8.dll` も削除可能です）。

---

## 起動オプション

設定ファイルは不要です。優先順位：**コマンドライン引数 > 環境変数 `DWORIGINSVR_MODE` > デフォルト `auto`**。

| 指定方法 | 値 | 動作 |
| --- | --- | --- |
| **コマンドライン** | `--vr` / `--vr-mode=on` | VR を強制オン |
| **コマンドライン** | `--novr` / `--flat` / `--vr-mode=off` | VR を強制オフ（ゼロフック 2D 起動） |
| **コマンドライン** | `--vr-auto` / `--vr-mode=auto` | HMD 自動検出（デフォルト） |
| **環境変数** | `DWORIGINSVR_MODE=auto\|on\|off` | コマンドラインと同一 |
| **性能・互換オプション** | `--vr-no-depth` / `DWORIGINSVR_DEPTH=off` | OpenXR 深度層の取得・提出を無効化 |
| **性能・互換オプション** | `--vr-hud-shader` / `DWORIGINSVR_HUD_LAYER=shader` | 片眼シェーダー合成曲面 HUD を強制使用（既定では対応ランタイムでネイティブ OpenXR 円筒層を優先し、非対応時はシェーダー合成へフォールバック） |
| **性能・互換オプション** | `--vr-per-eye-shadows` / `DWORIGINSVR_SHARED_SHADOWS=off` | 太陽平行光 CSM シャドウ共有を無効化し片眼ごとに再構築（既定では太陽 CSM のみ共有して静的シャドウキャッシュを維持・細い柵のちらつきを解消し、サブライトや局所ポイント/スポットライトのシャドウは常に片眼ごとに描画） |

---

## ビルドとテスト

<details>
<summary>開発者向けビルド・単体テスト・Hook 静的監査・ZIP パッケージ手順を表示（Windows x64 MSVC / CMake ≥ 3.28 / Ninja）</summary>

```powershell
# 1. Release プラグインをビルド（出力先：build/native-stereo/DWOriginsVR.asi）
cmake -S . -B build/native-stereo -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build/native-stereo

# 2. 9 種のオフラインテストをビルド・実行（D3D12 WARP ピクセル検証を含む）
cmake -S tests -B build/tests -G Ninja -DCMAKE_BUILD_TYPE=Release `
  -DOPENXR_INCLUDE_DIR=build/native-stereo/_deps/openxr-src/include
cmake --build build/tests
ctest --test-dir build/tests --output-on-failure

# 3. 全 263 箇所のフックを静的監査（署名・間隔・内部分岐）
python tools/audit_stereo_hooks.py "<ゲームフォルダ>\DWORIGINS.exe" "<MSVCパス>\bin\Hostx64\x64\dumpbin.exe"

# 4. 配布用 ZIP を作成
python tools/package_release.py --version 1.0.0 --asi build/native-stereo/DWOriginsVR.asi --asi-loader "<パス>\dinput8.dll"
```

</details>

---

## ドキュメント

*（`docs/` 配下の詳細技術ドキュメントは現在中国語で記述されています。）*

| ドキュメント | 内容 |
| --- | --- |
| [アーキテクチャ・開発ガイド](docs/project-overview.md) | 全体構成・モジュール一覧・ビルドと環境変数 |
| [保守・トラブルシューティング](docs/maintenance-guide.md) | 症状別調査表・ログ指標の読み方・リリース手順 |
| [Katana 解析カタログ（全 263 フック）](docs/reverse-engineering-catalog.md) | エンジンメモリ構造・全 263 RVA 一覧・移行ガイド |
| 個別解析ノート | [両眼 DLSS とビューポート](docs/stereo-dlss-21711288.md) · [空と頭上 UI](docs/katana-sky-overhead.md) · [カメラ](docs/katana-camera.md) · [描画パイプライン](docs/katana-render-pipeline.md) · [ネイティブ入口](docs/native-render-entry.md) |

---

## ライセンス

本プロジェクトは **[GNU General Public License v3.0 (GPLv3)](LICENSE)** の下で公開されています。サードパーティ製コンポーネントのライセンスは [THIRD-PARTY-NOTICES.md](THIRD-PARTY-NOTICES.md) を参照してください。

---

<div align="center">

[GPL-3.0 ライセンス](LICENSE) · [サードパーティライセンス](THIRD-PARTY-NOTICES.md)

</div>
