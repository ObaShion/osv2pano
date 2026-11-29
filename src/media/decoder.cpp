#include "media/decoder.hpp"

extern "C" {
#include <libavutil/hwcontext.h>
#include <libswscale/swscale.h>
}

#include <stdexcept>

namespace osv {

Decoder::Decoder(const std::string& path, int index, AVBufferRef* hwdev, const std::string& hw_name,
                 bool keep_on_device)
    : keep_on_device_(keep_on_device) {
    fmt_ = av::open_input(path);
    auto vs = av::video_streams(fmt_.get());
    if (static_cast<int>(vs.size()) <= index) throw std::runtime_error("missing fisheye video track");
    sidx_ = vs[index];
    const AVStream* s = fmt_->streams[sidx_];
    const AVCodec* codec = avcodec_find_decoder(s->codecpar->codec_id);
    if (!codec) throw std::runtime_error("no decoder for the video track");
    ctx_.reset(avcodec_alloc_context3(codec));
    av::check(avcodec_parameters_to_context(ctx_.get(), s->codecpar), "decoder params");
    ctx_->pkt_timebase = s->time_base;
    if (hwdev) {
        hw_.fmt = hw::device_pix_fmt(codec, hw_name);
        if (hw_.fmt != AV_PIX_FMT_NONE) {
            ctx_->hw_device_ctx = av_buffer_ref(hwdev);
            ctx_->opaque = &hw_;
            ctx_->get_format = hw::pick_format;
            ctx_->extra_hw_frames = 12;  // frames held in the queues downstream
        }
    }
    if (!ctx_->hw_device_ctx) ctx_->thread_count = 0;  // all cores for software decoding
    av::check(avcodec_open2(ctx_.get(), codec, nullptr), "open decoder");
    tb_ = s->time_base;
    AVRational fr = s->avg_frame_rate.num ? s->avg_frame_rate : s->r_frame_rate;
    fps_ = fr.num ? av_q2d(fr) : 30.0;
}

void Decoder::seek(double t) {
    if (t <= 0) return;
    av_seek_frame(fmt_.get(), sidx_, static_cast<int64_t>(t / av_q2d(tb_)), AVSEEK_FLAG_BACKWARD);
    avcodec_flush_buffers(ctx_.get());
}

av::FramePtr Decoder::next() {
    av::PacketPtr pkt(av_packet_alloc());
    av::FramePtr f(av_frame_alloc());
    for (;;) {
        int e = avcodec_receive_frame(ctx_.get(), f.get());
        if (e >= 0) return finish(std::move(f));
        if (e == AVERROR_EOF) return nullptr;
        if (e != AVERROR(EAGAIN)) av::check(e, "decode");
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
        av::check(r, "read");
        if (pkt->stream_index == sidx_) {
            int s = avcodec_send_packet(ctx_.get(), pkt.get());
            if (s < 0 && s != AVERROR(EAGAIN) && s != AVERROR_INVALIDDATA) av::check(s, "decode");
        }
        av_packet_unref(pkt.get());
    }
}

double Decoder::frame_time(const AVFrame* f) const {
    int64_t ts = f->pts != AV_NOPTS_VALUE ? f->pts : f->best_effort_timestamp;
    return ts == AV_NOPTS_VALUE ? 0.0 : ts * av_q2d(tb_);
}

av::FramePtr Decoder::finish(av::FramePtr f) {
    if (f->hw_frames_ctx && !keep_on_device_) {
        av::FramePtr sw(av_frame_alloc());
        av::check(av_hwframe_transfer_data(sw.get(), f.get(), 0), "download frame");
        sw->best_effort_timestamp = f->best_effort_timestamp;
        sw->pts = f->pts;
        f = std::move(sw);
    }
    const auto pf = static_cast<AVPixelFormat>(f->format);
    if (f->hw_frames_ctx) {
        auto* fc = reinterpret_cast<AVHWFramesContext*>(f->hw_frames_ctx->data);
        if (fc->sw_format != AV_PIX_FMT_P010LE) throw std::runtime_error("unexpected GPU frame format (expected 10-bit P010)");
    } else if (pf != AV_PIX_FMT_P010LE && pf != AV_PIX_FMT_YUV420P10LE) {
        // anything else (e.g. 8-bit sources): convert to P010
        av::FramePtr c(av_frame_alloc());
        c->format = AV_PIX_FMT_P010LE;
        c->width = f->width;
        c->height = f->height;
        av::check(av_frame_get_buffer(c.get(), 64), "alloc");
        SwsContext* sws = sws_getContext(f->width, f->height, pf, f->width, f->height, AV_PIX_FMT_P010LE, SWS_POINT,
                                         nullptr, nullptr, nullptr);
        if (!sws) throw std::runtime_error("unsupported source pixel format");
        sws_scale(sws, f->data, f->linesize, 0, f->height, c->data, c->linesize);
        sws_freeContext(sws);
        c->best_effort_timestamp = f->best_effort_timestamp;
        c->pts = f->pts;
        f = std::move(c);
    }
    return f;
}

}  // namespace osv
