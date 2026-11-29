// Unit tests that need no real .OSV file (run on the CPU backend).
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <random>
#include <string>
#include <vector>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
}

#include "attitude.hpp"
#include "backend.hpp"
#include "meta.hpp"
#include "spherical.hpp"
#include "stitcher.hpp"

using namespace osv;

// ---------------------------------------------------------------- tiny test framework
static int g_failed = 0, g_checks = 0;
static std::vector<std::pair<const char*, std::function<void()>>>& registry() {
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
static const double S = std::sqrt(0.5);
static LensCalib make_lens(double cx, double cy, double qx, double qy, double qz, double qw) {
    LensCalib L;
    L.fx = L.fy = 1050.0;
    L.cx = cx;
    L.cy = cy;
    L.k[0] = 0.06; L.k[1] = -0.004; L.k[2] = 0.0045; L.k[3] = -0.005;
    L.width = L.height = 3840.0;
    L.quat_xyzw[0] = qx; L.quat_xyzw[1] = qy; L.quat_xyzw[2] = qz; L.quat_xyzw[3] = qw;
    return L;
}
static const LensCalib FRONT = make_lens(1912, 1918, 0, 0, S, -S);
static const LensCalib BACK = make_lens(1914, 1916, S, S, 0, 0);

static std::string varint(uint64_t n) {
    std::string s;
    do {
        uint8_t b = n & 0x7F;
        n >>= 7;
        s.push_back(static_cast<char>(b | (n ? 0x80 : 0)));
    } while (n);
    return s;
}
static std::string f32(int field, float v) {
    std::string s = varint(static_cast<uint64_t>(field) << 3 | 5);
    char b[4];
    std::memcpy(b, &v, 4);
    return s + std::string(b, 4);
}
static std::string msg(int field, const std::string& payload) {
    return varint(static_cast<uint64_t>(field) << 3 | 2) + varint(payload.size()) + payload;
}
static std::string lens_pb(const LensCalib& L) {
    std::string q;
    for (int i = 0; i < 4; ++i) q += f32(i + 1, static_cast<float>(L.quat_xyzw[i]));
    std::string b = f32(1, L.fx) + f32(2, L.fy) + f32(3, L.cx) + f32(4, L.cy);
    for (int i = 0; i < 4; ++i) b += f32(5 + i, static_cast<float>(L.k[i]));
    return b + f32(10, L.width) + f32(11, L.height) + msg(28, q);
}

// ---------------------------------------------------------------- protobuf / metadata
TEST(pb_parse_basic) {
    std::string data = varint(1 << 3 | 0) + varint(300) + msg(2, "abc") + f32(3, 1.5f);
    std::vector<PbField> f;
    CHECK(pb_parse(data, f));
    CHECK(f.size() == 3);
    CHECK(f[0].field == 1 && f[0].varint == 300);
    CHECK(f[1].field == 2 && f[1].bytes == "abc");
    CHECK(f[2].field == 3 && f[2].number == 1.5);
    CHECK(!pb_parse(std::string("\x0a\x05" "ab", 4), f));  // truncated
}

TEST(parse_djmd_reads_lens_pair) {
    std::string calib = msg(1, lens_pb(FRONT)) + msg(2, lens_pb(BACK));
    OsvInfo info = parse_djmd(msg(2, msg(6, calib)));
    CHECK(info.lenses.size() == 2);
    CHECK_NEAR(info.lenses[0].fx, FRONT.fx, 1e-3);
    CHECK_NEAR(info.lenses[0].cy, FRONT.cy, 1e-3);
    CHECK_NEAR(info.lenses[1].quat_xyzw[0], BACK.quat_xyzw[0], 1e-6);
    CHECK_NEAR(info.lenses[0].k[0], FRONT.k[0], 1e-7);
    bool threw = false;
    try {
        parse_djmd(msg(2, msg(5, "")));
    } catch (const std::exception&) {
        threw = true;
    }
    CHECK(threw);
}

TEST(attitude_packet) {
    std::string q = f32(1, 0.1f) + f32(2, 0.2f) + f32(3, 0.3f) + f32(4, 0.9f);
    std::string pkt = msg(3, msg(2, msg(9, q)));
    double v[4];
    CHECK(parse_attitude_packet(pkt, v));
    CHECK_NEAR(v[3], 0.9, 1e-6);
    CHECK(!parse_attitude_packet(msg(3, msg(2, "")), v));
}

// ---------------------------------------------------------------- lens model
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

// ---------------------------------------------------------------- stitching (CPU)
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

// ---------------------------------------------------------------- spherical metadata
static bool write_tiny_mp4(const std::string& path) {
    AVFormatContext* oc = nullptr;
    if (avformat_alloc_output_context2(&oc, nullptr, "mp4", path.c_str()) < 0) return false;
    const AVCodec* c = avcodec_find_encoder(AV_CODEC_ID_MPEG4);
    if (!c) return false;
    AVCodecContext* ctx = avcodec_alloc_context3(c);
    ctx->width = 64;
    ctx->height = 32;
    ctx->pix_fmt = AV_PIX_FMT_YUV420P;
    ctx->time_base = {1, 30};
    if (oc->oformat->flags & AVFMT_GLOBALHEADER) ctx->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
    if (avcodec_open2(ctx, c, nullptr) < 0) return false;
    AVStream* s = avformat_new_stream(oc, nullptr);
    avcodec_parameters_from_context(s->codecpar, ctx);
    s->time_base = ctx->time_base;
    if (avio_open(&oc->pb, path.c_str(), AVIO_FLAG_WRITE) < 0) return false;
    if (avformat_write_header(oc, nullptr) < 0) return false;
    AVFrame* f = av_frame_alloc();
    f->format = ctx->pix_fmt;
    f->width = 64;
    f->height = 32;
    av_frame_get_buffer(f, 0);
    AVPacket* pkt = av_packet_alloc();
    for (int i = 0; i <= 5; ++i) {
        if (i < 5) {
            av_frame_make_writable(f);
            for (int p = 0; p < 3; ++p) std::memset(f->data[p], i * 40, size_t(f->linesize[p]) * (p ? 16 : 32));
            f->pts = i;
        }
        avcodec_send_frame(ctx, i < 5 ? f : nullptr);
        while (avcodec_receive_packet(ctx, pkt) >= 0) {
            av_packet_rescale_ts(pkt, ctx->time_base, s->time_base);
            pkt->stream_index = 0;
            av_interleaved_write_frame(oc, pkt);
        }
    }
    av_write_trailer(oc);
    avio_closep(&oc->pb);
    avformat_free_context(oc);
    av_packet_free(&pkt);
    av_frame_free(&f);
    avcodec_free_context(&ctx);
    return true;
}

static size_t count_in_file(const std::string& path, const std::string& needle) {
    std::ifstream f(path, std::ios::binary);
    std::string data((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    size_t n = 0;
    for (size_t p = data.find(needle); p != std::string::npos; p = data.find(needle, p + 1)) ++n;
    return n;
}

TEST(inject_spherical_tag) {
    std::string path = (std::filesystem::temp_directory_path() / "osv2pano_test_spherical.mp4").u8string();
    CHECK(write_tiny_mp4(path));
    CHECK(count_in_file(path, "GSpherical:ProjectionType") == 0);
    CHECK(inject_spherical(path));
    CHECK(count_in_file(path, "<GSpherical:ProjectionType>equirectangular") == 1);
    CHECK(inject_spherical(path));  // idempotent
    CHECK(count_in_file(path, "<GSpherical:ProjectionType>equirectangular") == 1);
    // still a readable file with all frames
    AVFormatContext* ic = nullptr;
    CHECK(avformat_open_input(&ic, path.c_str(), nullptr, nullptr) >= 0);
    if (ic) {
        CHECK(avformat_find_stream_info(ic, nullptr) >= 0);
        AVPacket* pkt = av_packet_alloc();
        int n = 0;
        while (av_read_frame(ic, pkt) >= 0) {
            ++n;
            av_packet_unref(pkt);
        }
        CHECK(n == 5);
        av_packet_free(&pkt);
        avformat_close_input(&ic);
    }
    std::filesystem::remove(path);
}

int main() {
    for (auto& [name, fn] : registry()) {
        int before = g_failed;
        fn();
        std::printf("%s %s\n", g_failed == before ? "ok  " : "FAIL", name);
    }
    std::printf("%d checks, %d failed\n", g_checks, g_failed);
    return g_failed ? 1 : 0;
}
