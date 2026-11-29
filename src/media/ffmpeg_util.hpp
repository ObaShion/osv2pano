// Small RAII wrappers and helpers around the FFmpeg C API (internal to src/media).
#pragma once

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
}

#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

namespace osv::av {

inline std::string err_str(int e) {
    char buf[AV_ERROR_MAX_STRING_SIZE] = {0};
    av_strerror(e, buf, sizeof(buf));
    return buf;
}

// throw on a negative FFmpeg return code
inline void check(int e, const std::string& what) {
    if (e < 0) throw std::runtime_error(what + ": " + err_str(e));
}

struct FormatCloser {
    void operator()(AVFormatContext* c) const {
        if (c) avformat_close_input(&c);
    }
};
using FormatPtr = std::unique_ptr<AVFormatContext, FormatCloser>;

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

// owning AVBufferRef (hw device / frames contexts)
struct BufferRef {
    AVBufferRef* r = nullptr;
    BufferRef() = default;
    explicit BufferRef(AVBufferRef* x) : r(x) {}
    BufferRef(const BufferRef&) = delete;
    BufferRef& operator=(const BufferRef&) = delete;
    ~BufferRef() { av_buffer_unref(&r); }
};

inline FormatPtr open_input(const std::string& path) {
    AVFormatContext* c = nullptr;
    check(avformat_open_input(&c, path.c_str(), nullptr, nullptr), "cannot open " + path);
    FormatPtr p(c);
    check(avformat_find_stream_info(c, nullptr), "cannot read " + path);
    return p;
}

// video streams in file order, cover art excluded
inline std::vector<int> video_streams(const AVFormatContext* c) {
    std::vector<int> v;
    for (unsigned i = 0; i < c->nb_streams; ++i) {
        const AVStream* s = c->streams[i];
        if (s->codecpar->codec_type == AVMEDIA_TYPE_VIDEO && !(s->disposition & AV_DISPOSITION_ATTACHED_PIC))
            v.push_back(static_cast<int>(i));
    }
    return v;
}

inline int first_stream(const AVFormatContext* c, AVMediaType type) {
    for (unsigned i = 0; i < c->nb_streams; ++i)
        if (c->streams[i]->codecpar->codec_type == type) return static_cast<int>(i);
    return -1;
}

// silence FFmpeg while probing codecs / devices that may not exist
class QuietLog {
public:
    QuietLog() : prev_(av_log_get_level()) { av_log_set_level(AV_LOG_QUIET); }
    ~QuietLog() { av_log_set_level(prev_); }
    QuietLog(const QuietLog&) = delete;
    QuietLog& operator=(const QuietLog&) = delete;

private:
    int prev_;
};

}  // namespace osv::av
