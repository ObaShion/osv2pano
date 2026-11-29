// osv2pano: stitch DJI Osmo 360 .OSV files into equirectangular (360°) MP4 on the GPU.
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <map>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <vector>

extern "C" {
#include <libavutil/log.h>
}

#include "attitude.hpp"
#include "backend.hpp"
#include "media.hpp"
#include "spherical.hpp"
#include "stitcher.hpp"

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <shellapi.h>
#endif

#ifndef OSV2PANO_VERSION
#define OSV2PANO_VERSION "dev"
#endif

namespace fs = std::filesystem;
using namespace osv;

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

struct Args {
    std::vector<std::string> inputs;
    std::string outdir, suffix = "_pano";
    bool recursive = false, overwrite = false;
    int width = 0;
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

Args parse_args(const std::vector<std::string>& argv) {
    Args a;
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

// "30", "29.97", "30000/1001" -> rational; common NTSC rates snapped to x/1001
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

std::string lower(std::string s) {
    for (auto& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

std::vector<fs::path> collect_inputs(const std::vector<std::string>& paths, bool recursive) {
    std::vector<fs::path> out;
    for (const auto& s : paths) {
        fs::path p = fs::u8path(s);
        std::error_code ec;
        if (fs::is_directory(p, ec)) {
            std::vector<fs::path> found;
            auto add = [&](const fs::directory_entry& e) {
                if (e.is_regular_file() && lower(e.path().extension().u8string()) == ".osv") found.push_back(e.path());
            };
            if (recursive)
                for (const auto& e : fs::recursive_directory_iterator(p, ec)) add(e);
            else
                for (const auto& e : fs::directory_iterator(p, ec)) add(e);
            std::sort(found.begin(), found.end());
            out.insert(out.end(), found.begin(), found.end());
        } else if (fs::is_regular_file(p, ec)) {
            out.push_back(p);
        } else {
            std::fprintf(stderr, "not found: %s\n", s.c_str());
        }
    }
    return out;
}

std::string backend_kind(const Backend& be) {
    std::string n = be.name();
    if (n.rfind("cuda", 0) == 0) return "cuda";
    if (n.rfind("metal", 0) == 0) return "metal";
    return "cpu";
}

int run(const std::vector<std::string>& argv) {
    Args a = parse_args(argv);
    av_log_set_level(AV_LOG_ERROR);

    auto files = collect_inputs(a.inputs, a.recursive);
    if (files.empty()) {
        std::fprintf(stderr, "no .OSV files to process\n");
        return 1;
    }
    int cuda_dev = 0;
    if (a.device.rfind("cuda:", 0) == 0) cuda_dev = std::stoi(a.device.substr(5));
    if (a.device == "auto" || a.device.rfind("cuda", 0) == 0) init_cuda_hwdevice(cuda_dev);
    std::unique_ptr<Backend> be;
    try {
        be = make_backend(a.device);
    } catch (const std::exception& e) {
        std::fprintf(stderr, "osv2pano: %s\n", e.what());
        return 1;
    }
    CodecPlan plan = plan_codecs(backend_kind(*be), files[0].u8string(), a.encoder, a.hwdec, a.bitrate, a.quality);
    std::fprintf(stderr, "GPU: %s  %s\n", be->name().c_str(), plan.label().c_str());

    Rational fps = parse_fps(a.fps);
    LevelMode level = a.level == "lock" ? LevelMode::Lock
                      : a.level == "horizon" ? LevelMode::Horizon
                      : a.level == "smooth" ? LevelMode::Smooth
                                            : LevelMode::None;

    std::unique_ptr<Stitcher> st;
    std::string st_key;
    int failed = 0;
    auto t_all = std::chrono::steady_clock::now();
    for (size_t i = 0; i < files.size(); ++i) {
        const fs::path& src = files[i];
        fs::path outdir = a.outdir.empty() ? src.parent_path() : fs::u8path(a.outdir);
        std::error_code ec;
        if (!outdir.empty()) fs::create_directories(outdir, ec);
        std::string tag;
        if (a.still) {
            std::ostringstream o;
            o << "_" << *a.still << "s";
            tag = o.str();
        }
        fs::path dst = outdir / fs::u8path(src.stem().u8string() + a.suffix + tag + (a.still ? ".jpg" : ".mp4"));
        std::fprintf(stderr, "[%zu/%zu] %s -> %s\n", i + 1, files.size(), src.filename().u8string().c_str(),
                     dst.u8string().c_str());
        if (fs::exists(dst) && !a.overwrite) {
            std::fprintf(stderr, "  skipped (output exists; use --overwrite)\n");
            continue;
        }
        fs::path tmp = dst;
        tmp.replace_filename(dst.stem().u8string() + ".part" + dst.extension().u8string());
        try {
            SourceInfo info = probe(src.u8string());
            if (info.video_streams < 2)
                throw std::runtime_error("expected two fisheye video tracks (is this an Osmo 360 .OSV?)");
            OsvInfo meta = read_osv_info(src.u8string(), a.calib_set);
            int out_w = a.width ? a.width : info.height * 2;
            out_w -= out_w % 4;
            int out_h = out_w / 2;

            Mat3 R0 = static_body_from_pano(a.yaw, a.pitch, a.roll);
            std::ostringstream key;
            key.precision(17);
            key << info.width << "x" << info.height << ">" << out_w;
            for (const auto& L : meta.lenses)
                key << "|" << L.fx << "," << L.cx << "," << L.cy << "," << L.quat_xyzw[0] << L.quat_xyzw[1]
                    << L.quat_xyzw[2] << L.quat_xyzw[3];
            if (!st || key.str() != st_key) {
                st = std::make_unique<Stitcher>(meta.lenses, info.width, info.height, out_w, out_h, a.blend,
                                                a.seam == "match" ? SeamMode::Match : SeamMode::None, R0);
                st_key = key.str();
            }
            st->reset();
            st->set_rotation(R0);

            RotationLookup lookup;
            if (level != LevelMode::None) {
                auto att = read_attitude(src.u8string());
                if (!att) {
                    std::fprintf(stderr, "  note: no attitude data, writing without leveling\n");
                } else {
                    Vec3 front = static_body_from_pano(a.yaw, 0, 0) * Vec3{0, 0, 1};
                    Mat3 extra = euler_matrix(0, a.pitch, a.roll);
                    bool use_extra = a.pitch != 0 || a.roll != 0;
                    auto rots = leveled_rotations(*att, front, level, a.smooth, use_extra ? &extra : nullptr);
                    lookup = RotationLookup(att->times, std::move(rots));
                }
            }

            Job job;
            job.src = src.u8string();
            job.dst = tmp.u8string();
            job.start = a.still ? *a.still : a.start;
            job.duration = a.still ? 0 : a.duration;
            job.fps = fps;
            job.still = a.still.has_value();
            job.rotation = lookup.empty() ? nullptr : &lookup;
            JobResult res = run_job(plan, job, info, *st, *be, cuda_dev);
            if (!job.still && !a.no_tag && !inject_spherical(job.dst))
                std::fprintf(stderr, "  note: could not write 360° metadata\n");
            fs::rename(tmp, dst);
            if (!job.still) {
                double ofps = fps.num ? fps.value() : info.fps.value();
                double speed = res.frames / ofps / res.seconds;
                std::fprintf(stderr, "  done: %ld frames, %.1f fps (%.2fx realtime)\n", res.frames, res.fps, speed);
            }
        } catch (const std::exception& e) {
            ++failed;
            std::fprintf(stderr, "  failed: %s\n", e.what());
            std::error_code ec2;
            fs::remove(tmp, ec2);
        }
    }
    double el = std::chrono::duration<double>(std::chrono::steady_clock::now() - t_all).count();
    std::fprintf(stderr, "finished: %zu/%zu succeeded, %.0fs\n", files.size() - failed, files.size(), el);
    return failed ? 1 : 0;
}

}  // namespace

int main(int argc, char** argv) {
    std::vector<std::string> args;
#ifdef _WIN32
    // UTF-8 command line and console on Windows
    SetConsoleOutputCP(CP_UTF8);
    int wargc = 0;
    LPWSTR* wargv = CommandLineToArgvW(GetCommandLineW(), &wargc);
    for (int i = 1; i < wargc; ++i) {
        int n = WideCharToMultiByte(CP_UTF8, 0, wargv[i], -1, nullptr, 0, nullptr, nullptr);
        std::string s(n > 0 ? n - 1 : 0, '\0');
        WideCharToMultiByte(CP_UTF8, 0, wargv[i], -1, s.data(), n, nullptr, nullptr);
        args.push_back(s);
    }
    LocalFree(wargv);
    (void)argc;
    (void)argv;
#else
    for (int i = 1; i < argc; ++i) args.emplace_back(argv[i]);
#endif
    try {
        return run(args);
    } catch (const std::exception& e) {
        std::fprintf(stderr, "osv2pano: %s\n", e.what());
        return 1;
    }
}
