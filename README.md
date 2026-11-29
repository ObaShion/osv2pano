# osv2pano

English | [日本語](README.ja.md)

Convert DJI Osmo 360 `.OSV` files (two fisheye streams) into equirectangular 360° MP4 —
stitched on the GPU, in batch, without opening DJI Studio. Written in C++ with FFmpeg.

- **GPU backends**: CUDA (NVIDIA), Metal (Apple Silicon) and a multithreaded CPU fallback.
  All three run the same kernel source ([`src/core/kernel_common.h`](src/core/kernel_common.h))
- **Zero-copy on NVIDIA**: NVDEC → CUDA stitching → NVENC without the frames leaving the GPU
  (6K60 at ~58 fps on an RTX 5070, about real time)
- **Factory calibration** from the OSV metadata (focal length, principal point, fisheye distortion,
  lens orientation). DJI's distortion polynomial is only valid up to ~60° off-axis, so the outer
  rim switches to an Osmo 360 lens profile measured against DJI Studio exports ([`src/core/lens_profile.hpp`](src/core/lens_profile.hpp))
- **Seam**: brightness and colour are matched in the lens overlap (~7° each side) and blended over 6°
- **Horizon leveling / stabilisation** from the per-frame attitude (gyro) stored in the OSV;
  the heading is locked to the world like DJI Studio does it, with the same rule for the initial heading
- **Output**: H.265 10-bit (BT.709 like the source), audio copied without re-encoding,
  Spherical V1 360° metadata

## Compared with DJI Studio

The same clip exported by DJI Studio (top) and osv2pano (bottom), both with default settings (horizon leveling on).

[![DJI Studio vs osv2pano](docs/compare_dji_studio.jpg)](docs/compare_dji_studio.mp4)

▶ [Watch the video (9 s, no audio)](docs/compare_dji_studio.mp4)

Scaled down from 6000×3000. The horizon at the far left is blurred to hide parked cars.
Details: [How close is it to DJI Studio?](#how-close-is-it-to-dji-studio)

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
2. Download an FFmpeg *shared* build with headers, e.g. `ffmpeg-n8.1-latest-win64-gpl-shared-8.1.zip`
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

Converting 10 s of an Osmo 360 clip (6000×3000, 59.94 fps) to H.265 10-bit at 170 Mbps.
RTX 5070 + Core Ultra 7 265, Linux in WSL2, Docker.

| Setting | Speed [fps] | × real time |
|---|---:|---:|
| 6000×3000 59.94p (default: NVDEC → CUDA → NVENC) | 58.7 | 0.98 |
| 6000×3000 29.97p (`--fps 29.97`) | 53.1 | 1.77 |
| 3840×1920 59.94p (`--width 3840`) | 131.1 | 2.19 |
| 3840×1920 29.97p | 102.4 | 3.42 |
| 6000×3000 59.94p, no corrections (`--level none --seam none`) | 54.8 | 0.91 |
| 6000×3000 59.94p, software decode (`--hwdec none`) | 26.5 | 0.44 |
| 6000×3000 59.94p, libx265 (CPU encoder) | 3.4 | 0.06 |
| 6000×3000 59.94p, CPU backend (`--device cpu`) | 5.4 | 0.09 |
| `--still` (one 6000×3000 JPEG) | 2.5 s per image | |

- × real time = clip length ÷ conversion time; above 1 means faster than the footage plays
- With default settings the bottleneck is NVENC encoding 6K; turning leveling and seam matching off does not make it faster

To measure on your machine:
```bash
tools/benchmark.sh build/osv2pano CAM_0001.OSV
```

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
| macOS, Metal / VideoToolbox | builds and unit tests in CI (macOS 15); Metal matches the CPU backend within 1 code value. **Not tested on real footage** |
| Windows native | builds and unit tests in CI (CPU backend, FFmpeg 8.1). **CUDA build and real footage not tested** |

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

```
src/
  core/      per-pixel math and geometry (no FFmpeg, no GPU API)
    kernel_common.h    kernels shared by CPU / CUDA / Metal (lens model, seam, sampling)
    lens_profile.hpp   Osmo 360 lens rim profile (measured against DJI Studio exports)
    meta.*             protobuf parsing, lens calibration, attitude packets
    attitude.*         leveling / heading rotations
    stitcher.*         kernel parameters, seam measurement and correction
    mathx.hpp          3D vectors and rotation matrices
  compute/   compute backends
    backend.*          common interface and selection (auto / cuda / metal / cpu)
    cpu_backend.cpp    CPU (thread pool)
    cuda_backend.cu    CUDA
    metal_backend.mm   Metal (kernels compiled at run time)
  media/     everything FFmpeg
    osv_file.*         .OSV stream info, calibration and attitude
    hwaccel.*          probing and choosing hardware decoders / encoders
    decoder.*          decoding a fisheye track
    pipeline.*         decode → stitch → encode threads
    audio_copy.*       audio passthrough
    jpeg.*             JPEG output for --still
    spherical.*        360° metadata in the MP4
  cli/       the command (main.cpp, options.*)
tests/       unit tests (no real .OSV needed)
tools/       speed matrix (benchmark.sh), README comparison video (make_compare.py)
docker/      Docker image
docs/        README images and video
```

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
