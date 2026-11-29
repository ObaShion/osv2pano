// Writes a 10-bit BT.709 limited-range frame as a full-range JPEG (for --still).
#pragma once

#include <string>

extern "C" {
#include <libavutil/frame.h>
}

namespace osv {

void write_jpeg(const AVFrame* frame, const std::string& path);

}  // namespace osv
