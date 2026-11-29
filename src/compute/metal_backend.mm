// Metal backend (Apple Silicon / macOS). Uses shared (unified) memory buffers.
// The kernels are compiled at runtime from kernel_common.h, embedded as text by CMake.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>

#include <cstring>
#include <stdexcept>
#include <string>

#include "compute/backend.hpp"

namespace osv {

namespace {

#include "metal_kernel_source.inc"  // const char* kKernelCommonSource

const char* kMetalKernels = R"MSL(
kernel void stitch_y(constant KParams& P [[buffer(0)]],
                     device const u8* y0 [[buffer(1)]], device const u8* y1 [[buffer(2)]],
                     device u8* yo [[buffer(3)]], uint2 gid [[thread_position_in_grid]]) {
    if ((int)gid.y >= P.out_h || (int)gid.x >= P.out_w) return;
    k_stitch_y(P, (int)gid.y, (int)gid.x, y0, y1, yo);
}

kernel void stitch_c(constant KParams& P [[buffer(0)]],
                     device const u8* u0 [[buffer(1)]], device const u8* v0 [[buffer(2)]],
                     device const u8* u1 [[buffer(3)]], device const u8* v1 [[buffer(4)]],
                     device u8* uo [[buffer(5)]], device u8* vo [[buffer(6)]],
                     uint2 gid [[thread_position_in_grid]]) {
    if ((int)gid.y >= P.out_h / 2 || (int)gid.x >= P.out_w / 2) return;
    k_stitch_c(P, (int)gid.y, (int)gid.x, u0, v0, u1, v1, uo, vo);
}

kernel void strip_sums(constant KParams& P [[buffer(0)]], constant int& rows [[buffer(1)]],
                       device const float* p0 [[buffer(2)]], device const float* p1 [[buffer(3)]],
                       device const u8* y0 [[buffer(4)]], device const u8* u0 [[buffer(5)]],
                       device const u8* v0 [[buffer(6)]], device const u8* y1 [[buffer(7)]],
                       device const u8* u1 [[buffer(8)]], device const u8* v1 [[buffer(9)]],
                       device float* out [[buffer(10)]], uint gid [[thread_position_in_grid]]) {
    if ((int)gid >= OSV_NPHI) return;
    k_strip_column(P, (int)gid, rows, p0, p1, y0, u0, v0, y1, u1, v1, out);
}
)MSL";

struct Buf {
    id<MTLBuffer> b = nil;
    size_t n = 0;
    void ensure(id<MTLDevice> dev, size_t size) {
        if (size <= n) return;
        b = [dev newBufferWithLength:size options:MTLResourceStorageModeShared];
        if (!b) throw std::runtime_error("Metal: out of memory");
        n = size;
    }
    void* ptr() { return [b contents]; }
};

class MetalBackend : public Backend {
public:
    MetalBackend() {
        @autoreleasepool {
            dev_ = MTLCreateSystemDefaultDevice();
            if (!dev_) throw std::runtime_error("no Metal device");
            queue_ = [dev_ newCommandQueue];
            std::string src = std::string(kKernelCommonSource) + "\n" + kMetalKernels;
            MTLCompileOptions* opt = [MTLCompileOptions new];
            // keep IEEE behaviour so results match the CUDA / CPU backends
            if (@available(macOS 15.0, *)) {
                opt.mathMode = MTLMathModeSafe;
            } else {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
                opt.fastMathEnabled = NO;
#pragma clang diagnostic pop
            }
            NSError* err = nil;
            id<MTLLibrary> lib = [dev_ newLibraryWithSource:[NSString stringWithUTF8String:src.c_str()]
                                                    options:opt
                                                      error:&err];
            if (!lib) {
                std::string msg = err ? [[err localizedDescription] UTF8String] : "unknown error";
                throw std::runtime_error("Metal shader compile failed: " + msg);
            }
            py_ = pipeline(lib, @"stitch_y");
            pc_ = pipeline(lib, @"stitch_c");
            ps_ = pipeline(lib, @"strip_sums");
            name_ = std::string("metal (") + [[dev_ name] UTF8String] + ")";
        }
    }

    std::string name() const override { return name_; }

    void begin_clip(const Stitcher& st) override {
        size_t n = st.strip_pts(0).size() * sizeof(float);
        for (int l = 0; l < 2; ++l) {
            pts_[l].ensure(dev_, n);
            std::memcpy(pts_[l].ptr(), st.strip_pts(l).data(), n);
        }
        sums_.ensure(dev_, OSV_NPHI * 5 * sizeof(float));
        params_.ensure(dev_, sizeof(KParams));
    }

    void set_inputs(const Stitcher& st, const InPlanes in[2]) override {
        const KParams& P = st.params();
        for (int l = 0; l < 2; ++l) {
            if (in[l].device) throw std::runtime_error("metal backend got CUDA memory");
            size_t ysz = static_cast<size_t>(in[l].ly) * P.in_h;
            size_t csz = static_cast<size_t>(in[l].luv) * (P.in_h / 2);
            iy_[l].ensure(dev_, ysz);
            iu_[l].ensure(dev_, csz);
            std::memcpy(iy_[l].ptr(), in[l].y, ysz);
            std::memcpy(iu_[l].ptr(), in[l].u, csz);
            if (!P.in_interleaved) {
                iv_[l].ensure(dev_, csz);
                std::memcpy(iv_[l].ptr(), in[l].v, csz);
            }
        }
    }

    void measure(const Stitcher& st, float* sums) override {
        @autoreleasepool {
            const KParams& P = st.params();
            std::memcpy(params_.ptr(), &P, sizeof(KParams));
            int rows = st.strip_rows();
            id<MTLCommandBuffer> cb = [queue_ commandBuffer];
            id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
            [enc setComputePipelineState:ps_];
            [enc setBuffer:params_.b offset:0 atIndex:0];
            [enc setBytes:&rows length:sizeof(int) atIndex:1];
            [enc setBuffer:pts_[0].b offset:0 atIndex:2];
            [enc setBuffer:pts_[1].b offset:0 atIndex:3];
            for (int l = 0; l < 2; ++l) {
                [enc setBuffer:iy_[l].b offset:0 atIndex:4 + 3 * l];
                [enc setBuffer:iu_[l].b offset:0 atIndex:5 + 3 * l];
                [enc setBuffer:(P.in_interleaved ? iu_[l].b : iv_[l].b) offset:0 atIndex:6 + 3 * l];
            }
            [enc setBuffer:sums_.b offset:0 atIndex:10];
            [enc dispatchThreads:MTLSizeMake(OSV_NPHI, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
            [enc endEncoding];
            [cb commit];
            [cb waitUntilCompleted];
            std::memcpy(sums, sums_.ptr(), OSV_NPHI * 5 * sizeof(float));
        }
    }

    void stitch(const Stitcher& st, const OutPlanes& out) override {
        @autoreleasepool {
            const KParams& P = st.params();
            if (out.device) throw std::runtime_error("metal backend got CUDA memory");
            std::memcpy(params_.ptr(), &P, sizeof(KParams));
            size_t ysz = static_cast<size_t>(out.ly) * P.out_h;
            size_t csz = static_cast<size_t>(out.luv) * (P.out_h / 2);
            oy_.ensure(dev_, ysz);
            ou_.ensure(dev_, csz);
            ov_.ensure(dev_, P.out_interleaved ? 16 : csz);
            id<MTLCommandBuffer> cb = [queue_ commandBuffer];
            id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
            [enc setComputePipelineState:py_];
            [enc setBuffer:params_.b offset:0 atIndex:0];
            [enc setBuffer:iy_[0].b offset:0 atIndex:1];
            [enc setBuffer:iy_[1].b offset:0 atIndex:2];
            [enc setBuffer:oy_.b offset:0 atIndex:3];
            [enc dispatchThreads:MTLSizeMake(P.out_w, P.out_h, 1) threadsPerThreadgroup:MTLSizeMake(32, 8, 1)];
            [enc setComputePipelineState:pc_];
            [enc setBuffer:params_.b offset:0 atIndex:0];
            [enc setBuffer:iu_[0].b offset:0 atIndex:1];
            [enc setBuffer:(P.in_interleaved ? iu_[0].b : iv_[0].b) offset:0 atIndex:2];
            [enc setBuffer:iu_[1].b offset:0 atIndex:3];
            [enc setBuffer:(P.in_interleaved ? iu_[1].b : iv_[1].b) offset:0 atIndex:4];
            [enc setBuffer:ou_.b offset:0 atIndex:5];
            [enc setBuffer:(P.out_interleaved ? ou_.b : ov_.b) offset:0 atIndex:6];
            [enc dispatchThreads:MTLSizeMake(P.out_w / 2, P.out_h / 2, 1) threadsPerThreadgroup:MTLSizeMake(32, 8, 1)];
            [enc endEncoding];
            [cb commit];
            [cb waitUntilCompleted];
            if (cb.status == MTLCommandBufferStatusError) throw std::runtime_error("Metal command buffer failed");
            std::memcpy(out.y, oy_.ptr(), ysz);
            std::memcpy(out.u, ou_.ptr(), csz);
            if (!P.out_interleaved) std::memcpy(out.v, ov_.ptr(), csz);
        }
    }

private:
    id<MTLComputePipelineState> pipeline(id<MTLLibrary> lib, NSString* fn) {
        id<MTLFunction> f = [lib newFunctionWithName:fn];
        NSError* err = nil;
        id<MTLComputePipelineState> p = [dev_ newComputePipelineStateWithFunction:f error:&err];
        if (!p) throw std::runtime_error("Metal pipeline creation failed");
        return p;
    }

    id<MTLDevice> dev_ = nil;
    id<MTLCommandQueue> queue_ = nil;
    id<MTLComputePipelineState> py_ = nil, pc_ = nil, ps_ = nil;
    std::string name_;
    Buf pts_[2], sums_, params_, iy_[2], iu_[2], iv_[2], oy_, ou_, ov_;
};

}  // namespace

std::unique_ptr<Backend> make_metal_backend() { return std::make_unique<MetalBackend>(); }

}  // namespace osv
