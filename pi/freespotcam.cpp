#include "freespotcam_core.h"
#include "fsc_aec.h"

#include <algorithm>
#include <arpa/inet.h>
#include <array>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <deque>
#include <fcntl.h>
#include <mutex>
#include <netinet/in.h>
#include <poll.h>
#include <sstream>
#include <string>
#include <sys/socket.h>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>
#include <vector>

#include <SDL2/SDL.h>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/imgutils.h>
#include <libavutil/log.h>
#include <libavutil/pixfmt.h>
#include <libswscale/swscale.h>
}

namespace {

constexpr uint32_t kMaxAudioQueueBytes = 4800; // ~300 ms @ 8kHz mono s16le

enum class HwMode {
    Auto,
    On,
    Off,
};

struct CliOptions {
    std::string config_path;
    std::string cloud_auth_path;
    std::string config_save_path;
    std::string cloud_auth_save_path;
    FscConfig core_cfg {};
    FscCloudAuth cloud_auth {};
    HwMode hw_mode = HwMode::Auto;
    bool fullscreen = false;
    bool mute = false;
    int volume_pct = 100;
    bool show_hud = false;
    bool vol_open = false;
    bool ptz_open = false;
    bool setup_open = false;
    int setup_port = 8099;
    bool test_ptz = false;
    bool test_login_list = false;
    bool check_update = false;
    int self_test_sec = 0;
};

struct VideoFrame {
    std::vector<uint8_t> y;
    std::vector<uint8_t> u;
    std::vector<uint8_t> v;
    int width = 0;
    int height = 0;
    uint32_t ts_ms = 0;
    uint64_t seq = 0;
};

struct FrameQueue {
    static constexpr size_t kMaxReadyFrames = 8;
    static constexpr size_t kMaxPoolFrames = 10;

    std::mutex mutex;
    std::deque<VideoFrame> ready;
    std::vector<VideoFrame> pool;
    uint64_t seq = 0;
    double last_y_avg = 0.0;

    std::atomic<bool> compute_y_avg{false};
    std::atomic<uint64_t> dropped_frames{0};
    std::atomic<uint64_t> rendered_frames{0};
    std::atomic<Uint32> frame_wakeup_event{static_cast<Uint32>(-1)};
    std::atomic<bool> wakeup_pending{false};

    VideoFrame acquire_buffer() {
        std::lock_guard<std::mutex> lock(mutex);
        if (!pool.empty()) {
            VideoFrame f = std::move(pool.back());
            pool.pop_back();
            return f;
        }
        return VideoFrame{};
    }

    void recycle(VideoFrame&& f) {
        if (f.y.empty() && f.u.empty() && f.v.empty()) return;
        std::lock_guard<std::mutex> lock(mutex);
        if (pool.size() < kMaxPoolFrames) {
            pool.push_back(std::move(f));
        }
    }

    void push_ready(VideoFrame&& f, bool has_y_avg, double y_avg_val) {
        {
            std::lock_guard<std::mutex> lock(mutex);
            while (ready.size() >= kMaxReadyFrames) {
                VideoFrame old = std::move(ready.front());
                ready.pop_front();
                if (pool.size() < kMaxPoolFrames) pool.push_back(std::move(old));
                dropped_frames.fetch_add(1);
            }
            f.seq = ++seq;
            if (has_y_avg) last_y_avg = y_avg_val;
            ready.push_back(std::move(f));
        }

        Uint32 ev_type = frame_wakeup_event.load();
        if (ev_type != static_cast<Uint32>(-1) && !wakeup_pending.exchange(true)) {
            SDL_Event ev {};
            ev.type = ev_type;
            if (SDL_PushEvent(&ev) <= 0) {
                wakeup_pending.store(false);
            }
        }
    }

    bool pop_ready(VideoFrame& out, size_t& remaining_out) {
        std::lock_guard<std::mutex> lock(mutex);
        if (ready.empty()) {
            remaining_out = 0;
            return false;
        }
        out = std::move(ready.front());
        ready.pop_front();
        remaining_out = ready.size();
        return true;
    }

    uint32_t peek_front_ts(bool& has_frame, size_t& qsize) {
        std::lock_guard<std::mutex> lock(mutex);
        qsize = ready.size();
        if (ready.empty()) {
            has_frame = false;
            return 0;
        }
        has_frame = true;
        return ready.front().ts_ms;
    }

    size_t size() {
        std::lock_guard<std::mutex> lock(mutex);
        return ready.size();
    }

    void clear() {
        std::lock_guard<std::mutex> lock(mutex);
        while (!ready.empty()) {
            VideoFrame f = std::move(ready.front());
            ready.pop_front();
            if (pool.size() < kMaxPoolFrames) pool.push_back(std::move(f));
        }
        wakeup_pending.store(false);
    }
};

struct SharedState {
    std::atomic<bool> muted{false};
    std::atomic<int> volume_pct{100};
    std::atomic<int> stream_mode{0};
    std::atomic<bool> connected{false};
    std::atomic<uint64_t> video_frames{0};
    std::atomic<uint64_t> audio_frames{0};
    std::atomic<int> video_width{0};
    std::atomic<int> video_height{0};
    std::atomic<SDL_AudioDeviceID> audio_dev{0};
    std::atomic<bool> hw_failed_permanently{false};
    std::atomic<bool> reset_decoder_flag{false};

    std::mutex info_mutex;
    std::string camera_ip;
    int camera_port = 49000;
    std::string decoder_name = "none";
    std::string status_text = "Connecting...";

    std::mutex toast_mutex;
    std::string toast_text;
    Uint64 toast_until_ms = 0;

    std::vector<int16_t> pcm_buf;
    FrameQueue frame_queue;
};

void log_msg(const std::string& msg) {
    auto now = std::time(nullptr);
    struct tm tm_buf {};
    localtime_r(&now, &tm_buf);
    char ts[32];
    std::strftime(ts, sizeof(ts), "%Y-%m-%d %H:%M:%S", &tm_buf);
    std::fprintf(stderr, "[%s] %s\n", ts, msg.c_str());
    std::fflush(stderr);
}

std::string to_lower_ascii(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

std::string get_exe_dir() {
    char buf[1024];
    ssize_t n = readlink("/proc/self/exe", buf, sizeof(buf) - 1);
    if (n <= 0) return ".";
    buf[n] = '\0';
    std::string path(buf);
    auto slash = path.rfind('/');
    return (slash == std::string::npos) ? "." : path.substr(0, slash);
}

std::string get_default_data_dir() {
    const char* xdg = std::getenv("XDG_CONFIG_HOME");
    if (xdg && xdg[0] != '\0') {
        return std::string(xdg) + "/FreeSpotCam";
    }
    const char* home = std::getenv("HOME");
    if (home && home[0] != '\0') {
        return std::string(home) + "/.config/FreeSpotCam";
    }
    return get_exe_dir();
}

std::string get_appimage_dir() {
    const char* ai = std::getenv("APPIMAGE");
    if (!ai || ai[0] == '\0') return "";
    std::string path(ai);
    auto slash = path.rfind('/');
    return (slash == std::string::npos) ? "." : path.substr(0, slash);
}

bool file_readable(const std::string& path) {
    return !path.empty() && ::access(path.c_str(), R_OK) == 0;
}

std::string find_file_with_fallbacks(const std::string& explicit_path, const char* filename) {
    if (!explicit_path.empty()) return explicit_path;
    std::vector<std::string> candidates;
    std::string ai_dir = get_appimage_dir();
    if (!ai_dir.empty()) {
        candidates.push_back(ai_dir + "/" + filename);
    }
    candidates.push_back(get_default_data_dir() + "/" + filename);
    candidates.push_back(std::string("./") + filename);
    candidates.push_back(get_exe_dir() + "/" + filename);
    candidates.push_back(std::string("/home/pi/free-spot-cam/") + filename);
    for (const auto& c : candidates) {
        if (file_readable(c)) return c;
    }
    return "";
}

void copy_cstr(char* dst, size_t dst_size, const char* src) {
    if (!dst || dst_size == 0) return;
    std::snprintf(dst, dst_size, "%s", src ? src : "");
}

void set_toast(SharedState& state, const std::string& msg) {
    std::lock_guard<std::mutex> lock(state.toast_mutex);
    state.toast_text = msg;
    state.toast_until_ms = SDL_GetTicks64() + 2500;
}

std::string get_toast(SharedState& state, Uint64 now_ms) {
    std::lock_guard<std::mutex> lock(state.toast_mutex);
    if (state.toast_text.empty() || now_ms >= state.toast_until_ms) return "";
    return state.toast_text;
}

// MARK: - libavcodec Video Decoder (h264_v4l2m2m hardware decode + software fallback)

class VideoDecoder {
public:
    explicit VideoDecoder(HwMode hw_mode, SharedState& state)
        : hw_mode_(hw_mode), state_(state) {
        pkt_ = av_packet_alloc();
        frame_ = av_frame_alloc();
    }

    ~VideoDecoder() {
        stop();
        close();
        if (sws_) sws_freeContext(sws_);
        if (frame_) av_frame_free(&frame_);
        if (pkt_) av_packet_free(&pkt_);
    }

    void start() {
        std::lock_guard<std::mutex> lock(pkt_mu_);
        if (worker_.joinable()) return;
        stop_worker_ = false;
        worker_ = std::thread(&VideoDecoder::worker_loop, this);
    }

    void stop() {
        {
            std::lock_guard<std::mutex> lock(pkt_mu_);
            stop_worker_ = true;
        }
        pkt_cv_.notify_all();
        if (worker_.joinable()) worker_.join();
    }

    void reset() {
        {
            std::lock_guard<std::mutex> lock(pkt_mu_);
            pkt_queue_.clear();
            state_.reset_decoder_flag.store(true);
        }
        state_.frame_queue.clear();
        pkt_cv_.notify_one();
    }

    void enqueue_packet(const uint8_t* data, size_t len, uint32_t ts_ms, bool is_keyframe) {
        if (!data || len == 0) return;
        EncodedPacket pkt;
        pkt.data.assign(data, data + len);
        pkt.ts_ms = ts_ms;
        pkt.is_keyframe = is_keyframe;
        {
            std::lock_guard<std::mutex> lock(pkt_mu_);
            constexpr size_t kMaxPktQueue = 24;
            if (pkt_queue_.size() >= kMaxPktQueue) {
                if (is_keyframe) {
                    pkt_queue_.clear();
                } else {
                    auto it = pkt_queue_.begin();
                    while (it != pkt_queue_.end() && it->is_keyframe) ++it;
                    if (it != pkt_queue_.end()) pkt_queue_.erase(it);
                    else pkt_queue_.pop_front();
                }
            }
            pkt_queue_.push_back(std::move(pkt));
        }
        pkt_cv_.notify_one();
    }

    bool open_decoder(bool allow_hw) {
        close();
        using_hw_ = false;
        waiting_for_keyframe_ = true;
        packets_sent_ = 0;
        frames_received_ = 0;

        bool try_hw = allow_hw && (hw_mode_ == HwMode::On ||
                                   (hw_mode_ == HwMode::Auto &&
                                    state_.stream_mode.load() == 0 &&
                                    !state_.hw_failed_permanently.load()));
        if (try_hw) {
            const AVCodec* hw_codec = avcodec_find_decoder_by_name("h264_v4l2m2m");
            if (hw_codec && init_context(hw_codec, true)) {
                using_hw_ = true;
                set_decoder_name("h264_v4l2m2m");
                log_msg("Video decoder opened: h264_v4l2m2m");
                return true;
            }
            if (hw_mode_ == HwMode::On) {
                log_msg("ERROR: Requested h264_v4l2m2m decoder failed to open");
                return false;
            }
            log_msg("h264_v4l2m2m unavailable; falling back to software h264");
            state_.hw_failed_permanently.store(true);
        }

        const AVCodec* sw_codec = avcodec_find_decoder(AV_CODEC_ID_H264);
        if (!sw_codec || !init_context(sw_codec, false)) {
            log_msg("ERROR: Failed to open software H.264 decoder");
            return false;
        }
        using_hw_ = false;
        set_decoder_name("h264");
        log_msg("Video decoder opened: h264 (4 threads)");
        return true;
    }

    void close() {
        if (ctx_) {
            avcodec_free_context(&ctx_);
            ctx_ = nullptr;
        }
        if (sws_) {
            sws_freeContext(sws_);
            sws_ = nullptr;
            sws_w_ = 0;
            sws_h_ = 0;
            sws_fmt_ = AV_PIX_FMT_NONE;
        }
        waiting_for_keyframe_ = true;
        packets_sent_ = 0;
        frames_received_ = 0;
    }

    void decode_packet(const uint8_t* data, size_t len, uint32_t ts_ms, bool is_keyframe) {
        std::lock_guard<std::mutex> lock(dec_mu_);
        if (state_.reset_decoder_flag.exchange(false)) {
            open_decoder(true);
        }
        if (!ctx_ && !open_decoder(true)) return;
        if (len == 0) return;

        if (is_keyframe) {
            waiting_for_keyframe_ = false;
        } else if (waiting_for_keyframe_) {
            return;
        }

        last_in_ts_ms_ = ts_ms;
        av_packet_unref(pkt_);
        if (av_new_packet(pkt_, static_cast<int>(len)) < 0) return;
        std::memcpy(pkt_->data, data, len);
        pkt_->pts = static_cast<int64_t>(ts_ms);
        if (is_keyframe) pkt_->flags |= AV_PKT_FLAG_KEY;

        int ret = avcodec_send_packet(ctx_, pkt_);
        if (ret == AVERROR(EAGAIN)) {
            drain_frames();
            ret = avcodec_send_packet(ctx_, pkt_);
        }
        if (ret < 0 && ret != AVERROR_EOF && ret != AVERROR_INVALIDDATA && ret != AVERROR(EAGAIN)) {
            if (using_hw_ && hw_mode_ == HwMode::Auto) {
                log_msg("h264_v4l2m2m send_packet error (" + std::to_string(ret) + "); falling back to h264");
                state_.hw_failed_permanently.store(true);
                if (open_decoder(false) && is_keyframe) {
                    av_packet_unref(pkt_);
                    if (av_new_packet(pkt_, static_cast<int>(len)) == 0) {
                        std::memcpy(pkt_->data, data, len);
                        pkt_->pts = static_cast<int64_t>(ts_ms);
                        pkt_->flags |= AV_PKT_FLAG_KEY;
                        if (avcodec_send_packet(ctx_, pkt_) == 0) ++packets_sent_;
                        drain_frames();
                    }
                }
            }
            return;
        }
        if (ret == 0) ++packets_sent_;
        drain_frames();

        if (using_hw_ && hw_mode_ == HwMode::Auto && packets_sent_ >= 30 && frames_received_ == 0) {
            log_msg("h264_v4l2m2m produced 0 frames after 30 packets; falling back to h264");
            state_.hw_failed_permanently.store(true);
            open_decoder(false);
        }
    }

private:
    struct EncodedPacket {
        std::vector<uint8_t> data;
        uint32_t ts_ms = 0;
        bool is_keyframe = false;
    };

    void worker_loop() {
        while (true) {
            EncodedPacket pkt;
            bool do_reset = false;
            bool have_pkt = false;
            {
                std::unique_lock<std::mutex> lock(pkt_mu_);
                pkt_cv_.wait(lock, [&]() {
                    return stop_worker_ || state_.reset_decoder_flag.load() || !pkt_queue_.empty();
                });
                if (stop_worker_ && pkt_queue_.empty()) break;
                if (state_.reset_decoder_flag.load()) {
                    do_reset = true;
                }
                if (!pkt_queue_.empty()) {
                    pkt = std::move(pkt_queue_.front());
                    pkt_queue_.pop_front();
                    have_pkt = true;
                }
            }
            if (do_reset && !have_pkt) {
                std::lock_guard<std::mutex> dlock(dec_mu_);
                if (state_.reset_decoder_flag.exchange(false)) {
                    open_decoder(true);
                }
                continue;
            }
            if (have_pkt) {
                decode_packet(pkt.data.data(), pkt.data.size(), pkt.ts_ms, pkt.is_keyframe);
            }
        }
    }
    bool init_context(const AVCodec* codec, bool is_hw) {
        ctx_ = avcodec_alloc_context3(codec);
        if (!ctx_) return false;
        if (is_hw) {
            ctx_->thread_count = 1;
        } else {
            ctx_->thread_count = 4;
            ctx_->flags |= AV_CODEC_FLAG_LOW_DELAY;
            ctx_->flags2 |= AV_CODEC_FLAG2_FAST;
        }
        if (avcodec_open2(ctx_, codec, nullptr) < 0) {
            avcodec_free_context(&ctx_);
            ctx_ = nullptr;
            return false;
        }
        return true;
    }

    void set_decoder_name(const std::string& name) {
        std::lock_guard<std::mutex> lock(state_.info_mutex);
        state_.decoder_name = name;
    }

    void drain_frames() {
        while (ctx_) {
            int ret = avcodec_receive_frame(ctx_, frame_);
            if (ret == AVERROR(EAGAIN) || ret == AVERROR_EOF || ret < 0) break;
            if (frame_->width <= 0 || frame_->height <= 0) {
                av_frame_unref(frame_);
                continue;
            }
            ++frames_received_;
            publish_frame(frame_);
            av_frame_unref(frame_);
        }
    }

    void publish_frame(const AVFrame* f) {
        const int w = f->width;
        const int h = f->height;
        const int cw = w / 2;
        const int ch = h / 2;
        const auto fmt = static_cast<AVPixelFormat>(f->format);

        VideoFrame vf = state_.frame_queue.acquire_buffer();
        vf.width = w;
        vf.height = h;
        vf.ts_ms = (f->pts != AV_NOPTS_VALUE && f->pts >= 0) ? static_cast<uint32_t>(f->pts) : last_in_ts_ms_;
        vf.y.resize(static_cast<size_t>(w) * static_cast<size_t>(h));
        vf.u.resize(static_cast<size_t>(cw) * static_cast<size_t>(ch));
        vf.v.resize(static_cast<size_t>(cw) * static_cast<size_t>(ch));

        if (fmt == AV_PIX_FMT_YUV420P || fmt == AV_PIX_FMT_YUVJ420P) {
            for (int row = 0; row < h; ++row) {
                std::memcpy(vf.y.data() + static_cast<size_t>(row) * w,
                            f->data[0] + static_cast<size_t>(row) * f->linesize[0],
                            static_cast<size_t>(w));
            }
            for (int row = 0; row < ch; ++row) {
                std::memcpy(vf.u.data() + static_cast<size_t>(row) * cw,
                            f->data[1] + static_cast<size_t>(row) * f->linesize[1],
                            static_cast<size_t>(cw));
                std::memcpy(vf.v.data() + static_cast<size_t>(row) * cw,
                            f->data[2] + static_cast<size_t>(row) * f->linesize[2],
                            static_cast<size_t>(cw));
            }
        } else {
            if (!sws_ || sws_w_ != w || sws_h_ != h || sws_fmt_ != fmt) {
                sws_ = sws_getCachedContext(sws_, w, h, fmt, w, h, AV_PIX_FMT_YUV420P,
                                            SWS_BILINEAR, nullptr, nullptr, nullptr);
                sws_w_ = w;
                sws_h_ = h;
                sws_fmt_ = fmt;
            }
            if (!sws_) {
                state_.frame_queue.recycle(std::move(vf));
                return;
            }
            uint8_t* dst_data[4] = {vf.y.data(), vf.u.data(), vf.v.data(), nullptr};
            int dst_linesize[4] = {w, cw, cw, 0};
            sws_scale(sws_, f->data, f->linesize, 0, h, dst_data, dst_linesize);
        }

        bool has_y_avg = false;
        double y_avg = 0.0;
        if (state_.frame_queue.compute_y_avg.load()) {
            uint64_t sum = 0;
            uint64_t count = 0;
            for (int row = 0; row < h; row += 16) {
                const uint8_t* row_ptr = vf.y.data() + static_cast<size_t>(row) * w;
                for (int col = 0; col < w; col += 16) {
                    sum += row_ptr[col];
                    ++count;
                }
            }
            y_avg = count > 0 ? static_cast<double>(sum) / static_cast<double>(count) : 0.0;
            has_y_avg = true;
        }

        state_.frame_queue.push_ready(std::move(vf), has_y_avg, y_avg);
        state_.video_width.store(w);
        state_.video_height.store(h);
        state_.video_frames.fetch_add(1);
    }

    HwMode hw_mode_;
    SharedState& state_;
    std::mutex dec_mu_;
    std::mutex pkt_mu_;
    std::condition_variable pkt_cv_;
    std::deque<EncodedPacket> pkt_queue_;
    bool stop_worker_ = false;
    std::thread worker_;
    uint32_t last_in_ts_ms_ = 0;
    AVCodecContext* ctx_ = nullptr;
    AVPacket* pkt_ = nullptr;
    AVFrame* frame_ = nullptr;
    SwsContext* sws_ = nullptr;
    int sws_w_ = 0;
    int sws_h_ = 0;
    AVPixelFormat sws_fmt_ = AV_PIX_FMT_NONE;
    bool using_hw_ = false;
    bool waiting_for_keyframe_ = true;
    int packets_sent_ = 0;
    int frames_received_ = 0;
};

struct CallbackContext {
    SharedState* state = nullptr;
    VideoDecoder* decoder = nullptr;
    FscAecProcessor aec{nullptr, "aec-pi"};
};

void on_owsp_status(void* user_data, FscStatus status, const char* host, int port, int /*mode*/, const char* msg) {
    auto* ctx = static_cast<CallbackContext*>(user_data);
    auto& state = *ctx->state;
    {
        std::lock_guard<std::mutex> lock(state.info_mutex);
        if (host && host[0] != '\0') state.camera_ip = host;
        if (port > 0) state.camera_port = port;
        state.status_text = (msg && msg[0] != '\0') ? msg : "Connecting...";
    }
    bool is_conn = (status == FSC_STATUS_CONNECTED);
    bool was_conn = state.connected.exchange(is_conn);
    if (is_conn && !was_conn) {
        state.reset_decoder_flag.store(true);
    }
}

void on_owsp_video(void* user_data, const uint8_t* data, size_t len, uint32_t ts, int is_keyframe) {
    auto* ctx = static_cast<CallbackContext*>(user_data);
    ctx->decoder->enqueue_packet(data, len, ts, is_keyframe != 0);
}

void on_owsp_audio(void* user_data, const uint8_t* data, size_t len, uint32_t /*ts*/) {
    auto* ctx = static_cast<CallbackContext*>(user_data);
    auto& state = *ctx->state;
    if (len == 0) return;
    state.audio_frames.fetch_add(1);
    SDL_AudioDeviceID dev = state.audio_dev.load();
    const int vol = state.volume_pct.load();
    if (dev == 0 || state.muted.load() || vol <= 0) return;

    state.pcm_buf.resize(len);
    fsc_alaw_decode(data, state.pcm_buf.data(), len);
    ctx->aec.process(state.pcm_buf.data(), len);
    if (vol < 100) {
        const int32_t gain_q12 = (vol * 4096) / 100;
        for (size_t i = 0; i < len; ++i) {
            int32_t s = (static_cast<int32_t>(state.pcm_buf[i]) * gain_q12) >> 12;
            if (s > 32767) s = 32767;
            else if (s < -32768) s = -32768;
            state.pcm_buf[i] = static_cast<int16_t>(s);
        }
    }
    if (SDL_GetQueuedAudioSize(dev) > kMaxAudioQueueBytes) {
        SDL_ClearQueuedAudio(dev);
    }
    SDL_QueueAudio(dev, state.pcm_buf.data(), static_cast<Uint32>(len * sizeof(int16_t)));
}

void on_ptz_toast(void* user_data, const char* msg, int /*ok*/) {
    auto* state = static_cast<SharedState*>(user_data);
    if (msg && msg[0] != '\0') set_toast(*state, msg);
}

// MARK: - CLI & Self-Test

void print_usage(const char* prog) {
    std::fprintf(stderr,
        "Usage: %s [options]\n"
        "  --config <path>      Path to config.json\n"
        "  --uid <uid>          Camera UID\n"
        "  --sn <sn>            Camera serial number\n"
        "  --channel <n>        Channel index (default: 0)\n"
        "  --ip <ip>            Skip LAN discovery and connect to IP\n"
        "  --port <port>        TCP port (default: 49000)\n"
        "  --mode <0|1>         0 = 1080p main stream, 1 = 360p sub-stream\n"
        "  --hw <auto|on|off>   Hardware decode (h264_v4l2m2m) mode (default: auto)\n"
        "  --fullscreen         Start in fullscreen mode\n"
        "  --windowed           Start in windowed mode (768x432)\n"
        "  --show-hud           Keep touch UI buttons always visible\n"
        "  --setup-port <port>  Port for phone web setup portal (default: 8099)\n"
        "  --setup-open         Open phone web setup portal on launch\n"
        "  --cloud-auth <path>  Path to cloud_auth.json for PTZ control\n"
        "  --test-ptz           Verify cloud PTZ login/endpoint and exit\n"
        "  --test-login-list    Verify cloud login & camera list and exit\n"
        "  --check-update       Check GitHub Releases for updates (JSON) and exit\n"
        "  --mute               Start muted\n"
        "  --volume <0-100>     Initial software audio volume percent (default: 100)\n"
        "  --self-test <sec>    Headless test mode; prints JSON and exits\n",
        prog);
}

bool parse_args(int argc, char** argv, CliOptions& opts) {
    fsc_config_init_defaults(&opts.core_cfg);
    std::string explicit_cfg;
    std::string explicit_cloud;
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--config") == 0 && i + 1 < argc) explicit_cfg = argv[++i];
        else if (std::strcmp(argv[i], "--cloud-auth") == 0 && i + 1 < argc) explicit_cloud = argv[++i];
    }

    opts.config_path = find_file_with_fallbacks(explicit_cfg, "config.json");
    if (!opts.config_path.empty()) {
        fsc_load_config_file(opts.config_path.c_str(), &opts.core_cfg);
    }
    opts.core_cfg.mode = 0; // Fixed 1080p default unless explicitly overridden via --mode

    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if ((arg == "--config" || arg == "--cloud-auth") && i + 1 < argc) {
            ++i;
        } else if (arg == "--uid" && i + 1 < argc) {
            copy_cstr(opts.core_cfg.uid, sizeof(opts.core_cfg.uid), argv[++i]);
        } else if (arg == "--sn" && i + 1 < argc) {
            copy_cstr(opts.core_cfg.sn, sizeof(opts.core_cfg.sn), argv[++i]);
        } else if (arg == "--channel" && i + 1 < argc) {
            opts.core_cfg.channel = std::atoi(argv[++i]);
        } else if (arg == "--ip" && i + 1 < argc) {
            copy_cstr(opts.core_cfg.ip, sizeof(opts.core_cfg.ip), argv[++i]);
        } else if (arg == "--port" && i + 1 < argc) {
            opts.core_cfg.port = std::atoi(argv[++i]);
        } else if (arg == "--mode" && i + 1 < argc) {
            opts.core_cfg.mode = std::atoi(argv[++i]) ? 1 : 0;
        } else if (arg == "--hw" && i + 1 < argc) {
            std::string hw = to_lower_ascii(argv[++i]);
            if (hw == "on") opts.hw_mode = HwMode::On;
            else if (hw == "off") opts.hw_mode = HwMode::Off;
            else opts.hw_mode = HwMode::Auto;
        } else if (arg == "--fullscreen") {
            opts.fullscreen = true;
        } else if (arg == "--windowed") {
            opts.fullscreen = false;
        } else if (arg == "--show-hud") {
            opts.show_hud = true;
        } else if (arg == "--vol-open") {
            opts.vol_open = true;
        } else if (arg == "--ptz-open") {
            opts.ptz_open = true;
        } else if (arg == "--setup-open") {
            opts.setup_open = true;
        } else if (arg == "--setup-port" && i + 1 < argc) {
            int p = std::atoi(argv[++i]);
            if (p > 0 && p < 65536) opts.setup_port = p;
        } else if (arg == "--test-ptz") {
            opts.test_ptz = true;
        } else if (arg == "--test-login-list") {
            opts.test_login_list = true;
        } else if (arg == "--check-update") {
            opts.check_update = true;
        } else if (arg == "--mute") {
            opts.mute = true;
        } else if (arg == "--volume" && i + 1 < argc) {
            opts.volume_pct = std::max(0, std::min(100, std::atoi(argv[++i])));
            if (opts.volume_pct == 0) opts.mute = true;
        } else if (arg == "--self-test" && i + 1 < argc) {
            opts.self_test_sec = std::atoi(argv[++i]);
        } else if (arg == "-h" || arg == "--help") {
            print_usage(argv[0]);
            return false;
        } else {
            std::fprintf(stderr, "Unknown argument: %s\n", arg.c_str());
            print_usage(argv[0]);
            return false;
        }
    }

    opts.cloud_auth_path = find_file_with_fallbacks(explicit_cloud, "cloud_auth.json");
    const bool in_appimage = (std::getenv("APPIMAGE") != nullptr && std::getenv("APPIMAGE")[0] != '\0');
    const std::string default_save_dir = in_appimage ? get_default_data_dir() : get_exe_dir();
    opts.config_save_path = !opts.config_path.empty() ? opts.config_path : (default_save_dir + "/config.json");
    opts.cloud_auth_save_path = !opts.cloud_auth_path.empty() ? opts.cloud_auth_path : (default_save_dir + "/cloud_auth.json");
    fsc_load_cloud_auth_file(opts.cloud_auth_path.empty() ? nullptr : opts.cloud_auth_path.c_str(),
                             opts.core_cfg.uid, &opts.cloud_auth);
    return true;
}

// MARK: - Embedded Phone Web Setup Portal

std::string json_esc(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 4);
    for (char c : s) {
        if (c == '\\' || c == '"') {
            out.push_back('\\');
            out.push_back(c);
        } else if (c == '\n') {
            out += "\\n";
        } else if (c == '\r') {
            out += "\\r";
        } else if (c == '\t') {
            out += "\\t";
        } else {
            out.push_back(c);
        }
    }
    return out;
}

int run_login_list_test(const CliOptions& opts) {
    if (!opts.cloud_auth.enabled) {
        std::printf("{\"ok\":false,\"error\":\"cloud_auth_missing\"}\n");
        std::fflush(stdout);
        return 1;
    }
    constexpr int kMaxCams = 64;
    FscCameraInfo cams[kMaxCams] {};
    int count = 0;
    char err[512] = {};
    int ok = fsc_cloud_login_and_list(opts.cloud_auth.base_url,
                                      opts.cloud_auth.email,
                                      opts.cloud_auth.password,
                                      cams, kMaxCams, &count,
                                      err, sizeof(err));
    if (!ok) {
        std::printf("{\"ok\":false,\"error\":\"%s\"}\n", json_esc(err).c_str());
        std::fflush(stdout);
        return 1;
    }
    std::ostringstream oss;
    oss << "{\"ok\":true,\"count\":" << count << ",\"cameras\":[";
    for (int i = 0; i < count; ++i) {
        if (i > 0) oss << ",";
        oss << "{\"sn\":\"" << json_esc(cams[i].sn) << "\""
            << ",\"uid\":\"" << json_esc(cams[i].uid) << "\""
            << ",\"cid\":\"" << json_esc(cams[i].cid) << "\""
            << ",\"cname\":\"" << json_esc(cams[i].cname) << "\""
            << ",\"pt_enable\":" << (cams[i].pt_enable ? "true" : "false")
            << ",\"alive\":" << (cams[i].alive ? "true" : "false") << "}";
    }
    oss << "]}\n";
    std::fputs(oss.str().c_str(), stdout);
    std::fflush(stdout);
    return 0;
}

class WebSetupServer {
public:
    struct ReloadRequest {
        bool config_changed = false;
        FscConfig cfg {};
        FscCloudAuth auth {};
        std::string toast;
    };

    WebSetupServer(int port, const std::string& cfg_save_path, const std::string& auth_save_path) {
        FscSetupCallbacks cbs {};
        cbs.user_data = this;
        cbs.on_reload = &WebSetupServer::on_reload_cb;
        cbs.on_state_changed = &WebSetupServer::on_state_cb;
        srv_ = fsc_setup_create(port, cfg_save_path.c_str(), auth_save_path.c_str(), &cbs);
    }

    ~WebSetupServer() {
        if (srv_) {
            fsc_setup_destroy(srv_);
            srv_ = nullptr;
        }
    }

    void update_snapshot(const FscConfig& cfg, const FscCloudAuth& auth, bool ptz_enabled) {
        if (srv_) fsc_setup_update_snapshot(srv_, &cfg, &auth, ptz_enabled ? 1 : 0);
    }

    bool start() { return srv_ && fsc_setup_start(srv_) != 0; }
    void stop() { if (srv_) fsc_setup_stop(srv_); }
    bool is_running() const { return srv_ && fsc_setup_is_running(srv_) != 0; }
    void check_auto_stop() {}

    std::string url_lower() const {
        char buf[256] {};
        if (srv_) fsc_setup_get_url(srv_, buf, sizeof(buf));
        return std::string(buf);
    }

    std::string url_upper() const {
        std::string s = url_lower();
        for (char& c : s) {
            if (c >= 'a' && c <= 'z') c = static_cast<char>(c - 'a' + 'A');
        }
        return s;
    }

    bool consume_reload(ReloadRequest& out) {
        std::lock_guard<std::mutex> lock(mu_);
        if (!has_reload_) return false;
        out = pending_reload_;
        has_reload_ = false;
        return true;
    }

private:
    static void on_reload_cb(void* ud, int cfg_changed, const FscConfig* new_cfg, const FscCloudAuth* new_auth, const char* toast) {
        auto* self = static_cast<WebSetupServer*>(ud);
        if (!self) return;
        std::lock_guard<std::mutex> lock(self->mu_);
        self->pending_reload_.config_changed = (cfg_changed != 0);
        if (new_cfg) self->pending_reload_.cfg = *new_cfg;
        if (new_auth) self->pending_reload_.auth = *new_auth;
        self->pending_reload_.toast = toast ? toast : "";
        self->has_reload_ = true;
    }

    static void on_state_cb(void*, int, const char*) {}

    FscSetupServer* srv_ = nullptr;
    std::mutex mu_;
    bool has_reload_ = false;
    ReloadRequest pending_reload_ {};
};

int run_self_test(const CliOptions& opts, SharedState& state) {
    const int duration = std::max(1, opts.self_test_sec);
    state.frame_queue.compute_y_avg.store(true);
    VideoDecoder decoder(opts.hw_mode, state);
    decoder.start();
    CallbackContext cb_ctx {&state, &decoder};
    FscOwspCallbacks cbs {&cb_ctx, &on_owsp_status, &on_owsp_video, &on_owsp_audio};
    FscOwspClient* client = fsc_owsp_create(&opts.core_cfg, &cbs);
    fsc_owsp_start(client);

    auto start = std::chrono::steady_clock::now();
    bool counting = false;
    auto count_start = start;
    uint64_t frames_at_start = 0;

    while (true) {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        auto now = std::chrono::steady_clock::now();
        uint64_t vf = state.video_frames.load();
        if (!counting && vf >= 1) {
            counting = true;
            count_start = now;
            frames_at_start = vf;
        }
        if (counting && std::chrono::duration<double>(now - count_start).count() >= duration) break;
        if (!counting && std::chrono::duration<double>(now - start).count() >= duration + 8) break;
    }

    auto end = std::chrono::steady_clock::now();
    double elapsed = counting ? std::chrono::duration<double>(end - count_start).count()
                              : std::chrono::duration<double>(end - start).count();
    fsc_owsp_destroy(client);
    decoder.stop();

    uint64_t vf = state.video_frames.load();
    uint64_t af = state.audio_frames.load();
    uint64_t vf_window = counting ? (vf - frames_at_start + 1) : vf;
    double fps = (elapsed > 0.05) ? static_cast<double>(vf_window) / elapsed : 0.0;
    int w = state.video_width.load();
    int h = state.video_height.load();
    double y_avg = 0.0;
    {
        std::lock_guard<std::mutex> lock(state.frame_queue.mutex);
        y_avg = state.frame_queue.last_y_avg;
    }

    std::string cam_ip;
    int cam_port = opts.core_cfg.port;
    std::string decoder_name;
    {
        std::lock_guard<std::mutex> lock(state.info_mutex);
        cam_ip = state.camera_ip;
        cam_port = state.camera_port;
        decoder_name = state.decoder_name;
    }

    bool ok = (vf >= 10 && w > 0 && h > 0);
    std::printf(
        "{\"connected\":%s,\"camera_ip\":\"%s\",\"port\":%d,\"mode\":%d,"
        "\"decoder\":\"%s\",\"width\":%d,\"height\":%d,"
        "\"video_frames\":%llu,\"audio_frames\":%llu,\"fps\":%.2f,\"y_avg\":%.2f}\n",
        (vf > 0) ? "true" : "false",
        cam_ip.c_str(),
        cam_port,
        opts.core_cfg.mode,
        decoder_name.c_str(),
        w,
        h,
        static_cast<unsigned long long>(vf),
        static_cast<unsigned long long>(af),
        fps,
        y_avg);
    std::fflush(stdout);
    return ok ? 0 : 1;
}

// MARK: - QR Code Encoder (backed by shared core fsc_qr_encode)

struct QrCode {
    int size = 0;
    std::vector<uint8_t> modules;

    bool get(int x, int y) const {
        return x >= 0 && y >= 0 && x < size && y < size && modules[static_cast<size_t>(y * size + x)] != 0;
    }
};

QrCode encode_qr_v3m(const std::string& text) {
    QrCode qr;
    qr.modules.resize(29 * 29, 0);
    int sz = 0;
    if (fsc_qr_encode(text.c_str(), qr.modules.data(), qr.modules.size(), &sz) && sz > 0) {
        qr.size = sz;
    } else {
        qr.modules.clear();
    }
    return qr;
}

// MARK: - Touch UI Overlay (5x7 bitmap font + vector icons)

SDL_Rect compute_letterbox_rect(int dst_w, int dst_h, int src_w, int src_h) {
    SDL_Rect r {0, 0, dst_w, dst_h};
    if (dst_w <= 0 || dst_h <= 0 || src_w <= 0 || src_h <= 0) return r;
    double dst_ar = static_cast<double>(dst_w) / static_cast<double>(dst_h);
    double src_ar = static_cast<double>(src_w) / static_cast<double>(src_h);
    if (src_ar > dst_ar) {
        r.w = dst_w;
        r.h = static_cast<int>(std::llround(static_cast<double>(dst_w) / src_ar));
        r.x = 0;
        r.y = (dst_h - r.h) / 2;
    } else {
        r.h = dst_h;
        r.w = static_cast<int>(std::llround(static_cast<double>(dst_h) * src_ar));
        r.x = (dst_w - r.w) / 2;
        r.y = 0;
    }
    return r;
}

struct Glyph5x7 {
    char ch;
    uint8_t rows[7];
};

const Glyph5x7 kFont5x7[] = {
    {' ', {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00}},
    {'.', {0x00, 0x00, 0x00, 0x00, 0x00, 0x0C, 0x0C}},
    {':', {0x00, 0x0C, 0x0C, 0x00, 0x0C, 0x0C, 0x00}},
    {'-', {0x00, 0x00, 0x00, 0x1F, 0x00, 0x00, 0x00}},
    {'/', {0x01, 0x02, 0x02, 0x04, 0x08, 0x08, 0x10}},
    {'%', {0x18, 0x19, 0x02, 0x04, 0x08, 0x13, 0x03}},
    {'+', {0x00, 0x04, 0x04, 0x1F, 0x04, 0x04, 0x00}},
    {'0', {0x0E, 0x11, 0x13, 0x15, 0x19, 0x11, 0x0E}},
    {'1', {0x04, 0x0C, 0x04, 0x04, 0x04, 0x04, 0x0E}},
    {'2', {0x0E, 0x11, 0x01, 0x02, 0x04, 0x08, 0x1F}},
    {'3', {0x1F, 0x02, 0x04, 0x02, 0x01, 0x11, 0x0E}},
    {'4', {0x02, 0x06, 0x0A, 0x12, 0x1F, 0x02, 0x02}},
    {'5', {0x1F, 0x10, 0x1E, 0x01, 0x01, 0x11, 0x0E}},
    {'6', {0x06, 0x08, 0x10, 0x1E, 0x11, 0x11, 0x0E}},
    {'7', {0x1F, 0x01, 0x02, 0x04, 0x08, 0x08, 0x08}},
    {'8', {0x0E, 0x11, 0x11, 0x0E, 0x11, 0x11, 0x0E}},
    {'9', {0x0E, 0x11, 0x11, 0x0F, 0x01, 0x02, 0x0C}},
    {'A', {0x0E, 0x11, 0x11, 0x1F, 0x11, 0x11, 0x11}},
    {'B', {0x1E, 0x11, 0x11, 0x1E, 0x11, 0x11, 0x1E}},
    {'C', {0x0E, 0x11, 0x10, 0x10, 0x10, 0x11, 0x0E}},
    {'D', {0x1C, 0x12, 0x11, 0x11, 0x11, 0x12, 0x1C}},
    {'E', {0x1F, 0x10, 0x10, 0x1E, 0x10, 0x10, 0x1F}},
    {'F', {0x1F, 0x10, 0x10, 0x1E, 0x10, 0x10, 0x10}},
    {'G', {0x0E, 0x11, 0x10, 0x17, 0x11, 0x11, 0x0F}},
    {'H', {0x11, 0x11, 0x11, 0x1F, 0x11, 0x11, 0x11}},
    {'I', {0x0E, 0x04, 0x04, 0x04, 0x04, 0x04, 0x0E}},
    {'J', {0x07, 0x02, 0x02, 0x02, 0x12, 0x12, 0x0C}},
    {'K', {0x11, 0x12, 0x14, 0x18, 0x14, 0x12, 0x11}},
    {'L', {0x10, 0x10, 0x10, 0x10, 0x10, 0x10, 0x1F}},
    {'M', {0x11, 0x1B, 0x15, 0x15, 0x11, 0x11, 0x11}},
    {'N', {0x11, 0x19, 0x15, 0x13, 0x11, 0x11, 0x11}},
    {'O', {0x0E, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0E}},
    {'P', {0x1E, 0x11, 0x11, 0x1E, 0x10, 0x10, 0x10}},
    {'Q', {0x0E, 0x11, 0x11, 0x11, 0x15, 0x12, 0x0D}},
    {'R', {0x1E, 0x11, 0x11, 0x1E, 0x14, 0x12, 0x11}},
    {'S', {0x0F, 0x10, 0x10, 0x0E, 0x01, 0x01, 0x1E}},
    {'T', {0x1F, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04}},
    {'U', {0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0E}},
    {'V', {0x11, 0x11, 0x11, 0x11, 0x11, 0x0A, 0x04}},
    {'W', {0x11, 0x11, 0x11, 0x15, 0x15, 0x1B, 0x11}},
    {'X', {0x11, 0x11, 0x0A, 0x04, 0x0A, 0x11, 0x11}},
    {'Y', {0x11, 0x11, 0x0A, 0x04, 0x04, 0x04, 0x04}},
    {'Z', {0x1F, 0x01, 0x02, 0x04, 0x08, 0x10, 0x1F}},
};

const uint8_t* find_glyph_rows(char c) {
    char uc = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    for (const auto& g : kFont5x7) {
        if (g.ch == uc) return g.rows;
    }
    return kFont5x7[0].rows;
}

int measure_text_width(const std::string& text, int scale) {
    if (text.empty()) return 0;
    return static_cast<int>(text.size()) * (6 * scale) - scale;
}

void draw_text(SDL_Renderer* r, int x, int y, const std::string& text, int scale, SDL_Color col) {
    SDL_SetRenderDrawColor(r, col.r, col.g, col.b, col.a);
    int cx = x;
    for (char c : text) {
        const uint8_t* rows = find_glyph_rows(c);
        for (int row = 0; row < 7; ++row) {
            uint8_t bits = rows[row];
            for (int col_i = 0; col_i < 5; ++col_i) {
                if (bits & (1u << (4 - col_i))) {
                    SDL_Rect px {cx + col_i * scale, y + row * scale, scale, scale};
                    SDL_RenderFillRect(r, &px);
                }
            }
        }
        cx += 6 * scale;
    }
}

void draw_text_centered(SDL_Renderer* r, const SDL_Rect& rect, const std::string& text, int scale, SDL_Color col) {
    int tw = measure_text_width(text, scale);
    int th = 7 * scale;
    draw_text(r, rect.x + (rect.w - tw) / 2, rect.y + (rect.h - th) / 2, text, scale, col);
}

void draw_panel(SDL_Renderer* r, const SDL_Rect& rect, SDL_Color bg, SDL_Color border) {
    SDL_SetRenderDrawColor(r, bg.r, bg.g, bg.b, bg.a);
    SDL_RenderFillRect(r, &rect);
    SDL_SetRenderDrawColor(r, border.r, border.g, border.b, border.a);
    SDL_RenderDrawRect(r, &rect);
}

void draw_status_dot(SDL_Renderer* r, int cx, int cy, int rad, SDL_Color col) {
    SDL_SetRenderDrawColor(r, col.r, col.g, col.b, col.a);
    SDL_Rect hbar {cx - rad, cy - rad + 2, rad * 2, (rad - 2) * 2};
    SDL_Rect vbar {cx - rad + 2, cy - rad, (rad - 2) * 2, rad * 2};
    SDL_RenderFillRect(r, &hbar);
    SDL_RenderFillRect(r, &vbar);
}

// MARK: - 4x4 Supersampled Anti-Aliased SDF Vector Icons (zero external deps)

float sd_segment(float px, float py, float ax, float ay, float bx, float by) {
    float pax = px - ax, pay = py - ay;
    float bax = bx - ax, bay = by - ay;
    float denom = bax * bax + bay * bay;
    float h = (denom > 1e-6f) ? std::max(0.0f, std::min(1.0f, (pax * bax + pay * bay) / denom)) : 0.0f;
    float dx = pax - bax * h;
    float dy = pay - bay * h;
    return std::sqrt(dx * dx + dy * dy);
}

float sd_circle(float px, float py, float cx, float cy, float r) {
    float dx = px - cx, dy = py - cy;
    return std::sqrt(dx * dx + dy * dy) - r;
}

float sd_rbox(float px, float py, float cx, float cy, float hx, float hy, float r) {
    float dx = std::fabs(px - cx) - hx + r;
    float dy = std::fabs(py - cy) - hy + r;
    float ox = std::max(dx, 0.0f);
    float oy = std::max(dy, 0.0f);
    return std::sqrt(ox * ox + oy * oy) + std::min(std::max(dx, dy), 0.0f) - r;
}

float sd_arc_right(float px, float py, float cx, float cy, float r, float half_angle, float half_w) {
    float dx = px - cx;
    float dy = py - cy;
    float ang = std::atan2(dy, dx);
    if (std::fabs(ang) <= half_angle) {
        return std::fabs(std::sqrt(dx * dx + dy * dy) - r) - half_w;
    }
    float ex = cx + r * std::cos(half_angle);
    float ey1 = cy + r * std::sin(half_angle);
    float ey2 = cy - r * std::sin(half_angle);
    float d1 = std::sqrt((px - ex) * (px - ex) + (py - ey1) * (py - ey1));
    float d2 = std::sqrt((px - ex) * (px - ex) + (py - ey2) * (py - ey2));
    return std::min(d1, d2) - half_w;
}

float sd_speaker_body(float x, float y) {
    // Rounded rectangular base on the left
    float box = sd_rbox(x, y, -0.44f, 0.0f, 0.22f, 0.23f, 0.06f);
    // Flared trapezoid cone from x=-0.32 to x=0.04
    float cone = 10.0f;
    if (x >= -0.34f && x <= 0.06f) {
        float t = std::max(0.0f, std::min(1.0f, (x + 0.34f) / 0.40f));
        float half_h = 0.21f + t * 0.36f;
        float d_tb = std::fabs(y) - half_h;
        float d_lr = std::max(-0.34f - x, x - 0.06f);
        cone = std::max(d_tb, d_lr);
    }
    // Slight rounding for vertical edges of cone
    float d_back = sd_segment(x, y, -0.32f, -0.20f, -0.32f, 0.20f) - 0.03f;
    float d_front = sd_segment(x, y, 0.04f, -0.53f, 0.04f, 0.53f) - 0.04f;
    float d_top = sd_segment(x, y, -0.32f, -0.20f, 0.04f, -0.53f) - 0.035f;
    float d_bot = sd_segment(x, y, -0.32f, 0.20f, 0.04f, 0.53f) - 0.035f;
    return std::min({box, cone, d_back, d_front, d_top, d_bot});
}

float sd_chevron(float x, float y, int dir) {
    // Base points UP (tip at ry = -0.26); rotate for down/left/right
    float rx = x, ry = y;
    if (dir == 1) { ry = -y; }               // DOWN: tip at y = +0.26
    else if (dir == 2) { rx = -y; ry = x; }  // LEFT: tip at x = -0.26
    else if (dir == 3) { rx = y; ry = -x; }  // RIGHT: tip at x = +0.26
    float d1 = sd_segment(rx, ry, -0.44f, 0.20f, 0.0f, -0.26f) - 0.11f;
    float d2 = sd_segment(rx, ry, 0.0f, -0.26f, 0.44f, 0.20f) - 0.11f;
    return std::min(d1, d2);
}

struct IconSet {
    SDL_Texture* speaker_mute = nullptr;
    SDL_Texture* speaker_low = nullptr;
    SDL_Texture* speaker_mid = nullptr;
    SDL_Texture* speaker_high = nullptr;
    SDL_Texture* ptz = nullptr;
    SDL_Texture* full_enter = nullptr;
    SDL_Texture* full_exit = nullptr;
    SDL_Texture* account = nullptr;
    SDL_Texture* close_x = nullptr;
    SDL_Texture* home = nullptr;
    SDL_Texture* chev_up = nullptr;
    SDL_Texture* chev_down = nullptr;
    SDL_Texture* chev_left = nullptr;
    SDL_Texture* chev_right = nullptr;
    SDL_Texture* plus = nullptr;
    SDL_Texture* minus = nullptr;
    SDL_Texture* update = nullptr;
    SDL_Texture* devices = nullptr;
    SDL_Texture* music = nullptr;
    SDL_Texture* zoom = nullptr;
    SDL_Texture* track = nullptr;

    template <typename Fn>
    static SDL_Texture* bake(SDL_Renderer* r, int sz, Fn sdf) {
        std::vector<uint8_t> rgba(static_cast<size_t>(sz * sz * 4), 255);
        constexpr int kSS = 4;
        for (int py = 0; py < sz; ++py) {
            for (int px = 0; px < sz; ++px) {
                int inside = 0;
                for (int sy = 0; sy < kSS; ++sy) {
                    float ny = ((static_cast<float>(py) + (static_cast<float>(sy) + 0.5f) / kSS) / sz) * 2.0f - 1.0f;
                    for (int sx = 0; sx < kSS; ++sx) {
                        float nx = ((static_cast<float>(px) + (static_cast<float>(sx) + 0.5f) / kSS) / sz) * 2.0f - 1.0f;
                        if (sdf(nx, ny) <= 0.0f) ++inside;
                    }
                }
                size_t idx = static_cast<size_t>((py * sz + px) * 4);
                rgba[idx + 0] = 255;
                rgba[idx + 1] = 255;
                rgba[idx + 2] = 255;
                rgba[idx + 3] = static_cast<uint8_t>((inside * 255) / (kSS * kSS));
            }
        }
        SDL_Texture* tex = SDL_CreateTexture(r, SDL_PIXELFORMAT_RGBA32, SDL_TEXTUREACCESS_STATIC, sz, sz);
        if (tex) {
            SDL_UpdateTexture(tex, nullptr, rgba.data(), sz * 4);
            SDL_SetTextureBlendMode(tex, SDL_BLENDMODE_BLEND);
        }
        return tex;
    }

    void init(SDL_Renderer* r) {
        constexpr int kSz = 64;
        speaker_mute = bake(r, kSz, [](float x, float y) {
            float body = sd_speaker_body(x, y);
            float x1 = sd_segment(x, y, 0.28f, -0.22f, 0.70f, 0.22f) - 0.075f;
            float x2 = sd_segment(x, y, 0.28f, 0.22f, 0.70f, -0.22f) - 0.075f;
            return std::min({body, x1, x2});
        });
        speaker_low = bake(r, kSz, [](float x, float y) {
            return std::min(sd_speaker_body(x, y),
                            sd_arc_right(x, y, 0.04f, 0.0f, 0.28f, 0.72f, 0.065f));
        });
        speaker_mid = bake(r, kSz, [](float x, float y) {
            float d = sd_speaker_body(x, y);
            d = std::min(d, sd_arc_right(x, y, 0.04f, 0.0f, 0.26f, 0.70f, 0.06f));
            d = std::min(d, sd_arc_right(x, y, 0.04f, 0.0f, 0.48f, 0.74f, 0.06f));
            return d;
        });
        speaker_high = bake(r, kSz, [](float x, float y) {
            float d = sd_speaker_body(x, y);
            d = std::min(d, sd_arc_right(x, y, 0.04f, 0.0f, 0.24f, 0.68f, 0.055f));
            d = std::min(d, sd_arc_right(x, y, 0.04f, 0.0f, 0.45f, 0.72f, 0.055f));
            d = std::min(d, sd_arc_right(x, y, 0.04f, 0.0f, 0.66f, 0.76f, 0.055f));
            return d;
        });
        ptz = bake(r, kSz, [](float x, float y) {
            float sw = 0.068f;
            float d = std::min(sd_segment(x, y, -0.56f, 0.0f, 0.56f, 0.0f) - sw,
                               sd_segment(x, y, 0.0f, -0.56f, 0.0f, 0.56f) - sw);
            float ah = 0.23f;
            // Up
            d = std::min(d, sd_segment(x, y, 0.0f, -0.66f, -ah, -0.66f + ah) - sw);
            d = std::min(d, sd_segment(x, y, 0.0f, -0.66f,  ah, -0.66f + ah) - sw);
            // Down
            d = std::min(d, sd_segment(x, y, 0.0f,  0.66f, -ah,  0.66f - ah) - sw);
            d = std::min(d, sd_segment(x, y, 0.0f,  0.66f,  ah,  0.66f - ah) - sw);
            // Left
            d = std::min(d, sd_segment(x, y, -0.66f, 0.0f, -0.66f + ah, -ah) - sw);
            d = std::min(d, sd_segment(x, y, -0.66f, 0.0f, -0.66f + ah,  ah) - sw);
            // Right
            d = std::min(d, sd_segment(x, y,  0.66f, 0.0f,  0.66f - ah, -ah) - sw);
            d = std::min(d, sd_segment(x, y,  0.66f, 0.0f,  0.66f - ah,  ah) - sw);
            return d;
        });
        full_enter = bake(r, kSz, [](float x, float y) {
            float sw = 0.075f;
            // Diagonal arrows pointing outward to top-right and bottom-left
            float d = sd_segment(x, y, 0.14f, -0.14f, 0.58f, -0.58f) - sw;
            d = std::min(d, sd_segment(x, y, 0.58f, -0.58f, 0.22f, -0.58f) - sw);
            d = std::min(d, sd_segment(x, y, 0.58f, -0.58f, 0.58f, -0.22f) - sw);
            d = std::min(d, sd_segment(x, y, -0.14f, 0.14f, -0.58f, 0.58f) - sw);
            d = std::min(d, sd_segment(x, y, -0.58f, 0.58f, -0.22f, 0.58f) - sw);
            d = std::min(d, sd_segment(x, y, -0.58f, 0.58f, -0.58f, 0.22f) - sw);
            return d;
        });
        full_exit = bake(r, kSz, [](float x, float y) {
            float sw = 0.075f;
            // Diagonal arrows pointing inward toward center
            float d = sd_segment(x, y, 0.62f, -0.62f, 0.18f, -0.18f) - sw;
            d = std::min(d, sd_segment(x, y, 0.18f, -0.18f, 0.52f, -0.18f) - sw);
            d = std::min(d, sd_segment(x, y, 0.18f, -0.18f, 0.18f, -0.52f) - sw);
            d = std::min(d, sd_segment(x, y, -0.62f, 0.62f, -0.18f, 0.18f) - sw);
            d = std::min(d, sd_segment(x, y, -0.18f, 0.18f, -0.52f, 0.18f) - sw);
            d = std::min(d, sd_segment(x, y, -0.18f, 0.18f, -0.18f, 0.52f) - sw);
            return d;
        });
        account = bake(r, kSz, [](float x, float y) {
            float ring = std::fabs(sd_circle(x, y, 0.0f, 0.0f, 0.72f)) - 0.065f;
            float head = sd_circle(x, y, 0.0f, -0.18f, 0.23f);
            float body_raw = sd_circle(x, y, 0.0f, 0.68f, 0.50f);
            float clip_in = sd_circle(x, y, 0.0f, 0.0f, 0.68f);
            float body = std::max(body_raw, clip_in);
            return std::min({ring, head, body});
        });
        close_x = bake(r, kSz, [](float x, float y) {
            return std::min(sd_segment(x, y, -0.45f, -0.45f, 0.45f, 0.45f) - 0.095f,
                            sd_segment(x, y, -0.45f, 0.45f, 0.45f, -0.45f) - 0.095f);
        });
        home = bake(r, kSz, [](float x, float y) {
            float r1 = sd_segment(x, y, -0.66f, 0.0f, 0.0f, -0.58f) - 0.085f;
            float r2 = sd_segment(x, y, 0.0f, -0.58f, 0.66f, 0.0f) - 0.085f;
            float body = sd_rbox(x, y, 0.0f, 0.26f, 0.44f, 0.34f, 0.06f);
            float gable = 10.0f;
            if (y >= -0.52f && y <= 0.0f) {
                float t = (y + 0.52f) / 0.52f;
                gable = std::fabs(x) - (t * 0.54f);
            }
            float house = std::min({r1, r2, body, gable});
            float door = sd_rbox(x, y, 0.0f, 0.42f, 0.14f, 0.22f, 0.05f);
            return std::max(house, -door);
        });
        chev_up    = bake(r, kSz, [](float x, float y) { return sd_chevron(x, y, 0); });
        chev_down  = bake(r, kSz, [](float x, float y) { return sd_chevron(x, y, 1); });
        chev_left  = bake(r, kSz, [](float x, float y) { return sd_chevron(x, y, 2); });
        chev_right = bake(r, kSz, [](float x, float y) { return sd_chevron(x, y, 3); });
        plus = bake(r, kSz, [](float x, float y) {
            return std::min(sd_segment(x, y, -0.44f, 0.0f, 0.44f, 0.0f) - 0.095f,
                            sd_segment(x, y, 0.0f, -0.44f, 0.0f, 0.44f) - 0.095f);
        });
        minus = bake(r, kSz, [](float x, float y) {
            return sd_segment(x, y, -0.44f, 0.0f, 0.44f, 0.0f) - 0.095f;
        });
        update = bake(r, kSz, [](float x, float y) {
            float stem = sd_segment(x, y, 0.0f, -0.60f, 0.0f, 0.16f) - 0.085f;
            float l1 = sd_segment(x, y, -0.34f, -0.14f, 0.0f, 0.20f) - 0.085f;
            float l2 = sd_segment(x, y, 0.34f, -0.14f, 0.0f, 0.20f) - 0.085f;
            float tray = sd_segment(x, y, -0.52f, 0.50f, 0.52f, 0.50f) - 0.085f;
            return std::min({stem, l1, l2, tray});
        });
        devices = bake(r, kSz, [](float x, float y) {
            // Clean 3-row checklist / whitelist icon
            float d1 = sd_circle(x, y, -0.50f, -0.40f, 0.11f);
            float d2 = sd_circle(x, y, -0.50f,  0.00f, 0.11f);
            float d3 = sd_circle(x, y, -0.50f,  0.40f, 0.11f);
            float l1 = sd_segment(x, y, -0.18f, -0.40f, 0.56f, -0.40f) - 0.085f;
            float l2 = sd_segment(x, y, -0.18f,  0.00f, 0.56f,  0.00f) - 0.085f;
            float l3 = sd_segment(x, y, -0.18f,  0.40f, 0.56f,  0.40f) - 0.085f;
            return std::min({d1, d2, d3, l1, l2, l3});
        });
        music = bake(r, kSz, [](float x, float y) {
            // Clean beamed eighth-note icon
            float n1 = sd_circle(x, y, -0.34f, 0.44f, 0.19f);
            float n2 = sd_circle(x, y,  0.34f, 0.30f, 0.19f);
            float s1 = sd_segment(x, y, -0.19f, 0.40f, -0.19f, -0.44f) - 0.068f;
            float s2 = sd_segment(x, y,  0.49f, 0.26f,  0.49f, -0.58f) - 0.068f;
            float bm = sd_segment(x, y, -0.19f, -0.44f,  0.49f, -0.58f) - 0.105f;
            return std::min({n1, n2, s1, s2, bm});
        });
        zoom = bake(r, kSz, [](float x, float y) {
            // Clean magnifying-glass icon
            float ring = std::fabs(sd_circle(x, y, -0.14f, -0.14f, 0.44f)) - 0.085f;
            float handle = sd_segment(x, y, 0.19f, 0.19f, 0.58f, 0.58f) - 0.095f;
            return std::min(ring, handle);
        });
        track = bake(r, kSz, [](float x, float y) {
            // Focus brackets + center target ring (auto-track icon)
            float sw = 0.080f;
            float c = 0.62f;
            float a = 0.28f;
            float d = sd_segment(x, y, -c, -c, -a, -c) - sw;
            d = std::min(d, sd_segment(x, y, -c, -c, -c, -a) - sw);
            d = std::min(d, sd_segment(x, y,  a, -c,  c, -c) - sw);
            d = std::min(d, sd_segment(x, y,  c, -c,  c, -a) - sw);
            d = std::min(d, sd_segment(x, y, -c,  c, -a,  c) - sw);
            d = std::min(d, sd_segment(x, y, -c,  c, -c,  a) - sw);
            d = std::min(d, sd_segment(x, y,  a,  c,  c,  c) - sw);
            d = std::min(d, sd_segment(x, y,  c,  c,  c,  a) - sw);
            d = std::min(d, std::fabs(sd_circle(x, y, 0.0f, 0.0f, 0.22f)) - 0.075f);
            return d;
        });
    }

    void destroy() {
        auto kill = [](SDL_Texture*& t) { if (t) { SDL_DestroyTexture(t); t = nullptr; } };
        kill(speaker_mute); kill(speaker_low); kill(speaker_mid); kill(speaker_high);
        kill(ptz); kill(full_enter); kill(full_exit); kill(account); kill(close_x);
        kill(home); kill(chev_up); kill(chev_down); kill(chev_left); kill(chev_right);
        kill(plus); kill(minus); kill(update); kill(devices); kill(music); kill(zoom); kill(track);
    }
};

void draw_icon_centered(SDL_Renderer* r, const SDL_Rect& rect, SDL_Texture* icon, int icon_px, SDL_Color col = {248, 250, 252, 255}) {
    if (!icon) return;
    SDL_SetTextureColorMod(icon, col.r, col.g, col.b);
    SDL_SetTextureAlphaMod(icon, col.a);
    int sz = std::max(8, std::min(icon_px, std::min(rect.w, rect.h) - 6));
    SDL_Rect dst {rect.x + (rect.w - sz) / 2, rect.y + (rect.h - sz) / 2, sz, sz};
    SDL_RenderCopy(r, icon, nullptr, &dst);
}

enum class HudButtonId {
    None = -1,
    Exit = 0,
    Mute = 3,
    Fullscreen = 5,
    PtzUp = 6,
    PtzDown = 7,
    PtzLeft = 8,
    PtzRight = 9,
    PtzHome = 10,
    PtzP1 = 11,
    PtzP2 = 12,
    Setup = 13,
    VolUp = 14,
    VolDown = 15,
    VolBar = 16,
    VolMute = 17,
    PtzToggle = 18,
    Update = 19,
    Devices = 20,
    Music = 21,
    ZoomToggle = 22,
    ZoomIn = 23,
    ZoomOut = 24,
    ZoomReset = 25,
    TrackToggle = 26,
};

struct HudLayout {
    SDL_Rect top_bar {};
    SDL_Rect bottom_dock {};
    SDL_Rect btn_ptz_toggle {};
    SDL_Rect btn_track {};
    SDL_Rect btn_zoom {};
    SDL_Rect btn_music {};
    SDL_Rect btn_update {};
    SDL_Rect btn_devices {};
    SDL_Rect btn_setup {};
    SDL_Rect btn_exit {};
    SDL_Rect btn_mute {};
    SDL_Rect btn_full {};

    SDL_Rect zoom_panel {};
    SDL_Rect btn_zoom_in {};
    SDL_Rect btn_zoom_reset {};
    SDL_Rect btn_zoom_out {};

    SDL_Rect vol_panel {};
    SDL_Rect btn_vol_up {};
    SDL_Rect vol_bar_track {};
    SDL_Rect btn_vol_down {};
    SDL_Rect btn_vol_mute {};

    bool has_ptz = false;
    SDL_Rect ptz_panel {};
    SDL_Rect btn_ptz_p1 {};
    SDL_Rect btn_ptz_up {};
    SDL_Rect btn_ptz_p2 {};
    SDL_Rect btn_ptz_left {};
    SDL_Rect btn_ptz_home {};
    SDL_Rect btn_ptz_right {};
    SDL_Rect btn_ptz_down {};
};

HudLayout compute_hud_layout(int out_w, int out_h, bool has_ptz) {
    HudLayout l;
    const int margin = 10;
    const int top_h = (out_h >= 400) ? 54 : 46;
    l.top_bar = SDL_Rect {margin, margin, std::max(100, out_w - margin * 2), top_h};

    const int exit_w = (out_h >= 400) ? 58 : 48;
    const int exit_h = top_h - 10;
    l.btn_exit = SDL_Rect {l.top_bar.x + l.top_bar.w - exit_w - 6, l.top_bar.y + 5, exit_w, exit_h};

    const int setup_w = exit_w;
    l.btn_setup = SDL_Rect {l.btn_exit.x - 8 - setup_w, l.top_bar.y + 5, setup_w, exit_h};
    l.btn_devices = SDL_Rect {l.btn_setup.x - 8 - setup_w, l.top_bar.y + 5, setup_w, exit_h};
    l.btn_update = SDL_Rect {l.btn_devices.x - 8 - setup_w, l.top_bar.y + 5, setup_w, exit_h};

    const int dock_h = (out_h >= 400) ? 68 : 58;
    const int pad = 10;
    const int gap = (out_w >= 700) ? 8 : 6;
    const int count = has_ptz ? 6 : 4;
    const int bw = (out_w >= 700) ? 62 : 48;
    const int bh = dock_h - 16;
    const int dock_w = pad * 2 + bw * count + gap * (count - 1);
    const int dock_x = (out_w - dock_w) / 2;
    l.bottom_dock = SDL_Rect {dock_x, out_h - margin - dock_h, dock_w, dock_h};

    int col = 0;
    int bx = dock_x + pad;
    int by = l.bottom_dock.y + 8;
    l.btn_mute = SDL_Rect {bx + (bw + gap) * col++, by, bw, bh};
    if (has_ptz) {
        l.btn_ptz_toggle = SDL_Rect {bx + (bw + gap) * col++, by, bw, bh};
        l.btn_track = SDL_Rect {bx + (bw + gap) * col++, by, bw, bh};
    } else {
        l.btn_ptz_toggle = SDL_Rect {};
        l.btn_track = SDL_Rect {};
    }
    l.btn_zoom = SDL_Rect {bx + (bw + gap) * col++, by, bw, bh};
    l.btn_music = SDL_Rect {bx + (bw + gap) * col++, by, bw, bh};
    l.btn_full = SDL_Rect {bx + (bw + gap) * col++, by, bw, bh};

    {
        const int z_pad = 8;
        const int z_gap = 6;
        const int z_w = (out_w >= 700) ? 84 : 72;
        const int z_bw = z_w - z_pad * 2;
        const int z_bh = 46;
        const int z_reset_h = 40;
        const int z_h = z_pad * 2 + z_bh * 2 + z_reset_h + z_gap * 2;
        int z_x = l.btn_zoom.x + (l.btn_zoom.w - z_w) / 2;
        z_x = std::max(margin, std::min(out_w - margin - z_w, z_x));
        int z_y = std::max(l.top_bar.y + l.top_bar.h + 6, l.bottom_dock.y - 8 - z_h);

        l.zoom_panel = SDL_Rect {z_x, z_y, z_w, z_h};
        l.btn_zoom_in = SDL_Rect {z_x + z_pad, z_y + z_pad, z_bw, z_bh};
        l.btn_zoom_reset = SDL_Rect {z_x + z_pad, z_y + z_pad + z_bh + z_gap, z_bw, z_reset_h};
        l.btn_zoom_out = SDL_Rect {z_x + z_pad, z_y + z_pad + z_bh + z_gap + z_reset_h + z_gap, z_bw, z_bh};
    }

    {
        const int v_pad = 8;
        const int v_gap = 6;
        const int v_w = (out_w >= 700) ? 84 : 72;
        const int v_bw = v_w - v_pad * 2;
        const int v_bh = (out_h >= 440) ? 42 : 36;
        const int v_bar_h = (out_h >= 440) ? 116 : 90;
        const int v_mute_h = (out_h >= 440) ? 38 : 32;
        const int v_h = v_pad * 2 + v_bh * 2 + v_bar_h + v_mute_h + v_gap * 3;
        int v_x = l.btn_mute.x + (l.btn_mute.w - v_w) / 2;
        v_x = std::max(margin, std::min(out_w - margin - v_w, v_x));
        int v_y = std::max(l.top_bar.y + l.top_bar.h + 6, l.bottom_dock.y - 8 - v_h);

        l.vol_panel = SDL_Rect {v_x, v_y, v_w, v_h};
        l.btn_vol_up = SDL_Rect {v_x + v_pad, v_y + v_pad, v_bw, v_bh};
        l.vol_bar_track = SDL_Rect {v_x + v_pad, v_y + v_pad + v_bh + v_gap, v_bw, v_bar_h};
        l.btn_vol_down = SDL_Rect {v_x + v_pad, v_y + v_pad + v_bh + v_gap + v_bar_h + v_gap, v_bw, v_bh};
        l.btn_vol_mute = SDL_Rect {v_x + v_pad, v_y + v_pad + v_bh + v_gap + v_bar_h + v_gap + v_bh + v_gap, v_bw, v_mute_h};
    }

    l.has_ptz = has_ptz;
    if (has_ptz) {
        const int p_pad = 10;
        const int p_gap = 8;
        const int p_bw = (out_w >= 700) ? 64 : 54;
        const int p_bh = (out_h >= 440) ? 56 : 46;
        const int panel_w = p_pad * 2 + p_bw * 3 + p_gap * 2;
        const int panel_h = p_pad * 2 + p_bh * 3 + p_gap * 2;
        const int top_bottom = l.top_bar.y + l.top_bar.h;
        const int dock_top = l.bottom_dock.y;
        const int panel_x = out_w - margin - panel_w;
        const int panel_y = top_bottom + std::max(6, (dock_top - top_bottom - panel_h) / 2);

        l.ptz_panel = SDL_Rect {panel_x, panel_y, panel_w, panel_h};
        auto cell = [&](int col, int row) {
            return SDL_Rect {panel_x + p_pad + col * (p_bw + p_gap), panel_y + p_pad + row * (p_bh + p_gap), p_bw, p_bh};
        };
        l.btn_ptz_p1    = cell(0, 0);
        l.btn_ptz_up    = cell(1, 0);
        l.btn_ptz_p2    = cell(2, 0);
        l.btn_ptz_left  = cell(0, 1);
        l.btn_ptz_home  = cell(1, 1);
        l.btn_ptz_right = cell(2, 1);
        l.btn_ptz_down  = cell(1, 2);
    }
    return l;
}

bool point_in_rect(int px, int py, const SDL_Rect& r) {
    return px >= r.x && px < r.x + r.w && py >= r.y && py < r.y + r.h;
}

void draw_hud_overlay(SDL_Renderer* r, const HudLayout& l, const IconSet& icons,
                      bool is_live, const std::string& top_status,
                      bool muted, int volume_pct, bool vol_panel_open,
                      bool ptz_panel_open,
                      bool track_enabled,
                      bool zoom_panel_open, double zoom_scale,
                      bool is_fullscreen,
                      bool update_available,
                      bool devices_open,
                      bool music_modal_open, bool music_playing,
                      bool setup_active, const std::string& setup_url,
                      const QrCode* setup_qr,
                      HudButtonId pressed_btn, bool flash_active,
                      const std::string& toast_text) {
    SDL_SetRenderDrawBlendMode(r, SDL_BLENDMODE_BLEND);

    const SDL_Color bar_bg     {12, 16, 22, 190};
    const SDL_Color bar_border {255, 255, 255, 50};
    const SDL_Color btn_bg     {38, 46, 58, 225};
    const SDL_Color btn_border {130, 145, 165, 170};
    const SDL_Color active_bg  {30, 136, 229, 238};
    const SDL_Color active_bd  {150, 210, 255, 255};
    const SDL_Color setup_bg   {0, 155, 195, 238};
    const SDL_Color setup_bd   {135, 235, 255, 255};
    const SDL_Color muted_bg   {215, 110, 30, 238};
    const SDL_Color muted_bd   {255, 195, 130, 255};
    const SDL_Color exit_bg    {205, 45, 45, 235};
    const SDL_Color exit_bd    {255, 140, 140, 255};
    const SDL_Color preset_bg  {46, 56, 72, 225};
    const SDL_Color text_white {248, 250, 252, 255};
    const SDL_Color text_dim   {180, 198, 220, 255};
    const SDL_Color dot_live   {46, 204, 113, 255};
    const SDL_Color dot_wait   {241, 196, 15, 255};
    const SDL_Color flash_col  {255, 255, 255, 75};

    draw_panel(r, l.top_bar, bar_bg, bar_border);
    draw_status_dot(r, l.top_bar.x + 22, l.top_bar.y + l.top_bar.h / 2, 7, is_live ? dot_live : dot_wait);
    draw_text(r, l.top_bar.x + 40, l.top_bar.y + (l.top_bar.h - 14) / 2, top_status, 2, text_white);

    if (update_available) {
        draw_panel(r, l.btn_update, SDL_Color{34, 165, 92, 238}, SDL_Color{135, 240, 175, 255});
        draw_icon_centered(r, l.btn_update, icons.update, 26, text_white);
        if (flash_active && pressed_btn == HudButtonId::Update) {
            SDL_SetRenderDrawColor(r, flash_col.r, flash_col.g, flash_col.b, flash_col.a);
            SDL_RenderFillRect(r, &l.btn_update);
        }
    }

    draw_panel(r, l.btn_devices, devices_open ? active_bg : btn_bg, devices_open ? active_bd : btn_border);
    draw_icon_centered(r, l.btn_devices, icons.devices, 26, text_white);
    if (flash_active && pressed_btn == HudButtonId::Devices) {
        SDL_SetRenderDrawColor(r, flash_col.r, flash_col.g, flash_col.b, flash_col.a);
        SDL_RenderFillRect(r, &l.btn_devices);
    }

    draw_panel(r, l.btn_setup, setup_active ? setup_bg : btn_bg, setup_active ? setup_bd : btn_border);
    draw_icon_centered(r, l.btn_setup, icons.account, 28, text_white);
    if (flash_active && pressed_btn == HudButtonId::Setup) {
        SDL_SetRenderDrawColor(r, flash_col.r, flash_col.g, flash_col.b, flash_col.a);
        SDL_RenderFillRect(r, &l.btn_setup);
    }

    draw_panel(r, l.btn_exit, exit_bg, exit_bd);
    draw_icon_centered(r, l.btn_exit, icons.close_x, 24, text_white);
    if (flash_active && pressed_btn == HudButtonId::Exit) {
        SDL_SetRenderDrawColor(r, flash_col.r, flash_col.g, flash_col.b, flash_col.a);
        SDL_RenderFillRect(r, &l.btn_exit);
    }

    if (l.has_ptz && ptz_panel_open) {
        draw_panel(r, l.ptz_panel, bar_bg, bar_border);
        auto draw_ptz_btn = [&](const SDL_Rect& rect, const SDL_Color& bg, HudButtonId id, const char* label, SDL_Texture* icon, int icon_px) {
            draw_panel(r, rect, bg, btn_border);
            if (icon) {
                draw_icon_centered(r, rect, icon, icon_px, text_white);
            } else if (label) {
                draw_text_centered(r, rect, label, (rect.w >= 60) ? 2 : 1, text_white);
            }
            if (flash_active && pressed_btn == id) {
                SDL_SetRenderDrawColor(r, flash_col.r, flash_col.g, flash_col.b, flash_col.a);
                SDL_RenderFillRect(r, &rect);
            }
        };
        draw_ptz_btn(l.btn_ptz_p1,    preset_bg, HudButtonId::PtzP1,    "P1",    nullptr,          0);
        draw_ptz_btn(l.btn_ptz_up,    btn_bg,    HudButtonId::PtzUp,    nullptr, icons.chev_up,    30);
        draw_ptz_btn(l.btn_ptz_p2,    preset_bg, HudButtonId::PtzP2,    "P2",    nullptr,          0);
        draw_ptz_btn(l.btn_ptz_left,  btn_bg,    HudButtonId::PtzLeft,  nullptr, icons.chev_left,  30);
        draw_ptz_btn(l.btn_ptz_home,  active_bg, HudButtonId::PtzHome,  nullptr, icons.home,       28);
        draw_ptz_btn(l.btn_ptz_right, btn_bg,    HudButtonId::PtzRight, nullptr, icons.chev_right, 30);
        draw_ptz_btn(l.btn_ptz_down,  btn_bg,    HudButtonId::PtzDown,  nullptr, icons.chev_down,  30);
    }

    draw_panel(r, l.bottom_dock, bar_bg, bar_border);
    auto draw_icon_btn = [&](const SDL_Rect& rect, SDL_Texture* icon, int icon_px, bool active,
                             const SDL_Color& abg, const SDL_Color& abd, HudButtonId id) {
        draw_panel(r, rect, active ? abg : btn_bg, active ? abd : btn_border);
        draw_icon_centered(r, rect, icon, icon_px, text_white);
        if (flash_active && pressed_btn == id) {
            SDL_SetRenderDrawColor(r, flash_col.r, flash_col.g, flash_col.b, flash_col.a);
            SDL_RenderFillRect(r, &rect);
        }
    };

    const int eff_vol_btn = muted ? 0 : std::max(0, std::min(100, volume_pct));
    SDL_Texture* spk_icon = icons.speaker_high;
    if (muted || eff_vol_btn <= 0) spk_icon = icons.speaker_mute;
    else if (eff_vol_btn < 34) spk_icon = icons.speaker_low;
    else if (eff_vol_btn < 67) spk_icon = icons.speaker_mid;

    bool vol_btn_active = muted || eff_vol_btn <= 0 || vol_panel_open;
    const SDL_Color& vol_btn_bg = (muted || eff_vol_btn <= 0) ? muted_bg : active_bg;
    const SDL_Color& vol_btn_bd = (muted || eff_vol_btn <= 0) ? muted_bd : active_bd;
    draw_icon_btn(l.btn_mute, spk_icon, 32, vol_btn_active, vol_btn_bg, vol_btn_bd, HudButtonId::Mute);
    const SDL_Color music_on_bg {22, 163, 74, 238};
    const SDL_Color music_on_bd {134, 239, 172, 255};
    if (l.has_ptz) {
        draw_icon_btn(l.btn_ptz_toggle, icons.ptz, 30, ptz_panel_open, active_bg, active_bd, HudButtonId::PtzToggle);
        draw_icon_btn(l.btn_track, icons.track, 28, track_enabled, music_on_bg, music_on_bd, HudButtonId::TrackToggle);
        if (track_enabled) {
            draw_status_dot(r, l.btn_track.x + l.btn_track.w - 10, l.btn_track.y + 10, 4, SDL_Color{134, 239, 172, 255});
        }
    }
    const bool zoom_active = zoom_panel_open || zoom_scale > 1.01;
    draw_icon_btn(l.btn_zoom, icons.zoom, 28, zoom_active, active_bg, active_bd, HudButtonId::ZoomToggle);
    draw_icon_btn(l.btn_music, icons.music, 30, music_playing || music_modal_open,
                  music_playing ? music_on_bg : active_bg,
                  music_playing ? music_on_bd : active_bd,
                  HudButtonId::Music);
    if (music_playing) {
        draw_status_dot(r, l.btn_music.x + l.btn_music.w - 11, l.btn_music.y + 11, 4, SDL_Color{134, 239, 172, 255});
    }
    draw_icon_btn(l.btn_full, is_fullscreen ? icons.full_exit : icons.full_enter, 28, false, active_bg, active_bd, HudButtonId::Fullscreen);

    if (setup_active && !setup_url.empty()) {
        const int left_x = l.top_bar.x + 8;
        const int right_x = (l.has_ptz && ptz_panel_open) ? (l.ptz_panel.x - 10) : (l.top_bar.x + l.top_bar.w - 8);
        const int avail_w = std::max(260, right_x - left_x);
        const int top_y = l.top_bar.y + l.top_bar.h + 10;
        const int bot_y = l.bottom_dock.y - 10;
        const int avail_h = std::max(200, bot_y - top_y);
        const int url_scale = (measure_text_width(setup_url, 2) + 40 <= avail_w) ? 2 : 1;

        const bool has_qr = (setup_qr && setup_qr->size > 0);
        const int quiet_modules = 4;
        int module_px = 0;
        int qr_box = 0;
        if (has_qr) {
            int max_qr_h = avail_h - 102;
            module_px = std::max(3, std::min(5, max_qr_h / (setup_qr->size + quiet_modules * 2)));
            qr_box = (setup_qr->size + quiet_modules * 2) * module_px;
        }

        const int content_w = std::max(measure_text_width(setup_url, url_scale), qr_box);
        const int card_w = std::min(avail_w, std::max(280, content_w + 48));
        const int card_h = has_qr
            ? std::min(avail_h, 42 + qr_box + 14 + (url_scale == 2 ? 20 : 12) + 28)
            : std::min(avail_h, 174);
        SDL_Rect card {left_x + (avail_w - card_w) / 2, top_y + (avail_h - card_h) / 2, card_w, card_h};
        draw_panel(r, card, SDL_Color{14, 20, 30, 236}, setup_bd);

        if (has_qr) {
            SDL_Rect title_r {card.x + 12, card.y + 12, card.w - 24, 20};
            draw_text_centered(r, title_r, "SCAN QR TO LOGIN", 2, setup_bd);

            SDL_Rect qr_bg {card.x + (card.w - qr_box) / 2, card.y + 40, qr_box, qr_box};
            SDL_SetRenderDrawColor(r, 255, 255, 255, 255);
            SDL_RenderFillRect(r, &qr_bg);

            const int ox = qr_bg.x + quiet_modules * module_px;
            const int oy = qr_bg.y + quiet_modules * module_px;
            SDL_SetRenderDrawColor(r, 0, 0, 0, 255);
            for (int y = 0; y < setup_qr->size; ++y) {
                for (int x = 0; x < setup_qr->size; ++x) {
                    if (setup_qr->get(x, y)) {
                        SDL_Rect mod_r {ox + x * module_px, oy + y * module_px, module_px, module_px};
                        SDL_RenderFillRect(r, &mod_r);
                    }
                }
            }

            const int url_y = qr_bg.y + qr_bg.h + 12;
            SDL_Rect url_r {card.x + 8, url_y, card.w - 16, (url_scale == 2) ? 18 : 12};
            draw_text_centered(r, url_r, setup_url, url_scale, text_white);

            SDL_Rect hint_r {card.x + 12, card.y + card.h - 22, card.w - 24, 14};
            draw_text_centered(r, hint_r, "TAP LOGIN TO CLOSE", 1, text_dim);
        } else {
            SDL_Rect title_r {card.x + 12, card.y + 18, card.w - 24, 20};
            draw_text_centered(r, title_r, "PHONE LOGIN SETUP", 2, setup_bd);

            SDL_Rect sub_r {card.x + 12, card.y + 48, card.w - 24, 16};
            draw_text_centered(r, sub_r, "OPEN ON PHONE OR PC:", 1, text_dim);

            const int pill_w = std::min(card.w - 24, measure_text_width(setup_url, url_scale) + 28);
            SDL_Rect pill {card.x + (card.w - pill_w) / 2, card.y + 72, pill_w, (url_scale == 2) ? 42 : 30};
            draw_panel(r, pill, SDL_Color{0, 110, 150, 235}, setup_bd);
            draw_text_centered(r, pill, setup_url, url_scale, text_white);

            SDL_Rect hint_r {card.x + 12, card.y + card.h - 32, card.w - 24, 16};
            draw_text_centered(r, hint_r, "TAP LOGIN TO CLOSE", 1, text_dim);
        }
    }

    if (vol_panel_open) {
        const int eff_vol = muted ? 0 : std::max(0, std::min(100, volume_pct));
        draw_panel(r, l.vol_panel, SDL_Color{12, 16, 22, 232}, active_bd);

        draw_panel(r, l.btn_vol_up, btn_bg, btn_border);
        draw_icon_centered(r, l.btn_vol_up, icons.plus, 24, text_white);
        if (flash_active && pressed_btn == HudButtonId::VolUp) {
            SDL_SetRenderDrawColor(r, flash_col.r, flash_col.g, flash_col.b, flash_col.a);
            SDL_RenderFillRect(r, &l.btn_vol_up);
        }

        draw_panel(r, l.vol_bar_track, SDL_Color{22, 28, 38, 235}, muted ? muted_bd : btn_border);
        if (eff_vol > 0) {
            int inner_h = std::max(0, l.vol_bar_track.h - 4);
            int fill_h = (inner_h * eff_vol) / 100;
            if (fill_h > 0) {
                SDL_Rect fill_r {
                    l.vol_bar_track.x + 2,
                    l.vol_bar_track.y + l.vol_bar_track.h - 2 - fill_h,
                    std::max(1, l.vol_bar_track.w - 4),
                    fill_h
                };
                SDL_SetRenderDrawColor(r, active_bg.r, active_bg.g, active_bg.b, active_bg.a);
                SDL_RenderFillRect(r, &fill_r);
            }
        }
        std::string vol_lbl = (muted || eff_vol == 0) ? "MUTE" : (std::to_string(eff_vol) + "%");
        draw_text_centered(r, l.vol_bar_track, vol_lbl, (l.vol_bar_track.w >= 64) ? 2 : 1, text_white);

        draw_panel(r, l.btn_vol_down, btn_bg, btn_border);
        draw_icon_centered(r, l.btn_vol_down, icons.minus, 24, text_white);
        if (flash_active && pressed_btn == HudButtonId::VolDown) {
            SDL_SetRenderDrawColor(r, flash_col.r, flash_col.g, flash_col.b, flash_col.a);
            SDL_RenderFillRect(r, &l.btn_vol_down);
        }

        const bool is_muted_now = (muted || eff_vol == 0);
        draw_panel(r, l.btn_vol_mute, is_muted_now ? muted_bg : btn_bg, is_muted_now ? muted_bd : btn_border);
        draw_icon_centered(r, l.btn_vol_mute, is_muted_now ? icons.speaker_mute : spk_icon, 24, text_white);
        if (flash_active && pressed_btn == HudButtonId::VolMute) {
            SDL_SetRenderDrawColor(r, flash_col.r, flash_col.g, flash_col.b, flash_col.a);
            SDL_RenderFillRect(r, &l.btn_vol_mute);
        }
    }

    if (zoom_panel_open) {
        draw_panel(r, l.zoom_panel, SDL_Color{12, 16, 22, 232}, active_bd);
        const bool can_in = zoom_scale < 3.99;
        const bool can_out = zoom_scale > 1.01;
        draw_panel(r, l.btn_zoom_in, can_in ? btn_bg : SDL_Color{25, 31, 40, 190}, btn_border);
        draw_icon_centered(r, l.btn_zoom_in, icons.plus, 24, can_in ? text_white : SDL_Color{120, 132, 150, 160});
        if (flash_active && pressed_btn == HudButtonId::ZoomIn) {
            SDL_SetRenderDrawColor(r, flash_col.r, flash_col.g, flash_col.b, flash_col.a);
            SDL_RenderFillRect(r, &l.btn_zoom_in);
        }

        char zbuf[16];
        std::snprintf(zbuf, sizeof(zbuf), "%.1fX", zoom_scale);
        draw_panel(r, l.btn_zoom_reset, zoom_scale > 1.01 ? active_bg : btn_bg, zoom_scale > 1.01 ? active_bd : btn_border);
        draw_text_centered(r, l.btn_zoom_reset, zbuf, (l.btn_zoom_reset.w >= 60) ? 2 : 1, text_white);
        if (flash_active && pressed_btn == HudButtonId::ZoomReset) {
            SDL_SetRenderDrawColor(r, flash_col.r, flash_col.g, flash_col.b, flash_col.a);
            SDL_RenderFillRect(r, &l.btn_zoom_reset);
        }

        draw_panel(r, l.btn_zoom_out, can_out ? btn_bg : SDL_Color{25, 31, 40, 190}, btn_border);
        draw_icon_centered(r, l.btn_zoom_out, icons.minus, 24, can_out ? text_white : SDL_Color{120, 132, 150, 160});
        if (flash_active && pressed_btn == HudButtonId::ZoomOut) {
            SDL_SetRenderDrawColor(r, flash_col.r, flash_col.g, flash_col.b, flash_col.a);
            SDL_RenderFillRect(r, &l.btn_zoom_out);
        }
    }

    if (!toast_text.empty()) {
        const int tw = measure_text_width(toast_text, 2) + 28;
        const int th = 34;
        int ty = l.bottom_dock.y - th - 10;
        if (vol_panel_open) ty = std::max(l.top_bar.y + l.top_bar.h + 6, l.vol_panel.y - th - 8);
        else if (zoom_panel_open) ty = std::max(l.top_bar.y + l.top_bar.h + 6, l.zoom_panel.y - th - 8);
        SDL_Rect toast_rect {l.bottom_dock.x + (l.bottom_dock.w - tw) / 2, ty, tw, th};
        draw_panel(r, toast_rect, SDL_Color{12, 16, 22, 220}, SDL_Color{150, 210, 255, 200});
        draw_text_centered(r, toast_rect, toast_text, 2, text_white);
    }

    SDL_SetRenderDrawBlendMode(r, SDL_BLENDMODE_NONE);
}

} // namespace

// MARK: - Web Viewer Pairing Approval Dialog (polls local gateway 127.0.0.1:8088)

struct PendingPair {
    bool active = false;
    std::string req_id;
    std::string code;
    std::string label;
    std::string ua;
    std::string ip;
    std::string geo;
    int remaining = 0;
};

static std::string simple_json_str(const std::string& json, const std::string& key) {
    std::string pat = "\"" + key + "\"";
    size_t pos = json.find(pat);
    if (pos == std::string::npos) return "";
    pos = json.find(':', pos + pat.size());
    if (pos == std::string::npos) return "";
    while (pos + 1 < json.size() && (json[pos + 1] == ' ' || json[pos + 1] == '\t')) ++pos;
    if (pos + 1 >= json.size() || json[pos + 1] != '"') return "";
    size_t start = pos + 2;
    std::string out;
    for (size_t i = start; i < json.size(); ++i) {
        char c = json[i];
        if (c == '\\' && i + 1 < json.size()) {
            out.push_back(json[++i]);
        } else if (c == '"') {
            break;
        } else {
            out.push_back(c);
        }
    }
    return out;
}

static int simple_json_int(const std::string& json, const std::string& key, int def = 0) {
    std::string pat = "\"" + key + "\"";
    size_t pos = json.find(pat);
    if (pos == std::string::npos) return def;
    pos = json.find(':', pos + pat.size());
    if (pos == std::string::npos) return def;
    while (pos + 1 < json.size() && (json[pos + 1] == ' ' || json[pos + 1] == '\t')) ++pos;
    return std::atoi(json.c_str() + pos + 1);
}

static bool simple_json_bool(const std::string& json, const std::string& key, bool def = false) {
    std::string pat = "\"" + key + "\"";
    size_t pos = json.find(pat);
    if (pos == std::string::npos) return def;
    pos = json.find(':', pos + pat.size());
    if (pos == std::string::npos) return def;
    while (pos + 1 < json.size() && (json[pos + 1] == ' ' || json[pos + 1] == '\t')) ++pos;
    if (json.compare(pos + 1, 4, "true") == 0) return true;
    if (json.compare(pos + 1, 5, "false") == 0) return false;
    return def;
}

static double simple_json_double(const std::string& json, const std::string& key, double def = 0.0) {
    std::string pat = "\"" + key + "\"";
    size_t pos = json.find(pat);
    if (pos == std::string::npos) return def;
    pos = json.find(':', pos + pat.size());
    if (pos == std::string::npos) return def;
    while (pos + 1 < json.size() && (json[pos + 1] == ' ' || json[pos + 1] == '\t')) ++pos;
    return std::atof(json.c_str() + pos + 1);
}

static std::string json_escape_str(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 4);
    for (unsigned char c : s) {
        if (c == '"') out += "\\\"";
        else if (c == '\\') out += "\\\\";
        else if (c == '\n') out += "\\n";
        else if (c == '\r') out += "\\r";
        else if (c == '\t') out += "\\t";
        else if (c < 0x20) continue;
        else out.push_back(static_cast<char>(c));
    }
    return out;
}

static std::string local_http_request(int port, const std::string& method, const std::string& path,
                                      const std::string& body, int timeout_sec = 2) {
    int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return "";
    struct timeval tv {std::max(1, timeout_sec), 0};
    ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    ::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    struct sockaddr_in addr {};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(static_cast<uint16_t>(port));
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (::connect(fd, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) != 0) {
        ::close(fd);
        return "";
    }
    std::ostringstream req;
    req << method << " " << path << " HTTP/1.1\r\n"
        << "Host: 127.0.0.1:" << port << "\r\n"
        << "Connection: close\r\n";
    if (!body.empty()) {
        req << "Content-Type: application/json\r\n"
            << "Content-Length: " << body.size() << "\r\n";
    }
    req << "\r\n" << body;
    std::string s = req.str();
    size_t off = 0;
    while (off < s.size()) {
        ssize_t n = ::send(fd, s.data() + off, s.size() - off, MSG_NOSIGNAL);
        if (n <= 0) { ::close(fd); return ""; }
        off += static_cast<size_t>(n);
    }
    std::string resp;
    char buf[2048];
    while (resp.size() < 65536) {
        ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
        if (n <= 0) break;
        resp.append(buf, static_cast<size_t>(n));
    }
    ::close(fd);
    size_t sep = resp.find("\r\n\r\n");
    return (sep == std::string::npos) ? "" : resp.substr(sep + 4);
}

class PairApprovalPoller {
public:
    explicit PairApprovalPoller(int port = 8088) : port_(port) {}
    ~PairApprovalPoller() { stop(); }

    void start() {
        stop_flag_.store(false);
        if (!worker_.joinable()) {
            worker_ = std::thread(&PairApprovalPoller::loop, this);
        }
    }

    void stop() {
        stop_flag_.store(true);
        if (worker_.joinable()) worker_.join();
    }

    PendingPair snapshot() const {
        std::lock_guard<std::mutex> lock(mu_);
        return cur_;
    }

    void decide(const std::string& req_id, bool allow) {
        {
            std::lock_guard<std::mutex> lock(mu_);
            if (cur_.req_id == req_id) cur_ = PendingPair{};
        }
        int p = port_;
        std::thread([p, req_id, allow]() {
            std::string body = std::string("{\"req_id\":\"") + req_id + "\",\"allow\":" + (allow ? "true" : "false") + "}";
            local_http_request(p, "POST", "/internal/decide", body);
        }).detach();
    }

private:
    void loop() {
        while (!stop_flag_.load()) {
            std::string json = local_http_request(port_, "GET", "/internal/pending", "");
            PendingPair next;
            if (!json.empty() &&
                (json.find("\"has_pending\": true") != std::string::npos ||
                 json.find("\"has_pending\":true") != std::string::npos)) {
                next.active = true;
                next.req_id = simple_json_str(json, "req_id");
                next.code = simple_json_str(json, "code");
                next.label = simple_json_str(json, "label");
                next.ua = simple_json_str(json, "ua");
                next.ip = simple_json_str(json, "ip");
                next.geo = simple_json_str(json, "geo");
                next.remaining = simple_json_int(json, "remaining", 60);
                if (next.req_id.empty()) next.active = false;
            }
            {
                std::lock_guard<std::mutex> lock(mu_);
                cur_ = next;
            }
            for (int i = 0; i < 10 && !stop_flag_.load(); ++i) {
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
            }
        }
    }

    int port_;
    std::atomic<bool> stop_flag_{false};
    mutable std::mutex mu_;
    PendingPair cur_;
    std::thread worker_;
};

static void compute_pair_dialog_rects(int out_w, int out_h, SDL_Rect& card, SDL_Rect& btn_cancel) {
    int cw = std::min(out_w - 32, 460);
    int ch = std::min(out_h - 32, 274);
    card = SDL_Rect{(out_w - cw) / 2, (out_h - ch) / 2, cw, ch};
    int bw = std::min(cw - 80, 220);
    int bh = 50;
    int by = card.y + ch - bh - 18;
    btn_cancel = SDL_Rect{card.x + (cw - bw) / 2, by, bw, bh};
}

static void draw_pair_approval_overlay(SDL_Renderer* r, int out_w, int out_h, const PendingPair& p) {
    SDL_Rect card, btn_cancel;
    compute_pair_dialog_rects(out_w, out_h, card, btn_cancel);

    SDL_SetRenderDrawBlendMode(r, SDL_BLENDMODE_BLEND);
    SDL_SetRenderDrawColor(r, 0, 0, 0, 155);
    SDL_Rect full{0, 0, out_w, out_h};
    SDL_RenderFillRect(r, &full);

    draw_panel(r, card, SDL_Color{15, 23, 36, 245}, SDL_Color{56, 189, 248, 255});

    SDL_Color white{248, 250, 252, 255};
    SDL_Color accent{125, 211, 252, 255};
    SDL_Color dim{185, 198, 216, 255};

    SDL_Rect title_r{card.x + 16, card.y + 16, card.w - 32, 24};
    draw_text_centered(r, title_r, "WEB PAIR CODE", 2, accent);

    SDL_Rect code_box{card.x + 56, card.y + 48, card.w - 112, 68};
    draw_panel(r, code_box, SDL_Color{8, 13, 22, 248}, SDL_Color{56, 189, 248, 235});
    draw_text_centered(r, code_box, p.code, 5, white);

    std::string line1 = p.label.empty() ? p.ua : p.label;
    if (!p.ua.empty() && line1 != p.ua && (line1.size() + p.ua.size() + 3) <= 34) {
        line1 += " / " + p.ua;
    }
    SDL_Rect dev_r{card.x + 14, card.y + 128, card.w - 28, 20};
    draw_text_centered(r, dev_r, line1, 2, white);

    std::string geo_txt = p.geo.empty() ? "UNKNOWN" : p.geo;
    std::string line2 = geo_txt + "   " + std::to_string(p.remaining) + "S";
    SDL_Rect meta_r{card.x + 14, card.y + 156, card.w - 28, 18};
    draw_text_centered(r, meta_r, line2, 2, dim);

    draw_panel(r, btn_cancel, SDL_Color{185, 28, 28, 240}, SDL_Color{252, 165, 165, 255});
    draw_text_centered(r, btn_cancel, "CANCEL", 2, white);

    SDL_SetRenderDrawBlendMode(r, SDL_BLENDMODE_NONE);
}

// MARK: - Localhost-only Approved Device Whitelist Manager (Pi Touchscreen)

struct ApprovedDevice {
    std::string device_id;
    std::string label;
    std::string ua;
    std::string geo;
};

static std::vector<ApprovedDevice> fetch_approved_devices(int port) {
    std::vector<ApprovedDevice> out;
    std::string json = local_http_request(port, "GET", "/internal/devices", "");
    if (json.empty()) return out;
    size_t arr = json.find("\"devices\"");
    if (arr == std::string::npos) return out;
    size_t pos = json.find('[', arr);
    if (pos == std::string::npos) return out;
    ++pos;
    while (pos < json.size()) {
        size_t os = json.find('{', pos);
        size_t ae = json.find(']', pos);
        if (os == std::string::npos || (ae != std::string::npos && ae < os)) break;
        int depth = 0;
        bool in_str = false;
        size_t oe = std::string::npos;
        for (size_t i = os; i < json.size(); ++i) {
            char c = json[i];
            if (in_str) {
                if (c == '\\') { ++i; continue; }
                if (c == '"') in_str = false;
                continue;
            }
            if (c == '"') in_str = true;
            else if (c == '{') ++depth;
            else if (c == '}') {
                --depth;
                if (depth == 0) { oe = i; break; }
            }
        }
        if (oe == std::string::npos) break;
        std::string obj = json.substr(os, oe - os + 1);
        ApprovedDevice d;
        d.device_id = simple_json_str(obj, "device_id");
        d.label = simple_json_str(obj, "label");
        d.ua = simple_json_str(obj, "ua");
        d.geo = simple_json_str(obj, "geo");
        if (d.label.empty()) d.label = d.ua;
        if (d.geo.empty()) d.geo = "UNKNOWN";
        if (!d.device_id.empty()) out.push_back(std::move(d));
        pos = oe + 1;
    }
    return out;
}

static bool revoke_approved_device(int port, const std::string& device_id) {
    std::string body = std::string("{\"device_id\":\"") + device_id + "\"}";
    std::string resp = local_http_request(port, "POST", "/internal/devices/revoke", body);
    return resp.find("\"ok\": true") != std::string::npos || resp.find("\"ok\":true") != std::string::npos;
}

struct DevicesModalRects {
    SDL_Rect card {};
    SDL_Rect btn_prev {};
    SDL_Rect btn_next {};
    SDL_Rect btn_close {};
    std::vector<SDL_Rect> row_rects;
    std::vector<SDL_Rect> del_rects;
    int per_page = 4;
};

static DevicesModalRects compute_devices_modal_rects(int out_w, int out_h, int total_count, int page) {
    DevicesModalRects m;
    m.per_page = (out_h >= 420) ? 4 : 3;
    int cw = std::min(out_w - 28, 600);
    int row_h = (out_h >= 420) ? 58 : 48;
    int row_gap = 8;
    int header_h = 52;
    int footer_h = 64;
    int ch = std::min(out_h - 24, header_h + m.per_page * row_h + (m.per_page - 1) * row_gap + footer_h);
    m.card = SDL_Rect{(out_w - cw) / 2, (out_h - ch) / 2, cw, ch};

    int start = page * m.per_page;
    int visible = std::max(0, std::min(m.per_page, total_count - start));
    int y = m.card.y + header_h;
    for (int i = 0; i < visible; ++i) {
        SDL_Rect row{m.card.x + 16, y, cw - 32, row_h};
        SDL_Rect del{row.x + row.w - 78, row.y + (row_h - 40) / 2, 70, 40};
        m.row_rects.push_back(row);
        m.del_rects.push_back(del);
        y += row_h + row_gap;
    }

    int fy = m.card.y + ch - 52;
    m.btn_close = SDL_Rect{m.card.x + (cw - 140) / 2, fy, 140, 40};
    m.btn_prev  = SDL_Rect{m.card.x + 16, fy, 92, 40};
    m.btn_next  = SDL_Rect{m.card.x + cw - 108, fy, 92, 40};
    return m;
}

static void draw_devices_modal(SDL_Renderer* r, int out_w, int out_h,
                               const std::vector<ApprovedDevice>& devs, int page) {
    int total = static_cast<int>(devs.size());
    DevicesModalRects m = compute_devices_modal_rects(out_w, out_h, total, page);
    int total_pages = std::max(1, (total + m.per_page - 1) / m.per_page);

    SDL_SetRenderDrawBlendMode(r, SDL_BLENDMODE_BLEND);
    SDL_SetRenderDrawColor(r, 0, 0, 0, 155);
    SDL_Rect full{0, 0, out_w, out_h};
    SDL_RenderFillRect(r, &full);

    draw_panel(r, m.card, SDL_Color{15, 23, 36, 245}, SDL_Color{56, 189, 248, 255});

    SDL_Color white{248, 250, 252, 255};
    SDL_Color accent{125, 211, 252, 255};
    SDL_Color dim{185, 198, 216, 255};

    SDL_Rect title_r{m.card.x + 16, m.card.y + 14, m.card.w - 32, 24};
    draw_text_centered(r, title_r, "APPROVED DEVICES (" + std::to_string(total) + ")", 2, accent);

    if (total == 0) {
        SDL_Rect empty_r{m.card.x + 20, m.card.y + 90, m.card.w - 40, 40};
        draw_text_centered(r, empty_r, "NO APPROVED DEVICES", 2, dim);
    } else {
        int start = page * m.per_page;
        for (size_t i = 0; i < m.row_rects.size(); ++i) {
            const ApprovedDevice& d = devs[static_cast<size_t>(start) + i];
            const SDL_Rect& row = m.row_rects[i];
            const SDL_Rect& del = m.del_rects[i];
            draw_panel(r, row, SDL_Color{28, 38, 54, 240}, SDL_Color{100, 116, 139, 170});

            int max_chars = std::max(10, (del.x - row.x - 20) / 12);
            std::string top = d.label;
            if (!d.ua.empty() && top != d.ua && static_cast<int>(top.size() + d.ua.size() + 3) <= max_chars) {
                top += " / " + d.ua;
            }
            if (static_cast<int>(top.size()) > max_chars) top = top.substr(0, static_cast<size_t>(max_chars));
            std::string bot = d.geo;
            if (static_cast<int>(bot.size()) > max_chars) bot = bot.substr(0, static_cast<size_t>(max_chars));

            draw_text(r, row.x + 12, row.y + 10, top, 2, white);
            draw_text(r, row.x + 12, row.y + row.h - 22, bot, 2, dim);

            draw_panel(r, del, SDL_Color{185, 28, 28, 240}, SDL_Color{252, 165, 165, 255});
            draw_text_centered(r, del, "DEL", 2, white);
        }
    }

    if (total_pages > 1) {
        if (page > 0) {
            draw_panel(r, m.btn_prev, SDL_Color{38, 46, 58, 235}, SDL_Color{148, 163, 184, 200});
            draw_text_centered(r, m.btn_prev, "PREV", 2, white);
        }
        if (page + 1 < total_pages) {
            draw_panel(r, m.btn_next, SDL_Color{38, 46, 58, 235}, SDL_Color{148, 163, 184, 200});
            draw_text_centered(r, m.btn_next, "NEXT", 2, white);
        }
    }

    draw_panel(r, m.btn_close, SDL_Color{45, 55, 72, 240}, SDL_Color{148, 163, 184, 220});
    draw_text_centered(r, m.btn_close, "CLOSE", 2, white);
    SDL_SetRenderDrawBlendMode(r, SDL_BLENDMODE_NONE);
}

// MARK: - Camera Speaker Music Modal (syncs with local gateway 127.0.0.1:8088/internal/audio/*)

struct MusicTrack {
    std::string id;
    std::string label;
    bool is_preset = false;
};

struct MusicState {
    bool reachable = false;
    bool playing = false;
    bool busy = false;
    std::string track_id;
    std::string track_label;
    int volume = 35;
    bool loop = true;
    int timer_min = 30;
    int remaining_sec = 0;
    std::vector<MusicTrack> tracks;
};

static bool parse_music_state(const std::string& json, MusicState& out) {
    if (json.empty() ||
        (json.find("\"ok\": true") == std::string::npos &&
         json.find("\"ok\":true") == std::string::npos)) {
        return false;
    }
    out.reachable = true;
    out.playing = simple_json_bool(json, "playing", false);
    out.track_id = simple_json_str(json, "track_id");
    out.track_label = simple_json_str(json, "track_label");
    out.volume = std::max(0, std::min(100, simple_json_int(json, "volume", 35)));
    out.loop = simple_json_bool(json, "loop", true);
    out.timer_min = simple_json_int(json, "timer_min", 0);
    out.remaining_sec = std::max(0, simple_json_int(json, "remaining_sec", 0));

    out.tracks.clear();
    size_t arr = json.find("\"tracks\"");
    if (arr != std::string::npos) {
        size_t pos = json.find('[', arr);
        if (pos != std::string::npos) {
            ++pos;
            while (pos < json.size()) {
                size_t os = json.find('{', pos);
                size_t ae = json.find(']', pos);
                if (os == std::string::npos || (ae != std::string::npos && ae < os)) break;
                int depth = 0;
                bool in_str = false;
                size_t oe = std::string::npos;
                for (size_t i = os; i < json.size(); ++i) {
                    char c = json[i];
                    if (in_str) {
                        if (c == '\\') { ++i; continue; }
                        if (c == '"') in_str = false;
                        continue;
                    }
                    if (c == '"') in_str = true;
                    else if (c == '{') ++depth;
                    else if (c == '}') {
                        --depth;
                        if (depth == 0) { oe = i; break; }
                    }
                }
                if (oe == std::string::npos) break;
                std::string obj = json.substr(os, oe - os + 1);
                MusicTrack t;
                t.id = simple_json_str(obj, "id");
                t.label = simple_json_str(obj, "label");
                t.is_preset = (simple_json_str(obj, "kind") == "preset");
                if (t.label.empty()) t.label = t.is_preset ? "PRESET" : "CUSTOM TRACK";
                if (!t.id.empty()) out.tracks.push_back(std::move(t));
                pos = oe + 1;
            }
        }
    }
    return true;
}

class MusicBridge {
public:
    MusicBridge(int port, SharedState& toast_state) : port_(port), toast_state_(toast_state) {}
    ~MusicBridge() { stop(); }

    void start() {
        stop_flag_.store(false);
        if (!worker_.joinable()) {
            worker_ = std::thread(&MusicBridge::loop, this);
        }
    }

    void stop() {
        {
            std::lock_guard<std::mutex> lock(mu_);
            stop_flag_.store(true);
        }
        cv_.notify_all();
        if (worker_.joinable()) worker_.join();
    }

    void set_fast_poll(bool fast) {
        fast_poll_.store(fast);
        if (fast) request_refresh();
    }

    void request_refresh() {
        {
            std::lock_guard<std::mutex> lock(mu_);
            refresh_requested_ = true;
        }
        cv_.notify_one();
    }

    MusicState snapshot() const {
        std::lock_guard<std::mutex> lock(mu_);
        return state_;
    }

    void play(const std::string& track_id, int volume, bool loop, int timer_min) {
        Cmd c;
        c.kind = CmdKind::Play;
        c.track_id = track_id;
        c.volume = std::max(0, std::min(100, volume));
        c.loop = loop;
        c.timer_min = timer_min;
        {
            std::lock_guard<std::mutex> lock(mu_);
            state_.busy = true;
            queue_.push_back(std::move(c));
        }
        cv_.notify_one();
    }

    void stop_playback() {
        Cmd c;
        c.kind = CmdKind::Stop;
        {
            std::lock_guard<std::mutex> lock(mu_);
            state_.busy = true;
            queue_.push_back(std::move(c));
        }
        cv_.notify_one();
    }

    void set_volume(int vol) {
        int clamped = std::max(0, std::min(100, vol));
        {
            std::lock_guard<std::mutex> lock(mu_);
            state_.volume = clamped;
            for (auto& existing : queue_) {
                if (existing.kind == CmdKind::Volume) {
                    existing.volume = clamped;
                    cv_.notify_one();
                    return;
                }
            }
            Cmd c;
            c.kind = CmdKind::Volume;
            c.volume = clamped;
            queue_.push_back(std::move(c));
        }
        cv_.notify_one();
    }

private:
    enum class CmdKind { Play, Stop, Volume };
    struct Cmd {
        CmdKind kind = CmdKind::Volume;
        std::string track_id;
        int volume = 35;
        bool loop = true;
        int timer_min = 30;
    };

    void exec_refresh() {
        std::string resp = local_http_request(port_, "GET", "/internal/audio/status", "", 2);
        MusicState next;
        bool ok = parse_music_state(resp, next);
        std::lock_guard<std::mutex> lock(mu_);
        if (ok) {
            next.busy = !queue_.empty();
            state_ = std::move(next);
        } else {
            state_.reachable = false;
            state_.busy = !queue_.empty();
        }
    }

    void exec_cmd(const Cmd& c) {
        if (c.kind == CmdKind::Volume) {
            std::string body = std::string("{\"volume\":") + std::to_string(c.volume) + "}";
            local_http_request(port_, "POST", "/internal/audio/volume", body, 2);
            return;
        }
        if (c.kind == CmdKind::Stop) {
            std::string resp = local_http_request(port_, "POST", "/internal/audio/stop", "{}", 4);
            MusicState next;
            if (parse_music_state(resp, next)) {
                std::lock_guard<std::mutex> lock(mu_);
                next.busy = !queue_.empty();
                state_ = std::move(next);
                set_toast(toast_state_, "MUSIC STOPPED");
            } else {
                std::lock_guard<std::mutex> lock(mu_);
                state_.busy = !queue_.empty();
                set_toast(toast_state_, "STOP FAILED");
            }
            return;
        }
        if (c.kind == CmdKind::Play) {
            std::ostringstream oss;
            oss << "{\"track\":\"" << json_escape_str(c.track_id)
                << "\",\"volume\":" << c.volume
                << ",\"loop\":" << (c.loop ? "true" : "false")
                << ",\"timer_min\":" << c.timer_min << "}";
            std::string resp = local_http_request(port_, "POST", "/internal/audio/play", oss.str(), 7);
            MusicState next;
            if (parse_music_state(resp, next) && next.playing) {
                std::string label = next.track_label.empty() ? "MUSIC" : next.track_label;
                std::lock_guard<std::mutex> lock(mu_);
                next.busy = !queue_.empty();
                state_ = std::move(next);
                set_toast(toast_state_, "PLAYING " + label);
            } else {
                std::lock_guard<std::mutex> lock(mu_);
                state_.busy = !queue_.empty();
                set_toast(toast_state_, "MUSIC PLAY FAILED");
            }
            return;
        }
    }

    void loop() {
        while (!stop_flag_.load()) {
            Cmd cmd;
            bool has_cmd = false;
            bool do_refresh = false;
            {
                std::unique_lock<std::mutex> lock(mu_);
                int wait_ms = fast_poll_.load() ? 1000 : 3000;
                cv_.wait_for(lock, std::chrono::milliseconds(wait_ms), [&]() {
                    return stop_flag_.load() || !queue_.empty() || refresh_requested_;
                });
                if (stop_flag_.load()) break;
                if (!queue_.empty()) {
                    cmd = std::move(queue_.front());
                    queue_.pop_front();
                    has_cmd = true;
                } else {
                    refresh_requested_ = false;
                    do_refresh = true;
                }
            }
            if (has_cmd) {
                exec_cmd(cmd);
            } else if (do_refresh) {
                exec_refresh();
            }
        }
    }

    int port_;
    SharedState& toast_state_;
    std::atomic<bool> stop_flag_{false};
    std::atomic<bool> fast_poll_{false};
    mutable std::mutex mu_;
    std::condition_variable cv_;
    MusicState state_;
    std::deque<Cmd> queue_;
    bool refresh_requested_ = true;
    std::thread worker_;
};

struct TrackState {
    bool reachable = false;
    bool enabled = false;
    bool busy = false;
    std::string state;
    std::string source;
    bool has_target = false;
    double tx = 0.0;
    double ty = 0.0;
    double tw = 0.0;
    double th = 0.0;
};

static bool parse_track_state(const std::string& json, TrackState& out) {
    if (json.empty() ||
        (json.find("\"ok\": true") == std::string::npos &&
         json.find("\"ok\":true") == std::string::npos)) {
        return false;
    }
    out.reachable = true;
    out.enabled = simple_json_bool(json, "enabled", false);
    out.state = simple_json_str(json, "state");
    out.source = simple_json_str(json, "source");
    out.has_target = false;
    size_t tpos = json.find("\"target\"");
    if (tpos != std::string::npos) {
        size_t colon = json.find(':', tpos + 8);
        if (colon != std::string::npos) {
            size_t v = colon + 1;
            while (v < json.size() && (json[v] == ' ' || json[v] == '\t')) ++v;
            if (v < json.size() && json[v] == '{') {
                size_t te = json.find('}', v);
                if (te != std::string::npos) {
                    std::string tobj = json.substr(v, te - v + 1);
                    out.tx = simple_json_double(tobj, "x", 0.0);
                    out.ty = simple_json_double(tobj, "y", 0.0);
                    out.tw = simple_json_double(tobj, "w", 0.0);
                    out.th = simple_json_double(tobj, "h", 0.0);
                    if (out.tw > 0.001 && out.th > 0.001) out.has_target = true;
                }
            }
        }
    }
    return true;
}

class TrackBridge {
public:
    TrackBridge(int port, SharedState& toast_state) : port_(port), toast_state_(toast_state) {}
    ~TrackBridge() { stop(); }

    void start() {
        stop_flag_.store(false);
        if (!worker_.joinable()) {
            worker_ = std::thread(&TrackBridge::loop, this);
        }
    }

    void stop() {
        {
            std::lock_guard<std::mutex> lock(mu_);
            stop_flag_.store(true);
        }
        cv_.notify_all();
        if (worker_.joinable()) worker_.join();
    }

    TrackState snapshot() const {
        std::lock_guard<std::mutex> lock(mu_);
        return state_;
    }

    void toggle() {
        bool want = false;
        {
            std::lock_guard<std::mutex> lock(mu_);
            if (state_.busy) return;
            want = !state_.enabled;
            state_.busy = true;
            queue_.push_back(Cmd{CmdKind::Toggle, want});
        }
        cv_.notify_one();
    }

    void notify_manual_ptz() {
        std::lock_guard<std::mutex> lock(mu_);
        if (!state_.enabled) return;
        for (const auto& c : queue_) {
            if (c.kind == CmdKind::Pause) return;
        }
        queue_.push_back(Cmd{CmdKind::Pause, false});
        cv_.notify_one();
    }

private:
    enum class CmdKind { Toggle, Pause };
    struct Cmd {
        CmdKind kind = CmdKind::Toggle;
        bool enable = false;
    };

    void exec_refresh() {
        std::string resp = local_http_request(port_, "GET", "/internal/track/status", "", 2);
        TrackState next;
        bool ok = parse_track_state(resp, next);
        std::lock_guard<std::mutex> lock(mu_);
        if (ok) {
            next.busy = !queue_.empty();
            state_ = std::move(next);
            enabled_poll_.store(state_.enabled);
        } else {
            state_.reachable = false;
            state_.busy = !queue_.empty();
        }
    }

    void exec_cmd(const Cmd& c) {
        if (c.kind == CmdKind::Pause) {
            local_http_request(port_, "POST", "/internal/track/pause", "{}", 2);
            return;
        }
        std::string body = std::string("{\"enabled\":") + (c.enable ? "true" : "false") + "}";
        std::string resp = local_http_request(port_, "POST", "/internal/track/toggle", body, 12);
        TrackState next;
        if (parse_track_state(resp, next)) {
            {
                std::lock_guard<std::mutex> lock(mu_);
                next.busy = !queue_.empty();
                state_ = std::move(next);
                enabled_poll_.store(state_.enabled);
            }
            set_toast(toast_state_, next.enabled ? "AUTO TRACK ON" : "AUTO TRACK OFF");
        } else {
            std::lock_guard<std::mutex> lock(mu_);
            state_.busy = !queue_.empty();
            set_toast(toast_state_, "TRACK FAILED");
        }
    }

    void loop() {
        while (!stop_flag_.load()) {
            Cmd cmd;
            bool has_cmd = false;
            {
                std::unique_lock<std::mutex> lock(mu_);
                int wait_ms = enabled_poll_.load() ? 600 : 3000;
                cv_.wait_for(lock, std::chrono::milliseconds(wait_ms), [&]() {
                    return stop_flag_.load() || !queue_.empty() || first_run_;
                });
                if (stop_flag_.load()) break;
                first_run_ = false;
                if (!queue_.empty()) {
                    cmd = std::move(queue_.front());
                    queue_.pop_front();
                    has_cmd = true;
                }
            }
            if (has_cmd) {
                exec_cmd(cmd);
            } else {
                exec_refresh();
            }
        }
    }

    int port_;
    SharedState& toast_state_;
    std::atomic<bool> stop_flag_{false};
    std::atomic<bool> enabled_poll_{false};
    mutable std::mutex mu_;
    std::condition_variable cv_;
    TrackState state_;
    std::deque<Cmd> queue_;
    bool first_run_ = true;
    std::thread worker_;
};

struct MusicModalRects {
    SDL_Rect card {};
    SDL_Rect btn_prev {};
    SDL_Rect btn_next {};
    std::vector<SDL_Rect> row_rects;
    SDL_Rect btn_vol_minus {};
    SDL_Rect vol_bar {};
    SDL_Rect btn_vol_plus {};
    SDL_Rect btn_loop {};
    SDL_Rect btn_timer {};
    SDL_Rect btn_action {};
    SDL_Rect btn_close {};
    int per_page = 3;
};

static MusicModalRects compute_music_modal_rects(int out_w, int out_h, int track_count, int page) {
    MusicModalRects m;
    m.per_page = (out_h >= 460) ? 3 : 2;
    const int cw = std::min(out_w - 24, 620);
    const int header_h = 56;
    const int row_h = (out_h >= 460) ? 44 : 40;
    const int row_gap = 6;
    const int vol_h = 46;
    const int opt_h = 44;
    const int footer_h = 52;
    const int gap = 10;
    const int ch = std::min(out_h - 18,
                            header_h + m.per_page * row_h + (m.per_page - 1) * row_gap +
                            gap + vol_h + gap + opt_h + gap + footer_h + 14);
    m.card = SDL_Rect{(out_w - cw) / 2, (out_h - ch) / 2, cw, ch};

    m.btn_prev = SDL_Rect{m.card.x + 14, m.card.y + 10, 44, 38};
    m.btn_next = SDL_Rect{m.card.x + cw - 58, m.card.y + 10, 44, 38};

    int y = m.card.y + header_h;
    int start = page * m.per_page;
    int visible = std::max(0, std::min(m.per_page, track_count - start));
    for (int i = 0; i < visible; ++i) {
        m.row_rects.push_back(SDL_Rect{m.card.x + 16, y, cw - 32, row_h});
        y += row_h + row_gap;
    }

    int ctrl_y = m.card.y + header_h + m.per_page * row_h + (m.per_page - 1) * row_gap + gap;
    const int inner_x = m.card.x + 16;
    const int inner_w = cw - 32;

    m.btn_vol_minus = SDL_Rect{inner_x, ctrl_y, 64, vol_h};
    m.btn_vol_plus  = SDL_Rect{inner_x + inner_w - 64, ctrl_y, 64, vol_h};
    m.vol_bar       = SDL_Rect{inner_x + 74, ctrl_y, inner_w - 148, vol_h};

    int opt_y = ctrl_y + vol_h + gap;
    int half_w = (inner_w - 10) / 2;
    m.btn_loop  = SDL_Rect{inner_x, opt_y, half_w, opt_h};
    m.btn_timer = SDL_Rect{inner_x + half_w + 10, opt_y, inner_w - half_w - 10, opt_h};

    int foot_y = opt_y + opt_h + gap;
    int close_w = 148;
    m.btn_action = SDL_Rect{inner_x, foot_y, inner_w - close_w - 10, footer_h};
    m.btn_close  = SDL_Rect{inner_x + inner_w - close_w, foot_y, close_w, footer_h};
    return m;
}

static std::string fmt_mmss(int sec) {
    int s = std::max(0, sec);
    char buf[16];
    std::snprintf(buf, sizeof(buf), "%02d:%02d", s / 60, s % 60);
    return std::string(buf);
}

static void draw_music_modal(SDL_Renderer* r, int out_w, int out_h,
                             const IconSet& icons,
                             const MusicState& ms,
                             const std::string& selected_id,
                             bool ui_loop, int ui_timer_min,
                             int page) {
    int total = static_cast<int>(ms.tracks.size());
    MusicModalRects m = compute_music_modal_rects(out_w, out_h, total, page);
    int total_pages = std::max(1, (total + m.per_page - 1) / m.per_page);

    SDL_SetRenderDrawBlendMode(r, SDL_BLENDMODE_BLEND);
    SDL_SetRenderDrawColor(r, 0, 0, 0, 155);
    SDL_Rect full{0, 0, out_w, out_h};
    SDL_RenderFillRect(r, &full);

    draw_panel(r, m.card, SDL_Color{15, 23, 36, 246}, SDL_Color{56, 189, 248, 255});

    SDL_Color white{248, 250, 252, 255};
    SDL_Color accent{125, 211, 252, 255};
    SDL_Color green{134, 239, 172, 255};
    SDL_Color amber{253, 224, 71, 255};
    SDL_Color red_txt{252, 165, 165, 255};
    SDL_Color dim{185, 198, 216, 255};
    SDL_Color btn_bg{38, 46, 58, 235};
    SDL_Color btn_bd{130, 145, 165, 180};

    SDL_Rect title_r{m.card.x + 68, m.card.y + 8, m.card.w - 136, 20};
    draw_text_centered(r, title_r, "SPEAKER MUSIC", 2, accent);

    std::string sub = "STOPPED";
    SDL_Color sub_col = dim;
    if (!ms.reachable) {
        sub = "GATEWAY OFFLINE";
        sub_col = red_txt;
    } else if (ms.busy) {
        sub = "CONNECTING...";
        sub_col = amber;
    } else if (ms.playing) {
        sub = "PLAYING: " + (ms.track_label.empty() ? "MUSIC" : ms.track_label);
        if (ms.remaining_sec > 0) sub += "  " + fmt_mmss(ms.remaining_sec);
        sub_col = green;
    }
    int max_sub = std::max(14, (m.card.w - 140) / 12);
    if (static_cast<int>(sub.size()) > max_sub) sub = sub.substr(0, static_cast<size_t>(max_sub));
    SDL_Rect sub_r{m.card.x + 68, m.card.y + 30, m.card.w - 136, 18};
    draw_text_centered(r, sub_r, sub, 2, sub_col);

    if (total_pages > 1) {
        if (page > 0) {
            draw_panel(r, m.btn_prev, btn_bg, btn_bd);
            draw_icon_centered(r, m.btn_prev, icons.chev_left, 24, white);
        }
        if (page + 1 < total_pages) {
            draw_panel(r, m.btn_next, btn_bg, btn_bd);
            draw_icon_centered(r, m.btn_next, icons.chev_right, 24, white);
        }
    }

    if (total == 0) {
        SDL_Rect empty_r{m.card.x + 20, m.card.y + 92, m.card.w - 40, 34};
        draw_text_centered(r, empty_r, ms.reachable ? "NO TRACKS" : "WAITING FOR GATEWAY", 2, dim);
    } else {
        int start = page * m.per_page;
        for (size_t i = 0; i < m.row_rects.size(); ++i) {
            const MusicTrack& t = ms.tracks[static_cast<size_t>(start) + i];
            const SDL_Rect& row = m.row_rects[i];
            bool is_playing_this = ms.playing && ms.track_id == t.id;
            bool is_sel = (!is_playing_this && selected_id == t.id);

            SDL_Color rbg{28, 38, 54, 240};
            SDL_Color rbd{100, 116, 139, 170};
            if (is_playing_this) {
                rbg = SDL_Color{20, 83, 45, 235};
                rbd = SDL_Color{74, 222, 128, 255};
            } else if (is_sel) {
                rbg = SDL_Color{12, 74, 110, 235};
                rbd = SDL_Color{56, 189, 248, 255};
            }
            draw_panel(r, row, rbg, rbd);

            const char* badge = t.is_preset ? "BUILTIN" : "FILE";
            int badge_w = measure_text_width(badge, 1) + 18;
            int max_chars = std::max(8, (row.w - badge_w - 28) / 12);
            std::string lbl = t.label;
            if (static_cast<int>(lbl.size()) > max_chars) lbl = lbl.substr(0, static_cast<size_t>(max_chars));
            draw_text(r, row.x + 14, row.y + (row.h - 14) / 2, lbl, 2, white);

            SDL_Rect br{row.x + row.w - badge_w - 8, row.y + (row.h - 22) / 2, badge_w, 22};
            draw_panel(r, br, SDL_Color{15, 23, 36, 180}, SDL_Color{148, 163, 184, 120});
            draw_text_centered(r, br, badge, 1, dim);
        }
    }

    // Volume bar row
    draw_panel(r, m.btn_vol_minus, btn_bg, btn_bd);
    draw_icon_centered(r, m.btn_vol_minus, icons.minus, 22, white);
    draw_panel(r, m.btn_vol_plus, btn_bg, btn_bd);
    draw_icon_centered(r, m.btn_vol_plus, icons.plus, 22, white);

    draw_panel(r, m.vol_bar, SDL_Color{22, 30, 44, 245}, btn_bd);
    int fill_w = ((m.vol_bar.w - 4) * std::max(0, std::min(100, ms.volume))) / 100;
    if (fill_w > 0) {
        SDL_Rect fill{m.vol_bar.x + 2, m.vol_bar.y + 2, fill_w, m.vol_bar.h - 4};
        SDL_SetRenderDrawColor(r, 2, 132, 199, 220);
        SDL_RenderFillRect(r, &fill);
    }
    draw_text_centered(r, m.vol_bar, "VOL " + std::to_string(ms.volume) + "%", 2, white);

    // Loop & Timer row
    draw_panel(r, m.btn_loop,
               ui_loop ? SDL_Color{12, 74, 110, 240} : btn_bg,
               ui_loop ? SDL_Color{56, 189, 248, 255} : btn_bd);
    draw_text_centered(r, m.btn_loop, ui_loop ? "LOOP: ON" : "LOOP: OFF", 2, white);

    std::string t_txt = (ui_timer_min > 0) ? ("TIMER: " + std::to_string(ui_timer_min) + "M") : "TIMER: OFF";
    draw_panel(r, m.btn_timer,
               (ui_timer_min > 0) ? SDL_Color{12, 74, 110, 240} : btn_bg,
               (ui_timer_min > 0) ? SDL_Color{56, 189, 248, 255} : btn_bd);
    draw_text_centered(r, m.btn_timer, t_txt, 2, white);

    // Footer action & close
    if (ms.playing) {
        draw_panel(r, m.btn_action, SDL_Color{205, 45, 45, 240}, SDL_Color{255, 140, 140, 255});
        draw_text_centered(r, m.btn_action, ms.busy ? "STOPPING..." : "STOP", 2, white);
    } else {
        draw_panel(r, m.btn_action, SDL_Color{2, 132, 199, 240}, SDL_Color{125, 211, 252, 255});
        draw_text_centered(r, m.btn_action, ms.busy ? "STARTING..." : "PLAY", 2, white);
    }
    draw_panel(r, m.btn_close, SDL_Color{45, 55, 72, 240}, SDL_Color{148, 163, 184, 220});
    draw_text_centered(r, m.btn_close, "CLOSE", 2, white);

    SDL_SetRenderDrawBlendMode(r, SDL_BLENDMODE_NONE);
}

int main(int argc, char** argv) {
    fsc_global_init();
    av_log_set_level(AV_LOG_WARNING);

    CliOptions opts;
    if (!parse_args(argc, argv, opts)) {
        fsc_global_cleanup();
        return (argc > 1 && (std::strcmp(argv[1], "-h") == 0 || std::strcmp(argv[1], "--help") == 0)) ? 0 : 1;
    }

    SharedState state;
    state.muted.store(opts.mute);
    state.volume_pct.store(opts.volume_pct);
    state.stream_mode.store(opts.core_cfg.mode ? 1 : 0);

    if (!opts.config_path.empty()) {
        log_msg("Loaded config: " + opts.config_path + " (sn=" + std::string(opts.core_cfg.sn) +
                ", ch=" + std::to_string(opts.core_cfg.channel) + ")");
    }
    if (opts.cloud_auth.enabled) {
        log_msg("Loaded PTZ cloud auth: " + opts.cloud_auth_path + " (cid=" + std::string(opts.cloud_auth.cid) + ")");
    }

    if (opts.self_test_sec > 0) {
        int rc = run_self_test(opts, state);
        fsc_global_cleanup();
        return rc;
    }
    if (opts.test_ptz) {
        int rc = fsc_ptz_self_test(&opts.cloud_auth, opts.core_cfg.sn);
        fsc_global_cleanup();
        return rc;
    }
    if (opts.test_login_list) {
        int rc = run_login_list_test(opts);
        fsc_global_cleanup();
        return rc;
    }
    if (opts.check_update) {
        FscUpdateInfo info {};
        fsc_update_check(nullptr, nullptr, "freespotcam_arm64.deb", &info);
        std::printf(
            "{\"available\":%s,\"current_version\":\"%s\",\"latest_version\":\"%s\","
            "\"asset_name\":\"%s\",\"download_url\":\"%s\",\"html_url\":\"%s\",\"error\":\"%s\"}\n",
            info.available ? "true" : "false",
            json_esc(info.current_version).c_str(),
            json_esc(info.latest_version).c_str(),
            json_esc(info.asset_name).c_str(),
            json_esc(info.download_url).c_str(),
            json_esc(info.html_url).c_str(),
            json_esc(info.error).c_str());
        std::fflush(stdout);
        fsc_global_cleanup();
        return (info.error[0] == '\0') ? 0 : 1;
    }

    SDL_SetHint(SDL_HINT_RENDER_SCALE_QUALITY, "1");
    SDL_SetHint(SDL_HINT_VIDEO_MINIMIZE_ON_FOCUS_LOSS, "0");
    SDL_SetHint(SDL_HINT_ENABLE_SCREEN_KEYBOARD, "0");

    bool audio_init_ok = true;
    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_AUDIO) < 0) {
        log_msg(std::string("SDL_Init(VIDEO|AUDIO) failed: ") + SDL_GetError() + "; retrying VIDEO only");
        audio_init_ok = false;
        if (SDL_Init(SDL_INIT_VIDEO) < 0) {
            log_msg(std::string("ERROR: SDL_Init(VIDEO) failed: ") + SDL_GetError());
            fsc_global_cleanup();
            return 1;
        }
    }

    log_msg(std::string("SDL video driver: ") + (SDL_GetCurrentVideoDriver() ? SDL_GetCurrentVideoDriver() : "unknown"));
    Uint32 frame_ev = SDL_RegisterEvents(1);
    if (frame_ev != static_cast<Uint32>(-1)) {
        state.frame_queue.frame_wakeup_event.store(frame_ev);
    }

    Uint32 win_flags = SDL_WINDOW_SHOWN | SDL_WINDOW_RESIZABLE;
    if (opts.fullscreen) win_flags |= SDL_WINDOW_FULLSCREEN_DESKTOP;

    SDL_Window* window = SDL_CreateWindow("FreeSpotCam — Connecting...",
                                          SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED,
                                          768, 432, win_flags);
    if (!window) {
        log_msg(std::string("ERROR: SDL_CreateWindow failed: ") + SDL_GetError());
        SDL_Quit();
        fsc_global_cleanup();
        return 1;
    }
    SDL_StopTextInput();

    SDL_Renderer* renderer = SDL_CreateRenderer(window, -1, SDL_RENDERER_ACCELERATED | SDL_RENDERER_PRESENTVSYNC);
    if (!renderer) renderer = SDL_CreateRenderer(window, -1, SDL_RENDERER_ACCELERATED);
    if (!renderer) renderer = SDL_CreateRenderer(window, -1, SDL_RENDERER_SOFTWARE);
    if (!renderer) {
        log_msg(std::string("ERROR: SDL_CreateRenderer failed: ") + SDL_GetError());
        SDL_DestroyWindow(window);
        SDL_Quit();
        fsc_global_cleanup();
        return 1;
    }

    SDL_RendererInfo rinfo {};
    if (SDL_GetRendererInfo(renderer, &rinfo) == 0) {
        std::ostringstream oss;
        oss << std::hex << rinfo.flags;
        log_msg(std::string("SDL renderer: ") + (rinfo.name ? rinfo.name : "unknown") + " (flags=0x" + oss.str() + ")");
    }

    SDL_AudioDeviceID audio_dev = 0;
    if (audio_init_ok) {
        SDL_AudioSpec want {};
        SDL_AudioSpec have {};
        want.freq = 8000;
        want.format = AUDIO_S16SYS;
        want.channels = 1;
        want.samples = 320;
        audio_dev = SDL_OpenAudioDevice(nullptr, 0, &want, &have, 0);
        if (audio_dev == 0) {
            log_msg(std::string("WARN: SDL_OpenAudioDevice failed: ") + SDL_GetError() + " (video only)");
        } else {
            state.audio_dev.store(audio_dev);
            SDL_PauseAudioDevice(audio_dev, 0);
            log_msg("SDL audio opened: " + std::to_string(have.freq) + " Hz, ch=" + std::to_string(have.channels));
        }
    }

    SDL_SetRenderDrawColor(renderer, 0, 0, 0, 255);
    SDL_RenderClear(renderer);
    SDL_RenderPresent(renderer);

    IconSet icons;
    icons.init(renderer);

    VideoDecoder decoder(opts.hw_mode, state);
    decoder.start();
    CallbackContext cb_ctx {&state, &decoder};
    FscOwspCallbacks owsp_cbs {&cb_ctx, &on_owsp_status, &on_owsp_video, &on_owsp_audio};
    FscOwspClient* owsp = fsc_owsp_create(&opts.core_cfg, &owsp_cbs);
    fsc_owsp_start(owsp);

    FscPtzCallbacks ptz_cbs {&state, &on_ptz_toast, nullptr};
    FscPtzClient* ptz = fsc_ptz_create(&opts.cloud_auth, opts.core_cfg.sn, &ptz_cbs);
    fsc_ptz_start(ptz);
    bool has_ptz = (fsc_ptz_is_enabled(ptz) != 0);

    WebSetupServer web_setup(opts.setup_port, opts.config_save_path, opts.cloud_auth_save_path);
    web_setup.update_snapshot(opts.core_cfg, opts.cloud_auth, has_ptz);
    if (!opts.cloud_auth.enabled || opts.core_cfg.sn[0] == '\0' || opts.setup_open) {
        web_setup.start();
    }

    PairApprovalPoller pair_poller(8088);
    pair_poller.start();
    std::string last_pair_key;
    bool devices_modal_open = false;
    std::vector<ApprovedDevice> approved_devices;
    int devices_page = 0;

    MusicBridge music_bridge(8088, state);
    music_bridge.start();
    bool music_modal_open = false;
    int music_page = 0;
    std::string music_selected_id = "preset:pink";
    bool music_ui_loop = true;
    int music_ui_timer_min = 30;
    std::string last_music_key;

    TrackBridge track_bridge(8088, state);
    track_bridge.start();
    std::string last_track_key;

    std::mutex update_mu;
    FscUpdateInfo update_info {};
    std::atomic<bool> update_available{false};
    std::atomic<bool> update_in_progress{false};
    std::atomic<bool> update_stop{false};
    std::atomic<bool> update_apply_exit{false};
    std::atomic<bool> update_notify_toast{false};
    std::thread update_check_thread;
    std::thread update_download_thread;

    update_check_thread = std::thread([&]() {
        for (int i = 0; i < 20; ++i) {
            if (update_stop.load()) return;
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
        FscUpdateInfo info {};
        fsc_update_check(nullptr, nullptr, "freespotcam_arm64.deb", &info);
        if (update_stop.load() || !info.available) return;
        {
            std::lock_guard<std::mutex> lock(update_mu);
            update_info = info;
        }
        update_available.store(true);
        set_toast(state, std::string("UPDATE V") + info.latest_version);
        update_notify_toast.store(true);
    });

    auto start_self_update = [&]() {
        if (!update_available.load() || update_in_progress.exchange(true)) return;
        if (update_download_thread.joinable()) update_download_thread.join();
        FscUpdateInfo info {};
        {
            std::lock_guard<std::mutex> lock(update_mu);
            info = update_info;
        }
        set_toast(state, std::string("UPDATING V") + info.latest_version + "...");
        update_download_thread = std::thread([&, info]() {
            const std::string deb_path = "/tmp/freespotcam_update.deb";
            struct ProgCtx {
                SharedState* st;
                int last_pct;
            } pctx {&state, -1};
            char err[256] {};
            int ok = fsc_update_download(
                info.download_url, deb_path.c_str(),
                [](void* ud, uint64_t done, uint64_t total) {
                    auto* p = static_cast<ProgCtx*>(ud);
                    if (total == 0) return;
                    int pct = static_cast<int>(std::min<uint64_t>(100, (done * 100) / total));
                    if (pct != p->last_pct) {
                        p->last_pct = pct;
                        set_toast(*p->st, "UPDATING " + std::to_string(pct) + "%");
                    }
                },
                &pctx, err, sizeof(err));

            bool magic_ok = false;
            if (ok) {
                int fd = ::open(deb_path.c_str(), O_RDONLY);
                if (fd >= 0) {
                    char m[8] {};
                    if (::read(fd, m, 8) == 8 && std::memcmp(m, "!<arch>\n", 8) == 0) {
                        magic_ok = true;
                    }
                    ::close(fd);
                }
            }
            if (!ok || !magic_ok) {
                ::unlink(deb_path.c_str());
                update_in_progress.store(false);
                set_toast(state, "UPDATE FAILED");
                return;
            }
            set_toast(state, "INSTALLING DEB...");
            int rc = std::system("sudo -n dpkg -i /tmp/freespotcam_update.deb >/tmp/freespotcam_update.log 2>&1");
            if (rc != 0) {
                rc = std::system("pkexec dpkg -i /tmp/freespotcam_update.deb >/tmp/freespotcam_update.log 2>&1");
            }
            if (rc != 0) {
                update_in_progress.store(false);
                set_toast(state, "SAVED /TMP/FREESPOTCAM_UPDATE.DEB");
                return;
            }
            ::unlink(deb_path.c_str());
            pid_t my_pid = ::getpid();
            pid_t child = ::fork();
            if (child == 0) {
                ::setsid();
                std::string cmd = "while kill -0 " + std::to_string(my_pid) +
                                  " 2>/dev/null; do sleep 0.2; done; "
                                  "if [ -x /usr/bin/freespotcam-launch ]; then exec /usr/bin/freespotcam-launch >/dev/null 2>&1; "
                                  "else exec /usr/bin/freespotcam --mode 0 --fullscreen >/dev/null 2>&1; fi";
                ::execl("/bin/sh", "sh", "-c", cmd.c_str(), static_cast<char*>(nullptr));
                ::_exit(1);
            }
            set_toast(state, "RESTARTING...");
            update_apply_exit.store(true);
        });
    };

    SDL_Texture* texture = nullptr;
    int tex_w = 0;
    int tex_h = 0;
    bool is_fullscreen = opts.fullscreen;

    VideoFrame current_frame;
    VideoFrame next_frame;
    constexpr double kTargetBufferMs = 80.0;
    constexpr uint32_t kMaxPtsJumpMs = 1000;
    bool clock_synced = false;
    double clock_offset_ms = 0.0;
    uint32_t last_pts_ms = 0;

    auto last_title_update = std::chrono::steady_clock::now();
    uint64_t last_title_frames = 0;
    double display_fps = 0.0;

    constexpr Uint64 kHudAutoHideMs = 5000;
    constexpr Uint64 kBtnFlashMs = 180;
    constexpr Uint64 kTouchMouseDedupMs = 300;
    constexpr Uint64 kHudStatusRefreshMs = 500;
    constexpr Uint64 kPtzHoldDelayMs = 300;
    constexpr Uint64 kPtzHoldRepeatMs = 900;

    bool hud_visible = true;
    bool prev_hud_visible = true;
    Uint64 hud_last_touch_ms = SDL_GetTicks64();
    Uint64 last_touch_ms = 0;
    Uint64 last_hud_refresh_ms = 0;
    HudButtonId pressed_btn = HudButtonId::None;
    Uint64 pressed_until_ms = 0;

    HudButtonId held_ptz_btn = HudButtonId::None;
    std::string held_ptz_cmd;
    std::string held_ptz_label;
    Uint64 held_start_ms = 0;
    Uint64 held_last_send_ms = 0;
    bool held_continuous = false;
    bool held_via_finger = false;
    SDL_FingerID held_finger_id = 0;

    auto release_held_ptz = [&]() -> bool {
        if (held_ptz_btn == HudButtonId::None) return false;
        track_bridge.notify_manual_ptz();
        if (!held_continuous) {
            fsc_ptz_move(ptz, held_ptz_cmd.c_str(), 1, (held_ptz_label + " 1").c_str());
        } else {
            fsc_ptz_stop_and_clear(ptz);
        }
        held_ptz_btn = HudButtonId::None;
        held_ptz_cmd.clear();
        held_ptz_label.clear();
        held_continuous = false;
        hud_last_touch_ms = SDL_GetTicks64();
        return true;
    };

    auto toggle_fullscreen = [&]() {
        is_fullscreen = !is_fullscreen;
        SDL_SetWindowFullscreen(window, is_fullscreen ? SDL_WINDOW_FULLSCREEN_DESKTOP : 0);
        SDL_StopTextInput();
    };

    bool running = true;
    bool vol_panel_open = opts.vol_open;
    bool zoom_panel_open = false;
    double zoom_scale = 1.0;
    double zoom_cx = 0.5;
    double zoom_cy = 0.5;
    bool pan_active = false;
    bool pan_moved = false;
    bool pan_via_finger = false;
    SDL_FingerID pan_finger_id = 0;
    int pan_start_x = 0;
    int pan_start_y = 0;
    int pan_last_x = 0;
    int pan_last_y = 0;

    auto clamp_zoom_center = [&]() {
        if (zoom_scale <= 1.02) {
            zoom_scale = 1.0;
            zoom_cx = 0.5;
            zoom_cy = 0.5;
            return;
        }
        if (zoom_scale > 4.0) zoom_scale = 4.0;
        double half = 0.5 / zoom_scale;
        if (zoom_cx < half) zoom_cx = half;
        if (zoom_cx > 1.0 - half) zoom_cx = 1.0 - half;
        if (zoom_cy < half) zoom_cy = half;
        if (zoom_cy > 1.0 - half) zoom_cy = 1.0 - half;
    };

    auto compute_zoom_src = [&](int tw, int th) -> SDL_Rect {
        if (zoom_scale <= 1.01 || tw <= 0 || th <= 0) {
            return SDL_Rect {0, 0, tw, th};
        }
        int sw = std::max(1, static_cast<int>(std::llround(static_cast<double>(tw) / zoom_scale)));
        int sh = std::max(1, static_cast<int>(std::llround(static_cast<double>(th) / zoom_scale)));
        int sx = static_cast<int>(std::llround(zoom_cx * tw - sw * 0.5));
        int sy = static_cast<int>(std::llround(zoom_cy * th - sh * 0.5));
        sx = std::max(0, std::min(tw - sw, sx));
        sy = std::max(0, std::min(th - sh, sy));
        return SDL_Rect {sx, sy, sw, sh};
    };

    auto format_zoom_toast = [](double s) -> std::string {
        char buf[32];
        std::snprintf(buf, sizeof(buf), "ZOOM %.1fX", s);
        return std::string(buf);
    };
    bool ptz_panel_open = opts.ptz_open && has_ptz;
    bool dragging_vol = false;
    bool drag_vol_via_finger = false;
    SDL_FingerID drag_vol_finger_id = 0;
    std::string last_toast;
    std::string cached_qr_url;
    QrCode cached_qr;

    auto set_volume_pct = [&](int pct) {
        int clamped = std::max(0, std::min(100, pct));
        state.volume_pct.store(clamped);
        if (clamped == 0) {
            state.muted.store(true);
            if (audio_dev != 0) SDL_ClearQueuedAudio(audio_dev);
            set_toast(state, "MUTED");
        } else {
            state.muted.store(false);
            set_toast(state, "VOL " + std::to_string(clamped) + "%");
        }
        hud_last_touch_ms = SDL_GetTicks64();
    };

    auto set_volume_from_bar_y = [&](int py, const SDL_Rect& track) {
        if (track.h <= 0) return;
        double ratio = 1.0 - static_cast<double>(py - track.y) / static_cast<double>(track.h);
        if (ratio < 0.0) ratio = 0.0;
        if (ratio > 1.0) ratio = 1.0;
        int raw_pct = static_cast<int>(std::llround(ratio * 100.0));
        int stepped = ((raw_pct + 2) / 5) * 5;
        set_volume_pct(stepped);
    };

    auto handle_tap = [&](int px, int py, bool via_finger, SDL_FingerID finger_id) -> bool {
        const Uint64 now_ms = SDL_GetTicks64();
        int out_w = 0, out_h = 0;
        SDL_GetRendererOutputSize(renderer, &out_w, &out_h);

        PendingPair pending_tap = pair_poller.snapshot();
        if (pending_tap.active) {
            SDL_Rect card, btn_cancel;
            compute_pair_dialog_rects(out_w, out_h, card, btn_cancel);
            if (point_in_rect(px, py, btn_cancel)) {
                pair_poller.decide(pending_tap.req_id, false);
                set_toast(state, "PAIR CANCELLED");
                hud_last_touch_ms = now_ms;
                return true;
            }
            return true;
        }

        if (devices_modal_open) {
            DevicesModalRects m = compute_devices_modal_rects(out_w, out_h, static_cast<int>(approved_devices.size()), devices_page);
            int total_pages = std::max(1, (static_cast<int>(approved_devices.size()) + m.per_page - 1) / m.per_page);
            if (point_in_rect(px, py, m.btn_close) || !point_in_rect(px, py, m.card)) {
                devices_modal_open = false;
                hud_last_touch_ms = now_ms;
                return true;
            }
            if (devices_page > 0 && point_in_rect(px, py, m.btn_prev)) {
                --devices_page;
                hud_last_touch_ms = now_ms;
                return true;
            }
            if (devices_page + 1 < total_pages && point_in_rect(px, py, m.btn_next)) {
                ++devices_page;
                hud_last_touch_ms = now_ms;
                return true;
            }
            int start = devices_page * m.per_page;
            for (size_t i = 0; i < m.del_rects.size(); ++i) {
                if (point_in_rect(px, py, m.del_rects[i])) {
                    size_t idx = static_cast<size_t>(start) + i;
                    if (idx < approved_devices.size()) {
                        std::string dev_id = approved_devices[idx].device_id;
                        if (revoke_approved_device(8088, dev_id)) {
                            approved_devices.erase(approved_devices.begin() + static_cast<std::ptrdiff_t>(idx));
                            int new_pages = std::max(1, (static_cast<int>(approved_devices.size()) + m.per_page - 1) / m.per_page);
                            if (devices_page >= new_pages) devices_page = new_pages - 1;
                            set_toast(state, "DEVICE REMOVED");
                        } else {
                            set_toast(state, "REMOVE FAILED");
                        }
                    }
                    hud_last_touch_ms = now_ms;
                    return true;
                }
            }
            return true;
        }

        if (music_modal_open) {
            MusicState ms = music_bridge.snapshot();
            int total = static_cast<int>(ms.tracks.size());
            MusicModalRects m = compute_music_modal_rects(out_w, out_h, total, music_page);
            int total_pages = std::max(1, (total + m.per_page - 1) / m.per_page);
            if (point_in_rect(px, py, m.btn_close) || !point_in_rect(px, py, m.card)) {
                music_modal_open = false;
                music_bridge.set_fast_poll(false);
                hud_last_touch_ms = now_ms;
                return true;
            }
            if (music_page > 0 && point_in_rect(px, py, m.btn_prev)) {
                --music_page;
                hud_last_touch_ms = now_ms;
                return true;
            }
            if (music_page + 1 < total_pages && point_in_rect(px, py, m.btn_next)) {
                ++music_page;
                hud_last_touch_ms = now_ms;
                return true;
            }
            int start = music_page * m.per_page;
            for (size_t i = 0; i < m.row_rects.size(); ++i) {
                if (point_in_rect(px, py, m.row_rects[i])) {
                    size_t idx = static_cast<size_t>(start) + i;
                    if (idx < ms.tracks.size()) {
                        music_selected_id = ms.tracks[idx].id;
                        if (ms.playing && ms.track_id != music_selected_id && !ms.busy) {
                            music_bridge.play(music_selected_id, ms.volume, music_ui_loop, music_ui_timer_min);
                        }
                    }
                    hud_last_touch_ms = now_ms;
                    return true;
                }
            }
            if (point_in_rect(px, py, m.btn_vol_minus)) {
                music_bridge.set_volume(ms.volume - 10);
                hud_last_touch_ms = now_ms;
                return true;
            }
            if (point_in_rect(px, py, m.btn_vol_plus)) {
                music_bridge.set_volume(ms.volume + 10);
                hud_last_touch_ms = now_ms;
                return true;
            }
            if (point_in_rect(px, py, m.vol_bar)) {
                int rel = std::max(0, std::min(m.vol_bar.w, px - m.vol_bar.x));
                int pct = (m.vol_bar.w > 0) ? ((rel * 100 + m.vol_bar.w / 2) / m.vol_bar.w) : ms.volume;
                music_bridge.set_volume(pct);
                hud_last_touch_ms = now_ms;
                return true;
            }
            if (point_in_rect(px, py, m.btn_loop)) {
                music_ui_loop = !music_ui_loop;
                hud_last_touch_ms = now_ms;
                return true;
            }
            if (point_in_rect(px, py, m.btn_timer)) {
                if (music_ui_timer_min == 0) music_ui_timer_min = 15;
                else if (music_ui_timer_min == 15) music_ui_timer_min = 30;
                else if (music_ui_timer_min == 30) music_ui_timer_min = 60;
                else music_ui_timer_min = 0;
                hud_last_touch_ms = now_ms;
                return true;
            }
            if (point_in_rect(px, py, m.btn_action)) {
                if (ms.playing) {
                    music_bridge.stop_playback();
                } else if (!ms.busy && ms.reachable) {
                    std::string target = music_selected_id;
                    if (target.empty() && !ms.tracks.empty()) target = ms.tracks[0].id;
                    if (!target.empty()) {
                        music_selected_id = target;
                        music_bridge.play(target, ms.volume, music_ui_loop, music_ui_timer_min);
                    }
                } else if (!ms.reachable) {
                    set_toast(state, "GATEWAY OFFLINE");
                }
                hud_last_touch_ms = now_ms;
                return true;
            }
            return true;
        }

        HudLayout layout = compute_hud_layout(out_w, out_h, has_ptz);

        if (!hud_visible) {
            hud_visible = true;
            hud_last_touch_ms = now_ms;
            return true;
        }

        auto flash = [&](HudButtonId id) {
            pressed_btn = id;
            pressed_until_ms = now_ms + kBtnFlashMs;
            hud_last_touch_ms = now_ms;
        };

        auto begin_hold = [&](HudButtonId id, const char* cmd, const char* label) {
            held_ptz_btn = id;
            held_ptz_cmd = cmd;
            held_ptz_label = label;
            held_start_ms = now_ms;
            held_last_send_ms = now_ms;
            held_continuous = false;
            held_via_finger = via_finger;
            held_finger_id = finger_id;
            pressed_btn = id;
            pressed_until_ms = now_ms + kBtnFlashMs;
            hud_last_touch_ms = now_ms;
        };

        if (layout.has_ptz && ptz_panel_open) {
            if (point_in_rect(px, py, layout.btn_ptz_up))    { track_bridge.notify_manual_ptz(); begin_hold(HudButtonId::PtzUp, "up", "UP"); return true; }
            if (point_in_rect(px, py, layout.btn_ptz_down))  { track_bridge.notify_manual_ptz(); begin_hold(HudButtonId::PtzDown, "down", "DOWN"); return true; }
            if (point_in_rect(px, py, layout.btn_ptz_left))  { track_bridge.notify_manual_ptz(); begin_hold(HudButtonId::PtzLeft, "left", "LEFT"); return true; }
            if (point_in_rect(px, py, layout.btn_ptz_right)) { track_bridge.notify_manual_ptz(); begin_hold(HudButtonId::PtzRight, "right", "RIGHT"); return true; }
            if (point_in_rect(px, py, layout.btn_ptz_home))  { flash(HudButtonId::PtzHome); track_bridge.notify_manual_ptz(); fsc_ptz_move(ptz, "home", 0, "HOME"); return true; }
            if (point_in_rect(px, py, layout.btn_ptz_p1))    { flash(HudButtonId::PtzP1); track_bridge.notify_manual_ptz(); fsc_ptz_go_preset(ptz, 1); return true; }
            if (point_in_rect(px, py, layout.btn_ptz_p2))    { flash(HudButtonId::PtzP2); track_bridge.notify_manual_ptz(); fsc_ptz_go_preset(ptz, 2); return true; }
        }

        if (layout.has_ptz && point_in_rect(px, py, layout.btn_ptz_toggle)) {
            flash(HudButtonId::PtzToggle);
            vol_panel_open = false;
            dragging_vol = false;
            zoom_panel_open = false;
            ptz_panel_open = !ptz_panel_open;
            if (!ptz_panel_open) release_held_ptz();
            hud_visible = true;
            hud_last_touch_ms = now_ms;
            return true;
        }
        if (layout.has_ptz && point_in_rect(px, py, layout.btn_track)) {
            flash(HudButtonId::TrackToggle);
            track_bridge.toggle();
            hud_visible = true;
            hud_last_touch_ms = now_ms;
            return true;
        }
        if (zoom_panel_open) {
            if (point_in_rect(px, py, layout.btn_zoom_in)) {
                flash(HudButtonId::ZoomIn);
                zoom_scale = std::min(4.0, zoom_scale + 0.5);
                clamp_zoom_center();
                set_toast(state, format_zoom_toast(zoom_scale));
                return true;
            }
            if (point_in_rect(px, py, layout.btn_zoom_out)) {
                flash(HudButtonId::ZoomOut);
                zoom_scale = std::max(1.0, zoom_scale - 0.5);
                clamp_zoom_center();
                set_toast(state, format_zoom_toast(zoom_scale));
                return true;
            }
            if (point_in_rect(px, py, layout.btn_zoom_reset)) {
                flash(HudButtonId::ZoomReset);
                zoom_scale = 1.0;
                clamp_zoom_center();
                set_toast(state, "ZOOM 1.0X");
                return true;
            }
        }
        if (point_in_rect(px, py, layout.btn_zoom)) {
            flash(HudButtonId::ZoomToggle);
            vol_panel_open = false;
            dragging_vol = false;
            ptz_panel_open = false;
            release_held_ptz();
            devices_modal_open = false;
            music_modal_open = false;
            music_bridge.set_fast_poll(false);
            zoom_panel_open = !zoom_panel_open;
            hud_visible = true;
            hud_last_touch_ms = now_ms;
            return true;
        }

        if (update_available.load() && point_in_rect(px, py, layout.btn_update)) {
            flash(HudButtonId::Update);
            start_self_update();
            return true;
        }
        if (point_in_rect(px, py, layout.btn_devices)) {
            flash(HudButtonId::Devices);
            vol_panel_open = false;
            dragging_vol = false;
            ptz_panel_open = false;
            zoom_panel_open = false;
            music_modal_open = false;
            music_bridge.set_fast_poll(false);
            if (web_setup.is_running()) web_setup.stop();
            devices_modal_open = !devices_modal_open;
            if (devices_modal_open) {
                approved_devices = fetch_approved_devices(8088);
                devices_page = 0;
            }
            hud_visible = true;
            hud_last_touch_ms = now_ms;
            return true;
        }
        if (point_in_rect(px, py, layout.btn_music)) {
            flash(HudButtonId::Music);
            vol_panel_open = false;
            dragging_vol = false;
            ptz_panel_open = false;
            zoom_panel_open = false;
            devices_modal_open = false;
            if (web_setup.is_running()) web_setup.stop();
            music_modal_open = !music_modal_open;
            music_bridge.set_fast_poll(music_modal_open);
            if (music_modal_open) {
                MusicState cur_ms = music_bridge.snapshot();
                if (cur_ms.playing && !cur_ms.track_id.empty()) {
                    music_selected_id = cur_ms.track_id;
                    music_ui_loop = cur_ms.loop;
                }
            }
            hud_visible = true;
            hud_last_touch_ms = now_ms;
            return true;
        }
        if (point_in_rect(px, py, layout.btn_setup)) {
            flash(HudButtonId::Setup);
            if (web_setup.is_running()) {
                update_stop.store(true);
    if (update_check_thread.joinable()) update_check_thread.join();
    if (update_download_thread.joinable()) update_download_thread.join();
    web_setup.stop();
                set_toast(state, "SETUP CLOSED");
            } else {
                vol_panel_open = false;
                dragging_vol = false;
                if (web_setup.start()) {
                    set_toast(state, "SETUP PORTAL OPEN");
                } else {
                    set_toast(state, "SETUP PORT ERROR");
                }
            }
            hud_visible = true;
            hud_last_touch_ms = now_ms;
            return true;
        }
        if (point_in_rect(px, py, layout.btn_exit)) {
            flash(HudButtonId::Exit);
            log_msg("Exit requested via touch UI button");
            running = false;
            return true;
        }
        if (vol_panel_open) {
            if (point_in_rect(px, py, layout.btn_vol_up)) {
                flash(HudButtonId::VolUp);
                int cur = state.muted.load() ? 0 : state.volume_pct.load();
                set_volume_pct(cur + 10);
                return true;
            }
            if (point_in_rect(px, py, layout.btn_vol_down)) {
                flash(HudButtonId::VolDown);
                int cur = state.muted.load() ? 0 : state.volume_pct.load();
                set_volume_pct(cur - 10);
                return true;
            }
            if (point_in_rect(px, py, layout.vol_bar_track)) {
                dragging_vol = true;
                drag_vol_via_finger = via_finger;
                drag_vol_finger_id = finger_id;
                pressed_btn = HudButtonId::VolBar;
                pressed_until_ms = now_ms + kBtnFlashMs;
                set_volume_from_bar_y(py, layout.vol_bar_track);
                return true;
            }
            if (point_in_rect(px, py, layout.btn_vol_mute)) {
                flash(HudButtonId::VolMute);
                bool m = !state.muted.load();
                if (!m && state.volume_pct.load() <= 0) state.volume_pct.store(50);
                state.muted.store(m);
                if (m && audio_dev != 0) SDL_ClearQueuedAudio(audio_dev);
                set_toast(state, m ? "MUTED" : ("VOL " + std::to_string(state.volume_pct.load()) + "%"));
                return true;
            }
        }
        if (point_in_rect(px, py, layout.btn_mute)) {
            flash(HudButtonId::Mute);
            zoom_panel_open = false;
            vol_panel_open = !vol_panel_open;
            if (!vol_panel_open) dragging_vol = false;
            hud_visible = true;
            hud_last_touch_ms = now_ms;
            return true;
        }
        if (point_in_rect(px, py, layout.btn_full)) {
            flash(HudButtonId::Fullscreen);
            toggle_fullscreen();
            return true;
        }

        if (point_in_rect(px, py, layout.top_bar) ||
            point_in_rect(px, py, layout.bottom_dock) ||
            (vol_panel_open && point_in_rect(px, py, layout.vol_panel)) ||
            (zoom_panel_open && point_in_rect(px, py, layout.zoom_panel)) ||
            (layout.has_ptz && ptz_panel_open && point_in_rect(px, py, layout.ptz_panel))) {
            hud_last_touch_ms = now_ms;
            return true;
        }

        if (vol_panel_open || ptz_panel_open || zoom_panel_open) {
            vol_panel_open = false;
            dragging_vol = false;
            ptz_panel_open = false;
            zoom_panel_open = false;
            release_held_ptz();
            hud_last_touch_ms = now_ms;
            return true;
        }
        if (zoom_scale > 1.01) {
            pan_active = true;
            pan_moved = false;
            pan_via_finger = via_finger;
            pan_finger_id = finger_id;
            pan_start_x = pan_last_x = px;
            pan_start_y = pan_last_y = py;
            hud_last_touch_ms = now_ms;
            return true;
        }
        hud_visible = false;
        return true;
    };

    while (running) {
        SDL_Event ev;
        bool need_redraw = false;

        int wait_ms = 16;
        {
            const double pre_now = static_cast<double>(SDL_GetTicks64());
            bool has_front = false;
            size_t qsz = 0;
            uint32_t front_ts = state.frame_queue.peek_front_ts(has_front, qsz);
            if (has_front && qsz > 0) {
                bool pts_jump = clock_synced &&
                    (front_ts < last_pts_ms || (front_ts - last_pts_ms) > kMaxPtsJumpMs);
                if (!clock_synced || pts_jump) {
                    wait_ms = 0;
                } else {
                    double due_ms = static_cast<double>(front_ts) + clock_offset_ms;
                    if (pre_now >= due_ms) {
                        wait_ms = 0;
                    } else {
                        wait_ms = std::min(16, std::max(1, static_cast<int>(std::ceil(due_ms - pre_now))));
                    }
                }
            }
        }

        const bool have_ev = (wait_ms > 0)
            ? (SDL_WaitEventTimeout(&ev, wait_ms) != 0)
            : (SDL_PollEvent(&ev) != 0);

        if (have_ev) {
            do {
                if (frame_ev != static_cast<Uint32>(-1) && ev.type == frame_ev) {
                    state.frame_queue.wakeup_pending.store(false);
                } else if (ev.type == SDL_QUIT) {
                    running = false;
                } else if (ev.type == SDL_WINDOWEVENT) {
                    if (ev.window.event == SDL_WINDOWEVENT_FOCUS_GAINED) {
                        SDL_StopTextInput();
                    } else if (ev.window.event == SDL_WINDOWEVENT_FOCUS_LOST) {
                        dragging_vol = false;
                        if (release_held_ptz()) need_redraw = true;
                    }
                    if (ev.window.event == SDL_WINDOWEVENT_EXPOSED ||
                        ev.window.event == SDL_WINDOWEVENT_RESIZED ||
                        ev.window.event == SDL_WINDOWEVENT_SIZE_CHANGED) {
                        need_redraw = true;
                    }
                } else if (ev.type == SDL_FINGERDOWN) {
                    last_touch_ms = SDL_GetTicks64();
                    int out_w = 0, out_h = 0;
                    SDL_GetRendererOutputSize(renderer, &out_w, &out_h);
                    int px = static_cast<int>(ev.tfinger.x * static_cast<float>(out_w));
                    int py = static_cast<int>(ev.tfinger.y * static_cast<float>(out_h));
                    if (!hud_visible && zoom_scale > 1.01 &&
                        !pair_poller.snapshot().active && !devices_modal_open && !music_modal_open) {
                        pan_active = true;
                        pan_moved = false;
                        pan_via_finger = true;
                        pan_finger_id = ev.tfinger.fingerId;
                        pan_start_x = pan_last_x = px;
                        pan_start_y = pan_last_y = py;
                    } else if (handle_tap(px, py, true, ev.tfinger.fingerId)) {
                        need_redraw = true;
                    }
                } else if (ev.type == SDL_FINGERMOTION) {
                    if (dragging_vol && drag_vol_via_finger && ev.tfinger.fingerId == drag_vol_finger_id) {
                        int out_w = 0, out_h = 0;
                        SDL_GetRendererOutputSize(renderer, &out_w, &out_h);
                        int py = static_cast<int>(ev.tfinger.y * static_cast<float>(out_h));
                        HudLayout layout = compute_hud_layout(out_w, out_h, has_ptz);
                        set_volume_from_bar_y(py, layout.vol_bar_track);
                        need_redraw = true;
                    } else if (pan_active && pan_via_finger && ev.tfinger.fingerId == pan_finger_id && zoom_scale > 1.01) {
                        int out_w = 0, out_h = 0;
                        SDL_GetRendererOutputSize(renderer, &out_w, &out_h);
                        int px = static_cast<int>(ev.tfinger.x * static_cast<float>(out_w));
                        int py = static_cast<int>(ev.tfinger.y * static_cast<float>(out_h));
                        if (!pan_moved && (std::abs(px - pan_start_x) > 10 || std::abs(py - pan_start_y) > 10)) {
                            pan_moved = true;
                        }
                        if (pan_moved && tex_w > 0 && tex_h > 0) {
                            SDL_Rect dst = compute_letterbox_rect(out_w, out_h, tex_w, tex_h);
                            if (dst.w > 0 && dst.h > 0) {
                                zoom_cx -= static_cast<double>(px - pan_last_x) / (dst.w * zoom_scale);
                                zoom_cy -= static_cast<double>(py - pan_last_y) / (dst.h * zoom_scale);
                                clamp_zoom_center();
                                need_redraw = true;
                            }
                        }
                        pan_last_x = px;
                        pan_last_y = py;
                    }
                } else if (ev.type == SDL_FINGERUP) {
                    if (dragging_vol && drag_vol_via_finger && ev.tfinger.fingerId == drag_vol_finger_id) {
                        dragging_vol = false;
                    }
                    if (pan_active && pan_via_finger && ev.tfinger.fingerId == pan_finger_id) {
                        bool was_tap = !pan_moved;
                        pan_active = false;
                        if (was_tap) {
                            hud_visible = !hud_visible;
                            hud_last_touch_ms = SDL_GetTicks64();
                            need_redraw = true;
                        }
                    }
                    if (held_via_finger && ev.tfinger.fingerId == held_finger_id && release_held_ptz()) {
                        need_redraw = true;
                    }
                } else if (ev.type == SDL_MULTIGESTURE) {
                    if (ev.mgesture.numFingers == 2 &&
                        !pair_poller.snapshot().active && !devices_modal_open && !music_modal_open && !web_setup.is_running()) {
                        pan_active = false;
                        pan_moved = true;
                        double factor = 1.0 + static_cast<double>(ev.mgesture.dDist) * 4.0;
                        if (factor > 0.5 && factor < 2.0) {
                            zoom_scale *= factor;
                            clamp_zoom_center();
                            need_redraw = true;
                        }
                    }
                } else if (ev.type == SDL_MOUSEWHEEL) {
                    if (!pair_poller.snapshot().active && !devices_modal_open && !music_modal_open && !web_setup.is_running()) {
                        zoom_scale += static_cast<double>(ev.wheel.y) * 0.25;
                        clamp_zoom_center();
                        set_toast(state, format_zoom_toast(zoom_scale));
                        need_redraw = true;
                    }
                } else if (ev.type == SDL_MOUSEBUTTONDOWN) {
                    if (ev.button.button == SDL_BUTTON_LEFT &&
                        ev.button.which != SDL_TOUCH_MOUSEID &&
                        (SDL_GetTicks64() - last_touch_ms) >= kTouchMouseDedupMs) {
                        int win_w = 0, win_h = 0, out_w = 0, out_h = 0;
                        SDL_GetWindowSize(window, &win_w, &win_h);
                        SDL_GetRendererOutputSize(renderer, &out_w, &out_h);
                        int px = (win_w > 0) ? (ev.button.x * out_w) / win_w : ev.button.x;
                        int py = (win_h > 0) ? (ev.button.y * out_h) / win_h : ev.button.y;
                        if (!hud_visible && zoom_scale > 1.01 &&
                            !pair_poller.snapshot().active && !devices_modal_open && !music_modal_open) {
                            pan_active = true;
                            pan_moved = false;
                            pan_via_finger = false;
                            pan_start_x = pan_last_x = px;
                            pan_start_y = pan_last_y = py;
                        } else if (handle_tap(px, py, false, 0)) {
                            need_redraw = true;
                        }
                    }
                } else if (ev.type == SDL_MOUSEMOTION) {
                    if (dragging_vol && !drag_vol_via_finger && ev.motion.which != SDL_TOUCH_MOUSEID) {
                        int win_w = 0, win_h = 0, out_w = 0, out_h = 0;
                        SDL_GetWindowSize(window, &win_w, &win_h);
                        SDL_GetRendererOutputSize(renderer, &out_w, &out_h);
                        int py = (win_h > 0) ? (ev.motion.y * out_h) / win_h : ev.motion.y;
                        HudLayout layout = compute_hud_layout(out_w, out_h, has_ptz);
                        set_volume_from_bar_y(py, layout.vol_bar_track);
                        need_redraw = true;
                    } else if (pan_active && !pan_via_finger && ev.motion.which != SDL_TOUCH_MOUSEID && zoom_scale > 1.01) {
                        int win_w = 0, win_h = 0, out_w = 0, out_h = 0;
                        SDL_GetWindowSize(window, &win_w, &win_h);
                        SDL_GetRendererOutputSize(renderer, &out_w, &out_h);
                        int px = (win_w > 0) ? (ev.motion.x * out_w) / win_w : ev.motion.x;
                        int py = (win_h > 0) ? (ev.motion.y * out_h) / win_h : ev.motion.y;
                        if (!pan_moved && (std::abs(px - pan_start_x) > 8 || std::abs(py - pan_start_y) > 8)) {
                            pan_moved = true;
                        }
                        if (pan_moved && tex_w > 0 && tex_h > 0) {
                            SDL_Rect dst = compute_letterbox_rect(out_w, out_h, tex_w, tex_h);
                            if (dst.w > 0 && dst.h > 0) {
                                zoom_cx -= static_cast<double>(px - pan_last_x) / (dst.w * zoom_scale);
                                zoom_cy -= static_cast<double>(py - pan_last_y) / (dst.h * zoom_scale);
                                clamp_zoom_center();
                                need_redraw = true;
                            }
                        }
                        pan_last_x = px;
                        pan_last_y = py;
                    }
                } else if (ev.type == SDL_MOUSEBUTTONUP) {
                    if (ev.button.button == SDL_BUTTON_LEFT &&
                        ev.button.which != SDL_TOUCH_MOUSEID) {
                        if (!drag_vol_via_finger) dragging_vol = false;
                        if (pan_active && !pan_via_finger) {
                            bool was_tap = !pan_moved;
                            pan_active = false;
                            if (was_tap) {
                                hud_visible = !hud_visible;
                                hud_last_touch_ms = SDL_GetTicks64();
                                need_redraw = true;
                            }
                        }
                        if (!held_via_finger && release_held_ptz()) {
                            need_redraw = true;
                        }
                    }
                } else if (ev.type == SDL_KEYDOWN) {
                    hud_last_touch_ms = SDL_GetTicks64();
                    switch (ev.key.keysym.sym) {
                        case SDLK_q:
                        case SDLK_ESCAPE: running = false; break;
                        case SDLK_f: toggle_fullscreen(); need_redraw = true; break;
                        case SDLK_m: {
                            bool m = !state.muted.load();
                            if (!m && state.volume_pct.load() <= 0) state.volume_pct.store(50);
                            state.muted.store(m);
                            if (m && audio_dev != 0) SDL_ClearQueuedAudio(audio_dev);
                            set_toast(state, m ? "MUTED" : ("VOL " + std::to_string(state.volume_pct.load()) + "%"));
                            need_redraw = true;
                            break;
                        }
                        case SDLK_PLUS:
                        case SDLK_EQUALS:
                        case SDLK_UP: {
                            int cur = state.muted.load() ? 0 : state.volume_pct.load();
                            set_volume_pct(cur + 10);
                            need_redraw = true;
                            break;
                        }
                        case SDLK_MINUS:
                        case SDLK_DOWN: {
                            int cur = state.muted.load() ? 0 : state.volume_pct.load();
                            set_volume_pct(cur - 10);
                            need_redraw = true;
                            break;
                        }
                        case SDLK_r:
                            decoder.reset();
                            clock_synced = false;
                            fsc_owsp_reconnect(owsp);
                            if (audio_dev != 0) SDL_ClearQueuedAudio(audio_dev);
                            need_redraw = true;
                            break;
                        default: break;
                    }
                }
            } while (running && SDL_PollEvent(&ev));
        }

        if (!running) break;

        const Uint64 now_ms = SDL_GetTicks64();
        PendingPair active_pair = pair_poller.snapshot();
        std::string cur_pair_key = active_pair.active
            ? (active_pair.req_id + ":" + std::to_string(active_pair.remaining))
            : "";
        if (cur_pair_key != last_pair_key) {
            last_pair_key = cur_pair_key;
            need_redraw = true;
        }
        MusicState music_state = music_bridge.snapshot();
        TrackState track_state = track_bridge.snapshot();
        std::string cur_track_key = std::string(track_state.enabled ? "1" : "0") + ":" +
            (track_state.busy ? "1" : "0") + ":" +
            track_state.state + ":" +
            (track_state.has_target ? (std::to_string(static_cast<int>(track_state.tx * 1000)) + "," +
                                       std::to_string(static_cast<int>(track_state.ty * 1000)) + "," +
                                       std::to_string(static_cast<int>(track_state.tw * 1000)) + "," +
                                       std::to_string(static_cast<int>(track_state.th * 1000))) : "");
        if (cur_track_key != last_track_key) {
            last_track_key = cur_track_key;
            need_redraw = true;
        }
        std::string cur_music_key = std::string(music_state.reachable ? "1" : "0") + ":" +
            (music_state.playing ? "1" : "0") + ":" +
            (music_state.busy ? "1" : "0") + ":" +
            music_state.track_id + ":" +
            std::to_string(music_state.volume) + ":" +
            std::to_string(music_state.remaining_sec) + ":" +
            std::to_string(music_state.tracks.size());
        if (cur_music_key != last_music_key) {
            last_music_key = cur_music_key;
            if (music_state.playing && !music_state.track_id.empty()) {
                music_selected_id = music_state.track_id;
            } else if (!music_state.tracks.empty()) {
                bool found = false;
                for (const auto& t : music_state.tracks) {
                    if (t.id == music_selected_id) { found = true; break; }
                }
                if (!found) music_selected_id = music_state.tracks[0].id;
            }
            int cur_ow = 0, cur_oh = 0;
            SDL_GetRendererOutputSize(renderer, &cur_ow, &cur_oh);
            int per_page_est = (cur_oh >= 460) ? 3 : 2;
            int max_pages = std::max(1, (static_cast<int>(music_state.tracks.size()) + per_page_est - 1) / per_page_est);
            if (music_page >= max_pages) music_page = max_pages - 1;
            need_redraw = true;
        }
        if (update_notify_toast.exchange(false)) {
            hud_visible = true;
            hud_last_touch_ms = now_ms;
            need_redraw = true;
        }
        if (update_apply_exit.load()) {
            running = false;
            break;
        }
        web_setup.check_auto_stop();
        WebSetupServer::ReloadRequest reload_req;
        if (web_setup.consume_reload(reload_req)) {
            release_held_ptz();
            if (reload_req.config_changed) {
                opts.core_cfg = reload_req.cfg;
                state.stream_mode.store(opts.core_cfg.mode ? 1 : 0);
                fsc_owsp_destroy(owsp);
                decoder.reset();
                clock_synced = false;
                state.connected.store(false);
                state.video_frames.store(0);
                if (audio_dev != 0) SDL_ClearQueuedAudio(audio_dev);
                owsp = fsc_owsp_create(&opts.core_cfg, &owsp_cbs);
                fsc_owsp_start(owsp);
            }
            opts.cloud_auth = reload_req.auth;
            fsc_ptz_destroy(ptz);
            ptz = fsc_ptz_create(&opts.cloud_auth, opts.core_cfg.sn, &ptz_cbs);
            fsc_ptz_start(ptz);
            has_ptz = (fsc_ptz_is_enabled(ptz) != 0);
            if (!has_ptz) ptz_panel_open = false;
            web_setup.update_snapshot(opts.core_cfg, opts.cloud_auth, has_ptz);
            if (!reload_req.toast.empty()) set_toast(state, reload_req.toast);
            hud_visible = true;
            hud_last_touch_ms = now_ms;
            need_redraw = true;
        }

        if (held_ptz_btn != HudButtonId::None) {
            hud_last_touch_ms = now_ms;
            pressed_btn = held_ptz_btn;
            pressed_until_ms = now_ms + kBtnFlashMs;
            if (!held_continuous && (now_ms - held_start_ms) >= kPtzHoldDelayMs) {
                held_continuous = true;
                held_last_send_ms = now_ms;
                fsc_ptz_move(ptz, held_ptz_cmd.c_str(), 0, (held_ptz_label + " HOLD").c_str());
                need_redraw = true;
            } else if (held_continuous && (now_ms - held_last_send_ms) >= kPtzHoldRepeatMs) {
                held_last_send_ms = now_ms;
                fsc_ptz_move(ptz, held_ptz_cmd.c_str(), 0, (held_ptz_label + " HOLD").c_str());
            }
        }

        const bool setup_active = web_setup.is_running();
        const bool is_live = state.connected.load() && state.video_frames.load() > 0;
        if (!opts.show_hud && !setup_active && !devices_modal_open && !music_modal_open && is_live && hud_visible && (now_ms - hud_last_touch_ms) >= kHudAutoHideMs) {
            hud_visible = false;
            vol_panel_open = false;
            dragging_vol = false;
            ptz_panel_open = false;
            zoom_panel_open = false;
            release_held_ptz();
        }
        if (hud_visible != prev_hud_visible) {
            prev_hud_visible = hud_visible;
            need_redraw = true;
        }
        if (pressed_btn != HudButtonId::None && now_ms >= pressed_until_ms) {
            pressed_btn = HudButtonId::None;
            need_redraw = true;
        }
        const std::string active_toast = get_toast(state, now_ms);
        if (active_toast != last_toast) {
            last_toast = active_toast;
            need_redraw = true;
        }
        if (hud_visible && (now_ms - last_hud_refresh_ms) >= kHudStatusRefreshMs) {
            need_redraw = true;
        }

        // PTS-synchronized jitter-buffer pacer: locks to camera's true capture cadence (e.g. 50/50/100 ms)
        {
            bool has_front = false;
            size_t qsz = 0;
            uint32_t front_ts = state.frame_queue.peek_front_ts(has_front, qsz);
            if (has_front && qsz > 0) {
                const double now_d = static_cast<double>(now_ms);
                bool pts_jump = clock_synced &&
                    (front_ts < last_pts_ms || (front_ts - last_pts_ms) > kMaxPtsJumpMs);
                bool should_present = false;
                double due_ms = now_d;
                if (!clock_synced || pts_jump) {
                    should_present = true;
                } else {
                    due_ms = static_cast<double>(front_ts) + clock_offset_ms;
                    if (now_d >= due_ms) should_present = true;
                }

                if (should_present) {
                    size_t remaining = 0;
                    if (state.frame_queue.pop_ready(next_frame, remaining)) {
                        state.frame_queue.wakeup_pending.store(false);
                        if (!clock_synced || pts_jump) {
                            // Show frame 0 immediately; give subsequent frames an 80 ms jitter cushion
                            clock_offset_ms = now_d - static_cast<double>(next_frame.ts_ms) + kTargetBufferMs;
                            clock_synced = true;
                        } else {
                            // Gentle drift correction keeps buffer steady without abrupt jumps
                            if (remaining >= 4) clock_offset_ms -= 4.0;
                            else if (remaining == 3) clock_offset_ms -= 1.5;
                            else if (remaining == 0 && (now_d - due_ms) > 25.0) clock_offset_ms += 2.0;
                        }
                        last_pts_ms = next_frame.ts_ms;

                        if (next_frame.width > 0 && next_frame.height > 0) {
                            if (!texture || tex_w != next_frame.width || tex_h != next_frame.height) {
                                if (texture) SDL_DestroyTexture(texture);
                                texture = SDL_CreateTexture(renderer, SDL_PIXELFORMAT_IYUV,
                                                            SDL_TEXTUREACCESS_STREAMING,
                                                            next_frame.width, next_frame.height);
                                if (!texture) {
                                    log_msg(std::string("ERROR: SDL_CreateTexture failed: ") + SDL_GetError());
                                    tex_w = 0;
                                    tex_h = 0;
                                } else {
                                    tex_w = next_frame.width;
                                    tex_h = next_frame.height;
                                    log_msg("Video texture created: " + std::to_string(tex_w) + "x" + std::to_string(tex_h));
                                }
                            }
                            if (texture) {
                                SDL_UpdateYUVTexture(texture, nullptr,
                                                     next_frame.y.data(), next_frame.width,
                                                     next_frame.u.data(), next_frame.width / 2,
                                                     next_frame.v.data(), next_frame.width / 2);
                                state.frame_queue.rendered_frames.fetch_add(1);
                                need_redraw = true;
                            }
                        }
                        state.frame_queue.recycle(std::move(current_frame));
                        current_frame = std::move(next_frame);
                    }
                }
            }
        }

        auto now = std::chrono::steady_clock::now();
        double dt = std::chrono::duration<double>(now - last_title_update).count();
        if (dt >= 1.0) {
            uint64_t total_frames = state.frame_queue.rendered_frames.load();
            display_fps = static_cast<double>(total_frames - last_title_frames) / dt;
            last_title_frames = total_frames;
            last_title_update = now;

            std::string dec_name, status_text;
            {
                std::lock_guard<std::mutex> lock(state.info_mutex);
                dec_name = state.decoder_name;
                status_text = state.status_text;
            }
            char title[256];
            int w = state.video_width.load();
            int h = state.video_height.load();
            const char* mute_suffix = state.muted.load() ? " [MUTED]" : "";
            if (state.connected.load() && w > 0 && h > 0) {
                std::snprintf(title, sizeof(title), "FreeSpotCam — %dx%d %.1f fps [%s]%s",
                              w, h, display_fps, dec_name.c_str(), mute_suffix);
            } else {
                std::snprintf(title, sizeof(title), "FreeSpotCam — %s%s", status_text.c_str(), mute_suffix);
            }
            SDL_SetWindowTitle(window, title);
        }

        if (need_redraw) {
            SDL_SetRenderDrawColor(renderer, 0, 0, 0, 255);
            SDL_RenderClear(renderer);
            int out_w = 0, out_h = 0;
            SDL_GetRendererOutputSize(renderer, &out_w, &out_h);
            if (texture && tex_w > 0 && tex_h > 0) {
                SDL_Rect dst = compute_letterbox_rect(out_w, out_h, tex_w, tex_h);
                SDL_Rect src = compute_zoom_src(tex_w, tex_h);
                SDL_RenderCopy(renderer, texture, &src, &dst);
                if (track_state.enabled && track_state.has_target && src.w > 0 && src.h > 0) {
                    int fx1 = static_cast<int>(std::llround(track_state.tx * tex_w));
                    int fy1 = static_cast<int>(std::llround(track_state.ty * tex_h));
                    int fx2 = static_cast<int>(std::llround((track_state.tx + track_state.tw) * tex_w));
                    int fy2 = static_cast<int>(std::llround((track_state.ty + track_state.th) * tex_h));
                    int sx1 = std::max(src.x, fx1);
                    int sy1 = std::max(src.y, fy1);
                    int sx2 = std::min(src.x + src.w, fx2);
                    int sy2 = std::min(src.y + src.h, fy2);
                    if (sx2 > sx1 && sy2 > sy1) {
                        int dx = dst.x + ((sx1 - src.x) * dst.w) / src.w;
                        int dy = dst.y + ((sy1 - src.y) * dst.h) / src.h;
                        int dw = ((sx2 - sx1) * dst.w) / src.w;
                        int dh = ((sy2 - sy1) * dst.h) / src.h;
                        if (dw >= 8 && dh >= 8) {
                            SDL_SetRenderDrawBlendMode(renderer, SDL_BLENDMODE_BLEND);
                            SDL_SetRenderDrawColor(renderer, 74, 222, 128, 220);
                            SDL_Rect b1{dx, dy, dw, dh};
                            SDL_Rect b2{dx + 1, dy + 1, dw - 2, dh - 2};
                            SDL_RenderDrawRect(renderer, &b1);
                            SDL_RenderDrawRect(renderer, &b2);
                            SDL_SetRenderDrawBlendMode(renderer, SDL_BLENDMODE_NONE);
                        }
                    }
                }
            }
            if (hud_visible) {
                last_hud_refresh_ms = now_ms;
                HudLayout layout = compute_hud_layout(out_w, out_h, has_ptz);
                std::string status_text;
                {
                    std::lock_guard<std::mutex> lock(state.info_mutex);
                    status_text = state.status_text;
                }
                char top_buf[128];
                int w = state.video_width.load();
                int h = state.video_height.load();
                if (is_live && w > 0 && h > 0) {
                    const char* trk_sfx = "";
                    if (track_state.enabled) {
                        if (track_state.state == "sweeping") trk_sfx = "  SWEEP";
                        else if (track_state.state == "locked") trk_sfx = "  LOCK";
                        else trk_sfx = "  TRACK";
                    }
                    if (zoom_scale > 1.01) {
                        std::snprintf(top_buf, sizeof(top_buf), "LIVE %dX%d %.1f FPS  %.1fX%s", w, h, display_fps, zoom_scale, trk_sfx);
                    } else {
                        std::snprintf(top_buf, sizeof(top_buf), "LIVE %dX%d %.1f FPS%s", w, h, display_fps, trk_sfx);
                    }
                } else {
                    std::snprintf(top_buf, sizeof(top_buf), "%s", status_text.c_str());
                }
                bool flash_active = (pressed_btn != HudButtonId::None && now_ms < pressed_until_ms);
                const QrCode* qr_ptr = nullptr;
                if (setup_active) {
                    std::string lower_url = web_setup.url_lower();
                    if (lower_url != cached_qr_url) {
                        cached_qr_url = lower_url;
                        cached_qr = encode_qr_v3m(lower_url);
                    }
                    if (cached_qr.size > 0) qr_ptr = &cached_qr;
                }
                draw_hud_overlay(renderer, layout, icons, is_live, top_buf,
                                 state.muted.load(), state.volume_pct.load(),
                                 vol_panel_open, ptz_panel_open,
                                 track_state.enabled,
                                 zoom_panel_open, zoom_scale,
                                 is_fullscreen,
                                 update_available.load(),
                                 devices_modal_open,
                                 music_modal_open, music_state.playing,
                                 setup_active, setup_active ? web_setup.url_upper() : "",
                                 qr_ptr,
                                 pressed_btn, flash_active, active_toast);
            } else if (!active_toast.empty()) {
                HudLayout layout = compute_hud_layout(out_w, out_h, false);
                SDL_SetRenderDrawBlendMode(renderer, SDL_BLENDMODE_BLEND);
                const int tw = measure_text_width(active_toast, 2) + 28;
                const int th = 34;
                SDL_Rect toast_rect {layout.bottom_dock.x + (layout.bottom_dock.w - tw) / 2, out_h - th - 16, tw, th};
                draw_panel(renderer, toast_rect, SDL_Color{12, 16, 22, 220}, SDL_Color{150, 210, 255, 200});
                draw_text_centered(renderer, toast_rect, active_toast, 2, SDL_Color{248, 250, 252, 255});
                SDL_SetRenderDrawBlendMode(renderer, SDL_BLENDMODE_NONE);
            }
            if (active_pair.active) {
                draw_pair_approval_overlay(renderer, out_w, out_h, active_pair);
            } else if (devices_modal_open) {
                draw_devices_modal(renderer, out_w, out_h, approved_devices, devices_page);
            } else if (music_modal_open) {
                draw_music_modal(renderer, out_w, out_h, icons, music_state,
                                 music_selected_id, music_ui_loop, music_ui_timer_min, music_page);
            }
            SDL_RenderPresent(renderer);
        }
    }

    track_bridge.stop();
    music_bridge.stop();
    pair_poller.stop();
    update_stop.store(true);
    if (update_check_thread.joinable()) update_check_thread.join();
    if (update_download_thread.joinable()) update_download_thread.join();
    web_setup.stop();
    fsc_owsp_destroy(owsp);
    decoder.stop();
    fsc_ptz_destroy(ptz);

    if (audio_dev != 0) {
        state.audio_dev.store(0);
        SDL_CloseAudioDevice(audio_dev);
    }
    if (texture) SDL_DestroyTexture(texture);
    icons.destroy();
    SDL_DestroyRenderer(renderer);
    SDL_DestroyWindow(window);
    SDL_Quit();
    fsc_global_cleanup();
    log_msg("Exited cleanly.");
    return 0;
}
