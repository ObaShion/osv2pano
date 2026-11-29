// Lens model, rotations and horizon leveling.
#include <random>

#include "core/attitude.hpp"
#include "core/mathx.hpp"
#include "core/stitcher.hpp"

#include "test_common.hpp"

using namespace osv;
using namespace osv::test;

TEST(theta_d_monotonic_and_smooth) {
    double prev = -1, prev_d = 0;
    double max_dd = 0;
    for (int i = 0; i < 2000; ++i) {
        double th = deg2rad(i * 0.05);
        double v = FRONT.theta_d(th);
        if (i > 0) {
            CHECK(v > prev);
            double d = v - prev;
            if (i > 1) max_dd = std::max(max_dd, std::abs(d - prev_d));
            prev_d = d;
        }
        prev = v;
    }
    CHECK(max_dd < 1e-4);
}

TEST(kernel_theta_d_matches_host) {
    Stitcher st({FRONT, BACK}, 3000, 3000, 64, 32, 6.0, SeamMode::Match, Mat3::identity());
    for (double deg : {10.0, 50.0, 58.0, 62.0, 80.0, 95.0, 99.0}) {
        double host = FRONT.theta_d(deg2rad(deg));
        float k = k_theta_d(st.params(), 0, static_cast<float>(deg2rad(deg)));
        CHECK_NEAR(k, host, 2e-6);
    }
}

TEST(theta_limit_and_scaling) {
    double d = rad2deg(FRONT.theta_limit());
    CHECK(d > 95 && d < 100);
    // the margin scales with resolution, so the limit barely depends on it
    CHECK_NEAR(rad2deg(FRONT.scaled(256, 256).theta_limit()), d, 1.0);
    LensCalib s = FRONT.scaled(3000, 3000);
    CHECK_NEAR(s.fx, FRONT.fx * 3000 / 3840, 1e-9);
    CHECK_NEAR((s.cx + 0.5) / 3000, (FRONT.cx + 0.5) / 3840, 1e-12);
}

TEST(optical_axis_hits_principal_point) {
    Stitcher st({FRONT, BACK}, 3840, 3840, 64, 32, 6.0, SeamMode::None, Mat3::identity());
    Vec3 axis = FRONT.rotation().col(2);
    float u, v;
    k_lens_px(st.params(), 0, static_cast<float>(axis.x), static_cast<float>(axis.y), static_cast<float>(axis.z), u, v);
    CHECK_NEAR(u, FRONT.cx, 1e-2);
    CHECK_NEAR(v, FRONT.cy, 1e-2);
}

TEST(rotations_orthonormal) {
    for (Mat3 R : {quat_matrix(0.1, 0.2, 0.3, 0.9), euler_matrix(30, -20, 10), static_body_from_pano(180, 5, 0)}) {
        Mat3 I = R * R.T();
        for (int i = 0; i < 3; ++i)
            for (int j = 0; j < 3; ++j) CHECK_NEAR(I(i, j), i == j ? 1.0 : 0.0, 1e-12);
        CHECK_NEAR(det(R), 1.0, 1e-12);
    }
}

// ---------------------------------------------------------------- leveling
static Attitude random_attitude(int n = 50) {
    std::mt19937 rng(1);
    std::normal_distribution<double> N(0, 1), small(0, 0.05);
    double q[4] = {N(rng), N(rng), N(rng), N(rng)};
    Attitude a;
    for (int i = 0; i < n; ++i) {
        double s = 0;
        for (double& x : q) {
            x += small(rng);
            s += x * x;
        }
        s = std::sqrt(s);
        a.times.push_back(i / 30.0);
        a.qxyz.push_back({q[0] / s, q[1] / s, q[2] / s});
        a.qw.push_back(q[3] / s);
    }
    return a;
}

TEST(leveled_rotations_keep_horizon) {
    Attitude att = random_attitude();
    for (LevelMode m : {LevelMode::Horizon, LevelMode::Smooth, LevelMode::Lock}) {
        auto rots = leveled_rotations(att, {0, 0, 1}, m, 0.5);
        for (size_t i = 0; i < att.size(); ++i) {
            const Mat3& R = rots[i];
            CHECK_NEAR(det(R), 1.0, 1e-9);
            Vec3 want = att.world_to_body(i) * WORLD_DOWN;  // panorama +y is world down
            Vec3 got = R.col(1);
            CHECK_NEAR(norm(got - want), 0.0, 1e-9);
        }
    }
}

TEST(lock_keeps_world_heading) {
    Attitude att = random_attitude();
    auto rots = leveled_rotations(att, {0, 0, 1}, LevelMode::Lock);
    Vec3 h0 = att.world_to_body(0).T() * rots[0].col(2);
    for (size_t i = 1; i < att.size(); ++i) {
        Vec3 h = att.world_to_body(i).T() * rots[i].col(2);
        CHECK_NEAR(norm(h - h0), 0.0, 1e-9);
    }
}

TEST(lock_heading_rule) {
    Vec3 h = lock_heading(Mat3::identity(), {0, 0, 1});
    CHECK_NEAR(norm(h - Vec3{0, 0, 1}), 0.0, 1e-12);
    Vec3 s = lock_heading(Mat3::identity(), {-1, 0, 0});  // camera front points up
    CHECK_NEAR(dot(s, WORLD_DOWN), 0.0, 1e-9);
    CHECK_NEAR(norm(s), 1.0, 1e-12);
}

TEST(rotation_lookup_nearest) {
    std::vector<double> t = {0, 1 / 30.0, 2 / 30.0, 3 / 30.0, 4 / 30.0};
    std::vector<Mat3> r(5);
    for (int i = 0; i < 5; ++i) r[i](0, 0) = i + 1;
    RotationLookup L(t, r);
    CHECK(L(0.0)(0, 0) == 1);
    CHECK(L(1 / 30.0 + 0.001)(0, 0) == 2);
    CHECK(L(100.0)(0, 0) == 5);
}

