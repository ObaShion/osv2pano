#include "media/audio_copy.hpp"

#include <stdexcept>

namespace osv {

AudioCopier::AudioCopier(const std::string& src, AVFormatContext* oc, double start, double duration)
    : oc_(oc), start_(start), end_(duration > 0 ? start + duration : -1) {
    in_ = av::open_input(src);
    aidx_ = av::first_stream(in_.get(), AVMEDIA_TYPE_AUDIO);
    if (aidx_ < 0) throw std::runtime_error("no audio");
    for (unsigned i = 0; i < in_->nb_streams; ++i)
        if (static_cast<int>(i) != aidx_) in_->streams[i]->discard = AVDISCARD_ALL;
    const AVStream* is = in_->streams[aidx_];
    os_ = avformat_new_stream(oc, nullptr);
    av::check(avcodec_parameters_copy(os_->codecpar, is->codecpar), "audio params");
    os_->codecpar->codec_tag = 0;
    os_->time_base = is->time_base;
    tb_ = is->time_base;
    if (start > 0) av_seek_frame(in_.get(), aidx_, static_cast<int64_t>(start / av_q2d(tb_)), AVSEEK_FLAG_BACKWARD);
    pkt_.reset(av_packet_alloc());
}

void AudioCopier::mux_until(double t_out) {
    while (!finished_) {
        if (!have_) {
            if (av_read_frame(in_.get(), pkt_.get()) < 0) {
                finished_ = true;
                return;
            }
            if (pkt_->stream_index != aidx_ || pkt_->pts == AV_NOPTS_VALUE || pkt_->size == 0) {
                av_packet_unref(pkt_.get());
                continue;
            }
            have_ = true;
        }
        const double t = pkt_->pts * av_q2d(tb_);
        if (t < start_ - 1e-3) {
            drop();
            continue;
        }
        if (end_ >= 0 && t >= end_) {
            finished_ = true;
            drop();
            return;
        }
        if (t_out >= 0 && t - start_ > t_out) return;  // keep it for the next call
        if (offset_ == AV_NOPTS_VALUE) offset_ = pkt_->pts;
        pkt_->pts -= offset_;
        pkt_->dts = pkt_->dts == AV_NOPTS_VALUE ? pkt_->pts : pkt_->dts - offset_;
        pkt_->stream_index = os_->index;
        av_packet_rescale_ts(pkt_.get(), tb_, os_->time_base);
        pkt_->pos = -1;
        av::check(av_interleaved_write_frame(oc_, pkt_.get()), "write audio");
        have_ = false;
    }
}

void AudioCopier::drop() {
    av_packet_unref(pkt_.get());
    have_ = false;
}

}  // namespace osv
