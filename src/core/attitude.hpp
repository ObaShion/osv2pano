// Horizon leveling / stabilisation from the per-frame attitude stored in the OSV.
//
// Convention (checked against DJI Studio's leveled export to within 0.35 deg):
//   mat(q) is world -> body; world "down" is +x.
#pragma once

#include <string>
#include <vector>

#include "core/mathx.hpp"
#include "core/meta.hpp"

namespace osv {

const Vec3 WORLD_DOWN{1.0, 0.0, 0.0};

enum class LevelMode { None, Horizon, Smooth, Lock };

// Initial heading when locking, as DJI Studio does it:
//   if the camera front is within max_elev_deg of horizontal at the first frame, use its heading;
//   otherwise use the heading of the camera's sideways direction (up x front).
Vec3 lock_heading(const Mat3& Rwb0, Vec3 front_body, double max_elev_deg = 30.0);

// per-frame body_from_pano rotations
std::vector<Mat3> leveled_rotations(const Attitude& att, Vec3 front_body, LevelMode mode, double smooth_sec = 1.0,
                                    const Mat3* extra = nullptr);

// time -> rotation of the nearest frame
class RotationLookup {
public:
    RotationLookup() = default;
    RotationLookup(std::vector<double> t, std::vector<Mat3> r) : t_(std::move(t)), r_(std::move(r)) {}
    bool empty() const { return t_.empty(); }
    const Mat3& operator()(double t) const;

private:
    std::vector<double> t_;
    std::vector<Mat3> r_;
};

}  // namespace osv
