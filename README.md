# 東方風神録 PS Vita ネイティブ移植（th10-vita-native）

PS Vita で東方風神録 ～ Mountain of Faith. を遊ぶための非公式の移植です。
PSP 版（[th10-psp-native](https://github.com/kan8223-dotcom/th10-psp-native)）と同じゲームロジックを、Vita の GPU（GXM）で直接描いています。

**原作のデータは入っていません。** 遊ぶには、ご自身で持っている原作（Windows 版 東方風神録 1.00a）のファイルが必要です。

English: [README_EN.md](README_EN.md)

## 特徴

- **追加のランタイム不要。** OpenGL ES などの互換層を使わず、GXM を直接使っています。シェーダーはコンパイル済みのものを VPK に入れてあります。
- **置くだけで起動。** 原作のフォルダにある `th10.dat` と `thbgm.dat` を決まった場所にコピーするだけです。名前の変更や変換はいりません。
- **フォント同梱。** Noto Sans CJK JP（SIL OFL 1.1）から作った文字の表を入れてあるので、フォントを用意しなくても遊べます。原作と同じ MS ゴシックにしたい場合だけ、自分の Windows の `msgothic.ttc` を任意で置けます。
- **ゲームの進行は原作と同じ速さ。** ゲームの計算は毎秒 60 回のまま間引きません。描画が間に合わなかったときだけ、その 1 枚を抜いて追いつきます。
- **クロックは標準のまま。** CPU 333 MHz / GPU 222 MHz（起動時にこの値を設定します）。オーバークロックのプラグインはいりません。

## 必要なもの

- CFW（HENkaku / Ensō など）の入った PS Vita と VitaShell
- 原作: 東方風神録 ～ Mountain of Faith. 1.00a（Windows 版）

## 導入

1. `th10-vita-native.vpk` を VitaShell でインストールします。
2. 原作のフォルダにあるファイルを、`ux0:data/touhou/TH10V0000/` にコピーします（フォルダが無ければ作ってください。一度起動すると作られます）。

   | ファイル | |
   |---|---|
   | `th10.dat` | 必須 |
   | `thbgm.dat` | 必須（BGM） |
   | `th10.exe` | 任意（アイコン用） |

3. 起動します。足りないファイルがあれば、その名前を画面に表示します（START で終了）。

`th10.exe` を置いておくと、初回起動時にその exe からアイコン（32×32 を 4 倍、ぼかしなし）を取り出して、LiveArea のアイコンに書き込みます。exe はこのためだけに読みます。無くても遊べます（同梱の汎用アイコンのままになります）。

設定・スコアは `ux0:data/touhou/TH10V0000/save/jp/` に、リプレイは `ux0:data/touhou/TH10V0000/save/jp/replay/` に保存されます。

### 任意: MS ゴシック

Windows の `C:\Windows\Fonts\msgothic.ttc` を `ux0:data/touhou/TH10V0000/` にコピーすると、次の起動のときに Vita の上で文字の表（`th10_font32.bin`、同じフォルダ）を作り、原作と同じ字になります（実機で 1 秒かかりません）。

- `th10_font32.bin` がすでにあるときは作り直しません。
- 同梱の Noto に戻すときは、`msgothic.ttc` と `th10_font32.bin` の両方を消してください。
- `msgothic.ttc` と、そこから作られた `th10_font32.bin` は個人用です。再配布しないでください。

PC で表を作りたい場合は [tools/fonts/](tools/fonts/) のスクリプトが使えます。Vita の上で作った表は、PC の `make_font_msgothic.py`（Pillow 12.1.1）で作った表と同じバイト列になります。

## 操作

| ボタン | 動作 |
|---|---|
| 方向キー / 左スティック | 移動 |
| × | ショット / 決定 |
| ○ | ボム / キャンセル |
| □ / L / R | 低速移動 |
| △ | 会話を飛ばす |
| START | ポーズ |

640×480 の画面を 960×544 に引き伸ばして表示します。オプションの画面モードで 4:3 表示に切り替えられます。

## 実機での速さ

PS Vita 実機（CPU 333 MHz / GPU 222 MHz）、難易度 Lunatic での測定です（2026-12-12〜13）。

| 測ったもの | 結果 |
|---|---|
| Lunatic の通しプレイ（1 面からエンディングまで）での、ゲーム内の処理落ち率の計数 | 0.27% |
| Lunatic のリプレイ 1 本（1〜6 面、82,669 フレーム）で描画を抜いたフレーム | 71 枚（0.086%） |

描画を抜いた 71 枚の内訳は、1 面 1・2 面 0・3 面 5・4 面 12・5 面 10・6 面 43 です。常に 60 fps で描けているわけではなく、弾やアイテムがとても多い場面（とくに 6 面の最後）で抜けます。

### 見た目を軽くしている所

重い場面のために、次の 3 つは既定で描く量を減らしています。**ゲームの進行・当たり判定・スコア・リプレイには影響しません**（Lunatic のリプレイ 2 本で、84,000 フレームのゲーム状態が減らさない場合と一致することを PC で確かめています）。原作どおりの見た目に戻すには、`ux0:data/touhou/TH10V0000/` に次の名前のテキストファイルを、右の内容で置いてください。

| 減らしているもの | ファイル名 | 内容 |
|---|---|---|
| 弾やレーザーが消えるときのエフェクト（大量に出たときだけ間引き） | `vita-cancel-thin.txt` | `0 0` |
| 加算合成の重ね塗り（画面を覆う量が多いときだけ一部を省略） | `vita-fill-budget.txt` | `0 1` |
| 小さい信仰アイテム（400 個を超えたら 1 個おきに描画） | `vita-item-thin.txt` | `0` |

## ビルド

[VitaSDK](https://vitasdk.org/)（libvita2d と zlib を含む標準のパッケージ一式）が必要です。

```sh
export VITASDK=/path/to/vitasdk
cmake -S vita -B build
cmake --build build
```

`build/th10-vita-native.vpk` ができます。ビルドに原作のデータは使いません。シェーダーはコンパイル済み（.gxp）をそのまま VPK に入れます。ソース（.cg）も同じ場所にあります（[SHADERS.md](vita/shared-snapshot/touhou-modern-vita/SHADERS.md)）。

## クレジットとライセンス

- 本体: **MIT**（[LICENSE](LICENSE)）。
- ゲームエンジン: [YomotsuHisami/th10](https://github.com/YomotsuHisami/th10)（MIT）の再実装を元にしています。
- 経路: YomotsuHisami/th10 → [kan8223-dotcom/th10-psp-native](https://github.com/kan8223-dotcom/th10-psp-native) → この Vita 版。
- `vita/shared-snapshot/touhou-modern-vita/`（GXM 描画・音声出力など Vita 側の共通層）: MIT。
- 同梱の文字の表: Noto Sans CJK JP から作成。SIL Open Font License 1.1（[licenses/NotoSansJP/](licenses/NotoSansJP/)）。
- 冴風（Saekaze）さん — Switch ネイティブ移植（[saekaze/touhou-switch](https://github.com/saekaze/touhou-switch)）。この一連の移植のきっかけになりました。
- 組み込んでいるライブラリとそのライセンス: [THIRD_PARTY.md](THIRD_PARTY.md)。
- 移植: kan82、OpenAI Codex、Anthropic Claude。

This software uses the FreeType Project font engine.

## 免責

- 東方風神録の著作権は上海アリス幻樂団にあります。この移植は非公式のもので、上海アリス幻樂団とは関係ありません。
- 原作のデータ・exe・音楽、MS ゴシックは、このリポジトリにも VPK にも含まれていません。
- 無保証です。上記の原作者・上流のプロジェクトへ、この移植についての問い合わせはしないでください。
