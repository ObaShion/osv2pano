// Small 3D vector / matrix helpers (double precision, host side).
#pragma once

#include <array>
#include <cmath>

namespace osv {

constexpr double PI = 3.14159265358979323846;
inline double deg2rad(double d) { return d * PI / 180.0; }
inline double rad2deg(double r) { return r * 180.0 / PI; }

struct Vec3 {
    double x = 0, y = 0, z = 0;
    Vec3() = default;
    Vec3(double x_, double y_, double z_) : x(x_), y(y_), z(z_) {}
    double operator[](int i) const { return i == 0 ? x : (i == 1 ? y : z); }
    double& operator[](int i) { return i == 0 ? x : (i == 1 ? y : z); }
};
inline Vec3 operator+(Vec3 a, Vec3 b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
inline Vec3 operator-(Vec3 a, Vec3 b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
inline Vec3 operator*(Vec3 a, double s) { return {a.x * s, a.y * s, a.z * s}; }
inline Vec3 operator*(double s, Vec3 a) { return a * s; }
inline double dot(Vec3 a, Vec3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
inline Vec3 cross(Vec3 a, Vec3 b) { return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; }
inline double norm(Vec3 a) { return std::sqrt(dot(a, a)); }
inline Vec3 normalize(Vec3 a) {
    double n = norm(a);
    return n > 0 ? a * (1.0 / n) : a;
}

// row-major 3x3
struct Mat3 {
    std::array<double, 9> m{1, 0, 0, 0, 1, 0, 0, 0, 1};
    double operator()(int r, int c) const { return m[r * 3 + c]; }
    double& operator()(int r, int c) { return m[r * 3 + c]; }
    static Mat3 identity() { return Mat3{}; }
    static Mat3 from_cols(Vec3 a, Vec3 b, Vec3 c) {
        Mat3 r;
        for (int i = 0; i < 3; ++i) {
            r(i, 0) = a[i];
            r(i, 1) = b[i];
            r(i, 2) = c[i];
        }
        return r;
    }
    Vec3 col(int c) const { return {m[c], m[3 + c], m[6 + c]}; }
    Mat3 T() const {
        Mat3 r;
        for (int i = 0; i < 3; ++i)
            for (int j = 0; j < 3; ++j) r(i, j) = (*this)(j, i);
        return r;
    }
};
inline Mat3 operator*(const Mat3& a, const Mat3& b) {
    Mat3 r;
    for (int i = 0; i < 3; ++i)
        for (int j = 0; j < 3; ++j) {
            double s = 0;
            for (int k = 0; k < 3; ++k) s += a(i, k) * b(k, j);
            r(i, j) = s;
        }
    return r;
}
inline Vec3 operator*(const Mat3& a, Vec3 v) {
    return {a(0, 0) * v.x + a(0, 1) * v.y + a(0, 2) * v.z, a(1, 0) * v.x + a(1, 1) * v.y + a(1, 2) * v.z,
            a(2, 0) * v.x + a(2, 1) * v.y + a(2, 2) * v.z};
}
inline double det(const Mat3& a) {
    return a(0, 0) * (a(1, 1) * a(2, 2) - a(1, 2) * a(2, 1)) - a(0, 1) * (a(1, 0) * a(2, 2) - a(1, 2) * a(2, 0)) +
           a(0, 2) * (a(1, 0) * a(2, 1) - a(1, 1) * a(2, 0));
}

// quaternion (x, y, z, w) -> rotation matrix
inline Mat3 quat_matrix(double x, double y, double z, double w) {
    double n = std::sqrt(x * x + y * y + z * z + w * w);
    if (n == 0) n = 1;
    x /= n; y /= n; z /= n; w /= n;
    Mat3 r;
    r.m = {1 - 2 * (y * y + z * z), 2 * (x * y - z * w),     2 * (x * z + y * w),
           2 * (x * y + z * w),     1 - 2 * (x * x + z * z), 2 * (y * z - x * w),
           2 * (x * z - y * w),     2 * (y * z + x * w),     1 - 2 * (x * x + y * y)};
    return r;
}

// view rotation of the output panorama (yaw: to the right, pitch: up, roll)
inline Mat3 euler_matrix(double yaw_deg, double pitch_deg, double roll_deg) {
    double y = deg2rad(yaw_deg), p = deg2rad(pitch_deg), r = deg2rad(roll_deg);
    double cy = std::cos(y), sy = std::sin(y), cp = std::cos(p), sp = std::sin(p), cr = std::cos(r), sr = std::sin(r);
    Mat3 Ry, Rx, Rz;
    Ry.m = {cy, 0, sy, 0, 1, 0, -sy, 0, cy};
    Rx.m = {1, 0, 0, 0, cp, sp, 0, -sp, cp};
    Rz.m = {cr, -sr, 0, sr, cr, 0, 0, 0, 1};
    return Ry * Rx * Rz;
}

// panorama -> DJI body frame: 180 deg about z
inline Mat3 pano_to_body() {
    Mat3 f;
    f.m = {-1, 0, 0, 0, -1, 0, 0, 0, 1};
    return f;
}

// fixed body_from_pano when not leveling
inline Mat3 static_body_from_pano(double yaw, double pitch, double roll) {
    return euler_matrix(yaw, pitch, roll) * pano_to_body();
}

}  // namespace osv
