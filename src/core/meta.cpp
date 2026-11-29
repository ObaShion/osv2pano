#include "core/meta.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <stdexcept>

#include "core/lens_profile.hpp"

namespace osv {

// ---------------------------------------------------------------- protobuf
static bool read_varint(const std::string& b, size_t& i, uint64_t& out) {
    uint64_t r = 0;
    int s = 0;
    while (i < b.size()) {
        uint8_t c = static_cast<uint8_t>(b[i++]);
        if (s < 64) r |= static_cast<uint64_t>(c & 0x7F) << s;
        s += 7;
        if (c < 0x80) {
            out = r;
            return true;
        }
    }
    return false;
}

bool pb_parse(const std::string& b, std::vector<PbField>& out) {
    out.clear();
    size_t i = 0;
    while (i < b.size()) {
        uint64_t key;
        if (!read_varint(b, i, key)) return false;
        PbField f;
        f.field = static_cast<int>(key >> 3);
        f.wire = static_cast<int>(key & 7);
        if (f.field == 0) return false;
        switch (f.wire) {
            case 0:
                if (!read_varint(b, i, f.varint)) return false;
                f.number = static_cast<double>(f.varint);
                break;
            case 1: {
                if (i + 8 > b.size()) return false;
                double d;
                std::memcpy(&d, b.data() + i, 8);  // little-endian hosts only
                f.number = d;
                i += 8;
                break;
            }
            case 5: {
                if (i + 4 > b.size()) return false;
                float v;
                std::memcpy(&v, b.data() + i, 4);
                f.number = v;
                i += 4;
                break;
            }
            case 2: {
                uint64_t n;
                if (!read_varint(b, i, n)) return false;
                if (n > b.size() - i) return false;
                f.bytes = b.substr(i, static_cast<size_t>(n));
                i += static_cast<size_t>(n);
                break;
            }
            default:
                return false;
        }
        out.push_back(std::move(f));
    }
    return true;
}

const PbField* pb_first(const std::vector<PbField>& items, int field) {
    for (const auto& f : items)
        if (f.field == field) return &f;
    return nullptr;
}

// ---------------------------------------------------------------- lens model
double LensCalib::theta_d_poly(double theta) const {
    double t2 = theta * theta;
    return theta * (1 + t2 * (k[0] + t2 * (k[1] + t2 * (k[2] + t2 * k[3]))));
}

double LensCalib::theta_d(double theta) const {
    using namespace profile;
    double deg = rad2deg(theta);
    if (deg <= BLEND_LO_DEG) return theta_d_poly(theta);
    double x = (deg - THETA0_DEG) / STEP_DEG;
    double prof;
    if (x >= N - 1) {
        prof = THETA_D[N - 1] + (THETA_D[N - 1] - THETA_D[N - 2]) * (x - (N - 1));
    } else {
        int i = static_cast<int>(x);
        prof = THETA_D[i] + (THETA_D[i + 1] - THETA_D[i]) * (x - i);
    }
    double w = std::min(1.0, (deg - BLEND_LO_DEG) / (BLEND_HI_DEG - BLEND_LO_DEG));
    w = w * w * (3 - 2 * w);
    return theta_d_poly(theta) * (1 - w) + prof * w;
}

double LensCalib::theta_limit(double edge_margin) const {
    double margin = edge_margin * std::min(width, height);
    double r_edge = std::min({cx, width - 1 - cx, cy, height - 1 - cy}) - margin;
    double th = deg2rad(60);
    while (th < deg2rad(125) && fx * theta_d(th) < r_edge) th += deg2rad(0.05);
    return th;
}

LensCalib LensCalib::scaled(int w, int h) const {
    double sx = w / width, sy = h / height;
    LensCalib r = *this;
    r.fx = fx * sx;
    r.fy = fy * sy;
    r.cx = (cx + 0.5) * sx - 0.5;
    r.cy = (cy + 0.5) * sy - 0.5;
    r.width = w;
    r.height = h;
    return r;
}

static bool parse_lens(const std::string& b, LensCalib& L) {
    std::vector<PbField> items;
    if (!pb_parse(b, items)) return false;
    auto num = [&](int f, double def = 0.0) {
        const PbField* p = pb_first(items, f);
        return p ? p->number : def;
    };
    if (!pb_first(items, 1)) return false;
    L.fx = num(1);
    L.fy = num(2);
    L.cx = num(3);
    L.cy = num(4);
    for (int i = 0; i < 4; ++i) L.k[i] = num(5 + i);
    L.width = num(10);
    L.height = num(11);
    const PbField* q = pb_first(items, 28);
    std::vector<PbField> qi;
    if (q && pb_parse(q->bytes, qi)) {
        for (int i = 0; i < 4; ++i) {
            const PbField* p = pb_first(qi, i + 1);
            L.quat_xyzw[i] = p ? p->number : 0.0;
        }
    }
    return L.width > 0 && L.height > 0;
}

OsvInfo parse_djmd(const std::string& data, int calib_set) {
    OsvInfo info;
    std::vector<PbField> top;
    if (!data.empty() && !pb_parse(data, top)) {
        // concatenated packets may end in a truncated one: parse as far as possible
        top.clear();
        std::vector<PbField> tmp;
        size_t cut = data.size();
        while (cut > 0 && !pb_parse(data.substr(0, cut), tmp)) --cut;
        top = tmp;
    }
    for (const auto& f : top) {
        if (f.field == 1 && f.wire == 2 && info.model.empty()) {
            std::vector<PbField> a, hdr;
            if (pb_parse(f.bytes, a)) {
                const PbField* h = pb_first(a, 1);
                if (h && pb_parse(h->bytes, hdr)) {
                    if (auto* m = pb_first(hdr, 10)) info.model = m->bytes;
                    if (auto* s = pb_first(hdr, 5)) info.serial = s->bytes;
                }
            }
        }
        if (f.field == 2 && f.wire == 2) {
            std::vector<PbField> sub, entries;
            if (!pb_parse(f.bytes, sub)) continue;
            const PbField* calib = pb_first(sub, 6);
            if (!calib || !pb_parse(calib->bytes, entries)) continue;
            std::vector<LensCalib> lenses;
            for (const auto& e : entries) {
                if (e.wire != 2) continue;
                LensCalib L;
                if (parse_lens(e.bytes, L)) lenses.push_back(L);
            }
            if (lenses.size() >= 2) {
                int pairs = static_cast<int>(lenses.size() / 2);
                int k = std::min(calib_set, pairs - 1);
                info.lenses = {lenses[2 * k], lenses[2 * k + 1]};
                return info;
            }
        }
    }
    throw std::runtime_error("no lens calibration found in the OSV metadata");
}

bool parse_attitude_packet(const std::string& pkt, double q[4]) {
    std::vector<PbField> a, b, c, d;
    if (!pb_parse(pkt, a)) return false;
    const PbField* m = pb_first(a, 3);
    if (!m || !pb_parse(m->bytes, b)) return false;
    const PbField* m2 = pb_first(b, 2);
    if (!m2 || !pb_parse(m2->bytes, c)) return false;
    const PbField* qf = pb_first(c, 9);
    if (!qf || qf->bytes.empty() || !pb_parse(qf->bytes, d)) return false;
    double s = 0;
    for (int i = 0; i < 4; ++i) {
        const PbField* p = pb_first(d, i + 1);
        q[i] = p ? p->number : 0.0;
        s += q[i] * q[i];
    }
    return s >= 0.5;
}

}  // namespace osv
