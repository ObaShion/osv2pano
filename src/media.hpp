// Reading OSV files and running one conversion job with FFmpeg (libavformat / libavcodec).
//
//   [decode lens 0] --+
//                     +--> [stitch on GPU / CPU] --> [encode + mux audio] --> MP4
//   [decode lens 1] --+
//
// With the CUDA backend, NVDEC and NVENC the frames stay in GPU memory the whole way.
#pragma once

#include <cstdint>
#include <map>
#include <optional>
#include <string>

#include "attitude.hpp"
#include "backend.hpp"
#include "meta.hpp"
#include "stitcher.hpp"

namespace osv {

struct Rational {
    int num = 0, den = 1;
    double value() const { return den ? static_cast<double>(num) / den : 0.0; }
};

struct SourceInfo {
    int width = 0, height = 0;
    Rational fps;
    double duration = 0;
    int video_streams = 0;
    bool has_audio = false;
};

SourceInfo probe(const std::string& path);

// Create FFmpeg's CUDA device on the primary context *before* the CUDA backend touches the GPU,
// so FFmpeg's context flags win and NVDEC / NVENC frames can be used by our kernels directly.
bool init_cuda_hwdevice(int device);
OsvInfo read_osv_info(const std::string& path, int calib_set = 0);
std::optional<Attitude> read_attitude(const std::string& path);

struct CodecPlan {
    std::string hwdec;    // "" = software decode
    std::string encoder;  // e.g. hevc_nvenc, hevc_videotoolbox, libx265
    std::map<std::string, std::string> options;
    int64_t bit_rate = 0;
    std::string label() const { return "decode=" + (hwdec.empty() ? std::string("cpu") : hwdec) + " encode=" + encoder; }
};

// backend_kind: "cuda", "metal" or "cpu"
CodecPlan plan_codecs(const std::string& backend_kind, const std::string& sample, const std::string& encoder,
                      const std::string& hwdec, const std::string& bitrate, int quality /* <0: off */);

struct Job {
    std::string src, dst;
    double start = 0;
    double duration = 0;  // 0 = until the end
    Rational fps;         // {0,1} = same as source
    bool still = false;   // only write one JPEG
    const RotationLookup* rotation = nullptr;
    bool quiet = false;
};

struct JobResult {
    long frames = 0;
    double seconds = 0;
    double fps = 0;
};

JobResult run_job(const CodecPlan& plan, const Job& job, const SourceInfo& info, Stitcher& st, Backend& be,
                  int cuda_device = 0);

}  // namespace osv
