# osv2pano

English | [日本語](README.ja.md)

Convert DJI Osmo 360 `.OSV` files (two fisheye streams) into equirectangular 360° MP4 —
stitched on the GPU, in batch, without opening DJI Studio. Written in C++ with FFmpeg.

- **GPU backends**: CUDA (NVIDIA), Metal (Apple Silicon) and a multithreaded CPU fallback.
  All three run the same kernel source ([`src/kernel_common.h`](src/kernel_common.h))
- **Zero-copy on NVIDIA**: NVDEC → CUDA stitching → NVENC without the frames leaving the GPU
  (6K60 at ~58 fps on an RTX 5070, about real time)
- **Factory calibration** from the OSV metadata (focal length, principal point, fisheye distortion,
  lens orientation). DJI's distortion polynomial is only valid up to ~60° off-axis, so the outer
  rim switches to an Osmo 360 lens profile measured against DJI Studio exports ([`src/profile.hpp`](src/profile.hpp))
- **Seam**: brightness and colour are matched in the lens overlap (~7° each side) and blended over 6°
- **Horizon leveling / stabilisation** from the per-frame attitude (gyro) stored in the OSV;
  the heading is locked to the world like DJI Studio does it, with the same rule for the initial heading
- **Output**: H.265 10-bit (BT.709 like the source), audio copied without re-encoding,
  Spherical V1 360° metadata

Measured against DJI Studio's own panorama export, the output is visually almost identical
(see [How close is it to DJI Studio?](#how-close-is-it-to-dji-studio)).

## Build

Requirements: CMake ≥ 3.20, a C++17 compiler, FFmpeg ≥ 6 development files
(libavformat, libavcodec, libavutil, libswscale). CUDA Toolkit ≥ 11.8 for the CUDA backend
(found automatically); the Metal backend is built automatically on macOS.

```bash
git clone https://github.com/ObaShion/osv2pano.git
cd osv2pano
```

**Linux (Ubuntu / Debian)**
```bash
sudo apt install build-essential cmake ninja-build pkg-config \
    libavformat-dev libavcodec-dev libavutil-dev libswscale-dev nvidia-cuda-toolkit
cmake -S . -B build -G Ninja
cmake --build build
./build/osv2pano --help
```
Without `nvidia-cuda-toolkit` you get the CPU backend only. NVDEC / NVENC come from the
NVIDIA driver at run time.

**Docker (Linux + NVIDIA GPU, nothing else to install)**
```bash
docker build -t osv2pano -f docker/Dockerfile .
docker run --rm --gpus all -v "$PWD:/data" osv2pano footage -o pano
```
Needs the [NVIDIA Container Toolkit](https://docs.nvidia.com/datacenter/cloud-native/container-toolkit/).
Also works on Windows with WSL2.

**macOS (Apple Silicon)**
```bash
brew install cmake ninja pkg-config ffmpeg
cmake -S . -B build -G Ninja
cmake --build build
```

**Windows**
1. Install Visual Studio 2022 (C++ workload), CMake, and optionally the CUDA Toolkit
2. Download an FFmpeg *shared* build with headers, e.g. `ffmpeg-n7.1-latest-win64-gpl-shared-7.1.zip`
   from [BtbN/FFmpeg-Builds](https://github.com/BtbN/FFmpeg-Builds/releases), and unpack it to `C:\ffmpeg`
3. Build:
   ```bat
   cmake -S . -B build -DFFMPEG_ROOT=C:/ffmpeg
   cmake --build build --config Release
   ```
4. Put `C:\ffmpeg\bin` on `PATH` (or copy its DLLs next to `build\Release\osv2pano.exe`)

## Usage

```bash
# convert every .OSV in a folder (existing outputs are skipped)
osv2pano footage/ -o pano/

# check the look: write a single JPEG at 5 s
osv2pano CAM_0001.OSV --still 5 -o check/

# lighter output: 30 fps, 4K (3840x1920), 10 s starting at 4 s
osv2pano CAM_0001.OSV --fps 30 --width 3840 --start 4 --duration 10 -o out/
```

Outputs are named `<input>_pano.mp4`. While writing, the file is `<input>_pano.part.mp4` and it is
renamed when finished, so an interrupted run never leaves something that looks complete.

| Option | Default | Description |
|---|---|---|
| `-o DIR` | next to input | output folder |
| `-r` | | search folders recursively |
| `--overwrite` | | re-create existing outputs |
| `--width N` | 2× fisheye height (6000 for Osmo 360) | output width; height is half |
| `--fps F` | source (59.94) | output fps (frames are dropped, not interpolated) |
| `--start S` / `--duration S` | | trim |
| `--bitrate R` | `170M` | video bitrate (about DJI Studio's "recommended") |
| `--quality Q` | | constant quality instead (NVENC CQ / x265 CRF; lower is better) |
| `--level` | `lock` | gyro correction. `lock`: level + world-locked heading (like DJI Studio) / `horizon`: level only, heading follows camera / `smooth`: level + smoothed heading / `none` |
| `--smooth S` | `1.0` | smoothing time for `--level smooth` [s] |
| `--yaw / --pitch / --roll` | `180 / 0 / 0` | view orientation [deg]; yaw 180 gives the same front as DJI Studio |
| `--blend D` | `6` | seam blend width [deg] |
| `--seam` | `match` | `match`: match brightness/colour of both lenses / `none`: plain blend |
| `--device` | `auto` | `cuda` / `cuda:1` / `metal` / `cpu` |
| `--encoder` / `--hwdec` | `auto` | force an encoder / HW decoder (`--hwdec none` for software decode) |
| `--no-spherical-tag` | | don't write 360° metadata |

## Speed

6000×3000 at 59.94 fps, H.265 10-bit, default settings:

| Setup | Speed |
|---|---|
| RTX 5070, Linux (WSL2, Docker), NVDEC → CUDA → NVENC | **~58 fps (≈ real time)** |
| same GPU, software decode | ~15 fps |
| CPU backend | much slower; use it for checks, not batches |

On NVIDIA the bottleneck is NVENC encoding 6K. `--fps 30` or `--width 3840` make it faster.

## How close is it to DJI Studio?

Compared frame-by-frame with DJI Studio's panorama export (horizon leveling on):

- **Horizon**: per-frame tilt differs by ~0.25° on average (probably rolling shutter, which is not corrected)
- **Heading**: DJI locks the heading to the world (checked on 7 clips, wobble < 0.4°). The initial
  heading is "the camera front if it is within 30° of horizontal at the first frame, otherwise the
  camera's sideways direction"; this rule matches all 7 clips within 0.7°
- **Lens rim**: DJI's calibration polynomial is wrong beyond ~60°, so a profile measured from DJI
  exports is used (RMS ~1.3 px between 59° and 94°)
- **Seam**: the error vs. DJI near the seam is lower than elsewhere in the frame; the brightness step
  across the seam is the same as DJI's (−9.4 vs. −9.0 averaged over 8 frames)
- **Brightness**: ~1% darker than DJI overall (uniform from centre to rim)
- Very close objects (< ~50 cm) can misalign slightly at the seam due to lens parallax (DJI too)

## Platform status

| | Status |
|---|---|
| Linux (WSL2 / Docker) + CUDA, NVDEC / NVENC | tested on real footage |
| CPU backend, libx265 | tested on real footage |
| macOS, Metal / VideoToolbox | builds and unit tests in CI (Metal compared against the CPU backend); **not tested on real footage** |
| Windows native | builds and unit tests in CI (CPU backend); **CUDA build not tested** |

Reports from macOS and Windows users are very welcome.

## How it works

```
OSV ─┬─ track1 (3000² HEVC 10-bit) ─ NVDEC ─┐
     ├─ track2 (3000² HEVC 10-bit) ─ NVDEC ─┼→ GPU: fisheye → equirect + seam blend → NVENC → MP4
     ├─ audio (AAC) ────────────────────────┼──────────────────────────── copied as is ─┘
     └─ djmd (protobuf) → lens calibration, per-frame attitude
```

- Works in YUV directly (P010 or planar 10-bit): luma is sampled at output resolution and chroma at
  half resolution, so there is no colour-conversion loss
- Every output pixel computes its direction, the lens model for both lenses, the seam weight and the
  brightness / colour correction on the fly, so leveling (a new rotation every frame) costs nothing extra
- The seam correction is measured each frame in a 6°-wide strip along the seam (720 positions × 61 rows),
  smoothed along the seam and over time
- Decoding (one thread per lens), stitching and encoding run in parallel threads

| File | Contents |
|---|---|
| `src/kernel_common.h` | per-pixel math shared by CPU / CUDA / Metal (lens model, seam, sampling) |
| `src/backend_cpu.cpp`, `backend_cuda.cu`, `backend_metal.mm` | compute backends |
| `src/stitcher.cpp` | kernel parameters, seam measurement strip and correction |
| `src/meta.cpp` | protobuf parsing, lens calibration, attitude packets |
| `src/profile.hpp` | Osmo 360 lens rim profile (measured against DJI Studio exports) |
| `src/attitude.cpp` | leveling / heading rotations |
| `src/media.cpp` | FFmpeg decode → stitch → encode pipeline, audio copy, JPEG stills |
| `src/spherical.cpp` | 360° metadata in the MP4 |
| `src/main.cpp` | command line |

### djmd lens metadata (as far as reverse-engineered)

`top.2.6.<n>` (n = 1, 2 are the lenses of track1 and track2; later pairs are other calibration
sets, selectable with `--calib-set`)

| field | meaning |
|---|---|
| 1, 2 | fx, fy (px at 3840×3840) |
| 3, 4 | cx, cy |
| 5–8 | k1–k4 (θd = θ(1 + k1θ² + k2θ⁴ + k3θ⁶ + k4θ⁸)). **Only valid for θ ≲ 60°** (~90 px too small at 90°, folds back at ~91°) |
| 10, 11 | calibration image size (3840) |
| 22, 23 | points on the valid image circle (centre 1920, radius 1815) |
| 28 | quaternion (x, y, z, w): lens → body |

Body coordinates are panorama coordinates (x right, y down, z forward) rotated 180° about z.

Per-frame packets (same djmd track, one packet per frame):

| field | meaning |
|---|---|
| `top.3.2.9` | attitude quaternion (x, y, z, w) for the frame. `mat(q)` is world → body; world up is **−x** |
| `top.3.3.2.1.3` | high-rate samples of the same attitude (17 per frame, ~1 kHz). Could be used for rolling-shutter correction (unused) |

## Tests

```bash
ctest --test-dir build --output-on-failure
```

The tests need no real `.OSV` files: protobuf parsing, lens model, leveling rotations,
360° metadata, CPU stitching, and every GPU backend in the build against the CPU backend.

## License and disclaimer

MIT License (see [LICENSE](LICENSE)). FFmpeg is used under its own license (LGPL / GPL depending on
the build you link against).

This is an unofficial tool and is not affiliated with or endorsed by DJI. "DJI" and "Osmo" are
trademarks of SZ DJI Technology Co., Ltd. The OSV metadata layout was inferred from real files and
may break with future firmware.
