#include "core/stitcher.hpp"

#include <algorithm>
#include <cmath>
#include <stdexcept>

#include "core/lens_profile.hpp"

namespace osv {

static void put_mat(float* dst, const Mat3& m) {
    for (int i = 0; i < 9; ++i) dst[i] = static_cast<float>(m.m[i]);
}

static std::vector<double> circ_gauss(const std::vector<double>& x, double sigma) {
    if (sigma <= 0.3) return x;
    int n = static_cast<int>(x.size());
    int r = static_cast<int>(std::ceil(3 * sigma));
    std::vector<double> k(2 * r + 1);
    double s = 0;
    for (int i = -r; i <= r; ++i) s += (k[i + r] = std::exp(-0.5 * (i / sigma) * (i / sigma)));
    for (auto& v : k) v /= s;
    std::vector<double> out(n);
    for (int i = 0; i < n; ++i) {
        double a = 0;
        for (int j = -r; j <= r; ++j) a += x[((i + j) % n + n) % n] * k[j + r];
        out[i] = a;
    }
    return out;
}

// circular moving average over 2*win+1 samples
static std::vector<double> box_phi(const std::vector<double>& x, int win) {
    int n = static_cast<int>(x.size());
    std::vector<double> out(n);
    for (int i = 0; i < n; ++i) {
        double a = 0;
        for (int j = -win; j <= win; ++j) a += x[((i + j) % n + n) % n];
        out[i] = a / (2 * win + 1);
    }
    return out;
}

Stitcher::Stitcher(const std::vector<LensCalib>& lenses_in, int in_w, int in_h, int out_w, int out_h,
                   double blend_deg, SeamMode seam, const Mat3& R)
    : seam_(seam), in_w_(in_w), in_h_(in_h), out_w_(out_w), out_h_(out_h) {
    if (lenses_in.size() != 2) throw std::runtime_error("need two lenses");
    if (out_w % 2 || out_h % 2) throw std::runtime_error("output size must be even");
    LensCalib L[2] = {lenses_in[0].scaled(in_w, in_h), lenses_in[1].scaled(in_w, in_h)};
    Mat3 Rl[2] = {L[0].rotation(), L[1].rotation()};

    P_.in_w = in_w;
    P_.in_h = in_h;
    P_.out_w = out_w;
    P_.out_h = out_h;
    for (int i = 0; i < 2; ++i) {
        KLens& k = P_.lens[i];
        k.fx = static_cast<float>(L[i].fx);
        k.fy = static_cast<float>(L[i].fy);
        k.cx = static_cast<float>(L[i].cx);
        k.cy = static_cast<float>(L[i].cy);
        k.k1 = static_cast<float>(L[i].k[0]);
        k.k2 = static_cast<float>(L[i].k[1]);
        k.k3 = static_cast<float>(L[i].k[2]);
        k.k4 = static_cast<float>(L[i].k[3]);
        put_mat(k.R, Rl[i]);
        k.w = static_cast<float>(in_w);
        k.h = static_cast<float>(in_h);
    }
    static_assert(profile::N <= OSV_PROFILE_MAX, "profile table too large");
    P_.prof_n = profile::N;
    P_.prof_theta0 = profile::THETA0_DEG;
    P_.prof_step = profile::STEP_DEG;
    P_.blend_lo = profile::BLEND_LO_DEG;
    P_.blend_hi = profile::BLEND_HI_DEG;
    for (int i = 0; i < profile::N; ++i) P_.prof[i] = profile::THETA_D[i];

    // seam frame
    Vec3 a = normalize(Rl[0].col(2) - Rl[1].col(2));
    Vec3 ref{0, 1, 0};
    if (std::abs(dot(a, ref)) > 0.9) ref = {1, 0, 0};
    Vec3 e1 = normalize(cross(a, ref));
    Vec3 e2 = cross(a, e1);
    for (int i = 0; i < 3; ++i) {
        P_.a[i] = static_cast<float>(a[i]);
        P_.e1[i] = static_cast<float>(e1[i]);
        P_.e2[i] = static_cast<float>(e2[i]);
    }
    double th_max[2] = {L[0].theta_limit(), L[1].theta_limit()};
    // blend centred between the lower limit of the front lens and the upper limit of the back lens
    double d_lo = PI / 2 - th_max[0];
    double d_hi = th_max[1] - PI / 2;
    double half = std::max((d_hi - d_lo) * 0.5, deg2rad(0.05));
    P_.center = static_cast<float>(0.5 * (d_lo + d_hi));
    P_.bw = static_cast<float>(std::min(deg2rad(std::max(blend_deg, 0.05)), 2 * half));
    P_.gain_ramp = static_cast<float>(deg2rad(GAIN_RAMP_DEG));
    P_.use_seam = seam == SeamMode::Match ? 1 : 0;
    for (int i = 0; i < OSV_NPHI; ++i) {
        P_.seam[i * 3] = 1.0f;
        P_.seam[i * 3 + 1] = 0.0f;
        P_.seam[i * 3 + 2] = 0.0f;
    }
    set_rotation(R);
    set_layouts(Layout{}, in_w * 2, in_w * 2, in_w * 2, in_w * 2, Layout{}, out_w * 2, out_w * 2);

    // measurement strip (fixed per clip)
    rows_ = static_cast<int>(std::floor((ROW_MAX - ROW_MIN) / ROW_STEP + 1e-6)) + 1;
    for (int l = 0; l < 2; ++l) pts_[l].assign(static_cast<size_t>(rows_) * OSV_NPHI * 2, 0.0f);
    // float lens params identical to the kernels for the strip positions
    KParams& P = P_;
    for (int r = 0; r < rows_; ++r) {
        double delta = deg2rad(static_cast<float>(ROW_MIN + r * ROW_STEP));
        for (int n = 0; n < OSV_NPHI; ++n) {
            double phi = n * (2 * PI / OSV_NPHI);
            Vec3 d = a * std::sin(delta) + (e1 * std::cos(phi) + e2 * std::sin(phi)) * std::cos(delta);
            for (int l = 0; l < 2; ++l) {
                Vec3 dl = Rl[l].T() * d;
                double rr = std::max(std::sqrt(dl.x * dl.x + dl.y * dl.y), 1e-12);
                double th = std::atan2(rr, dl.z);
                float u, v;
                k_lens_px(P, l, static_cast<float>(d.x), static_cast<float>(d.y), static_cast<float>(d.z), u, v);
                size_t idx = (static_cast<size_t>(r) * OSV_NPHI + n) * 2;
                bool ok = th <= th_max[l];
                pts_[l][idx] = ok ? u : -1e6f;
                pts_[l][idx + 1] = v;
            }
        }
    }
    // a point is used only if both lenses see it
    for (size_t i = 0; i < pts_[0].size(); i += 2) {
        if (pts_[0][i] < -1e5f || pts_[1][i] < -1e5f) pts_[0][i] = pts_[1][i] = -1e6f;
    }
}

void Stitcher::set_rotation(const Mat3& R) { put_mat(P_.R, R); }

void Stitcher::set_layouts(Layout in, int ly0, int luv0, int ly1, int luv1, Layout out, int ly_out, int luv_out) {
    P_.in_interleaved = in.interleaved ? 1 : 0;
    P_.in_shift = in.shift;
    P_.ly[0] = ly0;
    P_.ly[1] = ly1;
    P_.luv[0] = luv0;
    P_.luv[1] = luv1;
    P_.out_interleaved = out.interleaved ? 1 : 0;
    P_.out_shift = out.shift;
    P_.ly_out = ly_out;
    P_.luv_out = luv_out;
}

void Stitcher::update_seam(const float* sums) {
    const int N = OSV_NPHI;
    int win = std::max(1, static_cast<int>(std::lround(WINDOW_DEG / (360.0 / N))));
    std::vector<double> cnt(N), s0(N), s1(N), du(N), dv(N);
    for (int n = 0; n < N; ++n) {
        cnt[n] = sums[n * 5];
        s0[n] = sums[n * 5 + 1];
        s1[n] = sums[n * 5 + 2];
        du[n] = sums[n * 5 + 3];
        dv[n] = sums[n * 5 + 4];
    }
    std::vector<double> m0 = box_phi(s0, win), m1 = box_phi(s1, win), c = box_phi(cnt, win);
    std::vector<double> gain(N), u(N), v(N);
    for (int n = 0; n < N; ++n) {
        double cc = std::max(c[n], 1e-3);
        double g = std::clamp((m0[n] / cc + 16.0) / (m1[n] / cc + 16.0), 0.6, 1.6);
        gain[n] = c[n] > 2 ? g : 1.0;
        double k = std::max(cnt[n], 1e-3);
        u[n] = cnt[n] > 2 ? du[n] / k : 0.0;
        v[n] = cnt[n] > 2 ? dv[n] / k : 0.0;
    }
    double sigma = GAIN_PHI_DEG / (360.0 / N);
    gain = circ_gauss(gain, sigma);
    u = circ_gauss(u, sigma);
    v = circ_gauss(v, sigma);
    if (!have_state_) state_.assign(N * 3, 0.0);
    for (int n = 0; n < N; ++n) {
        double cur[3] = {gain[n], u[n], v[n]};
        for (int j = 0; j < 3; ++j) {
            double& s = state_[n * 3 + j];
            s = have_state_ ? s + TEMPORAL * (cur[j] - s) : cur[j];
            P_.seam[n * 3 + j] = static_cast<float>(s);
        }
    }
    have_state_ = true;
}

}  // namespace osv
