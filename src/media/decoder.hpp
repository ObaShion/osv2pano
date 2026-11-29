// Decodes one fisheye video track of an .OSV (optionally on the GPU).
#pragma once

#include <string>

#include "media/ffmpeg_util.hpp"
#include "media/hwaccel.hpp"

namespace osv {

class Decoder {
public:
    // index: which video track (0 / 1 = the two lenses).
    // hwdev: FFmpeg hw device or nullptr for software decoding.
    // keep_on_device: return GPU frames as they are instead of downloading them.
    Decoder(const std::string& path, int index, AVBufferRef* hwdev, const std::string& hw_name, bool keep_on_device);

    AVRational time_base() const { return tb_; }
    double fps() const { return fps_; }

    // seek to the keyframe at or before t seconds
    void seek(double t);

    // next frame as P010 (GPU) or P010 / yuv420p10 (CPU); nullptr at the end of the stream
    av::FramePtr next();

    // presentation time of a frame [s]
    double frame_time(const AVFrame* f) const;

private:
    av::FramePtr finish(av::FramePtr f);

    av::FormatPtr fmt_;
    av::CodecPtr ctx_;
    hw::FormatChoice hw_;
    int sidx_ = -1;
    AVRational tb_{1, 1};
    double fps_ = 30;
    bool eof_ = false;
    bool keep_on_device_ = false;
};

}  // namespace osv
