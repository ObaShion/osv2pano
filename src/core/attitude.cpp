#include "core/attitude.hpp"

#include <algorithm>
#include <cmath>

namespace osv {

Vec3 lock_heading(const Mat3& Rwb0, Vec3 front_body, double max_elev_deg) {
    const Vec3 down = WORLD_DOWN;
    Mat3 Rbw = Rwb0.T();
    Vec3 f = Rbw * front_body;
    double elev = rad2deg(std::asin(std::clamp(-dot(f, down), -1.0, 1.0)));
    if (std::abs(elev) > max_elev_deg) {
        Vec3 up_body{0.0, 1.0, 0.0};  // top of the camera
        f = Rbw * cross(up_body, front_body);
    }
    f = f - down * dot(f, down);
    double n = norm(f);
    if (n < 1e-6) {
        f = cross(down, Vec3{0.0, 1.0, 0.0});
        n = norm(f);
    }
    return f * (1.0 / n);
}

// Gaussian smoothing over time; edges mirrored like numpy's "reflect" padding
static std::vector<Vec3> gaussian_smooth(const std::vector<Vec3>& v, double sigma) {
    if (sigma <= 0 || v.empty()) return v;
    int r = static_cast<int>(std::ceil(3 * sigma));
    std::vector<double> k(2 * r + 1);
    double s = 0;
    for (int i = -r; i <= r; ++i) s += (k[i + r] = std::exp(-0.5 * (i / sigma) * (i / sigma)));
    for (auto& x : k) x /= s;
    const int n = static_cast<int>(v.size());
    auto at = [&](int i) {
        if (n == 1) return v[0];
        int p = 2 * (n - 1);
        i = ((i % p) + p) % p;
        return v[i < n ? i : p - i];
    };
    std::vector<Vec3> out(n);
    for (int i = 0; i < n; ++i) {
        Vec3 a;
        for (int j = -r; j <= r; ++j) a = a + at(i + j) * k[j + r];
        out[i] = a;
    }
    return out;
}

std::vector<Mat3> leveled_rotations(const Attitude& att, Vec3 front_body, LevelMode mode, double smooth_sec,
                                    const Mat3* extra) {
    const size_t n = att.size();
    const Vec3 down = WORLD_DOWN;
    std::vector<Mat3> Rwb(n);
    std::vector<Vec3> f(n);
    std::vector<bool> ok(n);
    bool any = false;
    for (size_t i = 0; i < n; ++i) {
        Rwb[i] = att.world_to_body(i);
        Vec3 w = Rwb[i].T() * front_body;  // front in world, projected to the horizontal plane
        w = w - down * dot(w, down);
        double nn = norm(w);
        ok[i] = nn > 0.2;  // looking straight up / down: keep the previous heading
        if (ok[i]) {
            f[i] = w * (1.0 / nn);
            any = true;
        }
    }
    if (!any) {
        for (auto& x : f) x = cross(down, Vec3{0.0, 1.0, 0.0});
    } else {
        Vec3 last;
        for (size_t i = 0; i < n; ++i)
            if (ok[i]) {
                last = f[i];
                break;
            }
        for (size_t i = 0; i < n; ++i) {
            if (ok[i]) last = f[i];
            else f[i] = last;
        }
    }

    if (mode == LevelMode::Lock && n > 0) {
        Vec3 h = lock_heading(Rwb[0], front_body);
        for (auto& x : f) x = h;
    } else if (mode == LevelMode::Smooth && smooth_sec > 0 && n > 1) {
        double fps = (n - 1) / std::max(att.times.back() - att.times.front(), 1e-6);
        f = gaussian_smooth(f, smooth_sec * fps);
        for (auto& x : f) {
            x = x - down * dot(x, down);
            x = x * (1.0 / std::max(norm(x), 1e-9));
        }
    }

    std::vector<Mat3> out(n);
    for (size_t i = 0; i < n; ++i) {
        Vec3 z = f[i], y = down, x = cross(y, z);
        Mat3 world_from_pano = Mat3::from_cols(x, y, z);
        out[i] = Rwb[i] * world_from_pano;
        if (extra) out[i] = out[i] * (*extra);
    }
    return out;
}

const Mat3& RotationLookup::operator()(double t) const {
    size_t n = t_.size();
    if (n == 1) return r_[0];
    size_t i = static_cast<size_t>(std::lower_bound(t_.begin(), t_.end(), t) - t_.begin());
    i = std::clamp<size_t>(i, 1, n - 1);
    if (std::abs(t_[i - 1] - t) <= std::abs(t_[i] - t)) --i;
    return r_[i];
}

}  // namespace osv
