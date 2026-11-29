// Protobuf parsing, djmd lens calibration and attitude packets.
#include <stdexcept>

#include "core/meta.hpp"

#include "test_common.hpp"

using namespace osv;
using namespace osv::test;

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

