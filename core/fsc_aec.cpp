#include "fsc_aec.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#if defined(FSC_ENABLE_AEC) && !defined(_WIN32)
#include <fcntl.h>
#include <modules/audio_processing/include/audio_processing.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include "fsc_aec_shm.h"

namespace {

constexpr size_t kFrame8k = 80;   // 10 ms at 8000 Hz
constexpr size_t kFrame16k = 160; // 10 ms at 16000 Hz
constexpr int kTargetLeadMs = 60;
constexpr int kTargetLeadSamples = kTargetLeadMs * 8; // 480 samples
constexpr size_t kMaxLagMs = 1800;
constexpr size_t kMicHist1k = 1000; // 1.0 s at 1 kHz (decim 8x)
constexpr int64_t kDriftRealignSamples = 45 * 8; // 45 ms
constexpr uint64_t kStaleTimeoutMs = 500;
constexpr size_t kMinCorrFrames = 50; // 500 ms before trusting lag
constexpr float kLockCorrThresh = 0.22f;

bool aec_disabled_by_env() {
    const char* v = std::getenv("FSC_AEC");
    return v && (std::strcmp(v, "0") == 0 || std::strcmp(v, "off") == 0);
}

} // namespace

struct FscAecProcessor::Impl {
    std::string shm_path;
    std::string tag;
    bool disabled = false;

    int fd = -1;
    fsc_aec::ShmBuffer* shm = nullptr;
    uint64_t last_open_attempt_ms = 0;

    rtc::scoped_refptr<webrtc::AudioProcessing> apm;
    webrtc::StreamConfig stream_cfg{16000, 1};

    bool was_active = false;
    uint32_t cur_session = 0;

    // Sample-accurate 8 kHz <-> 16 kHz resampling state
    int16_t prev_ref_8k = 0;
    int16_t prev_mic_8k = 0;
    float prev_out_16k = 0.0f;
    float prev_out_16k_2 = 0.0f;

    // Arbitrary input chunk -> 80-sample subframe staging
    int16_t in_stage[kFrame8k] {};
    size_t in_stage_len = 0;

    // Far-end ring read cursor & delay estimation state
    bool cursor_init = false;
    bool delay_locked = false;
    uint64_t ref_cursor = 0;
    int cur_lag_ms = 220;
    float cur_corr = 0.0f;
    float locked_corr = 0.0f;
    size_t frames_since_corr = 0;
    size_t active_frames = 0;

    // 1 kHz decimated mic history (ring buffer)
    std::vector<float> mic_1k;
    size_t mic_1k_pos = 0;
    size_t mic_1k_count = 0;
    float decim_acc = 0.0f;
    size_t decim_cnt = 0;

    // Telemetry accumulators (1 s ERLE update, 5 s log print)
    double win_in_sq = 0.0;
    double win_out_sq = 0.0;
    uint64_t win_samples = 0;
    double stat_in_sq = 0.0;
    double stat_out_sq = 0.0;
    uint64_t stat_samples = 0;
    float last_erle_db = 0.0f;
    bool has_erle_est = false;
    uint64_t last_log_ms = 0;

    Impl(const char* path, const char* t)
        : shm_path((path && path[0] != '\0') ? path : fsc_aec::kDefaultShmPath),
          tag((t && t[0] != '\0') ? t : "aec"),
          disabled(aec_disabled_by_env()),
          mic_1k(kMicHist1k, 0.0f) {}

    ~Impl() {
        close_shm();
    }

    void close_shm() {
        if (shm) {
            ::munmap(shm, sizeof(fsc_aec::ShmBuffer));
            shm = nullptr;
        }
        if (fd >= 0) {
            ::close(fd);
            fd = -1;
        }
    }

    bool ensure_shm() {
        if (disabled) return false;
        if (shm) return true;
        uint64_t now = fsc_aec::mono_ms();
        if (last_open_attempt_ms != 0 && (now - last_open_attempt_ms) < 500) {
            return false;
        }
        last_open_attempt_ms = now;
        fd = ::open(shm_path.c_str(), O_RDONLY);
        if (fd < 0) return false;
        struct stat st {};
        if (::fstat(fd, &st) != 0 || static_cast<size_t>(st.st_size) < sizeof(fsc_aec::ShmBuffer)) {
            ::close(fd);
            fd = -1;
            return false;
        }
        void* p = ::mmap(nullptr, sizeof(fsc_aec::ShmBuffer), PROT_READ, MAP_SHARED, fd, 0);
        if (p == MAP_FAILED) {
            ::close(fd);
            fd = -1;
            return false;
        }
        auto* buf = static_cast<fsc_aec::ShmBuffer*>(p);
        if (buf->magic != fsc_aec::kShmMagic || buf->version != fsc_aec::kShmVersion ||
            buf->ring_size != fsc_aec::kRingSamples) {
            ::munmap(p, sizeof(fsc_aec::ShmBuffer));
            ::close(fd);
            fd = -1;
            return false;
        }
        shm = buf;
        return true;
    }

    void init_apm() {
        webrtc::AudioProcessing::Config cfg;
        cfg.echo_canceller.enabled = true;
        cfg.echo_canceller.mobile_mode = false;
        cfg.high_pass_filter.enabled = true;
        cfg.noise_suppression.enabled = false;
        cfg.gain_controller1.enabled = false;
        cfg.gain_controller2.enabled = false;

        apm = webrtc::AudioProcessingBuilder().Create();
        if (apm) {
            apm->ApplyConfig(cfg);
            apm->Initialize(16000, 16000, 16000,
                            webrtc::AudioProcessing::kMono,
                            webrtc::AudioProcessing::kMono,
                            webrtc::AudioProcessing::kMono);
            apm->set_stream_delay_ms(kTargetLeadMs);
        }
    }

    void reset_state(uint32_t new_session) {
        cur_session = new_session;
        prev_ref_8k = 0;
        prev_mic_8k = 0;
        prev_out_16k = 0.0f;
        prev_out_16k_2 = 0.0f;
        in_stage_len = 0;
        cursor_init = false;
        delay_locked = false;
        ref_cursor = 0;
        cur_lag_ms = 220;
        cur_corr = 0.0f;
        locked_corr = 0.0f;
        frames_since_corr = 0;
        active_frames = 0;
        std::fill(mic_1k.begin(), mic_1k.end(), 0.0f);
        mic_1k_pos = 0;
        mic_1k_count = 0;
        decim_acc = 0.0f;
        decim_cnt = 0;
        win_in_sq = 0.0;
        win_out_sq = 0.0;
        win_samples = 0;
        stat_in_sq = 0.0;
        stat_out_sq = 0.0;
        stat_samples = 0;
        last_erle_db = 0.0f;
        has_erle_est = false;
        last_log_ms = fsc_aec::mono_ms();
        init_apm();
    }

    bool ref_active_now() {
        if (!ensure_shm()) return false;
        uint32_t act = shm->active.load(std::memory_order_acquire);
        if (act == 0) return false;
        uint64_t last_ms = shm->last_write_mono_ms.load(std::memory_order_relaxed);
        uint64_t now_ms = fsc_aec::mono_ms();
        if (now_ms > last_ms && (now_ms - last_ms) > kStaleTimeoutMs) return false;
        return true;
    }

    void push_mic_1k(const int16_t* s8k, size_t n) {
        for (size_t i = 0; i < n; ++i) {
            decim_acc += static_cast<float>(s8k[i]);
            ++decim_cnt;
            if (decim_cnt == 8) {
                mic_1k[mic_1k_pos] = decim_acc * 0.125f;
                mic_1k_pos = (mic_1k_pos + 1) % kMicHist1k;
                if (mic_1k_count < kMicHist1k) ++mic_1k_count;
                decim_acc = 0.0f;
                decim_cnt = 0;
            }
        }
    }

    void estimate_coarse_delay(uint64_t ref_write_total) {
        const size_t use_len = std::min<size_t>(mic_1k_count, 500); // 500 ms correlation window
        if (use_len < 300) return;

        // Build contiguous mic window at 1 kHz (mean-removed)
        float mic_win[500];
        double mic_mean = 0.0;
        size_t start_idx = (mic_1k_pos + kMicHist1k - use_len) % kMicHist1k;
        for (size_t i = 0; i < use_len; ++i) {
            mic_win[i] = mic_1k[(start_idx + i) % kMicHist1k];
            mic_mean += mic_win[i];
        }
        mic_mean /= static_cast<double>(use_len);
        double mic_e = 0.0;
        for (size_t i = 0; i < use_len; ++i) {
            mic_win[i] -= static_cast<float>(mic_mean);
            mic_e += static_cast<double>(mic_win[i]) * mic_win[i];
        }
        if (mic_e < (150.0 * 150.0 * use_len)) {
            return; // mic too quiet
        }

        const size_t max_ref_1k = std::min<size_t>(
            static_cast<size_t>(ref_write_total / 8),
            kMaxLagMs + use_len + 40);
        if (max_ref_1k <= use_len + 20) return;
        const size_t max_ref_1k_clamped = std::min<size_t>(max_ref_1k, (fsc_aec::kRingSamples / 8) - 16);
        if (max_ref_1k_clamped <= use_len + 20) return;

        std::vector<float> ref_1k(max_ref_1k_clamped, 0.0f);
        uint64_t base_sample = ref_write_total - static_cast<uint64_t>(max_ref_1k_clamped) * 8ULL;
        for (size_t i = 0; i < max_ref_1k_clamped; ++i) {
            float acc = 0.0f;
            uint64_t s0 = base_sample + static_cast<uint64_t>(i) * 8ULL;
            for (size_t k = 0; k < 8; ++k) {
                acc += static_cast<float>(shm->ring[(s0 + k) & fsc_aec::kRingMask]);
            }
            ref_1k[i] = acc * 0.125f;
        }

        const size_t max_lag_search = std::min<size_t>(kMaxLagMs, max_ref_1k_clamped - use_len);
        float best_corr = 0.0f;
        size_t best_lag_ms = 0;
        const double mic_norm = std::sqrt(mic_e);

        // Coarse search step 4 ms, then refine ±6 ms at 1 ms resolution
        auto eval_lag = [&](size_t lag_ms) -> float {
            size_t ref_end = max_ref_1k_clamped - lag_ms;
            if (ref_end < use_len) return 0.0f;
            size_t ref_start = ref_end - use_len;
            double dot = 0.0;
            double ref_e = 0.0;
            for (size_t i = 0; i < use_len; i += 2) {
                float rv = ref_1k[ref_start + i];
                dot += static_cast<double>(mic_win[i]) * rv;
                ref_e += static_cast<double>(rv) * rv;
            }
            if (ref_e < (80.0 * 80.0 * (use_len / 2))) return 0.0f;
            // Adjust norm for stride-2 subsampling
            double denom = std::sqrt(ref_e) * (mic_norm * 0.70710678);
            if (denom <= 1e-3) return 0.0f;
            return static_cast<float>(std::fabs(dot) / denom);
        };

        for (size_t lag = 0; lag <= max_lag_search; lag += 4) {
            float c = eval_lag(lag);
            if (c > best_corr) {
                best_corr = c;
                best_lag_ms = lag;
            }
        }
        size_t ref_lo = (best_lag_ms > 6) ? (best_lag_ms - 6) : 0;
        size_t ref_hi = std::min(max_lag_search, best_lag_ms + 6);
        for (size_t lag = ref_lo; lag <= ref_hi; ++lag) {
            float c = eval_lag(lag);
            if (c > best_corr) {
                best_corr = c;
                best_lag_ms = lag;
            }
        }

        cur_corr = best_corr;
        const float min_lock_thresh = delay_locked ? std::max(0.45f, locked_corr * 0.7f) : kLockCorrThresh;
        if (best_corr >= min_lock_thresh) {
            const int64_t new_lag_samples = static_cast<int64_t>(best_lag_ms) * 8;
            int64_t desired_cursor = static_cast<int64_t>(ref_write_total) - new_lag_samples + kTargetLeadSamples;
            int64_t max_cursor = static_cast<int64_t>(ref_write_total) - static_cast<int64_t>(kFrame8k);
            int64_t min_cursor = static_cast<int64_t>(ref_write_total) - static_cast<int64_t>(fsc_aec::kRingSamples) + 160;
            if (min_cursor < 0) min_cursor = 0;
            if (desired_cursor > max_cursor) desired_cursor = max_cursor;
            if (desired_cursor < min_cursor) desired_cursor = min_cursor;

            int64_t cur_diff = desired_cursor - static_cast<int64_t>(ref_cursor);
            if (!delay_locked || std::llabs(cur_diff) > kDriftRealignSamples) {
                ref_cursor = static_cast<uint64_t>(desired_cursor);
                cur_lag_ms = static_cast<int>(best_lag_ms);
                locked_corr = best_corr;
                delay_locked = true;
                std::fprintf(stderr, "[%s] delay locked: lag=%dms corr=%.2f lead=%dms\n",
                             tag.c_str(), cur_lag_ms, cur_corr, kTargetLeadMs);
                std::fflush(stderr);
            } else if (best_corr > locked_corr) {
                locked_corr = best_corr;
            }
        }
    }

    void process_frame_10ms(int16_t* mic_8k) {
        if (!apm) return;
        uint64_t write_total = shm->total_samples.load(std::memory_order_acquire);
        if (write_total < kFrame8k) return;

        if (!cursor_init) {
            int64_t init_lag = 220 * 8;
            int64_t c = static_cast<int64_t>(write_total) - init_lag + kTargetLeadSamples;
            if (c < 0) c = 0;
            if (c > static_cast<int64_t>(write_total - kFrame8k)) {
                c = static_cast<int64_t>(write_total - kFrame8k);
            }
            ref_cursor = static_cast<uint64_t>(c);
            cursor_init = true;
        }

        // Update 1 kHz mic history & run coarse delay search when needed
        push_mic_1k(mic_8k, kFrame8k);
        ++active_frames;
        ++frames_since_corr;
        if (active_frames >= kMinCorrFrames) {
            bool need_corr = (!delay_locked && frames_since_corr >= 25) ||
                             (delay_locked && has_erle_est && last_erle_db < 4.0f && frames_since_corr >= 200);
            if (need_corr) {
                estimate_coarse_delay(write_total);
                frames_since_corr = 0;
            }
        }

        // Guard against ring overrun / underrun
        if (ref_cursor + kFrame8k > write_total) {
            ref_cursor = (write_total > kFrame8k) ? (write_total - kFrame8k) : 0;
        } else if (write_total - ref_cursor > fsc_aec::kRingSamples - kFrame8k) {
            ref_cursor = write_total - (fsc_aec::kRingSamples - kFrame8k);
        }

        // Read 80 samples of far-end reference & advance strictly by 80 samples
        int16_t ref_8k[kFrame8k];
        for (size_t i = 0; i < kFrame8k; ++i) {
            ref_8k[i] = shm->ring[(ref_cursor + i) & fsc_aec::kRingMask];
        }
        ref_cursor += kFrame8k;

        // Track input energy
        for (size_t i = 0; i < kFrame8k; ++i) {
            double v = static_cast<double>(mic_8k[i]);
            win_in_sq += v * v;
            stat_in_sq += v * v;
        }

        // Upsample 8 kHz -> 16 kHz (linear interpolation)
        float ref_16k[kFrame16k];
        float mic_16k[kFrame16k];
        float out_16k[kFrame16k];
        for (size_t i = 0; i < kFrame8k; ++i) {
            float r_prev = static_cast<float>(prev_ref_8k);
            float r_cur = static_cast<float>(ref_8k[i]);
            ref_16k[i * 2] = ((r_prev + r_cur) * 0.5f) / 32768.0f;
            ref_16k[i * 2 + 1] = r_cur / 32768.0f;
            prev_ref_8k = ref_8k[i];

            float m_prev = static_cast<float>(prev_mic_8k);
            float m_cur = static_cast<float>(mic_8k[i]);
            mic_16k[i * 2] = ((m_prev + m_cur) * 0.5f) / 32768.0f;
            mic_16k[i * 2 + 1] = m_cur / 32768.0f;
            prev_mic_8k = mic_8k[i];
        }

        const float* ref_ptrs[1] = {ref_16k};
        float* ref_out_ptrs[1] = {ref_16k};
        const float* mic_ptrs[1] = {mic_16k};
        float* mic_out_ptrs[1] = {out_16k};

        apm->ProcessReverseStream(ref_ptrs, stream_cfg, stream_cfg, ref_out_ptrs);
        apm->set_stream_delay_ms(kTargetLeadMs);
        int rc = apm->ProcessStream(mic_ptrs, stream_cfg, stream_cfg, mic_out_ptrs);
        if (rc != 0) return;

        // Downsample 16 kHz -> 8 kHz with [0.25, 0.5, 0.25] anti-aliasing filter
        for (size_t i = 0; i < kFrame8k; ++i) {
            float s0 = (i == 0) ? prev_out_16k_2 : out_16k[i * 2 - 2];
            float s1 = (i == 0) ? prev_out_16k   : out_16k[i * 2 - 1];
            float s2 = out_16k[i * 2];
            float y = (0.25f * s0 + 0.5f * s1 + 0.25f * s2) * 32768.0f;
            if (y > 32767.0f) y = 32767.0f;
            else if (y < -32768.0f) y = -32768.0f;
            int16_t out_s = static_cast<int16_t>(std::lrintf(y));
            mic_8k[i] = out_s;
            double dv = static_cast<double>(out_s);
            win_out_sq += dv * dv;
            stat_out_sq += dv * dv;
        }
        prev_out_16k_2 = out_16k[kFrame16k - 2];
        prev_out_16k = out_16k[kFrame16k - 1];
        win_samples += kFrame8k;
        stat_samples += kFrame8k;

        if (win_samples >= 8000) { // update ERLE estimate every 1s of audio
            double in_rms = std::sqrt(win_in_sq / static_cast<double>(win_samples));
            double out_rms = std::sqrt(win_out_sq / static_cast<double>(win_samples));
            if (in_rms > 10.0 && out_rms > 0.5) {
                last_erle_db = static_cast<float>(20.0 * std::log10(in_rms / out_rms));
                has_erle_est = true;
            }
            win_in_sq = 0.0;
            win_out_sq = 0.0;
            win_samples = 0;
        }

        uint64_t now_ms = fsc_aec::mono_ms();
        if (now_ms - last_log_ms >= 5000 && stat_samples > 0) {
            double in_rms = std::sqrt(stat_in_sq / static_cast<double>(stat_samples));
            double out_rms = std::sqrt(stat_out_sq / static_cast<double>(stat_samples));
            if (in_rms > 10.0 && out_rms > 0.5) {
                last_erle_db = static_cast<float>(20.0 * std::log10(in_rms / out_rms));
            }
            std::fprintf(stderr,
                         "[%s] session=%u lag=%dms locked=%d corr=%.2f in_rms=%.0f out_rms=%.0f erle=%.1fdB\n",
                         tag.c_str(), cur_session, cur_lag_ms, delay_locked ? 1 : 0,
                         cur_corr, in_rms, out_rms, last_erle_db);
            std::fflush(stderr);
            stat_in_sq = 0.0;
            stat_out_sq = 0.0;
            stat_samples = 0;
            last_log_ms = now_ms;
        }
    }
};

FscAecProcessor::FscAecProcessor(const char* shm_path, const char* tag)
    : impl_(std::make_unique<Impl>(shm_path, tag)) {}

FscAecProcessor::~FscAecProcessor() = default;

bool FscAecProcessor::is_ref_active() {
    return impl_->ref_active_now();
}

void FscAecProcessor::reset_if_idle() {
    if (impl_->was_active && !impl_->ref_active_now()) {
        impl_->was_active = false;
        impl_->apm = nullptr;
        impl_->in_stage_len = 0;
        impl_->cursor_init = false;
        impl_->delay_locked = false;
    }
}

void FscAecProcessor::process(int16_t* mic_pcm_8k, size_t n_samples) {
    if (!mic_pcm_8k || n_samples == 0 || impl_->disabled) return;
    if (!impl_->ref_active_now()) {
        reset_if_idle();
        return;
    }
    uint32_t sid = impl_->shm->session_id.load(std::memory_order_acquire);
    if (!impl_->was_active || sid != impl_->cur_session || !impl_->apm) {
        impl_->reset_state(sid);
        impl_->was_active = true;
    }

    size_t offset = 0;
    while (offset < n_samples) {
        size_t need = kFrame8k - impl_->in_stage_len;
        size_t copy = std::min(need, n_samples - offset);
        std::memcpy(impl_->in_stage + impl_->in_stage_len, mic_pcm_8k + offset, copy * sizeof(int16_t));
        impl_->in_stage_len += copy;
        if (impl_->in_stage_len == kFrame8k) {
            impl_->process_frame_10ms(impl_->in_stage);
            // Write back the processed samples belonging to the current chunk
            size_t stage_off = kFrame8k - copy;
            std::memcpy(mic_pcm_8k + offset, impl_->in_stage + stage_off, copy * sizeof(int16_t));
            impl_->in_stage_len = 0;
        }
        offset += copy;
    }
}

int FscAecProcessor::last_lag_ms() const { return impl_->cur_lag_ms; }
float FscAecProcessor::last_corr() const { return impl_->cur_corr; }
float FscAecProcessor::last_erle_db() const { return impl_->last_erle_db; }

#else

struct FscAecProcessor::Impl {};
FscAecProcessor::FscAecProcessor(const char*, const char*) : impl_(std::make_unique<Impl>()) {}
FscAecProcessor::~FscAecProcessor() = default;
bool FscAecProcessor::is_ref_active() { return false; }
void FscAecProcessor::reset_if_idle() {}
void FscAecProcessor::process(int16_t*, size_t) {}
int FscAecProcessor::last_lag_ms() const { return 0; }
float FscAecProcessor::last_corr() const { return 0.0f; }
float FscAecProcessor::last_erle_db() const { return 0.0f; }

#endif
