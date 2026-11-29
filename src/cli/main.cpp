// osv2pano: stitch DJI Osmo 360 .OSV files into equirectangular (360°) MP4 on the GPU.
#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

extern "C" {
#include <libavutil/log.h>
}

#include "cli/options.hpp"
#include "compute/backend.hpp"
#include "core/attitude.hpp"
#include "core/stitcher.hpp"
#include "media/hwaccel.hpp"
#include "media/osv_file.hpp"
#include "media/pipeline.hpp"
#include "media/spherical.hpp"

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <shellapi.h>
#endif

namespace fs = std::filesystem;
using namespace osv;
using osv::cli::Options;

namespace {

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

LevelMode level_mode(const std::string& s) {
    if (s == "lock") return LevelMode::Lock;
    if (s == "horizon") return LevelMode::Horizon;
    if (s == "smooth") return LevelMode::Smooth;
    return LevelMode::None;
}

fs::path output_path(const Options& a, const fs::path& src) {
    fs::path outdir = a.outdir.empty() ? src.parent_path() : fs::u8path(a.outdir);
    std::string tag;
    if (a.still) {
        std::ostringstream o;
        o << "_" << *a.still << "s";
        tag = o.str();
    }
    return outdir / fs::u8path(src.stem().u8string() + a.suffix + tag + (a.still ? ".jpg" : ".mp4"));
}

// Reuses the stitcher (and its seam state) across clips with the same geometry and calibration.
class StitcherCache {
public:
    Stitcher& get(const Options& a, const SourceInfo& info, const OsvInfo& meta, int out_w, const Mat3& R0) {
        std::ostringstream key;
        key.precision(17);
        key << info.width << "x" << info.height << ">" << out_w;
        for (const auto& L : meta.lenses)
            key << "|" << L.fx << "," << L.cx << "," << L.cy << "," << L.quat_xyzw[0] << L.quat_xyzw[1]
                << L.quat_xyzw[2] << L.quat_xyzw[3];
        if (!st_ || key.str() != key_) {
            st_ = std::make_unique<Stitcher>(meta.lenses, info.width, info.height, out_w, out_w / 2, a.blend,
                                             a.seam == "match" ? SeamMode::Match : SeamMode::None, R0);
            key_ = key.str();
        }
        st_->reset();
        st_->set_rotation(R0);
        return *st_;
    }

private:
    std::unique_ptr<Stitcher> st_;
    std::string key_;
};

// per-frame view rotations from the gyro; empty if leveling is off or the file has no attitude data
RotationLookup leveling(const Options& a, const std::string& src) {
    const LevelMode level = level_mode(a.level);
    if (level == LevelMode::None) return {};
    auto att = read_attitude(src);
    if (!att) {
        std::fprintf(stderr, "  note: no attitude data, writing without leveling\n");
        return {};
    }
    const Vec3 front = static_body_from_pano(a.yaw, 0, 0) * Vec3{0, 0, 1};
    const Mat3 extra = euler_matrix(0, a.pitch, a.roll);
    const bool use_extra = a.pitch != 0 || a.roll != 0;
    auto rots = leveled_rotations(*att, front, level, a.smooth, use_extra ? &extra : nullptr);
    return RotationLookup(att->times, std::move(rots));
}

// converts one file into `tmp`; throws on failure
void convert(const Options& a, const fs::path& src, const fs::path& tmp, const CodecPlan& plan, Backend& be,
             StitcherCache& cache, int cuda_dev) {
    const std::string path = src.u8string();
    const SourceInfo info = probe(path);
    if (info.video_streams < 2) throw std::runtime_error("expected two fisheye video tracks (is this an Osmo 360 .OSV?)");
    const OsvInfo meta = read_osv_info(path, a.calib_set);
    int out_w = a.width ? a.width : info.height * 2;
    out_w -= out_w % 4;
    const Mat3 R0 = static_body_from_pano(a.yaw, a.pitch, a.roll);
    Stitcher& st = cache.get(a, info, meta, out_w, R0);
    const RotationLookup lookup = leveling(a, path);

    Job job;
    job.src = path;
    job.dst = tmp.u8string();
    job.start = a.still ? *a.still : a.start;
    job.duration = a.still ? 0 : a.duration;
    job.fps = cli::parse_fps(a.fps);
    job.still = a.still.has_value();
    job.rotation = lookup.empty() ? nullptr : &lookup;
    const JobResult res = run_job(plan, job, info, st, be, cuda_dev);
    if (job.still) return;
    if (!a.no_tag && !inject_spherical(job.dst)) std::fprintf(stderr, "  note: could not write 360° metadata\n");
    const double ofps = job.fps.num ? job.fps.value() : info.fps.value();
    std::fprintf(stderr, "  done: %ld frames, %.1f fps (%.2fx realtime)\n", res.frames, res.fps,
                 res.frames / ofps / res.seconds);
}

int run(const std::vector<std::string>& argv) {
    const Options a = cli::parse_options(argv);
    av_log_set_level(AV_LOG_ERROR);

    const auto files = collect_inputs(a.inputs, a.recursive);
    if (files.empty()) {
        std::fprintf(stderr, "no .OSV files to process\n");
        return 1;
    }
    int cuda_dev = 0;
    if (a.device.rfind("cuda:", 0) == 0) cuda_dev = std::stoi(a.device.substr(5));
    // must happen before the CUDA backend initialises the GPU (see init_cuda_hwdevice)
    if (a.device == "auto" || a.device.rfind("cuda", 0) == 0) init_cuda_hwdevice(cuda_dev);
    std::unique_ptr<Backend> be;
    try {
        be = make_backend(a.device);
    } catch (const std::exception& e) {
        std::fprintf(stderr, "osv2pano: %s\n", e.what());
        return 1;
    }
    const CodecPlan plan =
        plan_codecs(backend_kind(*be), files[0].u8string(), a.encoder, a.hwdec, a.bitrate, a.quality, cuda_dev);
    std::fprintf(stderr, "GPU: %s  %s\n", be->name().c_str(), plan.label().c_str());

    StitcherCache cache;
    size_t failed = 0;
    const auto t_all = std::chrono::steady_clock::now();
    for (size_t i = 0; i < files.size(); ++i) {
        const fs::path& src = files[i];
        const fs::path dst = output_path(a, src);
        std::fprintf(stderr, "[%zu/%zu] %s -> %s\n", i + 1, files.size(), src.filename().u8string().c_str(),
                     dst.u8string().c_str());
        if (fs::exists(dst) && !a.overwrite) {
            std::fprintf(stderr, "  skipped (output exists; use --overwrite)\n");
            continue;
        }
        std::error_code ec;
        if (dst.has_parent_path()) fs::create_directories(dst.parent_path(), ec);
        // write to <name>.part.<ext> and rename at the end, so an interrupted run never looks complete
        fs::path tmp = dst;
        tmp.replace_filename(dst.stem().u8string() + ".part" + dst.extension().u8string());
        try {
            convert(a, src, tmp, plan, *be, cache, cuda_dev);
            fs::rename(tmp, dst);
        } catch (const std::exception& e) {
            ++failed;
            std::fprintf(stderr, "  failed: %s\n", e.what());
            fs::remove(tmp, ec);
        }
    }
    const double el = std::chrono::duration<double>(std::chrono::steady_clock::now() - t_all).count();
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
