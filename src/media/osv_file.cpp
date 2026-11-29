#include "media/osv_file.hpp"

#include <stdexcept>

#include "media/ffmpeg_util.hpp"

namespace osv {

SourceInfo probe(const std::string& path) {
    av::FormatPtr c = av::open_input(path);
    auto vs = av::video_streams(c.get());
    if (vs.empty()) throw std::runtime_error("no video track");
    const AVStream* v = c->streams[vs[0]];
    SourceInfo s;
    s.width = v->codecpar->width;
    s.height = v->codecpar->height;
    AVRational fr = v->avg_frame_rate.num ? v->avg_frame_rate : v->r_frame_rate;
    if (!fr.num) fr = {30, 1};
    s.fps = {fr.num, fr.den};
    s.duration = v->duration > 0 ? v->duration * av_q2d(v->time_base)
                                 : (c->duration > 0 ? c->duration / static_cast<double>(AV_TIME_BASE) : 0.0);
    s.video_streams = static_cast<int>(vs.size());
    s.has_audio = av::first_stream(c.get(), AVMEDIA_TYPE_AUDIO) >= 0;
    return s;
}

OsvInfo read_osv_info(const std::string& path, int calib_set) {
    av::FormatPtr c = av::open_input(path);
    int d = av::first_stream(c.get(), AVMEDIA_TYPE_DATA);
    if (d < 0) throw std::runtime_error("no metadata track (is this an Osmo 360 .OSV?)");
    // the calibration is in the first packet(s) of the djmd track
    std::string data;
    av::PacketPtr pkt(av_packet_alloc());
    while (data.size() <= 4096 && av_read_frame(c.get(), pkt.get()) >= 0) {
        if (pkt->stream_index == d && pkt->size > 0) data.append(reinterpret_cast<const char*>(pkt->data), pkt->size);
        av_packet_unref(pkt.get());
    }
    return parse_djmd(data, calib_set);
}

std::optional<Attitude> read_attitude(const std::string& path) {
    av::FormatPtr c = av::open_input(path);
    int d = av::first_stream(c.get(), AVMEDIA_TYPE_DATA);
    if (d < 0) return std::nullopt;
    for (unsigned i = 0; i < c->nb_streams; ++i)
        if (static_cast<int>(i) != d) c->streams[i]->discard = AVDISCARD_ALL;
    const AVRational tb = c->streams[d]->time_base;
    Attitude att;
    av::PacketPtr pkt(av_packet_alloc());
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

}  // namespace osv
