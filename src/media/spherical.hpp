// Google Spherical Video V1 metadata (XMP in a uuid box) so players treat the MP4 as 360°.
// Only the moov box at the end of the file is rewritten; mdat is untouched.
#pragma once

#include <string>

namespace osv {

// Returns true if the metadata is present afterwards.
bool inject_spherical(const std::string& path);

}  // namespace osv
