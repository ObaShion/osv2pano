#include "media/hwaccel.hpp"

extern "C" {
#include <libavutil/hwcontext.h>
}

#include <algorithm>
#include <cctype>
#include <cstring>
#include <vector>

#include "media/ffmpeg_util.hpp"

namespace osv {

namespace {

AVBufferRef* g_cuda_device = nullptr;  // created by init_cuda_hwdevice, lives until exit
int g_cuda_device_index = -1;

AVHWDeviceType device_type(const std::string& name) {
    if (name.empty()) return AV_HWDEVICE_TYPE_NONE;
    return av_hwdevice_find_type_by_name(name.c_str());
}

std::vector<AVPixelFormat> encoder_formats(const AVCodec* c) {
    std::vector<AVPixelFormat> v;
#if LIBAVCODEC_VERSION_INT >= AV_VERSION_INT(61, 13, 100)
    const void* cfg = nullptr;
    int n = 0;
    if (avcodec_get_supported_config(nullptr, c, AV_CODEC_CONFIG_PIX_FORMAT, 0, &cfg, &n) >= 0 && cfg) {
        auto* f = static_cast<const AVPixelFormat*>(cfg);
        v.assign(f, f + n);
    }
#else
    if (c->pix_fmts)
        for (const AVPixelFormat* p = c->pix_fmts; *p != AV_PIX_FMT_NONE; ++p) v.push_back(*p);
#endif
    return v;
}

// "170M", "80000k", "5e7" -> bits per second
int64_t parse_rate(std::string s) {
    if (s.empty()) return 0;
    double mul = 1;
    char last = static_cast<char>(std::toupper(static_cast<unsigned char>(s.back())));
    if (last == 'K') mul = 1e3;
    if (last == 'M') mul = 1e6;
    if (last == 'G') mul = 1e9;
    if (mul != 1) s.pop_back();
    return static_cast<int64_t>(std::stod(s) * mul);
}

}  // namespace

bool init_cuda_hwdevice(int device) {
    if (g_cuda_device) return g_cuda_device_index == device;
    av::QuietLog quiet;
    g_cuda_device = hw::create_device("cuda", device);
    g_cuda_device_index = g_cuda_device ? device : -1;
    return g_cuda_device != nullptr;
}

namespace hw {

AVBufferRef* create_device(const std::string& name, int cuda_device) {
    AVHWDeviceType t = device_type(name);
    if (t == AV_HWDEVICE_TYPE_NONE) return nullptr;
    if (t == AV_HWDEVICE_TYPE_CUDA && g_cuda_device && g_cuda_device_index == cuda_device)
        return av_buffer_ref(g_cuda_device);
    AVDictionary* opts = nullptr;
    std::string dev;
    if (t == AV_HWDEVICE_TYPE_CUDA) {
        av_dict_set(&opts, "primary_ctx", "1", 0);  // share the CUDA runtime's context with our kernels
        dev = std::to_string(cuda_device);
    }
    AVBufferRef* ref = nullptr;
    int e = av_hwdevice_ctx_create(&ref, t, dev.empty() ? nullptr : dev.c_str(), opts, 0);
    av_dict_free(&opts);
    return e < 0 ? nullptr : ref;
}

AVPixelFormat device_pix_fmt(const AVCodec* codec, const std::string& name) {
    AVHWDeviceType t = device_type(name);
    for (int i = 0;; ++i) {
        const AVCodecHWConfig* cfg = avcodec_get_hw_config(codec, i);
        if (!cfg) return AV_PIX_FMT_NONE;
        if ((cfg->methods & AV_CODEC_HW_CONFIG_METHOD_HW_DEVICE_CTX) && cfg->device_type == t) return cfg->pix_fmt;
    }
}

AVPixelFormat pick_format(AVCodecContext* ctx, const AVPixelFormat* fmts) {
    auto* o = static_cast<FormatChoice*>(ctx->opaque);
    for (const AVPixelFormat* p = fmts; *p != AV_PIX_FMT_NONE; ++p)
        if (*p == o->fmt) return *p;
    if (!o->allow_sw) return AV_PIX_FMT_NONE;
    return avcodec_default_get_format(ctx, fmts);
}

AVPixelFormat encoder_sw_format(const AVCodec* c) {
    auto fmts = encoder_formats(c);
    if (fmts.empty()) return AV_PIX_FMT_P010LE;
    if (std::find(fmts.begin(), fmts.end(), AV_PIX_FMT_P010LE) != fmts.end()) return AV_PIX_FMT_P010LE;
    if (std::find(fmts.begin(), fmts.end(), AV_PIX_FMT_YUV420P10LE) != fmts.end()) return AV_PIX_FMT_YUV420P10LE;
    return AV_PIX_FMT_P010LE;
}

// opening an encoder is not enough (NVENC opens without a GPU on some setups): encode one frame
bool encoder_works(const std::string& name) {
    const AVCodec* c = avcodec_find_encoder_by_name(name.c_str());
    if (!c) return false;
    av::QuietLog quiet;
    av::CodecPtr ctx(avcodec_alloc_context3(c));
    ctx->width = 1024;
    ctx->height = 512;
    ctx->pix_fmt = encoder_sw_format(c);
    ctx->time_base = {1, 30};
    ctx->framerate = {30, 1};
    if (avcodec_open2(ctx.get(), c, nullptr) < 0) return false;
    av::FramePtr f(av_frame_alloc());
    f->format = ctx->pix_fmt;
    f->width = 1024;
    f->height = 512;
    if (av_frame_get_buffer(f.get(), 0) < 0) return false;
    for (int p = 0; p < 3 && f->data[p]; ++p)
        std::memset(f->data[p], 0, static_cast<size_t>(f->linesize[p]) * (p ? 256 : 512));
    f->pts = 0;
    bool ok = avcodec_send_frame(ctx.get(), f.get()) >= 0 && avcodec_send_frame(ctx.get(), nullptr) >= 0;
    av::PacketPtr pk(av_packet_alloc());
    while (ok && avcodec_receive_packet(ctx.get(), pk.get()) >= 0) av_packet_unref(pk.get());
    return ok;
}

// decode the first frame of `sample_file` on the device; true if a GPU frame comes out
bool decoder_works(const std::string& name, const std::string& sample_file, int cuda_device) {
    av::QuietLog quiet;
    try {
        av::BufferRef dev(create_device(name, cuda_device));
        if (!dev.r) return false;
        av::FormatPtr fmt = av::open_input(sample_file);
        auto vs = av::video_streams(fmt.get());
        if (vs.empty()) return false;
        const AVStream* s = fmt->streams[vs[0]];
        const AVCodec* codec = avcodec_find_decoder(s->codecpar->codec_id);
        if (!codec) return false;
        FormatChoice choice;
        choice.fmt = device_pix_fmt(codec, name);
        choice.allow_sw = false;
        if (choice.fmt == AV_PIX_FMT_NONE) return false;
        av::CodecPtr ctx(avcodec_alloc_context3(codec));
        avcodec_parameters_to_context(ctx.get(), s->codecpar);
        ctx->hw_device_ctx = av_buffer_ref(dev.r);
        ctx->opaque = &choice;
        ctx->get_format = pick_format;
        if (avcodec_open2(ctx.get(), codec, nullptr) < 0) return false;
        av::PacketPtr pkt(av_packet_alloc());
        av::FramePtr f(av_frame_alloc());
        for (int tries = 0; tries < 200; ++tries) {
            if (av_read_frame(fmt.get(), pkt.get()) < 0) return false;
            if (pkt->stream_index == vs[0]) {
                int e = avcodec_send_packet(ctx.get(), pkt.get());
                av_packet_unref(pkt.get());
                if (e < 0) return false;
                if (avcodec_receive_frame(ctx.get(), f.get()) >= 0) return f->hw_frames_ctx != nullptr;
            } else {
                av_packet_unref(pkt.get());
            }
        }
    } catch (const std::exception&) {
    }
    return false;
}

}  // namespace hw

CodecPlan plan_codecs(const std::string& kind, const std::string& sample, const std::string& encoder,
                      const std::string& hwdec, const std::string& bitrate, int quality, int cuda_device) {
    // the backend's own hardware first, then anything else that may exist
    std::vector<std::string> dec_prefs, enc_prefs;
    if (kind == "cuda") {
        dec_prefs = {"cuda"};
        enc_prefs = {"hevc_nvenc"};
    } else if (kind == "metal") {
        dec_prefs = {"videotoolbox"};
        enc_prefs = {"hevc_videotoolbox"};
    }
    for (auto x : {"cuda", "videotoolbox", "d3d11va", "qsv"}) dec_prefs.push_back(x);
    for (auto x : {"hevc_nvenc", "hevc_videotoolbox", "hevc_qsv", "hevc_amf"}) enc_prefs.push_back(x);

    CodecPlan p;
    if (hwdec == "none") {
        p.hwdec = "";
    } else if (hwdec != "auto") {
        p.hwdec = hwdec;
    } else {
        for (const auto& h : dec_prefs)
            if (hw::decoder_works(h, sample, cuda_device)) {
                p.hwdec = h;
                break;
            }
    }
    if (encoder == "auto") {
        p.encoder = "libx265";
        for (const auto& e : enc_prefs)
            if (hw::encoder_works(e)) {
                p.encoder = e;
                break;
            }
    } else {
        p.encoder = encoder;
    }

    const int64_t rate = parse_rate(bitrate.empty() ? "170M" : bitrate);
    p.bit_rate = rate;
    if (p.encoder == "hevc_nvenc") {
        p.options = {{"preset", "p5"}, {"tune", "hq"}, {"profile", "main10"}, {"rc", "vbr"}};
        if (cuda_device > 0) p.options["gpu"] = std::to_string(cuda_device);
        if (quality >= 0) {
            p.options["cq"] = std::to_string(quality);
            p.bit_rate = 0;
        } else {
            p.options["maxrate"] = std::to_string(static_cast<int64_t>(rate * 1.5));
        }
    } else if (p.encoder == "hevc_videotoolbox") {
        p.options = {{"profile", "main10"}, {"allow_sw", "1"}};
        if (quality >= 0) {
            p.options["q:v"] = std::to_string(std::clamp(100 - quality, 1, 100));
            p.bit_rate = 0;
        }
    } else if (p.encoder == "libx265") {
        p.options = {{"preset", "medium"}, {"profile", "main10"}};
        if (quality >= 0) {
            p.options["crf"] = std::to_string(quality);
            p.bit_rate = 0;
        }
    }
    return p;
}

}  // namespace osv
