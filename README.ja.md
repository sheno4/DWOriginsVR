# DWOriginsVR

[简体中文](README.md) | [English](README.en.md) | **日本語**

『真・三國無双 ORIGINS』（*DYNASTY WARRIORS: ORIGINS*）向けの Windows x64 **ネイティブ同一フレーム両眼 OpenXR VR Mod** です。オリジナルの三人称視点およびゲームパッド／キーボード・マウス操作をそのまま維持します。

## 対応バージョン

- Steam App `2384580` / Steam Build `21711288`（`DWORIGINS.exe` `1.0.1.2`）
- SHA-256：`5B8599854143EF7483B272DFA28F7CAE616ADD6B2A8C31550C8A0C8EB1BD63D9`

## 主な特徴

- **同一フレーム両眼ステレオ & 6DoF**：1 フレーム内で左右両眼を独立レンダリングし、HMD 視錐台とユニットカリングを完全対応。頭を動かしても移動方向には干渉しません。
- **OpenXR 推奨解像度・両眼 DLSS・深度レイヤー**：OpenXR 推奨の片眼解像度に同期し、左右独立 DLSS（フレーム生成は自動無効化）および `XR_KHR_composition_layer_depth` 提出に対応し、SSW / ASW リプロジェクションを改善します。
- **左右眼の描画整合性**：空・ボリュメトリック雲・水面シミュレーション・シャドウ・ポイント／スポットライト・露出・シーン遷移時のクリア処理を両眼で一致させています。
- **VR 向け UI 最適化**：常駐 HUD（士気変化エフェクト含む）を水平ワールド固定の 4:3 曲面透過レイヤーへ投影し、頭上の体力／外功ゲージ／ロックオン表示を 3D 空間に配置。メニューやカットシーンは正面平面パネルへ自動切替します。
- **非 VR 時はゼロフック**：デフォルトの `auto` モードは HMD 接続時のみ有効化（SteamVR の不要な自動起動を防止）。未接続時はフックを一切適用せず通常の 2D プレイで起動します。

## インストールとアンインストール

1. [Ultimate ASI Loader (x64)](https://github.com/ThirteenAG/Ultimate-ASI-Loader/releases/download/v10.1.3/Ultimate-ASI-Loader_x64.zip) から `dinput8.dll` をゲームルートフォルダ（`DWORIGINS.exe` と同じ場所）へ展開します。
2. リリース版の `DWOriginsVR.asi` を同じフォルダにコピーします。
3. OpenXR ランタイムを起動して HMD を接続した状態でゲームを起動します。
4. アンインストール：ゲームフォルダから `DWOriginsVR.asi`、`DWOriginsVR.log`、`DWOriginsVR.prev.log` を削除します（他の ASI Mod で使っていなければ `dinput8.dll` も削除可）。

## 起動オプション

優先順位：**コマンドライン引数 > 環境変数 `DWORIGINSVR_MODE` > デフォルト `auto`**（設定ファイル不要）。

- コマンドライン：`--vr`（強制オン）、`--novr` / `--flat`（強制オフ）、`--vr-auto`、`--vr-mode=<auto|on|off>`
- 環境変数：`DWORIGINSVR_MODE=auto|on|off`

## ビルドとテスト

必要環境：Windows x64 MSVC、CMake ≥ 3.28、Ninja、Windows SDK。

```powershell
# Release プラグインをビルド（出力先：build/native-stereo/DWOriginsVR.asi）
cmake -S . -B build/native-stereo -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build/native-stereo

# 9 種のオフラインテストをビルド・実行（D3D12 WARP 検証を含む）
cmake -S tests -B build/tests -G Ninja -DCMAKE_BUILD_TYPE=Release `
  -DOPENXR_INCLUDE_DIR=build/native-stereo/_deps/openxr-src/include
cmake --build build/tests
ctest --test-dir build/tests --output-on-failure

# 全 257 箇所のフックを静的監査
python tools/audit_stereo_hooks.py "<ゲームフォルダ>\DWORIGINS.exe" "<MSVCパス>\bin\Hostx64\x64\dumpbin.exe"

# 配布用 ZIP を作成
python tools/package_release.py --version 0.1.0 --asi build/native-stereo/DWOriginsVR.asi
```

## ドキュメント

*（`docs/` 配下の詳細技術ドキュメントは現在中国語で記述されています。）*

- [アーキテクチャ・開発ガイド](docs/project-overview.md)
- [保守・トラブルシューティング](docs/maintenance-guide.md)
- [Katana Engine 解析カタログ（全 257 フック）](docs/reverse-engineering-catalog.md)
- [両眼 DLSS とビューポート整合](docs/stereo-dlss-21711288.md) · [空と頭上 UI](docs/katana-sky-overhead.md) · [カメラ解析](docs/katana-camera.md) · [レンダーパイプライン](docs/katana-render-pipeline.md) · [ネイティブ描画入口](docs/native-render-entry.md)
- [コントリビューション規約](CONTRIBUTING.md) · [サードパーティライセンス](THIRD-PARTY-NOTICES.md)
