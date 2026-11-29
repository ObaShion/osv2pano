// Command-line options of the osv2pano tool.
#pragma once

#include <optional>
#include <string>
#include <vector>

#include "media/osv_file.hpp"

namespace osv::cli {

struct Options {
    std::vector<std::string> inputs;
    std::string outdir, suffix = "_pano";
    bool recursive = false, overwrite = false;
    int width = 0;  // 0 = 2x fisheye height
    std::string fps;
    double start = 0, duration = 0;
    std::optional<double> still;
    std::string bitrate;
    int quality = -1;
    bool no_tag = false;
    std::string level = "lock";
    double smooth = 1.0, yaw = 180, pitch = 0, roll = 0, blend = 6;
    std::string seam = "match";
    int calib_set = 0;
    std::string device = "auto", encoder = "auto", hwdec = "auto";
};

// exits the process on --help / --version / usage errors
Options parse_options(const std::vector<std::string>& argv);

// "30", "29.97", "30000/1001" -> rational; common NTSC rates are snapped to x/1001. "" = {0, 1}
Rational parse_fps(const std::string& s);

}  // namespace osv::cli
