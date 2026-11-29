// CUDA backend. With NVDEC / NVENC the frames never leave the GPU.
#include <cuda_runtime.h>

#include <stdexcept>
#include <string>

#include "compute/backend.hpp"

namespace osv {

namespace {

__constant__ KParams g_params;

__global__ void stitch_y_kernel(const u8* y0, const u8* y1, u8* yo) {
    int j = blockIdx.x * blockDim.x + threadIdx.x;
    int i = blockIdx.y * blockDim.y + threadIdx.y;
    if (i >= g_params.out_h || j >= g_params.out_w) return;
    k_stitch_y(g_params, i, j, y0, y1, yo);
}

__global__ void stitch_c_kernel(const u8* u0, const u8* v0, const u8* u1, const u8* v1, u8* uo, u8* vo) {
    int j = blockIdx.x * blockDim.x + threadIdx.x;
    int i = blockIdx.y * blockDim.y + threadIdx.y;
    if (i >= g_params.out_h / 2 || j >= g_params.out_w / 2) return;
    k_stitch_c(g_params, i, j, u0, v0, u1, v1, uo, vo);
}

__global__ void strip_kernel(int rows, const float* p0, const float* p1, const u8* y0, const u8* u0, const u8* v0,
                             const u8* y1, const u8* u1, const u8* v1, float* out) {
    int n = blockIdx.x * blockDim.x + threadIdx.x;
    if (n >= OSV_NPHI) return;
    k_strip_column(g_params, n, rows, p0, p1, y0, u0, v0, y1, u1, v1, out);
}

void check(cudaError_t e, const char* what) {
    if (e != cudaSuccess) throw std::runtime_error(std::string("CUDA ") + what + ": " + cudaGetErrorString(e));
}

struct DevBuf {
    void* p = nullptr;
    size_t n = 0;
    void ensure(size_t size) {
        if (size <= n) return;
        if (p) cudaFree(p);
        check(cudaMalloc(&p, size), "malloc");
        n = size;
    }
    ~DevBuf() {
        if (p) cudaFree(p);
    }
    u8* b() { return static_cast<u8*>(p); }
};

class CudaBackend : public Backend {
public:
    explicit CudaBackend(int device) : device_(device) {
        int count = 0;
        if (cudaGetDeviceCount(&count) != cudaSuccess || count <= device)
            throw std::runtime_error("no CUDA device");
        // FFmpeg's CUDA device (see init_cuda_hwdevice) should already own the primary context, so
        // NVDEC / NVENC frames and our kernels share it
        check(cudaSetDevice(device), "set device");
        // blocking stream: orders with FFmpeg's NVDEC copies on the legacy default stream
        check(cudaStreamCreate(&stream_), "stream");
        cudaDeviceProp prop{};
        cudaGetDeviceProperties(&prop, device);
        name_ = std::string("cuda (") + prop.name + ")";
    }
    ~CudaBackend() override {
        if (stream_) cudaStreamDestroy(stream_);
    }
    std::string name() const override { return name_; }
    bool supports_device_frames() const override { return true; }

    void begin_clip(const Stitcher& st) override {
        cudaSetDevice(device_);
        size_t n = st.strip_pts(0).size() * sizeof(float);
        pts_[0].ensure(n);
        pts_[1].ensure(n);
        check(cudaMemcpy(pts_[0].p, st.strip_pts(0).data(), n, cudaMemcpyHostToDevice), "copy strip");
        check(cudaMemcpy(pts_[1].p, st.strip_pts(1).data(), n, cudaMemcpyHostToDevice), "copy strip");
        sums_.ensure(OSV_NPHI * 5 * sizeof(float));
    }

    void set_inputs(const Stitcher& st, const InPlanes in[2]) override {
        cudaSetDevice(device_);
        upload_inputs(st, in, d_);
    }

    void measure(const Stitcher& st, float* sums) override {
        cudaSetDevice(device_);
        const InPlanes* d = d_;
        check(cudaMemcpyToSymbolAsync(g_params, &st.params(), sizeof(KParams), 0, cudaMemcpyHostToDevice, stream_),
              "params");
        strip_kernel<<<(OSV_NPHI + 127) / 128, 128, 0, stream_>>>(
            st.strip_rows(), static_cast<float*>(pts_[0].p), static_cast<float*>(pts_[1].p), d[0].y, d[0].u, d[0].v,
            d[1].y, d[1].u, d[1].v, static_cast<float*>(sums_.p));
        check(cudaGetLastError(), "strip kernel");
        check(cudaMemcpyAsync(sums, sums_.p, OSV_NPHI * 5 * sizeof(float), cudaMemcpyDeviceToHost, stream_), "sums");
        check(cudaStreamSynchronize(stream_), "sync");
    }

    void stitch(const Stitcher& st, const OutPlanes& out) override {
        cudaSetDevice(device_);
        const KParams& P = st.params();
        const InPlanes* d = d_;
        OutPlanes o = out;
        size_t ysz = static_cast<size_t>(out.ly) * P.out_h;
        size_t csz = static_cast<size_t>(out.luv) * (P.out_h / 2);
        if (!out.device) {
            oy_.ensure(ysz);
            ou_.ensure(csz);
            o.y = oy_.b();
            o.u = ou_.b();
            if (!P.out_interleaved) {
                ov_.ensure(csz);
                o.v = ov_.b();
            } else {
                o.v = o.u;
            }
        }
        check(cudaMemcpyToSymbolAsync(g_params, &P, sizeof(KParams), 0, cudaMemcpyHostToDevice, stream_), "params");
        dim3 blk(32, 8);
        dim3 gy((P.out_w + 31) / 32, (P.out_h + 7) / 8);
        dim3 gc((P.out_w / 2 + 31) / 32, (P.out_h / 2 + 7) / 8);
        stitch_y_kernel<<<gy, blk, 0, stream_>>>(d[0].y, d[1].y, o.y);
        stitch_c_kernel<<<gc, blk, 0, stream_>>>(d[0].u, d[0].v, d[1].u, d[1].v, o.u, o.v);
        check(cudaGetLastError(), "stitch kernel");
        if (!out.device) {
            check(cudaMemcpyAsync(out.y, o.y, ysz, cudaMemcpyDeviceToHost, stream_), "download");
            check(cudaMemcpyAsync(out.u, o.u, csz, cudaMemcpyDeviceToHost, stream_), "download");
            if (!P.out_interleaved) check(cudaMemcpyAsync(out.v, o.v, csz, cudaMemcpyDeviceToHost, stream_), "download");
        }
        check(cudaStreamSynchronize(stream_), "sync");
    }

private:
    // host frames are copied to device buffers
    void upload_inputs(const Stitcher& st, const InPlanes in[2], InPlanes d[2]) {
        const KParams& P = st.params();
        for (int l = 0; l < 2; ++l) {
            d[l] = in[l];
            if (in[l].device) continue;
            size_t ysz = static_cast<size_t>(in[l].ly) * P.in_h;
            size_t csz = static_cast<size_t>(in[l].luv) * (P.in_h / 2);
            iy_[l].ensure(ysz);
            iu_[l].ensure(csz);
            check(cudaMemcpyAsync(iy_[l].p, in[l].y, ysz, cudaMemcpyHostToDevice, stream_), "upload");
            check(cudaMemcpyAsync(iu_[l].p, in[l].u, csz, cudaMemcpyHostToDevice, stream_), "upload");
            d[l].y = iy_[l].b();
            d[l].u = iu_[l].b();
            d[l].v = d[l].u;
            if (!P.in_interleaved) {
                iv_[l].ensure(csz);
                check(cudaMemcpyAsync(iv_[l].p, in[l].v, csz, cudaMemcpyHostToDevice, stream_), "upload");
                d[l].v = iv_[l].b();
            }
            d[l].device = true;
        }
    }

    int device_;
    std::string name_;
    cudaStream_t stream_ = nullptr;
    DevBuf pts_[2], sums_, oy_, ou_, ov_, iy_[2], iu_[2], iv_[2];
    InPlanes d_[2];
};

}  // namespace

std::unique_ptr<Backend> make_cuda_backend(int device) { return std::make_unique<CudaBackend>(device); }

}  // namespace osv
