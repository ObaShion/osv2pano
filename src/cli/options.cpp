#include "cli/options.hpp"

#include <cmath>
#include <cstdio>
#include <cstdlib>

#ifndef OSV2PANO_VERSION
#define OSV2PANO_VERSION "dev"
#endif

namespace osv::cli {

namespace {

const char* kUsage = R"(usage: osv2pano [options] INPUT [INPUT ...]

Stitch DJI Osmo 360 .OSV files into equirectangular (360°) MP4 on the GPU.
INPUT is an .OSV file or a folder of them.

examples:
  osv2pano footage/ -o pano/                      convert every .OSV in a folder
  osv2pano A.OSV B.OSV -o out/ --fps 30 --width 3840
  osv2pano A.OSV --still 5 -o check/              write a single JPEG at 5 s to check the look

general:
  -o, --outdir DIR      output folder (default: next to the input)
  -r, --recursive       search folders recursively
  --suffix S            output file name suffix (default: _pano)
  --overwrite           overwrite existing outputs (default: skip them)
  -h, --help            show this help
  --version             show the version

output:
  --width N             output width; height is width/2 (default: 2x fisheye height, 6000 for Osmo 360)
  --fps F               output fps, e.g. 30 or 29.97 (default: same as source; frames are dropped)
  --start S             start time [s]
  --duration S          duration [s]
  --still SEC           only write the frame at SEC as a JPEG
  --bitrate R           video bitrate (default 170M, about DJI Studio's "recommended")
  --quality Q           constant quality instead (NVENC CQ / x265 CRF / VideoToolbox; lower is better)
  --no-spherical-tag    do not write 360° (Spherical V1) metadata

stitching:
  --level MODE          gyro correction (default lock)
                          lock    level horizon + world-locked heading (like DJI Studio)
                          horizon level horizon only, heading follows the camera
                          smooth  level horizon + smoothed heading
                          none    off
  --smooth S            smoothing time for --level smooth [s] (default 1.0)
  --yaw D / --pitch D / --roll D
                        view orientation [deg] (default 180 / 0 / 0; yaw 180 = DJI Studio's front)
  --blend D             seam blend width [deg] (default 6)
  --seam MODE           match: match brightness/colour of both lenses (default) / none: plain blend
  --calib-set N         which calibration set in the metadata to use (default 0)

GPU / codecs:
  --device D            auto / cuda / cuda:1 / metal / cpu (default auto)
  --encoder E           auto / hevc_nvenc / hevc_videotoolbox / libx265 / ... (default auto)
  --hwdec H             auto / cuda / videotoolbox / d3d11va / none (default auto)
)";


[[noreturn]] void usage_error(const std::string& msg) {
    std::fprintf(stderr, "osv2pano: %s\n(see osv2pano --help)\n", msg.c_str());
    std::exit(2);
}

double to_num(const std::string& opt, const std::string& v) {
    try {
        size_t n;
        double d = std::stod(v, &n);
        if (n != v.size()) throw 0;
        return d;
    } catch (...) {
        usage_error("invalid number for " + opt + ": " + v);
    }
}

}  // namespace

Options parse_options(const std::vector<std::string>& argv) {
    Options a;
    for (size_t i = 0; i < argv.size(); ++i) {
        std::string s = argv[i];
        std::string val;
        bool has_eq = false;
        if (s.rfind("--", 0) == 0) {
            auto eq = s.find('=');
            if (eq != std::string::npos) {
                val = s.substr(eq + 1);
                s = s.substr(0, eq);
                has_eq = true;
            }
        }
        auto value = [&]() -> std::string {
            if (has_eq) return val;
            if (i + 1 >= argv.size()) usage_error("missing value for " + s);
            return argv[++i];
        };
        if (s == "-h" || s == "--help") {
            std::fputs(kUsage, stdout);
            std::exit(0);
        } else if (s == "--version") {
            std::printf("osv2pano %s\n", OSV2PANO_VERSION);
            std::exit(0);
        } else if (s == "-o" || s == "--outdir") a.outdir = value();
        else if (s == "-r" || s == "--recursive") a.recursive = true;
        else if (s == "--suffix") a.suffix = value();
        else if (s == "--overwrite") a.overwrite = true;
        else if (s == "--width") a.width = static_cast<int>(to_num(s, value()));
        else if (s == "--fps") a.fps = value();
        else if (s == "--start") a.start = to_num(s, value());
        else if (s == "--duration") a.duration = to_num(s, value());
        else if (s == "--still") a.still = to_num(s, value());
        else if (s == "--bitrate") a.bitrate = value();
        else if (s == "--quality") a.quality = static_cast<int>(to_num(s, value()));
        else if (s == "--no-spherical-tag") a.no_tag = true;
        else if (s == "--level") a.level = value();
        else if (s == "--smooth") a.smooth = to_num(s, value());
        else if (s == "--yaw") a.yaw = to_num(s, value());
        else if (s == "--pitch") a.pitch = to_num(s, value());
        else if (s == "--roll") a.roll = to_num(s, value());
        else if (s == "--blend") a.blend = to_num(s, value());
        else if (s == "--seam") a.seam = value();
        else if (s == "--calib-set") a.calib_set = static_cast<int>(to_num(s, value()));
        else if (s == "--device") a.device = value();
        else if (s == "--encoder") a.encoder = value();
        else if (s == "--hwdec") a.hwdec = value();
        else if (!s.empty() && s[0] == '-' && s != "-") usage_error("unknown option " + s);
        else a.inputs.push_back(s);
    }
    if (a.inputs.empty()) usage_error("no input given");
    if (a.level != "lock" && a.level != "horizon" && a.level != "smooth" && a.level != "none")
        usage_error("--level must be lock, horizon, smooth or none");
    if (a.seam != "match" && a.seam != "none") usage_error("--seam must be match or none");
    return a;
}

Rational parse_fps(const std::string& s) {
    if (s.empty()) return {0, 1};
    auto slash = s.find('/');
    if (slash != std::string::npos) return {std::stoi(s.substr(0, slash)), std::stoi(s.substr(slash + 1))};
    double v = to_num("--fps", s);
    for (int base : {24, 30, 60, 120})
        if (std::abs(v - base * 1000.0 / 1001.0) < 0.01) return {base * 1000, 1001};
    if (std::abs(v - std::round(v)) < 1e-9) return {static_cast<int>(std::lround(v)), 1};
    return {static_cast<int>(std::lround(v * 1000)), 1000};
}

}  // namespace osv::cli
