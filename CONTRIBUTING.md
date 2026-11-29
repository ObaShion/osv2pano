# Contributing

Bug reports and pull requests are welcome.

- **Platform reports**: macOS (Metal / VideoToolbox) and native Windows are not tested on real
  footage yet. If you try them, please open an issue with your OS, GPU, the command and the
  first lines of output (`GPU: ... decode=... encode=...`).
- **Other cameras / firmware**: the OSV metadata layout was reverse-engineered from Osmo 360 files.
  If a file fails with "no lens calibration found", please say which camera and firmware version.
- **Don't attach full .OSV files to issues** (they can contain people and places). A short clip
  you are happy to share, or the output of `--still`, is enough.
- **Kernel changes** go into `src/core/kernel_common.h`, which is compiled for the CPU, CUDA and Metal.
  The `backends_match_cpu` test checks that every GPU backend in the build matches the CPU backend.

Development:

```bash
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo
cmake --build build
ctest --test-dir build --output-on-failure
```
