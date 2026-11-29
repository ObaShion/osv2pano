// Host side of the stitcher: fills KParams for the GPU kernels and runs the seam model.
//
// Seam handling (same idea as DJI Studio):
//   seam axis a = normalize(front lens axis - back lens axis), delta = asin(d . a) is the angle from
//   the seam (+ towards the front lens), phi = atan2(d . e2, d . e1) the position along it.
//   In a thin strip around the seam where both lenses see the scene, brightness and colour of the
//   back lens are measured against the front lens for every phi, smoothed along phi and over time,
//   and applied to the back lens with a ramp that fades out away from the seam.
#pragma once

#include <vector>

#include "core/kernel_common.h"
#include "core/mathx.hpp"
#include "core/meta.hpp"

namespace osv {

enum class SeamMode { None, Match };

struct Layout {
    bool interleaved = true;  // P010 (UV interleaved) vs planar yuv420p10
    int shift = 6;            // P010 keeps 10 bits in the high bits
};

class Stitcher {
public:
    static constexpr double ROW_MIN = -3.0, ROW_MAX = 3.0, ROW_STEP = 0.1;  // strip rows [deg]
    static constexpr double WINDOW_DEG = 4.0;                                // phi window for the measurement
    static constexpr double GAIN_PHI_DEG = 20.0;                             // phi smoothing of the corrections
    static constexpr double GAIN_RAMP_DEG = 30.0;
    static constexpr double TEMPORAL = 0.3;

    Stitcher(const std::vector<LensCalib>& lenses, int in_w, int in_h, int out_w, int out_h, double blend_deg,
             SeamMode seam, const Mat3& R);

    void set_rotation(const Mat3& body_from_pano);
    void set_layouts(Layout in, int ly0, int luv0, int ly1, int luv1, Layout out, int ly_out, int luv_out);
    void reset() { have_state_ = false; }

    bool adaptive() const { return seam_ == SeamMode::Match; }
    int strip_rows() const { return rows_; }
    const std::vector<float>& strip_pts(int lens) const { return pts_[lens]; }
    // column sums from k_strip_column (OSV_NPHI * 5) -> update the per-phi corrections in params()
    void update_seam(const float* sums);

    const KParams& params() const { return P_; }
    int out_w() const { return out_w_; }
    int out_h() const { return out_h_; }
    int in_w() const { return in_w_; }
    int in_h() const { return in_h_; }

private:
    KParams P_{};
    SeamMode seam_;
    int in_w_, in_h_, out_w_, out_h_;
    int rows_ = 0;
    std::vector<float> pts_[2];
    std::vector<double> state_;  // OSV_NPHI * 3
    bool have_state_ = false;
};

}  // namespace osv
