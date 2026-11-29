// Stitching on the CPU backend, and every GPU backend in the build against it.
#include <memory>
#include <stdexcept>

#include "compute/backend.hpp"
#include "core/stitcher.hpp"

#include "test_common.hpp"

using namespace osv;
using namespace osv::test;

static std::vector<uint16_t> flat_plane(int w, int h, int val) { return std::vector<uint16_t>(size_t(w) * h, uint16_t(val << 6)); }

static std::vector<int> stitch_flat(SeamMode mode, int out_w, int out_h, int n_in = 256) {
    Stitcher st({FRONT, BACK}, n_in, n_in, out_w, out_h, 6.0, mode, static_body_from_pano(180, 0, 0));
    auto y0 = flat_plane(n_in, n_in, 600), y1 = flat_plane(n_in, n_in, 400);
    auto c0 = flat_plane(n_in, n_in / 2, 512), c1 = flat_plane(n_in, n_in / 2, 512);
    std::vector<uint16_t> yo(size_t(out_w) * out_h), co(size_t(out_w) * out_h / 2);
    st.set_layouts(Layout{}, n_in * 2, n_in * 2, n_in * 2, n_in * 2, Layout{}, out_w * 2, out_w * 2);
    auto be = make_cpu_backend();
    be->begin_clip(st);
    InPlanes in[2];
    in[0] = {reinterpret_cast<uint8_t*>(y0.data()), reinterpret_cast<uint8_t*>(c0.data()),
             reinterpret_cast<uint8_t*>(c0.data()), n_in * 2, n_in * 2, false};
    in[1] = {reinterpret_cast<uint8_t*>(y1.data()), reinterpret_cast<uint8_t*>(c1.data()),
             reinterpret_cast<uint8_t*>(c1.data()), n_in * 2, n_in * 2, false};
    be->set_inputs(st, in);
    if (st.adaptive()) {
        std::vector<float> sums(OSV_NPHI * 5);
        be->measure(st, sums.data());
        st.update_seam(sums.data());
    }
    OutPlanes out{reinterpret_cast<uint8_t*>(yo.data()), reinterpret_cast<uint8_t*>(co.data()),
                  reinterpret_cast<uint8_t*>(co.data()), out_w * 2, out_w * 2, false};
    be->stitch(st, out);
    for (auto c : co) CHECK(std::abs((c >> 6) - 512) <= 1);
    std::vector<int> v;
    for (auto y : yo) v.push_back(y >> 6);
    return v;
}

TEST(cpu_stitch_end_to_end) {
    auto plain = stitch_flat(SeamMode::None, 128, 64);
    bool has400 = false, has600 = false;
    double mp = 0;
    for (int v : plain) {
        has400 |= v == 400;
        has600 |= v == 600;
        mp += v;
        CHECK(v >= 400 && v <= 600);
    }
    CHECK(has400 && has600);  // both lenses appear
    auto matched = stitch_flat(SeamMode::Match, 128, 64);
    double mm = 0;
    for (int v : matched) mm += v;
    // brightness matching lifts the darker back lens towards the front lens near the seam
    CHECK(mm / matched.size() > mp / plain.size() + 5);
}

// every GPU backend in this build must match the CPU backend on a textured frame
TEST(backends_match_cpu) {
    const int n_in = 512, out_w = 512, out_h = 256;
    for (bool planar : {false, true}) {
        Layout lay;
        lay.interleaved = !planar;
        lay.shift = planar ? 0 : 6;
        Stitcher st({FRONT, BACK}, n_in, n_in, out_w, out_h, 6.0, SeamMode::Match, static_body_from_pano(180, 10, 5));
        auto enc = [&](int v) { return uint16_t(v << lay.shift); };
        std::vector<uint16_t> y[2], u[2], v[2];
        for (int l = 0; l < 2; ++l) {
            y[l].resize(size_t(n_in) * n_in);
            for (int i = 0; i < n_in; ++i)
                for (int j = 0; j < n_in; ++j)
                    y[l][size_t(i) * n_in + j] = enc(300 + l * 80 + int(200 * std::sin(i * 0.05 + l) * std::cos(j * 0.07)));
            u[l].resize(size_t(n_in) * n_in / 2);
            v[l].resize(size_t(n_in) * n_in / 2);
            for (int i = 0; i < n_in / 2; ++i)
                for (int j = 0; j < n_in / 2; ++j) {
                    int a = 512 + int(100 * std::sin(i * 0.1)), b = 512 + int(90 * std::cos(j * 0.09 + l));
                    if (planar) {
                        u[l][size_t(i) * (n_in / 2) + j] = enc(a);
                        v[l][size_t(i) * (n_in / 2) + j] = enc(b);
                    } else {
                        u[l][size_t(i) * n_in + 2 * j] = enc(a);
                        u[l][size_t(i) * n_in + 2 * j + 1] = enc(b);
                    }
                }
        }
        int luv_in = planar ? n_in : n_in * 2, luv_out = planar ? out_w : out_w * 2;
        st.set_layouts(lay, n_in * 2, luv_in, n_in * 2, luv_in, lay, out_w * 2, luv_out);
        InPlanes in[2];
        for (int l = 0; l < 2; ++l)
            in[l] = {reinterpret_cast<uint8_t*>(y[l].data()), reinterpret_cast<uint8_t*>(u[l].data()),
                     reinterpret_cast<uint8_t*>(planar ? v[l].data() : u[l].data()), n_in * 2, luv_in, false};
        auto run = [&](Backend& be, std::vector<uint16_t>& yo, std::vector<uint16_t>& uo, std::vector<uint16_t>& vo,
                       std::vector<float>& sums) {
            Stitcher s2 = st;
            be.begin_clip(s2);
            be.set_inputs(s2, in);
            sums.assign(OSV_NPHI * 5, 0.f);
            be.measure(s2, sums.data());
            s2.update_seam(sums.data());
            yo.assign(size_t(out_w) * out_h, 0);
            uo.assign(size_t(out_w) * out_h / 2, 0);
            vo.assign(size_t(out_w) * out_h / 2, 0);
            OutPlanes op{reinterpret_cast<uint8_t*>(yo.data()), reinterpret_cast<uint8_t*>(uo.data()),
                         reinterpret_cast<uint8_t*>(planar ? vo.data() : uo.data()), out_w * 2, luv_out, false};
            be.stitch(s2, op);
        };
        auto cpu = make_cpu_backend();
        std::vector<uint16_t> ry, ru, rv;
        std::vector<float> rs;
        run(*cpu, ry, ru, rv, rs);
        for (const auto& name : available_backends()) {
            if (name == "cpu") continue;
            std::unique_ptr<Backend> be;
            try {
                be = make_backend(name);
            } catch (const std::exception& e) {
                std::printf("     (%s not usable here: %s)\n", name.c_str(), e.what());
                continue;
            }
            std::vector<uint16_t> gy, gu, gv;
            std::vector<float> gs;
            run(*be, gy, gu, gv, gs);
            double sd = 0;
            for (size_t i = 0; i < rs.size(); ++i) sd = std::max(sd, double(std::abs(rs[i] - gs[i])) / (1.0 + std::abs(rs[i])));
            CHECK(sd < 1e-3);
            int maxd = 0, nd = 0;
            auto cmp = [&](const std::vector<uint16_t>& a, const std::vector<uint16_t>& b) {
                for (size_t i = 0; i < a.size(); ++i) {
                    int d = std::abs(int(a[i] >> lay.shift) - int(b[i] >> lay.shift));
                    maxd = std::max(maxd, d);
                    nd += d > 1;
                }
            };
            cmp(ry, gy);
            cmp(ru, gu);
            if (planar) cmp(rv, gv);
            std::printf("     %s vs cpu (%s): max diff %d, %d samples > 1\n", be->name().c_str(), planar ? "planar" : "P010", maxd, nd);
            CHECK(maxd <= 4);
            CHECK(nd < 50);
        }
    }
}

TEST(stitcher_rejects_odd_size) {
    bool threw = false;
    try {
        Stitcher st({FRONT, BACK}, 64, 64, 65, 33, 6.0, SeamMode::None, Mat3::identity());
    } catch (const std::exception&) {
        threw = true;
    }
    CHECK(threw);
}

