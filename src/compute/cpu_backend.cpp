// CPU backend: the shared kernels run row by row on a pool of worker threads.
#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <functional>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <vector>

#include "compute/backend.hpp"

namespace osv {

namespace {

// Persistent workers; parallel_for(n, fn) runs fn(0..n-1) in chunks and returns when all are done.
class ThreadPool {
public:
    ThreadPool() {
        unsigned n = std::max(1u, std::thread::hardware_concurrency());
        for (unsigned i = 1; i < n; ++i) workers_.emplace_back([this] { worker(); });
    }
    ~ThreadPool() {
        {
            std::lock_guard<std::mutex> lk(m_);
            quit_ = true;
        }
        cv_.notify_all();
        for (auto& t : workers_) t.join();
    }
    ThreadPool(const ThreadPool&) = delete;
    ThreadPool& operator=(const ThreadPool&) = delete;

    void parallel_for(int n, const std::function<void(int)>& fn) {
        {
            std::lock_guard<std::mutex> lk(m_);
            fn_ = &fn;
            n_ = n;
            next_ = 0;
            busy_ = static_cast<int>(workers_.size());
            ++generation_;
        }
        cv_.notify_all();
        run_chunks();  // the calling thread helps
        std::unique_lock<std::mutex> lk(m_);
        done_cv_.wait(lk, [&] { return busy_ == 0; });
        fn_ = nullptr;
    }

private:
    static constexpr int kChunk = 8;

    void run_chunks() {
        for (;;) {
            int r = next_.fetch_add(kChunk);
            if (r >= n_) return;
            for (int i = r; i < std::min(n_, r + kChunk); ++i) (*fn_)(i);
        }
    }

    void worker() {
        unsigned long seen = 0;
        for (;;) {
            {
                std::unique_lock<std::mutex> lk(m_);
                cv_.wait(lk, [&] { return quit_ || generation_ != seen; });
                if (quit_) return;
                seen = generation_;
            }
            run_chunks();
            std::lock_guard<std::mutex> lk(m_);
            if (--busy_ == 0) done_cv_.notify_one();
        }
    }

    std::vector<std::thread> workers_;
    std::mutex m_;
    std::condition_variable cv_, done_cv_;
    const std::function<void(int)>* fn_ = nullptr;
    int n_ = 0;
    std::atomic<int> next_{0};
    int busy_ = 0;
    unsigned long generation_ = 0;
    bool quit_ = false;
};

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
        const int rows = st.strip_rows();
        pool_.parallel_for(OSV_NPHI, [&](int n) {
            k_strip_column(P, n, rows, p0, p1, in[0].y, in[0].u, in[0].v, in[1].y, in[1].u, in[1].v, sums);
        });
    }

    void stitch(const Stitcher& st, const OutPlanes& out) override {
        if (out.device) throw std::runtime_error("cpu backend got device memory");
        const KParams& P = st.params();
        const InPlanes* in = in_;
        pool_.parallel_for(P.out_h, [&](int i) {
            for (int j = 0; j < P.out_w; ++j) k_stitch_y(P, i, j, in[0].y, in[1].y, out.y);
        });
        pool_.parallel_for(P.out_h / 2, [&](int i) {
            for (int j = 0; j < P.out_w / 2; ++j) k_stitch_c(P, i, j, in[0].u, in[0].v, in[1].u, in[1].v, out.u, out.v);
        });
    }

private:
    InPlanes in_[2];
    ThreadPool pool_;
};

}  // namespace

std::unique_ptr<Backend> make_cpu_backend() { return std::make_unique<CpuBackend>(); }

}  // namespace osv
