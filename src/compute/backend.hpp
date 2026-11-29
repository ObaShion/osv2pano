// Compute backends: CPU (threads), CUDA, Metal. All run the kernels in kernel_common.h.
#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "core/stitcher.hpp"

namespace osv {

// One decoded fisheye frame (10-bit 4:2:0). For P010 u == v == the interleaved UV plane.
struct InPlanes {
    const uint8_t* y = nullptr;
    const uint8_t* u = nullptr;
    const uint8_t* v = nullptr;
    int ly = 0, luv = 0;
    bool device = false;  // pointers are CUDA device memory
};

struct OutPlanes {
    uint8_t* y = nullptr;
    uint8_t* u = nullptr;
    uint8_t* v = nullptr;
    int ly = 0, luv = 0;
    bool device = false;
};

class Backend {
public:
    virtual ~Backend() = default;
    virtual std::string name() const = 0;
    // true if frames can stay in GPU memory end to end (CUDA + NVDEC/NVENC)
    virtual bool supports_device_frames() const { return false; }
    // call when the stitcher (clip geometry) changes
    virtual void begin_clip(const Stitcher& st) = 0;
    // per frame: set_inputs, then (optionally) measure, then stitch
    virtual void set_inputs(const Stitcher& st, const InPlanes in[2]) = 0;
    // seam measurement: fills OSV_NPHI * 5 column sums
    virtual void measure(const Stitcher& st, float* sums) = 0;
    virtual void stitch(const Stitcher& st, const OutPlanes& out) = 0;
};

// name: "auto", "cpu", "cuda", "cuda:N", "metal"
std::unique_ptr<Backend> make_backend(const std::string& name);
std::vector<std::string> available_backends();

std::unique_ptr<Backend> make_cpu_backend();
#ifdef OSV2PANO_WITH_CUDA
std::unique_ptr<Backend> make_cuda_backend(int device);  // throws if no usable GPU
#endif
#ifdef OSV2PANO_WITH_METAL
std::unique_ptr<Backend> make_metal_backend();  // throws if no Metal device
#endif

}  // namespace osv
