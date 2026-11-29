# Contributing

Bug reports, platform reports and pull requests are all welcome. There are issue templates for bugs, feature requests and platform reports.

## Reports

- **Platform reports**: macOS (Metal / VideoToolbox) and native Windows are not tested on real
  footage yet. If you try them, please open an issue with your OS, GPU, the command and the
  first lines of output (`GPU: ... decode=... encode=...`).
- **Other cameras / firmware**: the OSV metadata layout was reverse-engineered from Osmo 360 files.
  If a file fails with "no lens calibration found", please say which camera and firmware version.
- **Don't attach full .OSV files to issues** (they can contain people and places). A short clip
  you are happy to share, or the output of `--still`, is enough.

## Development

```bash
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo
cmake --build build
ctest --test-dir build --output-on-failure
```

Where things live:

- `src/core/`: geometry, lens model, metadata and seam logic. No FFmpeg or GPU API here.
- `src/compute/`: one file per backend, all running the kernels in `src/core/kernel_common.h`.
- `src/media/`: FFmpeg code (reading `.OSV`, hardware codecs, the decode → stitch → encode threads).
- `src/cli/`: option parsing and the batch loop.
- `tests/`: unit tests (no footage needed); `tools/`: benchmark and README comparison scripts.

The metadata format is described in [docs/osv-format.md](docs/osv-format.md).

## Pull requests

- **Kernel changes** go into `src/core/kernel_common.h`, which is compiled for CPU, CUDA and Metal.
  The `backends_match_cpu` test checks that every GPU backend in the build matches the CPU backend.
- Keep changes focused, and match the style of the code around them (C++17, 4 spaces, 120 columns).
- If the output changes, convert some real footage and compare it before and after. `--still` is a
  quick way to do this.
- If users will notice the change, add a line to [CHANGELOG.md](CHANGELOG.md).
