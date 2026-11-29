# osv2pano

[English](README.md) | 日本語

DJI Osmo 360 の `.OSV`（魚眼 2 本入り）を、GPU でスティッチして正距円筒（360°）の MP4 に書き出すツール。
DJI Studio を開かずに、フォルダごとまとめて処理できる。C++ と FFmpeg で書いている。

- **GPU**: CUDA（NVIDIA）/ Metal（Apple Silicon）/ CPU（マルチスレッド）。
  3 つとも同じカーネルのソース（[`src/core/kernel_common.h`](src/core/kernel_common.h)）を使う
- **NVIDIA では映像を GPU から出さない**: NVDEC → CUDA でスティッチ → NVENC
  （RTX 5070 で 6K60 を約 58fps、ほぼ実時間）
- **スティッチ**: OSV のメタデータに入っている DJI の工場キャリブレーション（焦点距離・主点・魚眼歪み・レンズの向き）を使う。
  ただし DJI の歪みの式は光軸から 60° 程度までしか正しくないので、外周は DJI Studio の書き出しから実測した
  Osmo 360 のレンズ特性に切り替える（[`src/core/lens_profile.hpp`](src/core/lens_profile.hpp)）
- **継ぎ目**: 2 つのレンズの重なり（片側約 7°）で明るさ・色の差を測ってそろえ、6° の幅でブレンドする
- **水平補正・手ぶれ補正**: OSV に入っているフレームごとの姿勢（ジャイロ）で地平線を水平にし、
  正面の方位を固定する（DJI Studio の書き出しと同じ。向きの決め方も DJI に合わせてある）
- **出力**: H.265 10bit（元と同じ BT.709）、音声は再エンコードせずにコピー、360° メタデータ（Spherical V1）付き

## DJI Studio との比較

同じクリップを DJI Studio（上）と osv2pano（下）で書き出したもの。どちらも既定の設定（水平補正あり）。

[![DJI Studio と osv2pano の比較](docs/compare_dji_studio.jpg)](docs/compare_dji_studio.mp4)

▶ [動画で見る（9 秒・音声なし）](docs/compare_dji_studio.mp4)

縮小して並べてある（元は 6000×3000）。左端の地平線付近は、止まっている車が映るためぼかしている。
細かい違いは [DJI Studio との違い・制限](#dji-studio-との違い制限) を参照。

## ビルド

必要なもの: CMake 3.20 以上、C++17 のコンパイラ、FFmpeg 6 以上の開発用ファイル
（libavformat / libavcodec / libavutil / libswscale）。CUDA 版には CUDA Toolkit 11.8 以上（あれば自動で使う）。
Mac では Metal 版が自動でビルドされる。

```bash
git clone https://github.com/ObaShion/osv2pano.git
cd osv2pano
```

**Linux（Ubuntu / Debian）**
```bash
sudo apt install build-essential cmake ninja-build pkg-config \
    libavformat-dev libavcodec-dev libavutil-dev libswscale-dev nvidia-cuda-toolkit
cmake -S . -B build -G Ninja
cmake --build build
./build/osv2pano --help
```
`nvidia-cuda-toolkit` がなければ CPU 版だけになる。NVDEC / NVENC は実行時に NVIDIA のドライバから使う。

**Docker（Linux + NVIDIA GPU。ほかに何も入れなくてよい）**
```bash
docker build -t osv2pano -f docker/Dockerfile .
docker run --rm --gpus all -v "$PWD:/data" osv2pano footage -o pano
```
[NVIDIA Container Toolkit](https://docs.nvidia.com/datacenter/cloud-native/container-toolkit/) が必要。
Windows の WSL2 でも動く。

**Mac（Apple Silicon）**
```bash
brew install cmake ninja pkg-config ffmpeg
cmake -S . -B build -G Ninja
cmake --build build
```

**Windows**
1. Visual Studio 2022（C++ のワークロード）、CMake、必要なら CUDA Toolkit を入れる
2. ヘッダ付きの FFmpeg の *shared* ビルド（例: [BtbN/FFmpeg-Builds](https://github.com/BtbN/FFmpeg-Builds/releases) の
   `ffmpeg-n8.1-latest-win64-gpl-shared-8.1.zip`）を `C:\ffmpeg` に展開する
3. ビルド:
   ```bat
   cmake -S . -B build -DFFMPEG_ROOT=C:/ffmpeg
   cmake --build build --config Release
   ```
4. `C:\ffmpeg\bin` を `PATH` に入れる（または中の DLL を `build\Release\osv2pano.exe` と同じ場所にコピーする）

## 使い方

```bash
# フォルダ内の .OSV を全部変換（出力済みはスキップ）
osv2pano footage/ -o pano/

# 1 本だけ、5 秒目を JPEG で書き出して見た目を確認
osv2pano CAM_0001.OSV --still 5 -o check/

# 30fps・4K（3840x1920）に落として軽くする。4 秒目から 10 秒間だけ
osv2pano CAM_0001.OSV --fps 30 --width 3840 --start 4 --duration 10 -o out/
```

出力ファイル名は `<元の名前>_pano.mp4`。書き出し中は `.part.mp4` で、終わったら名前が変わる
（途中で止めたファイルが完成品に見えることはない）。

| オプション | 既定 | 内容 |
|---|---|---|
| `-o DIR` | 入力と同じ場所 | 出力フォルダ |
| `-r` | | フォルダを再帰的に探す |
| `--overwrite` | | 出力済みでも作り直す |
| `--width N` | 魚眼の高さ×2（Osmo 360 は 6000） | 出力の幅。高さは幅の半分 |
| `--fps F` | 元のまま（59.94） | 出力 fps。間引くだけ（補間しない） |
| `--start S` / `--duration S` | | 切り出し |
| `--bitrate R` | `170M` | 映像ビットレート（DJI Studio の「おすすめ」とほぼ同じ） |
| `--quality Q` | | 品質固定（NVENC は CQ、x265 は CRF。小さいほど高画質） |
| `--level` | `lock` | ジャイロでの補正。`lock`: 水平＋方位を固定（DJI Studio と同じ）/ `horizon`: 地平線だけ水平に（向きはカメラに追従）/ `smooth`: 水平＋向きの揺れを平滑化 / `none`: 補正なし |
| `--smooth S` | `1.0` | `--level smooth` の平滑化の強さ [秒] |
| `--yaw / --pitch / --roll` | `180 / 0 / 0` | パノラマの向き [度]。yaw 180 で DJI Studio と同じ正面 |
| `--blend D` | `6` | 継ぎ目のブレンド幅 [度] |
| `--seam` | `match` | `match`: 2 つのレンズの明るさ・色をそろえる / `none`: そのままブレンド |
| `--device` | `auto` | `cuda` / `cuda:1` / `metal` / `cpu` |
| `--encoder` / `--hwdec` | `auto` | エンコーダ・デコードの HW を指定（`--hwdec none` で CPU デコード） |
| `--no-spherical-tag` | | 360° メタデータを書かない |

## 速度の目安

Osmo 360 の 6000×3000 / 59.94fps のクリップから 10 秒を変換したときの速度（H.265 10bit、170Mbps）。
RTX 5070 + Core Ultra 7 265、WSL2 の Linux 上の Docker で測定。

| 設定 | 速度 [fps] | 実時間比 |
|---|---:|---:|
| 6000×3000 59.94p（既定。NVDEC → CUDA → NVENC） | 58.7 | 0.98 倍 |
| 6000×3000 29.97p（`--fps 29.97`） | 53.1 | 1.77 倍 |
| 3840×1920 59.94p（`--width 3840`） | 131.1 | 2.19 倍 |
| 3840×1920 29.97p | 102.4 | 3.42 倍 |
| 6000×3000 59.94p、補正なし（`--level none --seam none`） | 54.8 | 0.91 倍 |
| 6000×3000 59.94p、CPU デコード（`--hwdec none`） | 26.5 | 0.44 倍 |
| 6000×3000 59.94p、libx265（CPU でエンコード） | 3.4 | 0.06 倍 |
| 6000×3000 59.94p、CPU 版（`--device cpu`） | 5.4 | 0.09 倍 |
| `--still`（6000×3000 の JPEG 1 枚） | 1 枚 2.5 秒 | |

- 実時間比 = 動画の長さ ÷ 変換にかかった時間。1 倍を超えれば撮った時間より早く終わる
- 既定の設定では 6K の NVENC の符号化が律速。水平補正や継ぎ目の補正を切っても速くならない

自分の環境で測るには:
```bash
tools/benchmark.sh build/osv2pano CAM_0001.OSV
```

## DJI Studio との違い・制限

DJI Studio の書き出し（パノラマ動画・水平補正あり）と照合した結果:

- **水平**: フレームごとの傾きの差は平均約 0.25°（残りはローリングシャッターの影響と思われる）
- **正面の方位**: DJI は方位を世界に固定している（7 本で確認、揺れ 0.4° 以内）。固定する方位は
  「最初のフレームでカメラの正面が水平から 30° 以内ならその正面、そうでなければカメラの横方向」で、
  このルールで 7 本とも 0.7° 以内で一致
- **レンズの外周**: DJI のキャリブレーションの式は 60° より外で合わないので、DJI の書き出しから実測した特性を使う
  （59〜94° で誤差 RMS 約 1.3px）
- **継ぎ目**: DJI の書き出しとの差を測ると、継ぎ目付近の誤差は画面のほかの部分より小さい。
  継ぎ目の両側の明るさの差も DJI と同じ程度（8 フレーム平均で −9.4 / DJI −9.0）
- **明るさ**: 全体で DJI より約 1% 暗い（レンズの中心から外周まで一様）
- ローリングシャッターの補正はしない（速く回したときに縦の線がわずかに傾く）
- ごく近い被写体（50cm 以内など）は継ぎ目で少しずれることがある（2 つのレンズの視差。DJI も同様）

## 動作確認の状況

| | 状況 |
|---|---|
| Linux（WSL2・Docker）+ CUDA、NVDEC / NVENC | 実際の素材で確認済み |
| CPU 版、libx265 | 実際の素材で確認済み |
| Mac、Metal / VideoToolbox | CI（macOS 15）でビルドと単体テスト。Metal の結果は CPU 版と 1 段階以内で一致。**実際の素材では未確認** |
| Windows ネイティブ | CI でビルドと単体テスト（CPU 版、FFmpeg 8.1）。**CUDA 版のビルドと実際の素材では未確認** |

## 仕組み

```
OSV ─┬─ track1 (3000² HEVC 10bit) ─ NVDEC ─┐
     ├─ track2 (3000² HEVC 10bit) ─ NVDEC ─┼→ GPU: 魚眼 → 正距円筒 + 継ぎ目ブレンド → NVENC → MP4
     ├─ audio (AAC) ───────────────────────┼───────────────────────────── そのままコピー ─┘
     └─ djmd (protobuf) → レンズのキャリブレーション、フレームごとの姿勢
```

- YUV のまま処理する（P010 / プレーナ 10bit）。輝度は出力解像度、色差は半分の解像度でサンプリングするので、色変換の誤差がない
- 出力の 1 画素ごとに、方向・両レンズのモデル・継ぎ目の重み・明るさと色の補正をその場で計算する。
  水平補正でフレームごとに回転が変わっても追加の負荷はない
- 継ぎ目の補正は、継ぎ目に沿った幅 6° の帯（720 か所 × 61 行）で毎フレーム測り、継ぎ目方向と時間方向になめらかにする
- デコード（レンズごと）・スティッチ・エンコードはそれぞれ別スレッド

```
src/
  core/      画素ごとの計算と幾何（FFmpeg や GPU に依存しない）
    kernel_common.h    CPU / CUDA / Metal 共通のカーネル（レンズモデル、継ぎ目、サンプリング）
    lens_profile.hpp   Osmo 360 のレンズ外周の特性（DJI Studio の書き出しから実測）
    meta.*             protobuf の解析、レンズのキャリブレーション、姿勢のパケット
    attitude.*         水平補正・方位の回転
    stitcher.*         カーネルのパラメータ、継ぎ目の測定と補正
    mathx.hpp          3 次元ベクトル・回転行列
  compute/   計算のバックエンド
    backend.*          共通のインターフェースと選択（auto / cuda / metal / cpu）
    cpu_backend.cpp    CPU（スレッドプール）
    cuda_backend.cu    CUDA
    metal_backend.mm   Metal（カーネルは実行時にコンパイル）
  media/     FFmpeg まわり
    osv_file.*         .OSV の情報・キャリブレーション・姿勢の読み込み
    hwaccel.*          HW デコーダ・エンコーダの確認と選択
    decoder.*          魚眼トラックのデコード
    pipeline.*         デコード → スティッチ → エンコードのスレッド構成
    audio_copy.*       音声をそのままコピー
    jpeg.*             --still の JPEG 書き出し
    spherical.*        MP4 に 360° メタデータを書き込む
  cli/       コマンド（main.cpp、options.*）
tests/       単体テスト（実際の .OSV は不要）
tools/       速度の測定（benchmark.sh）、README の比較動画の作成（make_compare.py）
docker/      Docker イメージ
docs/        README の画像・動画
```

djmd のレンズ情報・姿勢データの形式は [README.md](README.md#djmd-lens-metadata-as-far-as-reverse-engineered) を参照。

## テスト

```bash
ctest --test-dir build --output-on-failure
```

実際の .OSV がなくても動く単体テスト（protobuf の解析、レンズモデル、水平補正の回転、360° メタデータ、
CPU でのスティッチ、ビルドに入っている GPU バックエンドと CPU 版の一致）。

## ライセンス・注意

MIT License（[LICENSE](LICENSE)）。FFmpeg はそれ自身のライセンス（リンクするビルドにより LGPL / GPL）で使う。

DJI とは無関係の非公式ツールです。「DJI」「Osmo」は SZ DJI Technology Co., Ltd. の商標です。
OSV のメタデータの形式は実ファイルを解析して推定したもので、ファームウェアの更新などで読めなくなる可能性があります。
