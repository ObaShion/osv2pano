// Spherical V1 (360°) metadata injection into an MP4.
extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
}

#include <filesystem>
#include <fstream>
#include <iterator>

#include "media/spherical.hpp"

#include "test_common.hpp"

using namespace osv;
using namespace osv::test;

static bool write_tiny_mp4(const std::string& path) {
    AVFormatContext* oc = nullptr;
    if (avformat_alloc_output_context2(&oc, nullptr, "mp4", path.c_str()) < 0) return false;
    const AVCodec* c = avcodec_find_encoder(AV_CODEC_ID_MPEG4);
    if (!c) return false;
    AVCodecContext* ctx = avcodec_alloc_context3(c);
    ctx->width = 64;
    ctx->height = 32;
    ctx->pix_fmt = AV_PIX_FMT_YUV420P;
    ctx->time_base = {1, 30};
    if (oc->oformat->flags & AVFMT_GLOBALHEADER) ctx->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
    if (avcodec_open2(ctx, c, nullptr) < 0) return false;
    AVStream* s = avformat_new_stream(oc, nullptr);
    avcodec_parameters_from_context(s->codecpar, ctx);
    s->time_base = ctx->time_base;
    if (avio_open(&oc->pb, path.c_str(), AVIO_FLAG_WRITE) < 0) return false;
    if (avformat_write_header(oc, nullptr) < 0) return false;
    AVFrame* f = av_frame_alloc();
    f->format = ctx->pix_fmt;
    f->width = 64;
    f->height = 32;
    av_frame_get_buffer(f, 0);
    AVPacket* pkt = av_packet_alloc();
    for (int i = 0; i <= 5; ++i) {
        if (i < 5) {
            av_frame_make_writable(f);
            for (int p = 0; p < 3; ++p) std::memset(f->data[p], i * 40, size_t(f->linesize[p]) * (p ? 16 : 32));
            f->pts = i;
        }
        avcodec_send_frame(ctx, i < 5 ? f : nullptr);
        while (avcodec_receive_packet(ctx, pkt) >= 0) {
            av_packet_rescale_ts(pkt, ctx->time_base, s->time_base);
            pkt->stream_index = 0;
            av_interleaved_write_frame(oc, pkt);
        }
    }
    av_write_trailer(oc);
    avio_closep(&oc->pb);
    avformat_free_context(oc);
    av_packet_free(&pkt);
    av_frame_free(&f);
    avcodec_free_context(&ctx);
    return true;
}

static size_t count_in_file(const std::string& path, const std::string& needle) {
    std::ifstream f(path, std::ios::binary);
    std::string data((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    size_t n = 0;
    for (size_t p = data.find(needle); p != std::string::npos; p = data.find(needle, p + 1)) ++n;
    return n;
}

TEST(inject_spherical_tag) {
    std::string path = (std::filesystem::temp_directory_path() / "osv2pano_test_spherical.mp4").u8string();
    CHECK(write_tiny_mp4(path));
    CHECK(count_in_file(path, "GSpherical:ProjectionType") == 0);
    CHECK(inject_spherical(path));
    CHECK(count_in_file(path, "<GSpherical:ProjectionType>equirectangular") == 1);
    CHECK(inject_spherical(path));  // idempotent
    CHECK(count_in_file(path, "<GSpherical:ProjectionType>equirectangular") == 1);
    // still a readable file with all frames
    AVFormatContext* ic = nullptr;
    CHECK(avformat_open_input(&ic, path.c_str(), nullptr, nullptr) >= 0);
    if (ic) {
        CHECK(avformat_find_stream_info(ic, nullptr) >= 0);
        AVPacket* pkt = av_packet_alloc();
        int n = 0;
        while (av_read_frame(ic, pkt) >= 0) {
            ++n;
            av_packet_unref(pkt);
        }
        CHECK(n == 5);
        av_packet_free(&pkt);
        avformat_close_input(&ic);
    }
    std::filesystem::remove(path);
}

