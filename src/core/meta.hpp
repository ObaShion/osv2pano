// OSV metadata: schema-less protobuf parsing, lens calibration, per-frame attitude.
//
// The djmd track (protobuf "dvtm_oq101.proto") is not documented; these fields were found by
// analysing real files:
//   top.2.6.<n>  lens calibration (n = 1, 2 are the lenses of video track 1 and 2; later pairs are
//                other calibration sets)
//     1,2  fx, fy   focal length [px] at the reference size in fields 10, 11 (3840 x 3840)
//     3,4  cx, cy   principal point [px]
//     5-8  k1..k4   fisheye distortion (OpenCV fisheye / Kannala-Brandt)
//     28   quaternion (x, y, z, w), lens -> body
//   per-frame packets:
//     top.3.2.9     attitude quaternion (x, y, z, w); mat(q) is world -> body, world up is -x
#pragma once

#include <cstdint>
#include <string>
#include <variant>
#include <vector>

#include "core/mathx.hpp"

namespace osv {

// ---------------------------------------------------------------- protobuf
struct PbField {
    int field = 0;
    int wire = 0;
    uint64_t varint = 0;
    double number = 0;  // fixed32 (float) / fixed64 (double)
    std::string bytes;  // length-delimited
};

// Returns false on malformed input.
bool pb_parse(const std::string& data, std::vector<PbField>& out);
const PbField* pb_first(const std::vector<PbField>& items, int field);

// ---------------------------------------------------------------- lens
struct LensCalib {
    double fx = 0, fy = 0, cx = 0, cy = 0;
    double k[4] = {0, 0, 0, 0};
    double width = 0, height = 0;  // reference image size
    double quat_xyzw[4] = {0, 0, 0, 1};

    double theta_d_poly(double theta) const;
    double theta_d(double theta) const;  // polynomial blended into the measured rim profile
    // angle [rad] at which the image circle reaches the nearest frame edge (minus a margin)
    double theta_limit(double edge_margin = 20.0 / 3000.0) const;
    LensCalib scaled(int w, int h) const;  // to the actual frame resolution, keeping pixel centres
    Mat3 rotation() const { return quat_matrix(quat_xyzw[0], quat_xyzw[1], quat_xyzw[2], quat_xyzw[3]); }
};

struct OsvInfo {
    std::vector<LensCalib> lenses;  // [front (track 1), back (track 2)]
    std::string model, serial;
};

// parse the beginning of the djmd track
OsvInfo parse_djmd(const std::string& data, int calib_set = 0);

// ---------------------------------------------------------------- attitude
struct Attitude {
    std::vector<double> times;   // seconds
    std::vector<Vec3> qxyz;      // x, y, z of the quaternion
    std::vector<double> qw;      // w
    size_t size() const { return times.size(); }
    Mat3 world_to_body(size_t i) const { return quat_matrix(qxyz[i].x, qxyz[i].y, qxyz[i].z, qw[i]); }
};

// parse one per-frame djmd packet; returns false if it carries no attitude
bool parse_attitude_packet(const std::string& pkt, double q_xyzw[4]);

}  // namespace osv
