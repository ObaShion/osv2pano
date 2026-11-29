// Copies the source audio track into the output file without re-encoding, trimmed to the job.
#pragma once

#include <string>

#include "media/ffmpeg_util.hpp"

namespace osv {

class AudioCopier {
public:
    // adds an audio stream to `out` (before avformat_write_header); throws if the source has no audio
    AudioCopier(const std::string& src, AVFormatContext* out, double start, double duration);

    // mux audio packets up to output time t_out [s]; t_out < 0 = everything that is left
    void mux_until(double t_out);

private:
    void drop();

    AVFormatContext* oc_;
    av::FormatPtr in_;
    int aidx_ = -1;
    AVStream* os_ = nullptr;
    AVRational tb_{1, 1};
    av::PacketPtr pkt_;
    bool have_ = false, finished_ = false;
    int64_t offset_ = AV_NOPTS_VALUE;
    double start_, end_;
};

}  // namespace osv
