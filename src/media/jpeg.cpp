#include "media/jpeg.hpp"

extern "C" {
#include <libswscale/swscale.h>
}

#include <fstream>
#include <stdexcept>

#include "media/ffmpeg_util.hpp"

namespace osv {

void write_jpeg(const AVFrame* src, const std::string& path) {
    const auto sf = static_cast<AVPixelFormat>(src->format);
    av::FramePtr j(av_frame_alloc());
    j->format = AV_PIX_FMT_YUVJ420P;
    j->width = src->width;
    j->height = src->height;
    av::check(av_frame_get_buffer(j.get(), 64), "alloc");
    SwsContext* sws = sws_getContext(src->width, src->height, sf, j->width, j->height, AV_PIX_FMT_YUVJ420P,
                                     SWS_BILINEAR, nullptr, nullptr, nullptr);
    if (!sws) throw std::runtime_error("cannot convert frame for JPEG");
    const int* cs = sws_getCoefficients(SWS_CS_ITU709);
    sws_setColorspaceDetails(sws, cs, 0 /* limited in */, cs, 1 /* full out */, 0, 1 << 16, 1 << 16);
    sws_scale(sws, src->data, src->linesize, 0, src->height, j->data, j->linesize);
    sws_freeContext(sws);

    const AVCodec* c = avcodec_find_encoder(AV_CODEC_ID_MJPEG);
    if (!c) throw std::runtime_error("no JPEG encoder");
    av::CodecPtr ctx(avcodec_alloc_context3(c));
    ctx->width = j->width;
    ctx->height = j->height;
    ctx->pix_fmt = AV_PIX_FMT_YUVJ420P;
    ctx->time_base = {1, 1};
    ctx->flags |= AV_CODEC_FLAG_QSCALE;
    ctx->global_quality = 2 * FF_QP2LAMBDA;  // q=2: high quality
    av::check(avcodec_open2(ctx.get(), c, nullptr), "open JPEG encoder");
    j->pts = 0;
    j->quality = ctx->global_quality;
    av::check(avcodec_send_frame(ctx.get(), j.get()), "encode JPEG");
    avcodec_send_frame(ctx.get(), nullptr);
    av::PacketPtr pkt(av_packet_alloc());
    std::ofstream out(path, std::ios::binary);
    while (avcodec_receive_packet(ctx.get(), pkt.get()) >= 0) {
        out.write(reinterpret_cast<const char*>(pkt->data), pkt->size);
        av_packet_unref(pkt.get());
    }
    if (!out) throw std::runtime_error("cannot write " + path);
}

}  // namespace osv
