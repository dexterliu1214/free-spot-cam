#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <unistd.h>
#include <vector>

#include "freespotcam_core.h"
#include "fsc_aec.h"

namespace {

std::atomic<bool> g_stop{false};

void handle_signal(int) {
    g_stop.store(true);
}

struct Nalu {
    const uint8_t* ptr;
    size_t len;
    uint8_t type;
};

std::vector<Nalu> parse_annexb(const uint8_t* data, size_t len) {
    std::vector<Nalu> out;
    size_t i = 0;
    size_t nalu_start = 0;
    bool in_nalu = false;

    auto push_nalu = [&](size_t end) {
        while (end > nalu_start && data[end - 1] == 0) --end;
        if (end > nalu_start) {
            out.push_back(Nalu{
                data + nalu_start,
                end - nalu_start,
                static_cast<uint8_t>(data[nalu_start] & 0x1F)
            });
        }
    };

    while (i + 3 <= len) {
        size_t sc = 0;
        if (data[i] == 0 && data[i + 1] == 0) {
            if (data[i + 2] == 1) {
                sc = 3;
            } else if (i + 4 <= len && data[i + 2] == 0 && data[i + 3] == 1) {
                sc = 4;
            }
        }
        if (sc > 0) {
            if (in_nalu) push_nalu(i);
            i += sc;
            nalu_start = i;
            in_nalu = true;
            continue;
        }
        ++i;
    }
    if (in_nalu) push_nalu(len);
    return out;
}

bool write_stdout_all(const uint8_t* data, size_t len) {
    size_t off = 0;
    while (off < len) {
        ssize_t n = ::write(STDOUT_FILENO, data + off, len - off);
        if (n < 0) {
            if (errno == EINTR) continue;
            g_stop.store(true);
            return false;
        }
        if (n == 0) {
            g_stop.store(true);
            return false;
        }
        off += static_cast<size_t>(n);
    }
    return true;
}

void put_be24(uint8_t* p, uint32_t v) {
    p[0] = static_cast<uint8_t>((v >> 16) & 0xFF);
    p[1] = static_cast<uint8_t>((v >> 8) & 0xFF);
    p[2] = static_cast<uint8_t>(v & 0xFF);
}

void put_be32(uint8_t* p, uint32_t v) {
    p[0] = static_cast<uint8_t>((v >> 24) & 0xFF);
    p[1] = static_cast<uint8_t>((v >> 16) & 0xFF);
    p[2] = static_cast<uint8_t>((v >> 8) & 0xFF);
    p[3] = static_cast<uint8_t>(v & 0xFF);
}

struct FlvMuxer {
    std::mutex mu;
    bool header_written = false;
    bool seq_header_written = false;
    bool started = false;
    bool has_base_ts = false;
    uint32_t base_ts_ms = 0;
    std::chrono::steady_clock::time_point start_wall {};
    uint32_t last_video_ts = 0;
    uint32_t last_audio_ts = 0;
    std::vector<uint8_t> sps;
    std::vector<uint8_t> pps;
    std::vector<uint8_t> tag_buf;
    FscAecProcessor aec{nullptr, "aec-web"};
    std::vector<int16_t> pcm_tmp;
    std::vector<uint8_t> alaw_tmp;

    bool ensure_header() {
        if (header_written) return true;
        static const uint8_t kFlvHdr[13] = {
            'F', 'L', 'V', 0x01, 0x05, 0x00, 0x00, 0x00, 0x09,
            0x00, 0x00, 0x00, 0x00
        };
        if (!write_stdout_all(kFlvHdr, sizeof(kFlvHdr))) return false;
        header_written = true;
        return true;
    }

    bool write_tag(uint8_t type, uint32_t ts_ms, const uint8_t* payload, size_t payload_len) {
        if (!ensure_header()) return false;
        uint8_t hdr[11];
        hdr[0] = type;
        put_be24(hdr + 1, static_cast<uint32_t>(payload_len));
        put_be24(hdr + 4, ts_ms & 0x00FFFFFFu);
        hdr[7] = static_cast<uint8_t>((ts_ms >> 24) & 0xFFu);
        hdr[8] = 0;
        hdr[9] = 0;
        hdr[10] = 0;

        uint8_t prev_sz[4];
        put_be32(prev_sz, static_cast<uint32_t>(11 + payload_len));

        return write_stdout_all(hdr, sizeof(hdr)) &&
               write_stdout_all(payload, payload_len) &&
               write_stdout_all(prev_sz, sizeof(prev_sz));
    }

    uint32_t next_ts(uint32_t raw_ts_ms, uint32_t& last_out) {
        auto now = std::chrono::steady_clock::now();
        if (!has_base_ts) {
            has_base_ts = true;
            base_ts_ms = raw_ts_ms;
            start_wall = now;
        }
        uint32_t rel = 0;
        if (raw_ts_ms != 0 && static_cast<int32_t>(raw_ts_ms - base_ts_ms) >= 0 &&
            (raw_ts_ms - base_ts_ms) < 86400000u) {
            rel = raw_ts_ms - base_ts_ms;
        } else {
            rel = static_cast<uint32_t>(
                std::chrono::duration_cast<std::chrono::milliseconds>(now - start_wall).count());
        }
        if (rel < last_out) rel = last_out;
        last_out = rel;
        return rel;
    }

    bool write_avc_seq_header(uint32_t ts_ms) {
        if (sps.size() < 4 || pps.empty()) return false;
        std::vector<uint8_t> cfg;
        cfg.reserve(16 + sps.size() + pps.size());
        cfg.push_back(0x17); // keyframe + AVC
        cfg.push_back(0x00); // AVC sequence header
        cfg.push_back(0x00);
        cfg.push_back(0x00);
        cfg.push_back(0x00);
        // AVCDecoderConfigurationRecord
        cfg.push_back(0x01); // configurationVersion
        cfg.push_back(sps[1]); // AVCProfileIndication
        cfg.push_back(sps[2]); // profile_compatibility
        cfg.push_back(sps[3]); // AVCLevelIndication
        cfg.push_back(0xFF);   // 4-byte NAL length size
        cfg.push_back(0xE1);   // 1 SPS
        cfg.push_back(static_cast<uint8_t>((sps.size() >> 8) & 0xFF));
        cfg.push_back(static_cast<uint8_t>(sps.size() & 0xFF));
        cfg.insert(cfg.end(), sps.begin(), sps.end());
        cfg.push_back(0x01);   // 1 PPS
        cfg.push_back(static_cast<uint8_t>((pps.size() >> 8) & 0xFF));
        cfg.push_back(static_cast<uint8_t>(pps.size() & 0xFF));
        cfg.insert(cfg.end(), pps.begin(), pps.end());
        return write_tag(0x09, ts_ms, cfg.data(), cfg.size());
    }

    void on_video(const uint8_t* data, size_t len, uint32_t raw_ts_ms, bool is_key) {
        if (g_stop.load() || !data || len == 0) return;
        std::lock_guard<std::mutex> lock(mu);

        auto nalus = parse_annexb(data, len);
        if (nalus.empty()) return;

        bool sps_pps_updated = false;
        std::vector<Nalu> vcl_nalus;
        for (const auto& n : nalus) {
            if (n.type == 7) {
                if (sps.size() != n.len || std::memcmp(sps.data(), n.ptr, n.len) != 0) {
                    sps.assign(n.ptr, n.ptr + n.len);
                    sps_pps_updated = true;
                }
            } else if (n.type == 8) {
                if (pps.size() != n.len || std::memcmp(pps.data(), n.ptr, n.len) != 0) {
                    pps.assign(n.ptr, n.ptr + n.len);
                    sps_pps_updated = true;
                }
            } else if (n.type == 5 || n.type == 1 || n.type == 6) {
                if (n.type == 5) is_key = true;
                vcl_nalus.push_back(n);
            }
        }

        if (!started) {
            if (!is_key || sps.size() < 4 || pps.empty()) return;
            uint32_t ts = next_ts(raw_ts_ms, last_video_ts);
            if (!write_avc_seq_header(ts)) return;
            seq_header_written = true;
            started = true;
        } else if (is_key && sps_pps_updated && sps.size() >= 4 && !pps.empty()) {
            uint32_t ts = next_ts(raw_ts_ms, last_video_ts);
            if (!write_avc_seq_header(ts)) return;
            seq_header_written = true;
        }

        if (!seq_header_written || vcl_nalus.empty()) return;

        uint32_t ts = next_ts(raw_ts_ms, last_video_ts);
        tag_buf.clear();
        tag_buf.reserve(len + vcl_nalus.size() * 4 + 8);
        tag_buf.push_back(is_key ? 0x17 : 0x27);
        tag_buf.push_back(0x01); // AVC NALU
        tag_buf.push_back(0x00);
        tag_buf.push_back(0x00);
        tag_buf.push_back(0x00);
        for (const auto& n : vcl_nalus) {
            uint8_t nlen[4];
            put_be32(nlen, static_cast<uint32_t>(n.len));
            tag_buf.insert(tag_buf.end(), nlen, nlen + 4);
            tag_buf.insert(tag_buf.end(), n.ptr, n.ptr + n.len);
        }
        write_tag(0x09, ts, tag_buf.data(), tag_buf.size());
    }

    void on_audio(const uint8_t* data, size_t len, uint32_t raw_ts_ms) {
        if (g_stop.load() || !data || len == 0) return;
        std::lock_guard<std::mutex> lock(mu);
        if (!started) return;
        uint32_t ts = next_ts(raw_ts_ms, last_audio_ts);
        tag_buf.clear();
        tag_buf.reserve(len + 1);
        tag_buf.push_back(0x72); // FLV SoundFormat=7 (G.711 A-law), 8kHz, 16-bit, mono
        if (aec.is_ref_active()) {
            pcm_tmp.resize(len);
            alaw_tmp.resize(len);
            fsc_alaw_decode(data, pcm_tmp.data(), len);
            aec.process(pcm_tmp.data(), len);
            fsc_alaw_encode(pcm_tmp.data(), alaw_tmp.data(), len);
            tag_buf.insert(tag_buf.end(), alaw_tmp.begin(), alaw_tmp.end());
        } else {
            aec.reset_if_idle();
            tag_buf.insert(tag_buf.end(), data, data + len);
        }
        write_tag(0x08, ts, tag_buf.data(), tag_buf.size());
    }
};

void cb_status(void*, FscStatus status, const char* host, int port, int mode, const char* msg) {
    std::fprintf(stderr, "[fsc_owsp_feed] status=%d host=%s port=%d mode=%d msg=%s\n",
                 static_cast<int>(status), host ? host : "", port, mode, msg ? msg : "");
    std::fflush(stderr);
}

void cb_video(void* ud, const uint8_t* data, size_t len, uint32_t ts_ms, int is_key) {
    static_cast<FlvMuxer*>(ud)->on_video(data, len, ts_ms, is_key != 0);
}

void cb_audio(void* ud, const uint8_t* data, size_t len, uint32_t ts_ms) {
    static_cast<FlvMuxer*>(ud)->on_audio(data, len, ts_ms);
}

} // namespace

int main(int argc, char** argv) {
    std::signal(SIGINT, handle_signal);
    std::signal(SIGTERM, handle_signal);
    std::signal(SIGPIPE, SIG_IGN);

    std::string cfg_path = "/home/pi/free-spot-cam/config.json";
    int mode = 0;

    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        if (a == "--config" && i + 1 < argc) {
            cfg_path = argv[++i];
        } else if (a == "--mode" && i + 1 < argc) {
            mode = std::atoi(argv[++i]) ? 1 : 0;
        } else if (a == "-h" || a == "--help") {
            std::fprintf(stderr, "Usage: %s [--config path] [--mode 0|1]\n", argv[0]);
            return 0;
        }
    }

    fsc_global_init();

    FscConfig cfg {};
    fsc_config_init_defaults(&cfg);
    if (!fsc_load_config_file(cfg_path.c_str(), &cfg)) {
        std::fprintf(stderr, "[fsc_owsp_feed] failed to load config: %s\n", cfg_path.c_str());
        fsc_global_cleanup();
        return 1;
    }
    cfg.mode = mode;
    if (cfg.sn[0] == '\0' || cfg.uid[0] == '\0') {
        std::fprintf(stderr, "[fsc_owsp_feed] config missing sn/uid: %s\n", cfg_path.c_str());
        fsc_global_cleanup();
        return 1;
    }

    FlvMuxer muxer;
    FscOwspCallbacks cbs {};
    cbs.user_data = &muxer;
    cbs.on_status = cb_status;
    cbs.on_video_frame = cb_video;
    cbs.on_audio_frame = cb_audio;

    FscOwspClient* client = fsc_owsp_create(&cfg, &cbs);
    fsc_owsp_start(client);

    while (!g_stop.load()) {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }

    fsc_owsp_destroy(client);
    fsc_global_cleanup();
    return 0;
}
