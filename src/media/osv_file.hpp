// Reading an .OSV container: stream layout, lens calibration and per-frame attitude.
#pragma once

#include <optional>
#include <string>

#include "core/attitude.hpp"
#include "core/meta.hpp"

namespace osv {

struct Rational {
    int num = 0, den = 1;
    double value() const { return den ? static_cast<double>(num) / den : 0.0; }
};

struct SourceInfo {
    int width = 0, height = 0;  // one fisheye stream
    Rational fps;
    double duration = 0;  // seconds
    int video_streams = 0;
    bool has_audio = false;
};

SourceInfo probe(const std::string& path);

// lens calibration from the djmd metadata track
OsvInfo read_osv_info(const std::string& path, int calib_set = 0);

// per-frame attitude quaternions; nullopt if the file has none
std::optional<Attitude> read_attitude(const std::string& path);

}  // namespace osv
