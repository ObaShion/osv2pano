#include "media/pipeline.hpp"

extern "C" {
#include <libavutil/hwcontext.h>
}

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <vector>

#include "media/audio_copy.hpp"
#include "media/blocking_queue.hpp"
#include "media/decoder.hpp"
#include "media/ffmpeg_util.hpp"
#include "media/jpeg.hpp"

namespace osv {

namespace {

using av::FramePtr;

// first error wins; everyone checks `stop`
struct SharedState {
    std::atomic<bool> stop{false};
    std::mutex m;
    std::exception_ptr error;
    void fail(std::exception_ptr e) {
        std::lock_guard<std::mutex> lk(m);
        if (!error) error = e;
        stop = true;
    }
};

struct Decoded {
    long k = -1;  // frame index relative to the job start; -1 = end of stream
    FramePtr f;
};

// Takes frames from both lens queues and returns pairs with the same index
// (a frame missing on one side is skipped on the other).
class Pairer {
public:
    Pairer(BlockingQueue<Decoded>& q0, BlockingQueue<Decoded>& q1) : q_{&q0, &q1} {}

    bool next(long& k, FramePtr& f0, FramePtr& f1) {
        for (;;) {
            for (auto it = pend_[0].begin(); it != pend_[0].end(); ++it) {
                auto jt = pend_[1].find(it->first);
                if (jt != pend_[1].end()) {
                    k = it->first;
                    f0 = std::move(it->second);
                    f1 = std::move(jt->second);
                    pend_[0].erase(pend_[0].begin(), std::next(it));
                    pend_[1].erase(pend_[1].begin(), std::next(jt));
                    return true;
                }
            }
            if (done_[0] && done_[1]) return false;
            if (done_[0] || done_[1]) {
                int d = done_[0] ? 0 : 1;
                if (pend_[d].empty() || (!pend_[1 - d].empty() && pend_[1 - d].rbegin()->first > pend_[d].rbegin()->first))
                    return false;
            }
            // read from the side that is behind
            int i;
            if (done_[0]) i = 1;
            else if (done_[1]) i = 0;
            else {
                long m0 = pend_[0].empty() ? -1 : pend_[0].rbegin()->first;
                long m1 = pend_[1].empty() ? -1 : pend_[1].rbegin()->first;
                i = m1 < m0 ? 1 : 0;
            }
            Decoded d;
            if (!q_[i]->pop(d) || d.k < 0) done_[i] = true;
            else pend_[i][d.k] = std::move(d.f);
        }
    }

private:
    BlockingQueue<Decoded>* q_[2];
    std::map<long, FramePtr> pend_[2];
    bool done_[2] = {false, false};
};

// Output frames: NVENC hw frames (zero copy) or pooled CPU buffers in the encoder's 10-bit format.
class OutputFrames {
public:
    OutputFrames(int w, int h, AVPixelFormat sw_format, AVBufferRef* gpu_device) : w_(w), h_(h), fmt_(sw_format) {
        if (gpu_device) {
            gpu_.r = av_hwframe_ctx_alloc(gpu_device);
            auto* fc = reinterpret_cast<AVHWFramesContext*>(gpu_.r->data);
            fc->format = AV_PIX_FMT_CUDA;
            fc->sw_format = AV_PIX_FMT_P010LE;
            fc->width = w;
            fc->height = h;
            fc->initial_pool_size = 0;
            av::check(av_hwframe_ctx_init(gpu_.r), "GPU frame pool");
            return;
        }
        const int align = 64;
        planar_ = fmt_ == AV_PIX_FMT_YUV420P10LE;
        ly_ = (w * 2 + align - 1) / align * align;
        luv_ = planar_ ? (w + align - 1) / align * align : ly_;
        pool_y_ = av_buffer_pool_init(static_cast<size_t>(ly_) * h + align, nullptr);
        pool_c_ = av_buffer_pool_init(static_cast<size_t>(luv_) * (h / 2) + align, nullptr);
    }
    ~OutputFrames() {
        av_buffer_pool_uninit(&pool_y_);
        av_buffer_pool_uninit(&pool_c_);
    }
    OutputFrames(const OutputFrames&) = delete;
    OutputFrames& operator=(const OutputFrames&) = delete;

    AVBufferRef* hw_frames() const { return gpu_.r; }

    FramePtr get() {
        FramePtr f(av_frame_alloc());
        if (gpu_.r) {
            av::check(av_hwframe_get_buffer(gpu_.r, f.get(), 0), "GPU frame");
            return f;
        }
        f->format = fmt_;
        f->width = w_;
        f->height = h_;
        const int nplanes = planar_ ? 3 : 2;
        for (int p = 0; p < nplanes; ++p) {
            f->buf[p] = av_buffer_pool_get(p == 0 ? pool_y_ : pool_c_);
            if (!f->buf[p]) throw std::runtime_error("out of memory");
            f->data[p] = f->buf[p]->data;
            f->linesize[p] = p == 0 ? ly_ : luv_;
        }
        return f;
    }

private:
    int w_, h_;
    AVPixelFormat fmt_;
    av::BufferRef gpu_;
    bool planar_ = false;
    int ly_ = 0, luv_ = 0;
    AVBufferPool* pool_y_ = nullptr;
    AVBufferPool* pool_c_ = nullptr;
};

void set_bt709(AVCodecContext* c) {
    c->color_primaries = AVCOL_PRI_BT709;
    c->color_trc = AVCOL_TRC_BT709;
    c->colorspace = AVCOL_SPC_BT709;
    c->color_range = AVCOL_RANGE_MPEG;
}

void set_bt709(AVFrame* f) {
    f->color_primaries = AVCOL_PRI_BT709;
    f->color_trc = AVCOL_TRC_BT709;
    f->colorspace = AVCOL_SPC_BT709;
    f->color_range = AVCOL_RANGE_MPEG;
}

// Encoder thread body: encode frames from `queue` (nullptr = end) into an MP4 with the source audio.
void encode_to_mp4(const CodecPlan& plan, const AVCodec* codec, const Job& job, const SourceInfo& info,
                   Rational fps, int w, int h, AVPixelFormat sw_format, AVBufferRef* hw_frames,
                   BlockingQueue<FramePtr>& queue) {
    struct OutputCloser {
        void operator()(AVFormatContext* oc) const {
            if (!(oc->oformat->flags & AVFMT_NOFILE) && oc->pb) avio_closep(&oc->pb);
            avformat_free_context(oc);
        }
    };
    AVFormatContext* raw = nullptr;
    av::check(avformat_alloc_output_context2(&raw, nullptr, "mp4", job.dst.c_str()), "output");
    std::unique_ptr<AVFormatContext, OutputCloser> oc(raw);

    av::CodecPtr ctx(avcodec_alloc_context3(codec));
    ctx->width = w;
    ctx->height = h;
    ctx->time_base = {fps.den, fps.num};
    ctx->framerate = {fps.num, fps.den};
    set_bt709(ctx.get());
    if (plan.bit_rate > 0) ctx->bit_rate = plan.bit_rate;
    if (hw_frames) {
        ctx->pix_fmt = AV_PIX_FMT_CUDA;
        ctx->hw_frames_ctx = av_buffer_ref(hw_frames);
    } else {
        ctx->pix_fmt = sw_format;
    }
    if (oc->oformat->flags & AVFMT_GLOBALHEADER) ctx->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
    AVDictionary* opts = nullptr;
    for (const auto& kv : plan.options) av_dict_set(&opts, kv.first.c_str(), kv.second.c_str(), 0);
    int e = avcodec_open2(ctx.get(), codec, &opts);
    av_dict_free(&opts);
    av::check(e, "open encoder " + plan.encoder);

    AVStream* vs = avformat_new_stream(oc.get(), nullptr);
    av::check(avcodec_parameters_from_context(vs->codecpar, ctx.get()), "stream params");
    vs->codecpar->codec_tag = MKTAG('h', 'v', 'c', '1');  // plays on Apple devices
    vs->time_base = ctx->time_base;
    vs->avg_frame_rate = ctx->framerate;

    std::unique_ptr<AudioCopier> audio;
    if (info.has_audio) audio = std::make_unique<AudioCopier>(job.src, oc.get(), job.start, job.duration);
    if (!(oc->oformat->flags & AVFMT_NOFILE))
        av::check(avio_open(&oc->pb, job.dst.c_str(), AVIO_FLAG_WRITE), "create " + job.dst);
    av::check(avformat_write_header(oc.get(), nullptr), "write header");

    const double out_fps = fps.value();
    av::PacketPtr pkt(av_packet_alloc());
    auto drain = [&] {
        for (;;) {
            int r = avcodec_receive_packet(ctx.get(), pkt.get());
            if (r == AVERROR(EAGAIN) || r == AVERROR_EOF) return;
            av::check(r, "encode");
            av_packet_rescale_ts(pkt.get(), ctx->time_base, vs->time_base);
            pkt->stream_index = vs->index;
            av::check(av_interleaved_write_frame(oc.get(), pkt.get()), "write video");
        }
    };
    FramePtr f;
    while (queue.pop(f) && f) {
        if (audio) audio->mux_until(f->pts / out_fps + 0.5);  // keep audio slightly ahead for interleaving
        av::check(avcodec_send_frame(ctx.get(), f.get()), "encode");
        f.reset();
        drain();
    }
    av::check(avcodec_send_frame(ctx.get(), nullptr), "flush encoder");
    drain();
    if (audio) audio->mux_until(-1);
    av::check(av_write_trailer(oc.get()), "finish file");
}

Layout layout_of(AVPixelFormat f) {
    Layout l;  // P010: interleaved UV, 10 bits in the high bits
    if (f == AV_PIX_FMT_YUV420P10LE) {
        l.interleaved = false;
        l.shift = 0;
    }
    return l;
}

// a frame's pixel format as the kernels see it (GPU frames are P010)
AVPixelFormat kernel_format(const AVFrame* f) {
    return f->hw_frames_ctx ? AV_PIX_FMT_P010LE : static_cast<AVPixelFormat>(f->format);
}

InPlanes in_planes(const AVFrame* f) {
    InPlanes p;
    p.y = f->data[0];
    p.u = f->data[1];
    p.v = f->data[2] ? f->data[2] : f->data[1];
    p.ly = f->linesize[0];
    p.luv = f->linesize[1];
    p.device = f->hw_frames_ctx != nullptr;
    return p;
}

OutPlanes out_planes(AVFrame* f) {
    OutPlanes p;
    p.y = f->data[0];
    p.u = f->data[1];
    p.v = f->data[2] ? f->data[2] : f->data[1];
    p.ly = f->linesize[0];
    p.luv = f->linesize[1];
    p.device = f->hw_frames_ctx != nullptr;
    return p;
}

// debugging aid: OSV2PANO_DUMP_RAW=file.raw writes the stitched still as raw P010 planes
void dump_raw_if_requested(const AVFrame* f) {
    const char* path = std::getenv("OSV2PANO_DUMP_RAW");
    if (!path) return;
    std::ofstream rf(path, std::ios::binary);
    for (int r = 0; r < f->height; ++r)
        rf.write(reinterpret_cast<const char*>(f->data[0] + static_cast<size_t>(r) * f->linesize[0]), f->width * 2);
    for (int r = 0; r < f->height / 2; ++r)
        rf.write(reinterpret_cast<const char*>(f->data[1] + static_cast<size_t>(r) * f->linesize[1]), f->width * 2);
}

class Progress {
public:
    Progress(long total, bool quiet) : total_(total), quiet_(quiet), t0_(clock::now()), last_(t0_) {}
    void tick(long done) {
        auto now = clock::now();
        if (quiet_ || std::chrono::duration<double>(now - last_).count() < 1.0) return;
        last_ = now;
        double rate = done / elapsed();
        double eta = rate > 0 ? (total_ - done) / rate : 0;
        std::fprintf(stderr, "\r  %ld/%ld frames  %5.1f fps  ETA %5.0fs ", done, total_, rate, eta);
        std::fflush(stderr);
    }
    void finish(long done) const {
        if (quiet_) return;
        double el = elapsed();
        std::fprintf(stderr, "\r  %ld/%ld frames  %5.1f fps  %.0fs          \n", done, total_, done / el, el);
    }
    double elapsed() const { return std::max(1e-9, std::chrono::duration<double>(clock::now() - t0_).count()); }

private:
    using clock = std::chrono::steady_clock;
    long total_;
    bool quiet_;
    clock::time_point t0_, last_;
};

}  // namespace

JobResult run_job(const CodecPlan& plan, const Job& job, const SourceInfo& info, Stitcher& st, Backend& be,
                  int cuda_device) {
    const double src_fps = info.fps.value();
    const Rational out_fps_r = job.fps.num ? job.fps : info.fps;
    const double out_fps = out_fps_r.value();
    const int out_w = st.out_w(), out_h = st.out_h();

    av::BufferRef hwdev;
    if (!plan.hwdec.empty()) {
        hwdev.r = hw::create_device(plan.hwdec, cuda_device);
        if (!hwdev.r) throw std::runtime_error("cannot open HW decoder device: " + plan.hwdec);
    }
    // zero copy: CUDA kernels read NVDEC frames and write NVENC frames directly
    const bool gpu_in = be.supports_device_frames() && plan.hwdec == "cuda";
    const bool gpu_out = gpu_in && plan.encoder == "hevc_nvenc" && !job.still;

    // ------------------------------------------------ decoder threads
    SharedState sh;
    BlockingQueue<Decoded> dq0(4), dq1(4);
    BlockingQueue<Decoded>* dqs[2] = {&dq0, &dq1};
    std::vector<std::thread> decoders;
    for (int i = 0; i < 2; ++i) {
        decoders.emplace_back([&, i] {
            try {
                Decoder dec(job.src, i, hwdev.r, plan.hwdec, gpu_in);
                const double fps = dec.fps();
                const double start = job.start;
                const double end = job.duration > 0 ? start + job.duration : -1;
                dec.seek(start);
                while (!sh.stop) {
                    FramePtr f = dec.next();
                    if (!f) break;
                    double t = dec.frame_time(f.get());
                    if (t < start - 0.5 / fps) continue;
                    if (end >= 0 && t >= end - 0.5 / fps) break;
                    Decoded d;
                    d.k = std::lround((t - start) * fps);
                    d.f = std::move(f);
                    if (!dqs[i]->push(std::move(d))) break;
                    if (job.still) break;
                }
            } catch (...) {
                sh.fail(std::current_exception());
            }
            dqs[i]->push(Decoded{});
        });
    }

    // ------------------------------------------------ encoder thread
    const AVCodec* enc_codec = nullptr;
    AVPixelFormat out_sw = AV_PIX_FMT_P010LE;
    if (!job.still) {
        enc_codec = avcodec_find_encoder_by_name(plan.encoder.c_str());
        if (!enc_codec) {
            sh.stop = true;
            dq0.close();
            dq1.close();
            for (auto& t : decoders) t.join();
            throw std::runtime_error("encoder not found: " + plan.encoder);
        }
        if (!gpu_out) out_sw = hw::encoder_sw_format(enc_codec);
    }
    std::unique_ptr<OutputFrames> frames;
    if (!job.still) frames = std::make_unique<OutputFrames>(out_w, out_h, out_sw, gpu_out ? hwdev.r : nullptr);

    BlockingQueue<FramePtr> eq(3);
    std::thread encoder;
    if (!job.still) {
        encoder = std::thread([&] {
            try {
                encode_to_mp4(plan, enc_codec, job, info, out_fps_r, out_w, out_h, out_sw, frames->hw_frames(), eq);
            } catch (...) {
                sh.fail(std::current_exception());
                eq.close();
            }
        });
    }

    // ------------------------------------------------ stitching (this thread)
    const long total = job.still ? 1
                                 : std::lround((job.duration > 0 ? job.duration : std::max(0.0, info.duration - job.start)) *
                                               out_fps);
    const double step = src_fps / out_fps;  // > 1 drops frames for a lower output fps
    double next_out = 0;
    long n_out = 0;
    Progress progress(total, job.quiet || job.still);
    std::vector<float> sums(OSV_NPHI * 5);
    Pairer pairer(dq0, dq1);
    bool began = false;
    try {
        long k;
        FramePtr f0, f1;
        while (!sh.stop && pairer.next(k, f0, f1)) {
            if (k + 1e-6 < next_out) continue;
            next_out += step;
            if (job.rotation) st.set_rotation((*job.rotation)(job.start + k / src_fps));

            FramePtr out;
            if (job.still) {
                out.reset(av_frame_alloc());
                out->format = AV_PIX_FMT_P010LE;
                out->width = out_w;
                out->height = out_h;
                av::check(av_frame_get_buffer(out.get(), 64), "alloc");
            } else {
                out = frames->get();
            }
            InPlanes in[2] = {in_planes(f0.get()), in_planes(f1.get())};
            st.set_layouts(layout_of(kernel_format(f0.get())), in[0].ly, in[0].luv, in[1].ly, in[1].luv,
                           layout_of(kernel_format(out.get())), out->linesize[0], out->linesize[1]);
            if (!began) {
                be.begin_clip(st);
                began = true;
            }
            be.set_inputs(st, in);
            if (st.adaptive()) {
                be.measure(st, sums.data());
                st.update_seam(sums.data());
            }
            be.stitch(st, out_planes(out.get()));
            f0.reset();
            f1.reset();

            if (job.still) {
                dump_raw_if_requested(out.get());
                write_jpeg(out.get(), job.dst);
                ++n_out;
                break;
            }
            out->pts = n_out;
            set_bt709(out.get());
            if (!eq.push(std::move(out))) break;
            ++n_out;
            progress.tick(n_out);
        }
    } catch (...) {
        sh.fail(std::current_exception());
    }
    sh.stop = true;
    eq.push(FramePtr());  // end of stream for the encoder
    if (encoder.joinable()) encoder.join();
    dq0.close();
    dq1.close();
    for (auto& t : decoders) t.join();

    if (sh.error) std::rethrow_exception(sh.error);
    if (n_out == 0) throw std::runtime_error("could not decode any frame");
    progress.finish(n_out);
    const double elapsed = progress.elapsed();
    return {n_out, elapsed, n_out / elapsed};
}

}  // namespace osv
