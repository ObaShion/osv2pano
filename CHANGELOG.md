# Changelog

All notable changes to this project are documented here. The format follows
[Keep a Changelog](https://keepachangelog.com/en/1.1.0/), and the project uses
[Semantic Versioning](https://semver.org/).

## [Unreleased]

## [0.2.0] - 2026-11-29

First public version (a C++ rewrite of an internal Python prototype).

### Added
- GPU stitching with CUDA (NVIDIA) and Metal (Apple Silicon) backends, plus a multithreaded CPU fallback.
- Zero-copy NVDEC → CUDA → NVENC pipeline: 6K60 at about real time on an RTX 5070.
- Factory lens calibration read from the OSV metadata, with an Osmo 360 lens-rim profile measured against DJI Studio.
- Seam brightness and colour matching.
- Horizon leveling from the per-frame gyro attitude, with DJI Studio's world-locked heading rule.
- H.265 10-bit output, audio passthrough and Spherical V1 360° metadata.
- Batch conversion of files and folders, `--still` JPEG previews, trimming and frame-rate reduction.
- Docker image and CI on Linux, macOS and Windows.

[Unreleased]: https://github.com/ObaShion/osv2pano/compare/v0.2.0...HEAD
[0.2.0]: https://github.com/ObaShion/osv2pano/releases/tag/v0.2.0
