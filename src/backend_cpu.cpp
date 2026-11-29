#include <algorithm>
#include <atomic>
#include <stdexcept>
#include <thread>

#include "backend.hpp"

namespace osv {

namespace {

template <class F>
void parallel_rows(int rows, F&& fn) {
    unsigned nt = std::max(1u, std::thread::hardware_concurrency());
    std::atomic<int> next{0};
    auto work = [&] {
        for (;;) {
            int r = next.fetch_add(8);
            if (r >= rows) return;
            for (int i = r; i < std::min(rows, r + 8); ++i) fn(i);
        }
    };
    std::vector<std::thread> ts;
    for (unsigned t = 1; t < nt; ++t) ts.emplace_back(work);
    work();
    for (auto& t : ts) t.join();
}

class CpuBackend : public Backend {
public:
    std::string name() const override { return "cpu"; }
    void begin_clip(const Stitcher&) override {}

    void set_inputs(const Stitcher&, const InPlanes in[2]) override {
        if (in[0].device || in[1].device) throw std::runtime_error("cpu backend got device memory");
        in_[0] = in[0];
        in_[1] = in[1];
    }

    void measure(const Stitcher& st, float* sums) override {
        const InPlanes* in = in_;
        const KParams& P = st.params();
        const float* p0 = st.strip_pts(0).data();
        const float* p1 = st.strip_pts(1).data();
        parallel_rows(OSV_NPHI, [&](int n) {
            k_strip_column(P, n, st.strip_rows(), p0, p1, in[0].y, in[0].u, in[0].v, in[1].y, in[1].u, in[1].v, sums);
        });
    }

    void stitch(const Stitcher& st, const OutPlanes& out) override {
        const KParams& P = st.params();
        const InPlanes* in = in_;
        if (out.device) throw std::runtime_error("cpu backend got device memory");
        parallel_rows(P.out_h, [&](int i) {
            for (int j = 0; j < P.out_w; ++j) k_stitch_y(P, i, j, in[0].y, in[1].y, out.y);
        });
        parallel_rows(P.out_h / 2, [&](int i) {
            for (int j = 0; j < P.out_w / 2; ++j)
                k_stitch_c(P, i, j, in[0].u, in[0].v, in[1].u, in[1].v, out.u, out.v);
        });
    }

private:
    InPlanes in_[2];
};

}  // namespace

std::unique_ptr<Backend> make_cpu_backend() { return std::make_unique<CpuBackend>(); }

std::unique_ptr<Backend> make_backend(const std::string& name) {
    if (name == "cpu") return make_cpu_backend();
#ifdef OSV2PANO_WITH_CUDA
    if (name.rfind("cuda", 0) == 0) {
        int dev = name.size() > 5 ? std::stoi(name.substr(5)) : 0;
        return make_cuda_backend(dev);
    }
#endif
#ifdef OSV2PANO_WITH_METAL
    if (name == "metal" || name == "mps") return make_metal_backend();
#endif
    if (name == "auto") {
#ifdef OSV2PANO_WITH_CUDA
        try {
            return make_cuda_backend(0);
        } catch (const std::exception&) {
        }
#endif
#ifdef OSV2PANO_WITH_METAL
        try {
            return make_metal_backend();
        } catch (const std::exception&) {
        }
#endif
        return make_cpu_backend();
    }
    throw std::runtime_error("backend not available in this build: " + name);
}

std::vector<std::string> available_backends() {
    std::vector<std::string> v;
#ifdef OSV2PANO_WITH_CUDA
    v.push_back("cuda");
#endif
#ifdef OSV2PANO_WITH_METAL
    v.push_back("metal");
#endif
    v.push_back("cpu");
    return v;
}

}  // namespace osv
