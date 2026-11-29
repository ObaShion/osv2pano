// One conversion job: decode both lenses -> stitch -> encode (+ copy audio) -> MP4, or a single JPEG.
//
//   [decode lens 0] --+
//                     +--> [stitch on GPU / CPU] --> [encode + mux audio] --> MP4
//   [decode lens 1] --+
//
// Each box is its own thread. With the CUDA backend, NVDEC and NVENC the frames stay in GPU memory.
#pragma once

#include <string>

#include "compute/backend.hpp"
#include "core/attitude.hpp"
#include "core/stitcher.hpp"
#include "media/hwaccel.hpp"
#include "media/osv_file.hpp"

namespace osv {

struct Job {
    std::string src, dst;
    double start = 0;
    double duration = 0;  // 0 = until the end
    Rational fps;         // {0,1} = same as source
    bool still = false;   // write one JPEG instead of a video
    const RotationLookup* rotation = nullptr;  // per-frame view rotation (leveling); nullptr = fixed
    bool quiet = false;   // no progress line
};

struct JobResult {
    long frames = 0;
    double seconds = 0;
    double fps = 0;
};

JobResult run_job(const CodecPlan& plan, const Job& job, const SourceInfo& info, Stitcher& st, Backend& be,
                  int cuda_device = 0);

}  // namespace osv
