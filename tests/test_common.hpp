// Tiny test framework and shared fixtures (synthetic lenses, protobuf builders).
#pragma once

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <string>
#include <utility>
#include <vector>

#include "core/meta.hpp"

namespace osv::test {

// ---------------------------------------------------------------- tiny test framework
inline int g_failed = 0, g_checks = 0;
inline std::vector<std::pair<const char*, std::function<void()>>>& registry() {
    static std::vector<std::pair<const char*, std::function<void()>>> r;
    return r;
}
struct Reg {
    Reg(const char* n, std::function<void()> f) { registry().emplace_back(n, std::move(f)); }
};
#define TEST(name)                         \
    static void name();                    \
    static Reg reg_##name(#name, name);    \
    static void name()
#define CHECK(cond)                                                                   \
    do {                                                                              \
        ++g_checks;                                                                   \
        if (!(cond)) {                                                                \
            ++g_failed;                                                               \
            std::fprintf(stderr, "  FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);   \
        }                                                                             \
    } while (0)
#define CHECK_NEAR(a, b, tol) CHECK(std::abs((a) - (b)) <= (tol))

// ---------------------------------------------------------------- fixtures
inline const double S = std::sqrt(0.5);
inline LensCalib make_lens(double cx, double cy, double qx, double qy, double qz, double qw) {
    LensCalib L;
    L.fx = L.fy = 1050.0;
    L.cx = cx;
    L.cy = cy;
    L.k[0] = 0.06; L.k[1] = -0.004; L.k[2] = 0.0045; L.k[3] = -0.005;
    L.width = L.height = 3840.0;
    L.quat_xyzw[0] = qx; L.quat_xyzw[1] = qy; L.quat_xyzw[2] = qz; L.quat_xyzw[3] = qw;
    return L;
}
inline const LensCalib FRONT = make_lens(1912, 1918, 0, 0, S, -S);
inline const LensCalib BACK = make_lens(1914, 1916, S, S, 0, 0);

inline std::string varint(uint64_t n) {
    std::string s;
    do {
        uint8_t b = n & 0x7F;
        n >>= 7;
        s.push_back(static_cast<char>(b | (n ? 0x80 : 0)));
    } while (n);
    return s;
}
inline std::string f32(int field, float v) {
    std::string s = varint(static_cast<uint64_t>(field) << 3 | 5);
    char b[4];
    std::memcpy(b, &v, 4);
    return s + std::string(b, 4);
}
inline std::string msg(int field, const std::string& payload) {
    return varint(static_cast<uint64_t>(field) << 3 | 2) + varint(payload.size()) + payload;
}
inline std::string lens_pb(const LensCalib& L) {
    std::string q;
    for (int i = 0; i < 4; ++i) q += f32(i + 1, static_cast<float>(L.quat_xyzw[i]));
    std::string b = f32(1, L.fx) + f32(2, L.fy) + f32(3, L.cx) + f32(4, L.cy);
    for (int i = 0; i < 4; ++i) b += f32(5 + i, static_cast<float>(L.k[i]));
    return b + f32(10, L.width) + f32(11, L.height) + msg(28, q);
}

}  // namespace osv::test
