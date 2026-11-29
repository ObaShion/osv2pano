#include "media.hpp"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/hwcontext.h>
#include <libavutil/imgutils.h>
#include <libavutil/opt.h>
#include <libavutil/pixdesc.h>
#include <libswscale/swscale.h>
}

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <cstdio>
#include <deque>
#include <exception>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <vector>

namespace osv {

// ================================================================ helpers
namespace {

std::string av_err(int e) {
    char buf[AV_ERROR_MAX_STRING_SIZE] = {0};
    av_strerror(e, buf, sizeof(buf));
    return buf;
}

void check(int e, const std::string& what) {
    if (e < 0) throw std::runtime_error(what + ": " + av_err(e));
}

struct FmtCloser {
    void operator()(AVFormatContext* c) const {
        if (c) avformat_close_input(&c);
    }
};
using FmtPtr = std::unique_ptr<AVFormatContext, FmtCloser>;

struct CodecCloser {
    void operator()(AVCodecContext* c) const { avcodec_free_context(&c); }
};
using CodecPtr = std::unique_ptr<AVCodecContext, CodecCloser>;

struct FrameFree {
    void operator()(AVFrame* f) const { av_frame_free(&f); }
};
using FramePtr = std::unique_ptr<AVFrame, FrameFree>;

struct PacketFree {
    void operator()(AVPacket* p) const { av_packet_free(&p); }
};
using PacketPtr = std::unique_ptr<AVPacket, PacketFree>;

struct BufRef {
    AVBufferRef* r = nullptr;
    BufRef() = default;
    explicit BufRef(AVBufferRef* x) : r(x) {}
    BufRef(const BufRef&) = delete;
    BufRef& operator=(const BufRef&) = delete;
    ~BufRef() { av_buffer_unref(&r); }
};

FmtPtr open_input(const std::string& path) {
    AVFormatContext* c = nullptr;
    check(avformat_open_input(&c, path.c_str(), nullptr, nullptr), "cannot open " + path);
    FmtPtr p(c);
    check(avformat_find_stream_info(c, nullptr), "cannot read " + path);
    return p;
}

std::vector<int> video_streams(AVFormatContext* c) {
    std::vector<int> v;
    for (unsigned i = 0; i < c->nb_streams; ++i) {
        AVStream* s = c->streams[i];
        if (s->codecpar->codec_type == AVMEDIA_TYPE_VIDEO && !(s->disposition & AV_DISPOSITION_ATTACHED_PIC))
            v.push_back(static_cast<int>(i));
    }
    return v;
}

int first_stream(AVFormatContext* c, AVMediaType type) {
    for (unsigned i = 0; i < c->nb_streams; ++i)
        if (c->streams[i]->codecpar->codec_type == type) return static_cast<int>(i);
    return -1;
}

template <class T>
class BlockingQueue {
public:
    explicit BlockingQueue(size_t cap) : cap_(cap) {}
    // returns false if the queue was closed
    bool push(T v) {
        std::unique_lock<std::mutex> lk(m_);
        cv_.wait(lk, [&] { return q_.size() < cap_ || closed_; });
        if (closed_) return false;
        q_.push_back(std::move(v));
        cv_.notify_all();
        return true;
    }
    bool pop(T& v) {
        std::unique_lock<std::mutex> lk(m_);
        cv_.wait(lk, [&] { return !q_.empty() || closed_; });
        if (q_.empty()) return false;
        v = std::move(q_.front());
        q_.pop_front();
        cv_.notify_all();
        return true;
    }
    void close() {
        std::lock_guard<std::mutex> lk(m_);
        closed_ = true;
        cv_.notify_all();
    }

private:
    size_t cap_;
    std::deque<T> q_;
    bool closed_ = false;
    std::mutex m_;
    std::condition_variable cv_;
};

AVHWDeviceType hw_type(const std::string& name) {
    if (name.empty()) return AV_HWDEVICE_TYPE_NONE;
    return av_hwdevice_find_type_by_name(name.c_str());
}

AVBufferRef* g_cuda_device = nullptr;  // created by init_cuda_hwdevice, lives until exit
int g_cuda_device_index = -1;

AVBufferRef* create_hw_device(const std::string& name, int cuda_device) {
    AVHWDeviceType t = hw_type(name);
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

AVPixelFormat hw_pix_fmt(const AVCodec* codec, AVHWDeviceType t) {
    for (int i = 0;; ++i) {
        const AVCodecHWConfig* cfg = avcodec_get_hw_config(codec, i);
        if (!cfg) return AV_PIX_FMT_NONE;
        if ((cfg->methods & AV_CODEC_HW_CONFIG_METHOD_HW_DEVICE_CTX) && cfg->device_type == t) return cfg->pix_fmt;
    }
}

struct HwOpaque {
    AVPixelFormat fmt = AV_PIX_FMT_NONE;
    bool allow_sw = true;
};

AVPixelFormat pick_hw_format(AVCodecContext* ctx, const AVPixelFormat* fmts) {
    auto* o = static_cast<HwOpaque*>(ctx->opaque);
    for (const AVPixelFormat* p = fmts; *p != AV_PIX_FMT_NONE; ++p)
        if (*p == o->fmt) return *p;
    if (!o->allow_sw) return AV_PIX_FMT_NONE;
    return avcodec_default_get_format(ctx, fmts);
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

AVPixelFormat encoder_sw_format(const AVCodec* c) {
    auto fmts = encoder_formats(c);
    if (fmts.empty()) return AV_PIX_FMT_P010LE;
    if (std::find(fmts.begin(), fmts.end(), AV_PIX_FMT_P010LE) != fmts.end()) return AV_PIX_FMT_P010LE;
    if (std::find(fmts.begin(), fmts.end(), AV_PIX_FMT_YUV420P10LE) != fmts.end()) return AV_PIX_FMT_YUV420P10LE;
    return AV_PIX_FMT_P010LE;
}

bool encoder_works(const std::string& name) {
    const AVCodec* c = avcodec_find_encoder_by_name(name.c_str());
    if (!c) return false;
    CodecPtr ctx(avcodec_alloc_context3(c));
    ctx->width = 1024;
    ctx->height = 512;
    ctx->pix_fmt = encoder_sw_format(c);
    ctx->time_base = {1, 30};
    ctx->framerate = {30, 1};
    av_log_set_level(AV_LOG_QUIET);
    bool ok = avcodec_open2(ctx.get(), c, nullptr) >= 0;
    if (ok) {
        FramePtr f(av_frame_alloc());
        f->format = ctx->pix_fmt;
        f->width = 1024;
        f->height = 512;
        ok = av_frame_get_buffer(f.get(), 0) >= 0;
        if (ok) {
            for (int p = 0; p < 3 && f->data[p]; ++p)
                std::memset(f->data[p], 0, static_cast<size_t>(f->linesize[p]) * (p ? 256 : 512));
            f->pts = 0;
            ok = avcodec_send_frame(ctx.get(), f.get()) >= 0 && avcodec_send_frame(ctx.get(), nullptr) >= 0;
            PacketPtr pk(av_packet_alloc());
            while (ok && avcodec_receive_packet(ctx.get(), pk.get()) >= 0) av_packet_unref(pk.get());
        }
    }
    av_log_set_level(AV_LOG_ERROR);
    return ok;
}

// ================================================================ decoder
struct Decoded {
    long k = -1;  // output frame index relative to the start; -1 = end of stream
    FramePtr f;
};

class Decoder {
public:
    Decoder(const std::string& path, int index, AVBufferRef* hwdev, const std::string& hwname, bool keep_hw)
        : keep_hw_(keep_hw) {
        fmt_ = open_input(path);
        auto vs = video_streams(fmt_.get());
        if (static_cast<int>(vs.size()) <= index) throw std::runtime_error("missing fisheye video track");
        sidx_ = vs[index];
        AVStream* s = fmt_->streams[sidx_];
        const AVCodec* codec = avcodec_find_decoder(s->codecpar->codec_id);
        if (!codec) throw std::runtime_error("no decoder for the video track");
        ctx_.reset(avcodec_alloc_context3(codec));
        check(avcodec_parameters_to_context(ctx_.get(), s->codecpar), "decoder params");
        ctx_->pkt_timebase = s->time_base;
        if (hwdev) {
            hw_.fmt = hw_pix_fmt(codec, hw_type(hwname));
            if (hw_.fmt != AV_PIX_FMT_NONE) {
                ctx_->hw_device_ctx = av_buffer_ref(hwdev);
                ctx_->opaque = &hw_;
                ctx_->get_format = pick_hw_format;
                ctx_->extra_hw_frames = 12;
            }
        }
        if (!ctx_->hw_device_ctx) ctx_->thread_count = 0;
        check(avcodec_open2(ctx_.get(), codec, nullptr), "open decoder");
        tb_ = s->time_base;
        AVRational fr = s->avg_frame_rate.num ? s->avg_frame_rate : s->r_frame_rate;
        fps_ = fr.num ? av_q2d(fr) : 30.0;
    }

    AVRational time_base() const { return tb_; }
    double fps() const { return fps_; }

    void seek(double t) {
        if (t <= 0) return;
        int64_t ts = static_cast<int64_t>(t / av_q2d(tb_));
        av_seek_frame(fmt_.get(), sidx_, ts, AVSEEK_FLAG_BACKWARD);
        avcodec_flush_buffers(ctx_.get());
    }

    // next decoded frame (software P010 / yuv420p10 unless keep_hw); nullptr at the end
    FramePtr next() {
        PacketPtr pkt(av_packet_alloc());
        FramePtr f(av_frame_alloc());
        for (;;) {
            int e = avcodec_receive_frame(ctx_.get(), f.get());
            if (e >= 0) return finish(std::move(f));
            if (e == AVERROR_EOF) return nullptr;
            if (e != AVERROR(EAGAIN)) check(e, "decode");
            if (eof_) {
                avcodec_send_packet(ctx_.get(), nullptr);
                continue;
            }
            int r = av_read_frame(fmt_.get(), pkt.get());
            if (r == AVERROR_EOF) {
                eof_ = true;
                avcodec_send_packet(ctx_.get(), nullptr);
                continue;
            }
            check(r, "read");
            if (pkt->stream_index == sidx_) {
                int s = avcodec_send_packet(ctx_.get(), pkt.get());
                if (s < 0 && s != AVERROR(EAGAIN) && s != AVERROR_INVALIDDATA) check(s, "decode");
            }
            av_packet_unref(pkt.get());
        }
    }

    double frame_time(const AVFrame* f) const {
        int64_t ts = f->pts != AV_NOPTS_VALUE ? f->pts : f->best_effort_timestamp;
        return ts == AV_NOPTS_VALUE ? 0.0 : ts * av_q2d(tb_);
    }

private:
    FramePtr finish(FramePtr f) {
        if (f->hw_frames_ctx && !keep_hw_) {
            FramePtr sw(av_frame_alloc());
            check(av_hwframe_transfer_data(sw.get(), f.get(), 0), "download frame");
            sw->best_effort_timestamp = f->best_effort_timestamp;
            sw->pts = f->pts;
            f = std::move(sw);
        }
        AVPixelFormat pf = static_cast<AVPixelFormat>(f->format);
        if (f->hw_frames_ctx) {
            auto* fc = reinterpret_cast<AVHWFramesContext*>(f->hw_frames_ctx->data);
            if (fc->sw_format != AV_PIX_FMT_P010LE)
                throw std::runtime_error("unexpected GPU frame format (expected 10-bit P010)");
        } else if (pf != AV_PIX_FMT_P010LE && pf != AV_PIX_FMT_YUV420P10LE) {
            // anything else (e.g. 8-bit sources): convert to P010
            FramePtr c(av_frame_alloc());
            c->format = AV_PIX_FMT_P010LE;
            c->width = f->width;
            c->height = f->height;
            check(av_frame_get_buffer(c.get(), 64), "alloc");
            SwsContext* sws = sws_getContext(f->width, f->height, pf, f->width, f->height, AV_PIX_FMT_P010LE,
                                             SWS_POINT, nullptr, nullptr, nullptr);
            sws_scale(sws, f->data, f->linesize, 0, f->height, c->data, c->linesize);
            sws_freeContext(sws);
            c->best_effort_timestamp = f->best_effort_timestamp;
            c->pts = f->pts;
            f = std::move(c);
        }
        return f;
    }

    FmtPtr fmt_;
    CodecPtr ctx_;
    HwOpaque hw_;
    int sidx_ = -1;
    AVRational tb_{1, 1};
    double fps_ = 30;
    bool eof_ = false;
    bool keep_hw_ = false;
};

bool hwdec_works(const std::string& name, const std::string& path, int cuda_device) {
    av_log_set_level(AV_LOG_QUIET);
    bool ok = false;
    try {
        BufRef dev(create_hw_device(name, cuda_device));
        if (dev.r) {
            FmtPtr fmt = open_input(path);
            auto vs = video_streams(fmt.get());
            if (!vs.empty()) {
                AVStream* s = fmt->streams[vs[0]];
                const AVCodec* codec = avcodec_find_decoder(s->codecpar->codec_id);
                HwOpaque o;
                o.fmt = hw_pix_fmt(codec, hw_type(name));
                o.allow_sw = false;
                if (o.fmt != AV_PIX_FMT_NONE) {
                    CodecPtr ctx(avcodec_alloc_context3(codec));
                    avcodec_parameters_to_context(ctx.get(), s->codecpar);
                    ctx->hw_device_ctx = av_buffer_ref(dev.r);
                    ctx->opaque = &o;
                    ctx->get_format = pick_hw_format;
                    if (avcodec_open2(ctx.get(), codec, nullptr) >= 0) {
                        PacketPtr pkt(av_packet_alloc());
                        FramePtr f(av_frame_alloc());
                        for (int tries = 0; tries < 200 && !ok; ++tries) {
                            if (av_read_frame(fmt.get(), pkt.get()) < 0) break;
                            if (pkt->stream_index == vs[0]) {
                                if (avcodec_send_packet(ctx.get(), pkt.get()) < 0) {
                                    av_packet_unref(pkt.get());
                                    break;
                                }
                                if (avcodec_receive_frame(ctx.get(), f.get()) >= 0) ok = f->hw_frames_ctx != nullptr;
                            }
                            av_packet_unref(pkt.get());
                        }
                    }
                }
            }
        }
    } catch (const std::exception&) {
        ok = false;
    }
    av_log_set_level(AV_LOG_ERROR);
    return ok;
}

// ================================================================ audio copy
class AudioCopier {
public:
    AudioCopier(const std::string& src, AVFormatContext* oc, double start, double duration)
        : oc_(oc), start_(start), end_(duration > 0 ? start + duration : -1) {
        in_ = open_input(src);
        aidx_ = first_stream(in_.get(), AVMEDIA_TYPE_AUDIO);
        if (aidx_ < 0) throw std::runtime_error("no audio");
        AVStream* is = in_->streams[aidx_];
        os_ = avformat_new_stream(oc, nullptr);
        check(avcodec_parameters_copy(os_->codecpar, is->codecpar), "audio params");
        os_->codecpar->codec_tag = 0;
        os_->time_base = is->time_base;
        tb_ = is->time_base;
        if (start > 0) av_seek_frame(in_.get(), aidx_, static_cast<int64_t>(start / av_q2d(tb_)), AVSEEK_FLAG_BACKWARD);
        pkt_.reset(av_packet_alloc());
    }

    // mux audio packets up to output time t_out (seconds); t_out < 0 = everything
    void mux_until(double t_out) {
        while (!finished_) {
            if (!have_) {
                int r = av_read_frame(in_.get(), pkt_.get());
                if (r < 0) {
                    finished_ = true;
                    return;
                }
                if (pkt_->stream_index != aidx_ || pkt_->pts == AV_NOPTS_VALUE || pkt_->size == 0) {
                    av_packet_unref(pkt_.get());
                    continue;
                }
                have_ = true;
            }
            double t = pkt_->pts * av_q2d(tb_);
            if (t < start_ - 1e-3) {
                drop();
                continue;
            }
            if (end_ >= 0 && t >= end_) {
                finished_ = true;
                drop();
                return;
            }
            if (t_out >= 0 && t - start_ > t_out) return;
            if (offset_ == AV_NOPTS_VALUE) offset_ = pkt_->pts;
            pkt_->pts -= offset_;
            pkt_->dts = pkt_->dts == AV_NOPTS_VALUE ? pkt_->pts : pkt_->dts - offset_;
            pkt_->stream_index = os_->index;
            av_packet_rescale_ts(pkt_.get(), tb_, os_->time_base);
            pkt_->pos = -1;
            check(av_interleaved_write_frame(oc_, pkt_.get()), "write audio");
            have_ = false;
        }
    }

private:
    void drop() {
        av_packet_unref(pkt_.get());
        have_ = false;
    }
    AVFormatContext* oc_;
    FmtPtr in_;
    int aidx_ = -1;
    AVStream* os_ = nullptr;
    AVRational tb_{1, 1};
    PacketPtr pkt_;
    bool have_ = false, finished_ = false;
    int64_t offset_ = AV_NOPTS_VALUE;
    double start_, end_;
};

Layout layout_of(AVPixelFormat f) {
    Layout l;
    if (f == AV_PIX_FMT_YUV420P10LE) {
        l.interleaved = false;
        l.shift = 0;
    }
    return l;
}

InPlanes planes_of(const AVFrame* f) {
    InPlanes p;
    p.y = f->data[0];
    p.u = f->data[1];
    p.v = f->data[2] ? f->data[2] : f->data[1];
    p.ly = f->linesize[0];
    p.luv = f->linesize[1];
    p.device = f->hw_frames_ctx != nullptr;
    return p;
}

void write_jpeg(const AVFrame* src, const std::string& path) {
    AVPixelFormat sf = static_cast<AVPixelFormat>(src->format);
    FramePtr j(av_frame_alloc());
    j->format = AV_PIX_FMT_YUVJ420P;
    j->width = src->width;
    j->height = src->height;
    check(av_frame_get_buffer(j.get(), 64), "alloc");
    SwsContext* sws = sws_getContext(src->width, src->height, sf, j->width, j->height, AV_PIX_FMT_YUVJ420P,
                                     SWS_BILINEAR, nullptr, nullptr, nullptr);
    const int* cs = sws_getCoefficients(SWS_CS_ITU709);
    sws_setColorspaceDetails(sws, cs, 0, cs, 1, 0, 1 << 16, 1 << 16);
    sws_scale(sws, src->data, src->linesize, 0, src->height, j->data, j->linesize);
    sws_freeContext(sws);

    const AVCodec* c = avcodec_find_encoder(AV_CODEC_ID_MJPEG);
    if (!c) throw std::runtime_error("no JPEG encoder");
    CodecPtr ctx(avcodec_alloc_context3(c));
    ctx->width = j->width;
    ctx->height = j->height;
    ctx->pix_fmt = AV_PIX_FMT_YUVJ420P;
    ctx->time_base = {1, 1};
    ctx->flags |= AV_CODEC_FLAG_QSCALE;
    ctx->global_quality = 2 * FF_QP2LAMBDA;
    check(avcodec_open2(ctx.get(), c, nullptr), "open JPEG encoder");
    j->pts = 0;
    j->quality = ctx->global_quality;
    check(avcodec_send_frame(ctx.get(), j.get()), "encode JPEG");
    avcodec_send_frame(ctx.get(), nullptr);
    PacketPtr pkt(av_packet_alloc());
    std::ofstream out(path, std::ios::binary);
    while (avcodec_receive_packet(ctx.get(), pkt.get()) >= 0) {
        out.write(reinterpret_cast<const char*>(pkt->data), pkt->size);
        av_packet_unref(pkt.get());
    }
    if (!out) throw std::runtime_error("cannot write " + path);
}

}  // namespace

bool init_cuda_hwdevice(int device) {
    if (g_cuda_device) return g_cuda_device_index == device;
    av_log_set_level(AV_LOG_QUIET);
    g_cuda_device = create_hw_device("cuda", device);
    av_log_set_level(AV_LOG_ERROR);
    g_cuda_device_index = g_cuda_device ? device : -1;
    return g_cuda_device != nullptr;
}

// ================================================================ probing
SourceInfo probe(const std::string& path) {
    FmtPtr c = open_input(path);
    auto vs = video_streams(c.get());
    if (vs.empty()) throw std::runtime_error("no video track");
    AVStream* v = c->streams[vs[0]];
    SourceInfo s;
    s.width = v->codecpar->width;
    s.height = v->codecpar->height;
    AVRational fr = v->avg_frame_rate.num ? v->avg_frame_rate : v->r_frame_rate;
    if (!fr.num) fr = {30, 1};
    s.fps = {fr.num, fr.den};
    s.duration = v->duration > 0 ? v->duration * av_q2d(v->time_base)
                                 : (c->duration > 0 ? c->duration / static_cast<double>(AV_TIME_BASE) : 0.0);
    s.video_streams = static_cast<int>(vs.size());
    s.has_audio = first_stream(c.get(), AVMEDIA_TYPE_AUDIO) >= 0;
    return s;
}

OsvInfo read_osv_info(const std::string& path, int calib_set) {
    FmtPtr c = open_input(path);
    int d = first_stream(c.get(), AVMEDIA_TYPE_DATA);
    if (d < 0) throw std::runtime_error("no metadata track (is this an Osmo 360 .OSV?)");
    std::string data;
    PacketPtr pkt(av_packet_alloc());
    while (data.size() <= 4096 && av_read_frame(c.get(), pkt.get()) >= 0) {
        if (pkt->stream_index == d && pkt->size > 0) data.append(reinterpret_cast<const char*>(pkt->data), pkt->size);
        av_packet_unref(pkt.get());
    }
    return parse_djmd(data, calib_set);
}

std::optional<Attitude> read_attitude(const std::string& path) {
    FmtPtr c = open_input(path);
    int d = first_stream(c.get(), AVMEDIA_TYPE_DATA);
    if (d < 0) return std::nullopt;
    for (unsigned i = 0; i < c->nb_streams; ++i)
        if (static_cast<int>(i) != d) c->streams[i]->discard = AVDISCARD_ALL;
    AVRational tb = c->streams[d]->time_base;
    Attitude att;
    PacketPtr pkt(av_packet_alloc());
    while (av_read_frame(c.get(), pkt.get()) >= 0) {
        if (pkt->stream_index == d && pkt->size > 0 && pkt->pts != AV_NOPTS_VALUE) {
            double q[4];
            if (parse_attitude_packet(std::string(reinterpret_cast<const char*>(pkt->data), pkt->size), q)) {
                att.times.push_back(pkt->pts * av_q2d(tb));
                att.qxyz.push_back({q[0], q[1], q[2]});
                att.qw.push_back(q[3]);
            }
        }
        av_packet_unref(pkt.get());
    }
    if (att.size() < 2) return std::nullopt;
    return att;
}

// ================================================================ codec plan
static int64_t parse_rate(std::string s) {
    if (s.empty()) return 0;
    double mul = 1;
    char last = static_cast<char>(std::toupper(static_cast<unsigned char>(s.back())));
    if (last == 'K') mul = 1e3;
    if (last == 'M') mul = 1e6;
    if (last == 'G') mul = 1e9;
    if (mul != 1) s.pop_back();
    return static_cast<int64_t>(std::stod(s) * mul);
}

CodecPlan plan_codecs(const std::string& kind, const std::string& sample, const std::string& encoder,
                      const std::string& hwdec, const std::string& bitrate, int quality) {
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
            if (hwdec_works(h, sample, 0)) {
                p.hwdec = h;
                break;
            }
    }
    if (encoder == "auto") {
        p.encoder = "libx265";
        for (const auto& e : enc_prefs)
            if (encoder_works(e)) {
                p.encoder = e;
                break;
            }
    } else {
        p.encoder = encoder;
    }

    int64_t rate = parse_rate(bitrate.empty() ? "170M" : bitrate);
    p.bit_rate = rate;
    if (p.encoder == "hevc_nvenc") {
        p.options = {{"preset", "p5"}, {"tune", "hq"}, {"profile", "main10"}, {"rc", "vbr"}};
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

// ================================================================ job
namespace {

struct Shared {
    std::atomic<bool> stop{false};
    std::mutex m;
    std::exception_ptr error;
    void fail(std::exception_ptr e) {
        std::lock_guard<std::mutex> lk(m);
        if (!error) error = e;
        stop = true;
    }
};

// frames from both lenses with the same index
class Pairer {
public:
    Pairer(BlockingQueue<Decoded>& q0, BlockingQueue<Decoded>& q1) : q_{&q0, &q1} {}

    bool next(long& k, FramePtr& f0, FramePtr& f1) {
        for (;;) {
            for (auto it = pend_[0].begin(); it != pend_[0].end(); ++it) {
                auto jt = pend_[1].find(it->first);
                if (jt != pend_[1].end()) {
                    k = it->first;
                    f0 = std::move(it->second);
                    f1 = std::move(jt->second);
                    pend_[0].erase(pend_[0].begin(), std::next(it));
                    pend_[1].erase(pend_[1].begin(), std::next(jt));
                    return true;
                }
            }
            if (done_[0] && done_[1]) return false;
            if (done_[0] || done_[1]) {
                int d = done_[0] ? 0 : 1;
                if (pend_[d].empty() || (!pend_[1 - d].empty() && pend_[1 - d].rbegin()->first > pend_[d].rbegin()->first))
                    return false;
            }
            int i;
            if (done_[0]) i = 1;
            else if (done_[1]) i = 0;
            else {
                long m0 = pend_[0].empty() ? -1 : pend_[0].rbegin()->first;
                long m1 = pend_[1].empty() ? -1 : pend_[1].rbegin()->first;
                i = m1 < m0 ? 1 : 0;
            }
            Decoded d;
            if (!q_[i]->pop(d) || d.k < 0) done_[i] = true;
            else pend_[i][d.k] = std::move(d.f);
        }
    }

private:
    BlockingQueue<Decoded>* q_[2];
    std::map<long, FramePtr> pend_[2];
    bool done_[2] = {false, false};
};

}  // namespace

JobResult run_job(const CodecPlan& plan, const Job& job, const SourceInfo& info, Stitcher& st, Backend& be,
                  int cuda_device) {
    const double src_fps = info.fps.value();
    const Rational out_fps_r = job.fps.num ? job.fps : info.fps;
    const double out_fps = out_fps_r.value();
    const int out_w = st.out_w(), out_h = st.out_h();

    // ---------------------------------------------------- devices
    BufRef hwdev;
    if (!plan.hwdec.empty()) {
        hwdev.r = create_hw_device(plan.hwdec, cuda_device);
        if (!hwdev.r) throw std::runtime_error("cannot open HW decoder device: " + plan.hwdec);
    }
    // zero copy: CUDA kernels read NVDEC frames and write NVENC frames directly
    const bool gpu_in = be.supports_device_frames() && plan.hwdec == "cuda";
    const bool gpu_out = gpu_in && plan.encoder == "hevc_nvenc" && !job.still;

    // ---------------------------------------------------- decoders
    Shared sh;
    BlockingQueue<Decoded> dq0(4), dq1(4);
    BlockingQueue<Decoded>* dqs[2] = {&dq0, &dq1};
    std::vector<std::thread> decs;
    for (int i = 0; i < 2; ++i) {
        decs.emplace_back([&, i] {
            try {
                Decoder dec(job.src, i, hwdev.r, plan.hwdec, gpu_in);
                double fps = dec.fps();
                double start = job.start;
                double end = job.duration > 0 ? start + job.duration : -1;
                dec.seek(start);
                while (!sh.stop) {
                    FramePtr f = dec.next();
                    if (!f) break;
                    double t = dec.frame_time(f.get());
                    if (t < start - 0.5 / fps) continue;
                    if (end >= 0 && t >= end - 0.5 / fps) break;
                    Decoded d;
                    d.k = std::lround((t - start) * fps);
                    d.f = std::move(f);
                    if (!dqs[i]->push(std::move(d))) break;
                    if (job.still) break;
                }
            } catch (...) {
                sh.fail(std::current_exception());
            }
            dqs[i]->push(Decoded{});
        });
    }

    // ---------------------------------------------------- encoder / output frames
    const AVCodec* enc_codec = nullptr;
    AVPixelFormat out_sw = AV_PIX_FMT_P010LE;
    if (!job.still) {
        enc_codec = avcodec_find_encoder_by_name(plan.encoder.c_str());
        if (!enc_codec) throw std::runtime_error("encoder not found: " + plan.encoder);
        out_sw = gpu_out ? AV_PIX_FMT_P010LE : encoder_sw_format(enc_codec);
    }
    BufRef enc_frames;
    if (gpu_out) {
        enc_frames.r = av_hwframe_ctx_alloc(hwdev.r);
        auto* fc = reinterpret_cast<AVHWFramesContext*>(enc_frames.r->data);
        fc->format = AV_PIX_FMT_CUDA;
        fc->sw_format = AV_PIX_FMT_P010LE;
        fc->width = out_w;
        fc->height = out_h;
        fc->initial_pool_size = 0;
        check(av_hwframe_ctx_init(enc_frames.r), "GPU frame pool");
    }
    // pooled CPU output frames
    const int align = 64;
    int ly_out = 0, luv_out = 0;
    const bool planar_out = out_sw == AV_PIX_FMT_YUV420P10LE;
    ly_out = (out_w * 2 + align - 1) / align * align;
    luv_out = planar_out ? ((out_w + align - 1) / align * align) : ly_out;
    AVBufferPool* pool_y = av_buffer_pool_init(static_cast<size_t>(ly_out) * out_h + align, nullptr);
    AVBufferPool* pool_c = av_buffer_pool_init(static_cast<size_t>(luv_out) * (out_h / 2) + align, nullptr);
    std::unique_ptr<AVBufferPool, void (*)(AVBufferPool*)> pyg(pool_y, [](AVBufferPool* p) { av_buffer_pool_uninit(&p); });
    std::unique_ptr<AVBufferPool, void (*)(AVBufferPool*)> pcg(pool_c, [](AVBufferPool* p) { av_buffer_pool_uninit(&p); });

    auto new_out_frame = [&]() -> FramePtr {
        FramePtr f(av_frame_alloc());
        if (gpu_out) {
            check(av_hwframe_get_buffer(enc_frames.r, f.get(), 0), "GPU frame");
            return f;
        }
        f->format = out_sw;
        f->width = out_w;
        f->height = out_h;
        f->buf[0] = av_buffer_pool_get(pool_y);
        f->buf[1] = av_buffer_pool_get(pool_c);
        if (!f->buf[0] || !f->buf[1]) throw std::runtime_error("out of memory");
        f->data[0] = f->buf[0]->data;
        f->data[1] = f->buf[1]->data;
        f->linesize[0] = ly_out;
        f->linesize[1] = luv_out;
        if (planar_out) {
            f->buf[2] = av_buffer_pool_get(pool_c);
            if (!f->buf[2]) throw std::runtime_error("out of memory");
            f->data[2] = f->buf[2]->data;
            f->linesize[2] = luv_out;
        }
        return f;
    };

    BlockingQueue<FramePtr> eq(3);
    std::thread enc_thread;
    if (!job.still) {
        enc_thread = std::thread([&] {
            AVFormatContext* oc = nullptr;
            CodecPtr ctx;
            bool header = false;
            try {
                check(avformat_alloc_output_context2(&oc, nullptr, "mp4", job.dst.c_str()), "output");
                ctx.reset(avcodec_alloc_context3(enc_codec));
                ctx->width = out_w;
                ctx->height = out_h;
                ctx->time_base = {out_fps_r.den, out_fps_r.num};
                ctx->framerate = {out_fps_r.num, out_fps_r.den};
                ctx->color_primaries = AVCOL_PRI_BT709;
                ctx->color_trc = AVCOL_TRC_BT709;
                ctx->colorspace = AVCOL_SPC_BT709;
                ctx->color_range = AVCOL_RANGE_MPEG;
                if (plan.bit_rate > 0) ctx->bit_rate = plan.bit_rate;
                if (gpu_out) {
                    ctx->pix_fmt = AV_PIX_FMT_CUDA;
                    ctx->hw_frames_ctx = av_buffer_ref(enc_frames.r);
                } else {
                    ctx->pix_fmt = out_sw;
                }
                if (oc->oformat->flags & AVFMT_GLOBALHEADER) ctx->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
                AVDictionary* opts = nullptr;
                for (const auto& kv : plan.options) av_dict_set(&opts, kv.first.c_str(), kv.second.c_str(), 0);
                int e = avcodec_open2(ctx.get(), enc_codec, &opts);
                av_dict_free(&opts);
                check(e, "open encoder " + plan.encoder);
                AVStream* vs = avformat_new_stream(oc, nullptr);
                check(avcodec_parameters_from_context(vs->codecpar, ctx.get()), "stream params");
                vs->codecpar->codec_tag = MKTAG('h', 'v', 'c', '1');  // plays on Apple devices
                vs->time_base = ctx->time_base;
                vs->avg_frame_rate = ctx->framerate;

                std::unique_ptr<AudioCopier> audio;
                if (info.has_audio) audio = std::make_unique<AudioCopier>(job.src, oc, job.start, job.duration);
                if (!(oc->oformat->flags & AVFMT_NOFILE)) check(avio_open(&oc->pb, job.dst.c_str(), AVIO_FLAG_WRITE), "create " + job.dst);
                check(avformat_write_header(oc, nullptr), "write header");
                header = true;

                PacketPtr pkt(av_packet_alloc());
                auto drain = [&] {
                    for (;;) {
                        int r = avcodec_receive_packet(ctx.get(), pkt.get());
                        if (r == AVERROR(EAGAIN) || r == AVERROR_EOF) return;
                        check(r, "encode");
                        av_packet_rescale_ts(pkt.get(), ctx->time_base, vs->time_base);
                        pkt->stream_index = vs->index;
                        check(av_interleaved_write_frame(oc, pkt.get()), "write video");
                    }
                };
                FramePtr f;
                while (eq.pop(f)) {
                    if (!f) break;
                    if (audio) audio->mux_until(f->pts / out_fps + 0.5);
                    check(avcodec_send_frame(ctx.get(), f.get()), "encode");
                    f.reset();
                    drain();
                }
                check(avcodec_send_frame(ctx.get(), nullptr), "flush encoder");
                drain();
                if (audio) audio->mux_until(-1);
                check(av_write_trailer(oc), "finish file");
            } catch (...) {
                sh.fail(std::current_exception());
                eq.close();
            }
            if (oc) {
                if (!(oc->oformat->flags & AVFMT_NOFILE) && oc->pb) avio_closep(&oc->pb);
                avformat_free_context(oc);
            }
            (void)header;
        });
    }

    // ---------------------------------------------------- main loop
    const long total = job.still ? 1
                                 : std::lround((job.duration > 0 ? job.duration : std::max(0.0, info.duration - job.start)) *
                                               out_fps);
    const double step = src_fps / out_fps;
    double next_out = 0;
    long n_out = 0;
    auto t0 = std::chrono::steady_clock::now();
    auto last = t0;
    std::vector<float> sums(OSV_NPHI * 5);
    Pairer pairer(dq0, dq1);
    bool began = false;
    try {
        long k;
        FramePtr f0, f1;
        while (!sh.stop && pairer.next(k, f0, f1)) {
            if (k + 1e-6 < next_out) continue;
            next_out += step;
            if (job.rotation) st.set_rotation((*job.rotation)(job.start + k / src_fps));

            FramePtr out = job.still ? FramePtr(av_frame_alloc()) : new_out_frame();
            if (job.still) {
                out->format = AV_PIX_FMT_P010LE;
                out->width = out_w;
                out->height = out_h;
                check(av_frame_get_buffer(out.get(), align), "alloc");
            }
            InPlanes in[2] = {planes_of(f0.get()), planes_of(f1.get())};
            AVPixelFormat in_fmt = f0->hw_frames_ctx ? AV_PIX_FMT_P010LE : static_cast<AVPixelFormat>(f0->format);
            AVPixelFormat o_fmt = out->hw_frames_ctx ? AV_PIX_FMT_P010LE : static_cast<AVPixelFormat>(out->format);
            st.set_layouts(layout_of(in_fmt), in[0].ly, in[0].luv, in[1].ly, in[1].luv, layout_of(o_fmt),
                           out->linesize[0], out->linesize[1]);
            if (!began) {
                be.begin_clip(st);
                began = true;
            }
            be.set_inputs(st, in);
            if (st.adaptive()) {
                be.measure(st, sums.data());
                st.update_seam(sums.data());
            }
            OutPlanes op;
            op.y = out->data[0];
            op.u = out->data[1];
            op.v = out->data[2] ? out->data[2] : out->data[1];
            op.ly = out->linesize[0];
            op.luv = out->linesize[1];
            op.device = out->hw_frames_ctx != nullptr;
            be.stitch(st, op);
            f0.reset();
            f1.reset();

            if (job.still) {
                if (const char* dump = std::getenv("OSV2PANO_DUMP_RAW")) {  // debugging: raw P010 planes
                    std::ofstream rf(dump, std::ios::binary);
                    for (int r = 0; r < out_h; ++r)
                        rf.write(reinterpret_cast<const char*>(out->data[0] + static_cast<size_t>(r) * out->linesize[0]), out_w * 2);
                    for (int r = 0; r < out_h / 2; ++r)
                        rf.write(reinterpret_cast<const char*>(out->data[1] + static_cast<size_t>(r) * out->linesize[1]), out_w * 2);
                }
                write_jpeg(out.get(), job.dst);
                ++n_out;
                break;
            }
            out->pts = n_out;
            out->color_primaries = AVCOL_PRI_BT709;
            out->color_trc = AVCOL_TRC_BT709;
            out->colorspace = AVCOL_SPC_BT709;
            out->color_range = AVCOL_RANGE_MPEG;
            if (!eq.push(std::move(out))) break;
            ++n_out;

            auto now = std::chrono::steady_clock::now();
            if (!job.quiet && std::chrono::duration<double>(now - last).count() > 1.0) {
                last = now;
                double el = std::chrono::duration<double>(now - t0).count();
                double rate = n_out / el;
                double eta = rate > 0 ? (total - n_out) / rate : 0;
                std::fprintf(stderr, "\r  %ld/%ld frames  %5.1f fps  ETA %5.0fs ", n_out, total, rate, eta);
                std::fflush(stderr);
            }
        }
    } catch (...) {
        sh.fail(std::current_exception());
    }
    sh.stop = true;
    eq.push(FramePtr());  // end of stream for the encoder
    if (enc_thread.joinable()) enc_thread.join();
    dq0.close();
    dq1.close();
    for (auto& t : decs) t.join();

    double elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    if (!job.quiet && !job.still)
        std::fprintf(stderr, "\r  %ld/%ld frames  %5.1f fps  %.0fs          \n", n_out, total,
                     n_out / std::max(elapsed, 1e-9), elapsed);
    if (sh.error) std::rethrow_exception(sh.error);
    if (n_out == 0) throw std::runtime_error("could not decode any frame");
    return {n_out, elapsed, n_out / std::max(elapsed, 1e-9)};
}

}  // namespace osv
