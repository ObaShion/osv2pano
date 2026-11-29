// Hardware decoders / encoders: probing what works on this machine and choosing codecs.
#pragma once

extern "C" {
#include <libavcodec/avcodec.h>
}

#include <cstdint>
#include <map>
#include <string>

namespace osv {

// Create FFmpeg's CUDA device on the primary context *before* the CUDA backend touches the GPU,
// so FFmpeg's context flags win and NVDEC / NVENC frames can be used by our kernels directly.
bool init_cuda_hwdevice(int device);

struct CodecPlan {
    std::string hwdec;    // "" = software decode; otherwise an FFmpeg hw device type ("cuda", ...)
    std::string encoder;  // e.g. hevc_nvenc, hevc_videotoolbox, libx265
    std::map<std::string, std::string> options;  // encoder private options
    int64_t bit_rate = 0;                         // 0 = constant quality (options hold it)
    std::string label() const { return "decode=" + (hwdec.empty() ? std::string("cpu") : hwdec) + " encode=" + encoder; }
};

// backend_kind: "cuda", "metal" or "cpu" (decides which hardware is tried first).
// encoder / hwdec: "auto" or a name; hwdec "none" = software decode. quality < 0: use bitrate.
CodecPlan plan_codecs(const std::string& backend_kind, const std::string& sample_file, const std::string& encoder,
                      const std::string& hwdec, const std::string& bitrate, int quality, int cuda_device = 0);

namespace hw {
// FFmpeg hw device of type `name` ("cuda" reuses the one from init_cuda_hwdevice); nullptr on failure
AVBufferRef* create_device(const std::string& name, int cuda_device);
// pixel format a decoder outputs on that device type (AV_PIX_FMT_NONE if unsupported)
AVPixelFormat device_pix_fmt(const AVCodec* codec, const std::string& name);
// get_format callback; ctx->opaque must point to a FormatChoice
struct FormatChoice {
    AVPixelFormat fmt = AV_PIX_FMT_NONE;
    bool allow_sw = true;
};
AVPixelFormat pick_format(AVCodecContext* ctx, const AVPixelFormat* fmts);
// 10-bit software input format an encoder accepts (P010 preferred, else planar yuv420p10)
AVPixelFormat encoder_sw_format(const AVCodec* codec);

bool encoder_works(const std::string& name);
bool decoder_works(const std::string& hw_name, const std::string& sample_file, int cuda_device);
}  // namespace hw

}  // namespace osv
