#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <string>
#include <sys/time.h>
#include <thread>
#include <unistd.h>

#include "freespotcam_core.h"
#include "fsc_aec_shm.h"

namespace {

constexpr size_t kSamplesPerFrame = 160; // 20 ms at 8000 Hz mono
constexpr size_t kPcmFrameBytes = kSamplesPerFrame * sizeof(int16_t);
constexpr auto kFrameInterval = std::chrono::milliseconds(20);
constexpr int kFadeOutFrames = 15; // 300 ms smooth fade-out on stop
constexpr float kMaxGainSlewPerFrame = 0.04f;

std::atomic<bool> g_stop{false};

void handle_signal(int) {
    g_stop.store(true);
}

uint32_t local_midnight_ms() {
    struct timeval tv {};
    ::gettimeofday(&tv, nullptr);
    struct tm lt {};
    time_t sec = tv.tv_sec;
    ::localtime_r(&sec, &lt);
    uint32_t ms = static_cast<uint32_t>(lt.tm_hour * 3600 + lt.tm_min * 60 + lt.tm_sec) * 1000u +
                  static_cast<uint32_t>(tv.tv_usec / 1000);
    return ms;
}

int read_vol_file(const std::string& path, int fallback) {
    if (path.empty()) return fallback;
    FILE* fp = std::fopen(path.c_str(), "r");
    if (!fp) return fallback;
    char buf[32] {};
    size_t n = std::fread(buf, 1, sizeof(buf) - 1, fp);
    std::fclose(fp);
    if (n == 0) return fallback;
    char* end = nullptr;
    long v = std::strtol(buf, &end, 10);
    if (end == buf) return fallback;
    return std::max(0, std::min(100, static_cast<int>(v)));
}

float volume_to_gain(int vol) {
    if (vol <= 0) return 0.0f;
    if (vol >= 100) return 1.0f;
    return std::pow(static_cast<float>(vol) / 100.0f, 1.8f);
}

ssize_t read_stdin_chunk(uint8_t* dst, size_t target_len) {
    size_t total = 0;
    while (total < target_len) {
        ssize_t n = ::read(STDIN_FILENO, dst + total, target_len - total);
        if (n < 0) {
            if (errno == EINTR) {
                if (g_stop.load()) return static_cast<ssize_t>(total);
                continue;
            }
            return -1;
        }
        if (n == 0) {
            break; // EOF
        }
        total += static_cast<size_t>(n);
    }
    return static_cast<ssize_t>(total);
}

} // namespace

int main(int argc, char** argv) {
    std::signal(SIGINT, handle_signal);
    std::signal(SIGTERM, handle_signal);
    std::signal(SIGPIPE, SIG_IGN);

    std::string cfg_path = "/home/pi/free-spot-cam/config.json";
    std::string vol_file;
    int volume = 35;
    int fade_in_ms = 1500;
    bool probe_silent = false;

    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        if (a == "--config" && i + 1 < argc) {
            cfg_path = argv[++i];
        } else if (a == "--volume" && i + 1 < argc) {
            volume = std::max(0, std::min(100, std::atoi(argv[++i])));
        } else if (a == "--vol-file" && i + 1 < argc) {
            vol_file = argv[++i];
        } else if (a == "--fade-in-ms" && i + 1 < argc) {
            fade_in_ms = std::max(0, std::min(10000, std::atoi(argv[++i])));
        } else if (a == "--probe-silent") {
            probe_silent = true;
        } else if (a == "-h" || a == "--help") {
            std::fprintf(stderr,
                         "Usage: %s [--config path] [--volume 0..100] [--vol-file path] "
                         "[--fade-in-ms ms] [--probe-silent]\n",
                         argv[0]);
            return 0;
        }
    }

    if (!vol_file.empty()) {
        volume = read_vol_file(vol_file, volume);
    }

    fsc_global_init();

    FscConfig cfg {};
    fsc_config_init_defaults(&cfg);
    if (!fsc_load_config_file(cfg_path.c_str(), &cfg)) {
        std::fprintf(stderr, "ERROR failed to load config: %s\n", cfg_path.c_str());
        std::fflush(stderr);
        fsc_global_cleanup();
        return 1;
    }
    if (cfg.sn[0] == '\0' || cfg.uid[0] == '\0') {
        std::fprintf(stderr, "ERROR config missing sn/uid: %s\n", cfg_path.c_str());
        std::fflush(stderr);
        fsc_global_cleanup();
        return 1;
    }

    FscTalkbackFormat fmt {};
    char err[256] {};
    FscTalkbackClient* client = fsc_talkback_open(&cfg, &fmt, err, sizeof(err));
    if (!client) {
        std::fprintf(stderr, "ERROR %s\n", err[0] ? err : "talkback open failed");
        std::fflush(stderr);
        fsc_global_cleanup();
        return 2;
    }

    std::fprintf(stderr, "READY result=%u fmt=0x%X rate=%u ch=%u bits=%u\n",
                 fmt.result, fmt.audio_fmt, fmt.sample_rate, fmt.channels, fmt.bits_per_sample);
    std::fflush(stderr);

    if (probe_silent) {
        uint8_t silence[kSamplesPerFrame];
        std::memset(silence, 0xD5, sizeof(silence)); // ITU-T G.711 A-law digital silence
        auto next_tick = std::chrono::steady_clock::now();
        int sent_ok = 0;
        for (int i = 0; i < 5 && !g_stop.load(); ++i) {
            if (!fsc_talkback_send_audio(client, silence, sizeof(silence), local_midnight_ms())) {
                std::fprintf(stderr, "ERROR send silent frame %d failed\n", i);
                std::fflush(stderr);
                fsc_talkback_close(client);
                fsc_global_cleanup();
                return 3;
            }
            ++sent_ok;
            next_tick += kFrameInterval;
            std::this_thread::sleep_until(next_tick);
        }
        std::fprintf(stderr, "PROBE_OK sent_silent_frames=%d\n", sent_ok);
        std::fflush(stderr);
        fsc_talkback_close(client);
        fsc_global_cleanup();
        return 0;
    }

    const int fade_in_frames = std::max(0, fade_in_ms / 20);
    int frame_idx = 0;
    int fade_out_rem = -1;
    float current_gain = 0.0f;
    float target_gain = volume_to_gain(volume);
    bool last_gain_was_zero = (target_gain <= 0.0f);

    uint8_t pcm_bytes[kPcmFrameBytes];
    int16_t pcm_in[kSamplesPerFrame];
    int16_t pcm_scaled[kSamplesPerFrame];
    uint8_t alaw_out[kSamplesPerFrame];

    auto next_tick = std::chrono::steady_clock::now();
    int exit_code = 0;
    int16_t ref_pcm[kSamplesPerFrame];
    fsc_aec::RefWriter ref_writer;
    if (!ref_writer.open()) {
        std::fprintf(stderr, "WARN failed to open AEC shm %s\n", fsc_aec::kDefaultShmPath);
        std::fflush(stderr);
    }

    while (fsc_talkback_is_alive(client)) {
        if (g_stop.load() && fade_out_rem < 0) {
            fade_out_rem = kFadeOutFrames;
        }
        if (fade_out_rem == 0) {
            break;
        }

        if (!vol_file.empty() && (frame_idx % 10) == 0) {
            volume = read_vol_file(vol_file, volume);
            target_gain = volume_to_gain(volume);
            if (target_gain <= 0.0f) last_gain_was_zero = true;
            else last_gain_was_zero = false;
        }

        ssize_t n = read_stdin_chunk(pcm_bytes, kPcmFrameBytes);
        if (n < 0) {
            std::fprintf(stderr, "ERROR stdin read failed\n");
            std::fflush(stderr);
            exit_code = 4;
            break;
        }
        if (n == 0) {
            break; // Clean EOF
        }
        if (static_cast<size_t>(n) < kPcmFrameBytes) {
            std::memset(pcm_bytes + n, 0, kPcmFrameBytes - static_cast<size_t>(n));
        }

        // Smooth slew towards target gain to avoid clicks on live volume adjustments.
        if (last_gain_was_zero && current_gain <= 0.0001f) {
            current_gain = 0.0f;
        } else {
            float diff = target_gain - current_gain;
            if (diff > kMaxGainSlewPerFrame) current_gain += kMaxGainSlewPerFrame;
            else if (diff < -kMaxGainSlewPerFrame) current_gain -= kMaxGainSlewPerFrame;
            else current_gain = target_gain;
        }

        float frame_gain = current_gain;
        if (fade_in_frames > 0 && frame_idx < fade_in_frames) {
            frame_gain *= static_cast<float>(frame_idx + 1) / static_cast<float>(fade_in_frames);
        }
        if (fade_out_rem > 0) {
            frame_gain *= static_cast<float>(fade_out_rem) / static_cast<float>(kFadeOutFrames);
            --fade_out_rem;
        }

        if (frame_gain <= 0.0f) {
            std::memset(alaw_out, 0xD5, sizeof(alaw_out));
        } else {
            std::memcpy(pcm_in, pcm_bytes, kPcmFrameBytes);
            for (size_t i = 0; i < kSamplesPerFrame; ++i) {
                float s = static_cast<float>(pcm_in[i]) * frame_gain;
                if (s > 32767.0f) s = 32767.0f;
                else if (s < -32768.0f) s = -32768.0f;
                pcm_scaled[i] = static_cast<int16_t>(s);
            }
            fsc_alaw_encode(pcm_scaled, alaw_out, kSamplesPerFrame);
        }

        if (!fsc_talkback_send_audio(client, alaw_out, sizeof(alaw_out), local_midnight_ms())) {
            std::fprintf(stderr, "ERROR talkback send failed\n");
            std::fflush(stderr);
            exit_code = 5;
            break;
        }
        if (ref_writer.is_open()) {
            fsc_alaw_decode(alaw_out, ref_pcm, kSamplesPerFrame);
            ref_writer.write_samples(ref_pcm, kSamplesPerFrame);
        }

        ++frame_idx;
        next_tick += kFrameInterval;
        auto now = std::chrono::steady_clock::now();
        if (next_tick > now) {
            std::this_thread::sleep_until(next_tick);
        } else if (now - next_tick > std::chrono::milliseconds(200)) {
            next_tick = now;
        }
    }

    ref_writer.close();
    fsc_talkback_close(client);
    fsc_global_cleanup();
    return exit_code;
}
