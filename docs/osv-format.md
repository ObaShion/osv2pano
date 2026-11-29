# The Osmo 360 `.OSV` format

This is what osv2pano knows about the file, worked out by reverse-engineering real files. None of it
comes from DJI, so firmware updates may change it.

## Container

An `.OSV` is an MP4 (ISO BMFF) with:

| Track | Contents |
|---|---|
| video 1 | front fisheye, HEVC Main10, 3000×3000 (BT.709) |
| video 2 | back fisheye, same format |
| audio | AAC |
| data (`djmd`) | protobuf messages: lens calibration in the first packet, then one attitude packet per frame |

## Lens calibration

The calibration is at `top.2.6.<n>`. Entries n = 1 and n = 2 are the lenses of video 1 and video 2.
Later pairs are other calibration sets, which `--calib-set` selects.

| Field | Meaning |
|---|---|
| 1, 2 | fx, fy (pixels at 3840×3840) |
| 3, 4 | cx, cy |
| 5–8 | k1–k4: θd = θ(1 + k1θ² + k2θ⁴ + k3θ⁶ + k4θ⁸). **Only valid for θ ≲ 60°**: it is ~90 px too small at 90° and folds back at ~91° |
| 10, 11 | calibration image size (3840) |
| 22, 23 | points on the valid image circle (centre 1920, radius 1815) |
| 28 | quaternion (x, y, z, w), lens → body |

Body coordinates are panorama coordinates (x right, y down, z forward) rotated 180° about z.

The formula breaks down beyond ~60° off-axis, so osv2pano uses it only up to 55°. Between 55° and 65°
it blends into a rim profile measured against DJI Studio exports
([`src/core/lens_profile.hpp`](../src/core/lens_profile.hpp)). The profile agrees with DJI within
~1.3 px RMS from 59° to 94°.

## Per-frame attitude

The `djmd` track has one packet per video frame:

| Field | Meaning |
|---|---|
| `top.3.2.9` | attitude quaternion (x, y, z, w) for the frame. `mat(q)` is world → body; world up is **−x** |
| `top.3.3.2.1.3` | high-rate samples of the same attitude (17 per frame, ~1 kHz). These could be used for rolling-shutter correction, which osv2pano does not do yet |

## DJI Studio's heading rule

With horizon leveling on, DJI Studio locks the heading to the world: on 7 clips it wobbles by less
than 0.4°. The locked heading is chosen from the first frame:

- if the camera's front is within 30° of horizontal, the heading is that front direction;
- otherwise it is the camera's sideways direction.

osv2pano uses the same rule in `--level lock`, which is the default. The rule matches all 7 clips
within 0.7°.
