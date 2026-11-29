#include "media/spherical.hpp"

#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <vector>

namespace osv {

namespace {

const uint8_t kUuid[16] = {0xff, 0xcc, 0x82, 0x63, 0xf8, 0x55, 0x4a, 0x93,
                           0x88, 0x14, 0x58, 0x7a, 0x02, 0x52, 0x1f, 0xdd};
const char* kXmp =
    "<?xml version=\"1.0\"?>"
    "<rdf:SphericalVideo xmlns:rdf=\"http://www.w3.org/1999/02/22-rdf-syntax-ns#\" "
    "xmlns:GSpherical=\"http://ns.google.com/videos/1.0/spherical/\">"
    "<GSpherical:Spherical>true</GSpherical:Spherical>"
    "<GSpherical:Stitched>true</GSpherical:Stitched>"
    "<GSpherical:StitchingSoftware>osv2pano</GSpherical:StitchingSoftware>"
    "<GSpherical:ProjectionType>equirectangular</GSpherical:ProjectionType>"
    "</rdf:SphericalVideo>";

uint32_t rd32(const uint8_t* p) { return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | p[3]; }
void wr32(uint8_t* p, uint32_t v) {
    p[0] = uint8_t(v >> 24);
    p[1] = uint8_t(v >> 16);
    p[2] = uint8_t(v >> 8);
    p[3] = uint8_t(v);
}
uint64_t rd64(const uint8_t* p) { return (uint64_t(rd32(p)) << 32) | rd32(p + 4); }

struct Box {
    uint64_t off, size;
    char type[5];
};

bool read_top_boxes(std::ifstream& f, uint64_t filesize, std::vector<Box>& out) {
    uint64_t i = 0;
    while (i + 8 <= filesize) {
        uint8_t h[16];
        f.seekg(static_cast<std::streamoff>(i));
        f.read(reinterpret_cast<char*>(h), 8);
        if (!f) return false;
        uint64_t size = rd32(h);
        if (size == 1) {
            f.read(reinterpret_cast<char*>(h + 8), 8);
            size = rd64(h + 8);
        } else if (size == 0) {
            size = filesize - i;
        }
        if (size < 8) return false;
        Box b{i, size, {0}};
        std::memcpy(b.type, h + 4, 4);
        out.push_back(b);
        i += size;
    }
    return true;
}

bool contains(const std::vector<uint8_t>& buf, const uint8_t* pat, size_t n) {
    if (buf.size() < n) return false;
    for (size_t i = 0; i + n <= buf.size(); ++i)
        if (std::memcmp(buf.data() + i, pat, n) == 0) return true;
    return false;
}

}  // namespace

bool inject_spherical(const std::string& path) {
    namespace fs = std::filesystem;
    std::error_code ec;
    uint64_t filesize = fs::file_size(fs::u8path(path), ec);
    if (ec) return false;
    std::vector<Box> tops;
    std::vector<uint8_t> moov;
    uint64_t moov_off = 0;
    {
        std::ifstream f(fs::u8path(path), std::ios::binary);
        if (!f || !read_top_boxes(f, filesize, tops)) return false;
        const Box* m = nullptr;
        for (const auto& b : tops)
            if (std::strcmp(b.type, "moov") == 0) m = &b;
        if (!m || m->off + m->size != filesize) return false;  // moov must be the last box
        if (m->size > (1u << 30)) return false;
        moov_off = m->off;
        moov.resize(static_cast<size_t>(m->size));
        f.seekg(static_cast<std::streamoff>(m->off));
        f.read(reinterpret_cast<char*>(moov.data()), static_cast<std::streamsize>(moov.size()));
        if (!f) return false;
    }
    if (contains(moov, kUuid, 16)) return true;
    if (rd32(moov.data()) == 1) return false;  // 64-bit moov header: not produced by FFmpeg for our sizes

    // find the video trak (hdlr handler_type 'vide')
    size_t i = 8;
    while (i + 8 <= moov.size()) {
        uint32_t size = rd32(&moov[i]);
        if (size < 8 || i + size > moov.size()) return false;
        if (std::memcmp(&moov[i + 4], "trak", 4) == 0) {
            std::vector<uint8_t> trak(moov.begin() + i, moov.begin() + i + size);
            const uint8_t hdlr[4] = {'h', 'd', 'l', 'r'};
            for (size_t h = 0; h + 16 <= trak.size(); ++h) {
                if (std::memcmp(&trak[h], hdlr, 4) != 0) continue;
                if (std::memcmp(&trak[h + 12], "vide", 4) != 0) break;
                // append the uuid box to this trak
                size_t xl = std::strlen(kXmp);
                std::vector<uint8_t> box(8 + 16 + xl);
                wr32(box.data(), static_cast<uint32_t>(box.size()));
                std::memcpy(&box[4], "uuid", 4);
                std::memcpy(&box[8], kUuid, 16);
                std::memcpy(&box[24], kXmp, xl);
                trak.insert(trak.end(), box.begin(), box.end());
                wr32(trak.data(), static_cast<uint32_t>(trak.size()));
                std::vector<uint8_t> nm(moov.begin(), moov.begin() + i);
                nm.insert(nm.end(), trak.begin(), trak.end());
                nm.insert(nm.end(), moov.begin() + i + size, moov.end());
                wr32(nm.data(), static_cast<uint32_t>(nm.size()));
                std::fstream out(fs::u8path(path), std::ios::binary | std::ios::in | std::ios::out);
                if (!out) return false;
                out.seekp(static_cast<std::streamoff>(moov_off));
                out.write(reinterpret_cast<const char*>(nm.data()), static_cast<std::streamsize>(nm.size()));
                return static_cast<bool>(out);
                // (the new moov is always larger, so nothing needs truncating)
            }
        }
        i += size;
    }
    return false;
}

}  // namespace osv
