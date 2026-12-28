#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>
#include <windowsx.h>
#include <commctrl.h>
#include <d2d1.h>
#include <dwrite.h>
#include <dwmapi.h>
#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <mftransform.h>
#include <mmsystem.h>
#include <codecapi.h>
#include <icodecapi.h>
#include <shellapi.h>
#include <shlobj.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <fstream>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "freespotcam_core.h"

namespace {

constexpr int IDI_APP_ICON = 101;
constexpr UINT WM_APP_FRAME_READY = WM_APP + 1;
constexpr UINT WM_APP_STATUS = WM_APP + 2;
constexpr UINT WM_APP_TOAST = WM_APP + 3;
constexpr UINT WM_APP_PRESETS = WM_APP + 4;
constexpr UINT WM_APP_UPDATE_READY = WM_APP + 6;
constexpr UINT WM_APP_UPDATE_DONE = WM_APP + 7;
constexpr UINT WM_APP_SETUP_RELOAD = WM_APP + 8;
constexpr UINT WM_APP_SETUP_STATE = WM_APP + 9;

constexpr UINT_PTR TIMER_UI_TICK = 1;
constexpr UINT_PTR TIMER_PTZ_HOLD = 2;

constexpr double kHudFadeDelaySec = 2.5;
constexpr double kToastDurationSec = 2.2;
constexpr int kPtzHoldDelayMs = 300;
constexpr int kPtzRepeatMs = 900;
constexpr int kPtzTapAngle = 1;
constexpr int kPtzHoldAngle = 8;
constexpr int64_t kJitterCushionMs = 80;

// Standard Microsoft CLSID_CMSH264DecoderMFT (avoids linking wmcodecdspuuid).
static const CLSID kClsidH264DecoderMFT = {
    0x62ce7e72, 0x4c71, 0x4d20, {0xb1, 0x5d, 0x45, 0x28, 0x31, 0xa8, 0x7d, 0x9d}};

// Standard MFVideoFormat_I420 FourCC GUID (in case MinGW only defines IYUV).
static const GUID kMfVideoFormatI420 = {
    0x30323449, 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71}};

// Standard CODECAPI_AVLowLatencyMode GUID.
static const GUID kCodecApiAvLowLatencyMode = {
    0x9c27891a, 0xed7a, 0x40e1, {0x88, 0xe8, 0xb2, 0x27, 0x27, 0xa0, 0x24, 0xee}};

template <typename T>
inline void safe_release(T*& p) {
    if (p) {
        p->Release();
        p = nullptr;
    }
}

std::wstring utf8_to_wide(const std::string& s) {
    if (s.empty()) return L"";
    int n = ::MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (n <= 0) return L"";
    std::wstring w(static_cast<size_t>(n), L'\0');
    ::MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), &w[0], n);
    return w;
}

std::string wide_to_utf8(const std::wstring& w) {
    if (w.empty()) return "";
    int n = ::WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return "";
    std::string s(static_cast<size_t>(n), '\0');
    ::WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), &s[0], n, nullptr, nullptr);
    return s;
}

inline int clamp_i(int v, int lo, int hi) {
    return std::max(lo, std::min(hi, v));
}

inline uint8_t clamp_u8(int v) {
    return static_cast<uint8_t>(v < 0 ? 0 : (v > 255 ? 255 : v));
}

std::wstring get_exe_dir() {
    wchar_t buf[MAX_PATH] {};
    DWORD n = ::GetModuleFileNameW(nullptr, buf, MAX_PATH);
    std::wstring path(buf, n);
    size_t slash = path.find_last_of(L"\\/");
    return (slash != std::wstring::npos) ? path.substr(0, slash) : L".";
}

std::wstring get_appdata_dir() {
    wchar_t buf[MAX_PATH] {};
    if (SUCCEEDED(::SHGetFolderPathW(nullptr, CSIDL_APPDATA, nullptr, SHGFP_TYPE_CURRENT, buf))) {
        std::wstring dir = std::wstring(buf) + L"\\FreeSpotCam";
        ::CreateDirectoryW(dir.c_str(), nullptr);
        return dir;
    }
    return get_exe_dir();
}

bool file_exists_w(const std::wstring& p) {
    DWORD attr = ::GetFileAttributesW(p.c_str());
    return (attr != INVALID_FILE_ATTRIBUTES) && ((attr & FILE_ATTRIBUTE_DIRECTORY) == 0);
}

struct AppPaths {
    std::string config_save;
    std::string auth_save;
    std::string prefs_save;
    std::string config_load;
    std::string auth_load;
};

AppPaths resolve_paths() {
    AppPaths p;
    std::wstring appdir = get_appdata_dir();
    std::wstring exedir = get_exe_dir();

    std::wstring cfg_app = appdir + L"\\config.json";
    std::wstring auth_app = appdir + L"\\cloud_auth.json";
    std::wstring prefs_app = appdir + L"\\ui_prefs.json";
    std::wstring cfg_exe = exedir + L"\\config.json";
    std::wstring auth_exe = exedir + L"\\cloud_auth.json";

    p.config_save = wide_to_utf8(cfg_app);
    p.auth_save = wide_to_utf8(auth_app);
    p.prefs_save = wide_to_utf8(prefs_app);
    p.config_load = file_exists_w(cfg_app) ? p.config_save : (file_exists_w(cfg_exe) ? wide_to_utf8(cfg_exe) : p.config_save);
    p.auth_load = file_exists_w(auth_app) ? p.auth_save : (file_exists_w(auth_exe) ? wide_to_utf8(auth_exe) : p.auth_save);
    return p;
}

void load_ui_prefs(const std::string& path, int& volume, bool& muted) {
    volume = 100;
    muted = false;
    std::wstring wpath = utf8_to_wide(path);
    HANDLE h = ::CreateFileW(wpath.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return;
    char buf[512] {};
    DWORD got = 0;
    if (::ReadFile(h, buf, sizeof(buf) - 1, &got, nullptr) && got > 0) {
        std::string s(buf, got);
        auto parse_int = [&](const char* key, int def) -> int {
            size_t pos = s.find(key);
            if (pos == std::string::npos) return def;
            pos = s.find(':', pos);
            if (pos == std::string::npos) return def;
            return std::atoi(s.c_str() + pos + 1);
        };
        volume = clamp_i(parse_int("\"volume\"", 100), 0, 100);
        muted = parse_int("\"muted\"", 0) != 0;
    }
    ::CloseHandle(h);
}

void save_ui_prefs(const std::string& path, int volume, bool muted) {
    std::ostringstream oss;
    oss << "{\n  \"volume\": " << clamp_i(volume, 0, 100)
        << ",\n  \"muted\": " << (muted ? 1 : 0) << "\n}\n";
    std::string data = oss.str();
    std::wstring wpath = utf8_to_wide(path);
    HANDLE h = ::CreateFileW(wpath.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return;
    DWORD written = 0;
    ::WriteFile(h, data.data(), static_cast<DWORD>(data.size()), &written, nullptr);
    ::CloseHandle(h);
}

// MARK: - WinAudioPlayer (waveOut 8 kHz mono 16-bit PCM)

class WinAudioPlayer {
public:
    static constexpr int kNumBuffers = 24;
    static constexpr int kSampleRate = 8000;

    WinAudioPlayer() = default;
    ~WinAudioPlayer() { close(); }

    bool open() {
        std::lock_guard<std::mutex> lock(mu_);
        if (hwo_) return true;
        WAVEFORMATEX wfx {};
        wfx.wFormatTag = WAVE_FORMAT_PCM;
        wfx.nChannels = 1;
        wfx.nSamplesPerSec = kSampleRate;
        wfx.wBitsPerSample = 16;
        wfx.nBlockAlign = 2;
        wfx.nAvgBytesPerSec = kSampleRate * 2;
        MMRESULT mr = ::waveOutOpen(&hwo_, WAVE_MAPPER, &wfx, 0, 0, CALLBACK_NULL);
        if (mr != MMSYSERR_NOERROR) {
            hwo_ = nullptr;
            return false;
        }
        for (int i = 0; i < kNumBuffers; ++i) {
            slots_[i].in_use = false;
            slots_[i].hdr = {};
            slots_[i].pcm.clear();
        }
        return true;
    }

    void close() {
        std::lock_guard<std::mutex> lock(mu_);
        if (!hwo_) return;
        ::waveOutReset(hwo_);
        for (int i = 0; i < kNumBuffers; ++i) {
            if (slots_[i].in_use) {
                ::waveOutUnprepareHeader(hwo_, &slots_[i].hdr, sizeof(WAVEHDR));
                slots_[i].in_use = false;
            }
        }
        ::waveOutClose(hwo_);
        hwo_ = nullptr;
    }

    void set_volume(int percent, bool muted) {
        volume_.store(clamp_i(percent, 0, 100));
        muted_.store(muted);
    }

    void push_alaw(const uint8_t* data, size_t len) {
        if (!data || len == 0) return;
        std::lock_guard<std::mutex> lock(mu_);
        if (!hwo_) return;

        // Reclaim finished buffers.
        for (int i = 0; i < kNumBuffers; ++i) {
            if (slots_[i].in_use && (slots_[i].hdr.dwFlags & WHDR_DONE)) {
                ::waveOutUnprepareHeader(hwo_, &slots_[i].hdr, sizeof(WAVEHDR));
                slots_[i].in_use = false;
            }
        }

        int slot_idx = -1;
        for (int i = 0; i < kNumBuffers; ++i) {
            if (!slots_[i].in_use) {
                slot_idx = i;
                break;
            }
        }
        if (slot_idx < 0) return; // Drop oldest pressure silently to preserve low latency.

        Slot& slot = slots_[slot_idx];
        slot.pcm.resize(len);
        fsc_alaw_decode(data, slot.pcm.data(), len);

        const bool is_muted = muted_.load();
        const int vol = volume_.load();
        if (is_muted || vol == 0) {
            std::fill(slot.pcm.begin(), slot.pcm.end(), int16_t{0});
        } else if (vol < 100) {
            const float gain = static_cast<float>(vol) / 100.0f;
            for (auto& sample : slot.pcm) {
                int v = static_cast<int>(sample * gain);
                if (v > 32767) v = 32767;
                if (v < -32768) v = -32768;
                sample = static_cast<int16_t>(v);
            }
        }

        slot.hdr = {};
        slot.hdr.lpData = reinterpret_cast<LPSTR>(slot.pcm.data());
        slot.hdr.dwBufferLength = static_cast<DWORD>(slot.pcm.size() * sizeof(int16_t));
        if (::waveOutPrepareHeader(hwo_, &slot.hdr, sizeof(WAVEHDR)) == MMSYSERR_NOERROR) {
            slot.in_use = true;
            if (::waveOutWrite(hwo_, &slot.hdr, sizeof(WAVEHDR)) != MMSYSERR_NOERROR) {
                ::waveOutUnprepareHeader(hwo_, &slot.hdr, sizeof(WAVEHDR));
                slot.in_use = false;
            }
        }
    }

private:
    struct Slot {
        WAVEHDR hdr {};
        std::vector<int16_t> pcm;
        bool in_use = false;
    };

    std::mutex mu_;
    HWAVEOUT hwo_ = nullptr;
    Slot slots_[kNumBuffers] {};
    std::atomic<int> volume_{100};
    std::atomic<bool> muted_{false};
};

// MARK: - Decoded Frame Pool & Media Foundation H.264 Decoder

struct VideoFrame {
    int width = 0;
    int height = 0;
    uint32_t ts_ms = 0;
    std::vector<uint8_t> bgra;
};

struct EncodedPacket {
    std::vector<uint8_t> data;
    uint32_t ts_ms = 0;
    bool is_keyframe = false;
};

class MfH264Decoder {
public:
    explicit MfH264Decoder(HWND notify_hwnd) : notify_hwnd_(notify_hwnd) {}
    ~MfH264Decoder() { stop(); }

    void start() {
        if (running_.exchange(true)) return;
        decode_thread_ = std::thread(&MfH264Decoder::decode_loop, this);
        pacer_thread_ = std::thread(&MfH264Decoder::pacer_loop, this);
    }

    void stop() {
        if (!running_.exchange(false)) return;
        pkt_cv_.notify_all();
        frame_cv_.notify_all();
        if (decode_thread_.joinable()) decode_thread_.join();
        if (pacer_thread_.joinable()) pacer_thread_.join();
    }

    void reset_stream() {
        std::lock_guard<std::mutex> lock(pkt_mu_);
        pkt_queue_.clear();
        reset_requested_.store(true);
        pkt_cv_.notify_all();
    }

    void push_packet(const uint8_t* data, size_t len, uint32_t ts_ms, bool is_keyframe) {
        if (!running_.load() || !data || len == 0) return;
        std::lock_guard<std::mutex> lock(pkt_mu_);
        if (pkt_queue_.size() >= 60) {
            if (is_keyframe) {
                pkt_queue_.clear();
            } else {
                // Drop oldest non-keyframe pressure by keeping queue bounded.
                pkt_queue_.pop_front();
            }
        }
        EncodedPacket p;
        p.data.assign(data, data + len);
        p.ts_ms = ts_ms;
        p.is_keyframe = is_keyframe;
        pkt_queue_.push_back(std::move(p));
        pkt_cv_.notify_one();
    }

    bool copy_latest_frame(std::vector<uint8_t>& out_bgra, int& out_w, int& out_h, uint64_t& last_seq) {
        std::lock_guard<std::mutex> lock(present_mu_);
        if (present_seq_ == last_seq || present_w_ <= 0 || present_h_ <= 0) return false;
        out_w = present_w_;
        out_h = present_h_;
        out_bgra = present_bgra_;
        last_seq = present_seq_;
        return true;
    }

    double current_fps() const { return fps_.load(); }
    int current_width() const { return disp_w_.load(); }
    int current_height() const { return disp_h_.load(); }

private:
    enum class YuvFormat { None, NV12, I420, YV12 };

    struct OutputFormat {
        YuvFormat fmt = YuvFormat::None;
        int coded_w = 0;
        int coded_h = 0;
        int stride = 0;
        int crop_x = 0;
        int crop_y = 0;
        int disp_w = 0;
        int disp_h = 0;
    };

    static void yuv_pixel_to_bgra(int y, int u, int v, bool bt709, uint8_t* dst) {
        int c = y - 16;
        if (c < 0) c = 0;
        int d = u - 128;
        int e = v - 128;
        int r, g, b;
        if (bt709) {
            r = (298 * c + 459 * e + 128) >> 8;
            g = (298 * c - 55 * d - 136 * e + 128) >> 8;
            b = (298 * c + 541 * d + 128) >> 8;
        } else {
            r = (298 * c + 409 * e + 128) >> 8;
            g = (298 * c - 100 * d - 208 * e + 128) >> 8;
            b = (298 * c + 516 * d + 128) >> 8;
        }
        dst[0] = clamp_u8(b);
        dst[1] = clamp_u8(g);
        dst[2] = clamp_u8(r);
        dst[3] = 255;
    }

    static void convert_to_bgra(const uint8_t* src, size_t src_len, const OutputFormat& fmt, VideoFrame& out) {
        const int dw = fmt.disp_w;
        const int dh = fmt.disp_h;
        if (dw <= 0 || dh <= 0 || fmt.stride <= 0 || fmt.coded_h <= 0) return;
        const size_t y_plane_size = static_cast<size_t>(fmt.stride) * static_cast<size_t>(fmt.coded_h);
        if (src_len < y_plane_size) return;

        out.width = dw;
        out.height = dh;
        out.bgra.resize(static_cast<size_t>(dw) * static_cast<size_t>(dh) * 4);
        const bool bt709 = (dh >= 720);

        if (fmt.fmt == YuvFormat::NV12) {
            const uint8_t* uv_base = src + y_plane_size;
            if (src_len < y_plane_size + static_cast<size_t>(fmt.stride) * static_cast<size_t>(fmt.coded_h / 2)) return;
            for (int y = 0; y < dh; ++y) {
                int sy = fmt.crop_y + y;
                const uint8_t* y_row = src + sy * fmt.stride + fmt.crop_x;
                const uint8_t* uv_row = uv_base + (sy >> 1) * fmt.stride + (fmt.crop_x & ~1);
                uint8_t* dst = out.bgra.data() + static_cast<size_t>(y) * dw * 4;
                for (int x = 0; x < dw; ++x) {
                    int cx = x & ~1;
                    yuv_pixel_to_bgra(y_row[x], uv_row[cx], uv_row[cx + 1], bt709, dst + x * 4);
                }
            }
        } else if (fmt.fmt == YuvFormat::I420 || fmt.fmt == YuvFormat::YV12) {
            const int c_stride = fmt.stride / 2;
            const size_t c_plane_size = static_cast<size_t>(c_stride) * static_cast<size_t>(fmt.coded_h / 2);
            if (src_len < y_plane_size + c_plane_size * 2) return;
            const uint8_t* p1 = src + y_plane_size;
            const uint8_t* p2 = p1 + c_plane_size;
            const uint8_t* u_plane = (fmt.fmt == YuvFormat::I420) ? p1 : p2;
            const uint8_t* v_plane = (fmt.fmt == YuvFormat::I420) ? p2 : p1;
            for (int y = 0; y < dh; ++y) {
                int sy = fmt.crop_y + y;
                const uint8_t* y_row = src + sy * fmt.stride + fmt.crop_x;
                const uint8_t* u_row = u_plane + (sy >> 1) * c_stride + (fmt.crop_x >> 1);
                const uint8_t* v_row = v_plane + (sy >> 1) * c_stride + (fmt.crop_x >> 1);
                uint8_t* dst = out.bgra.data() + static_cast<size_t>(y) * dw * 4;
                for (int x = 0; x < dw; ++x) {
                    int cx = x >> 1;
                    yuv_pixel_to_bgra(y_row[x], u_row[cx], v_row[cx], bt709, dst + x * 4);
                }
            }
        }
    }

    static void read_output_format(IMFMediaType* mt, OutputFormat& out) {
        out = {};
        GUID sub = {};
        if (SUCCEEDED(mt->GetGUID(MF_MT_SUBTYPE, &sub))) {
            if (sub == MFVideoFormat_NV12) out.fmt = YuvFormat::NV12;
            else if (sub == MFVideoFormat_IYUV || sub == kMfVideoFormatI420) out.fmt = YuvFormat::I420;
            else if (sub == MFVideoFormat_YV12) out.fmt = YuvFormat::YV12;
        }
        UINT32 w = 0, h = 0;
        if (SUCCEEDED(MFGetAttributeSize(mt, MF_MT_FRAME_SIZE, &w, &h))) {
            out.coded_w = static_cast<int>(w);
            out.coded_h = static_cast<int>(h);
        }
        UINT32 stride_u = 0;
        if (SUCCEEDED(mt->GetUINT32(MF_MT_DEFAULT_STRIDE, &stride_u))) {
            int s = static_cast<int>(stride_u);
            out.stride = (s < 0) ? -s : s;
        } else {
            out.stride = out.coded_w;
        }
        out.disp_w = out.coded_w;
        out.disp_h = out.coded_h;
        MFVideoArea area {};
        UINT32 blob_sz = 0;
        if (SUCCEEDED(mt->GetBlob(MF_MT_MINIMUM_DISPLAY_APERTURE,
                                  reinterpret_cast<UINT8*>(&area), sizeof(area), &blob_sz)) &&
            blob_sz == sizeof(area) && area.Area.cx > 0 && area.Area.cy > 0) {
            out.crop_x = area.OffsetX.value;
            out.crop_y = area.OffsetY.value;
            out.disp_w = area.Area.cx;
            out.disp_h = area.Area.cy;
        }
    }

    static bool select_output_type(IMFTransform* mft, OutputFormat& out_fmt, bool& caller_alloc) {
        IMFMediaType* chosen = nullptr;
        int best_rank = 999;
        for (DWORD idx = 0;; ++idx) {
            IMFMediaType* cand = nullptr;
            HRESULT hr = mft->GetOutputAvailableType(0, idx, &cand);
            if (FAILED(hr)) break;
            GUID sub = {};
            int rank = 999;
            if (SUCCEEDED(cand->GetGUID(MF_MT_SUBTYPE, &sub))) {
                if (sub == MFVideoFormat_NV12) rank = 0;
                else if (sub == MFVideoFormat_IYUV || sub == kMfVideoFormatI420) rank = 1;
                else if (sub == MFVideoFormat_YV12) rank = 2;
            }
            if (rank < best_rank) {
                safe_release(chosen);
                chosen = cand;
                best_rank = rank;
            } else {
                safe_release(cand);
            }
            if (best_rank == 0) break;
        }
        if (!chosen) return false;
        HRESULT hr = mft->SetOutputType(0, chosen, 0);
        if (SUCCEEDED(hr)) {
            read_output_format(chosen, out_fmt);
        }
        safe_release(chosen);
        if (FAILED(hr)) return false;

        MFT_OUTPUT_STREAM_INFO osi {};
        if (SUCCEEDED(mft->GetOutputStreamInfo(0, &osi))) {
            caller_alloc = ((osi.dwFlags & (MFT_OUTPUT_STREAM_PROVIDES_SAMPLES |
                                            MFT_OUTPUT_STREAM_CAN_PROVIDE_SAMPLES)) == 0);
        } else {
            caller_alloc = true;
        }
        return true;
    }

    void decode_loop() {
        HRESULT co_hr = ::CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        bool mf_ok = SUCCEEDED(::MFStartup(MF_VERSION));
        IMFTransform* mft = nullptr;
        OutputFormat out_fmt {};
        bool caller_alloc = true;
        bool need_keyframe = true;

        auto setup_mft = [&]() -> bool {
            safe_release(mft);
            out_fmt = {};
            if (!mf_ok) return false;
            HRESULT hr = ::CoCreateInstance(kClsidH264DecoderMFT, nullptr,
                                            CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&mft));
            if (FAILED(hr) || !mft) return false;

            ICodecAPI* codec_api = nullptr;
            if (SUCCEEDED(mft->QueryInterface(IID_PPV_ARGS(&codec_api))) && codec_api) {
                VARIANT var {};
                var.vt = VT_BOOL;
                var.boolVal = VARIANT_TRUE;
                codec_api->SetValue(&kCodecApiAvLowLatencyMode, &var);
                safe_release(codec_api);
            }

            IMFMediaType* in_mt = nullptr;
            hr = ::MFCreateMediaType(&in_mt);
            if (FAILED(hr)) {
                safe_release(mft);
                return false;
            }
            in_mt->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
            in_mt->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_H264);
            in_mt->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
            hr = mft->SetInputType(0, in_mt, 0);
            safe_release(in_mt);
            if (FAILED(hr)) {
                safe_release(mft);
                return false;
            }

            select_output_type(mft, out_fmt, caller_alloc);
            mft->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
            mft->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);
            need_keyframe = true;
            return true;
        };

        auto drain_outputs = [&](uint32_t fallback_ts) {
            if (!mft) return;
            for (int iter = 0; iter < 16; ++iter) {
                MFT_OUTPUT_STREAM_INFO osi {};
                if (FAILED(mft->GetOutputStreamInfo(0, &osi))) break;
                bool provide = ((osi.dwFlags & (MFT_OUTPUT_STREAM_PROVIDES_SAMPLES |
                                                MFT_OUTPUT_STREAM_CAN_PROVIDE_SAMPLES)) == 0);
                caller_alloc = provide;

                MFT_OUTPUT_DATA_BUFFER odb {};
                IMFSample* out_sample = nullptr;
                IMFMediaBuffer* out_buf = nullptr;
                if (provide) {
                    DWORD buf_sz = osi.cbSize > 0 ? osi.cbSize : (1920u * 1088u * 2u);
                    if (FAILED(::MFCreateMemoryBuffer(buf_sz, &out_buf))) break;
                    if (FAILED(::MFCreateSample(&out_sample))) {
                        safe_release(out_buf);
                        break;
                    }
                    out_sample->AddBuffer(out_buf);
                    odb.pSample = out_sample;
                }

                DWORD status = 0;
                HRESULT hr = mft->ProcessOutput(0, 1, &odb, &status);
                if (odb.pEvents) {
                    odb.pEvents->Release();
                    odb.pEvents = nullptr;
                }

                if (hr == MF_E_TRANSFORM_STREAM_CHANGE) {
                    safe_release(out_sample);
                    safe_release(out_buf);
                    if (odb.pSample && !provide) odb.pSample->Release();
                    if (!select_output_type(mft, out_fmt, caller_alloc)) break;
                    continue;
                }
                if (hr == MF_E_TRANSFORM_NEED_MORE_INPUT || FAILED(hr)) {
                    safe_release(out_sample);
                    safe_release(out_buf);
                    if (odb.pSample && !provide) odb.pSample->Release();
                    break;
                }

                IMFSample* sample = provide ? out_sample : odb.pSample;
                if (sample) {
                    if (out_fmt.fmt == YuvFormat::None) {
                        IMFMediaType* cur = nullptr;
                        if (SUCCEEDED(mft->GetOutputCurrentType(0, &cur)) && cur) {
                            read_output_format(cur, out_fmt);
                            safe_release(cur);
                        }
                    }
                    IMFMediaBuffer* contig = nullptr;
                    if (SUCCEEDED(sample->ConvertToContiguousBuffer(&contig)) && contig) {
                        BYTE* ptr = nullptr;
                        DWORD max_len = 0, cur_len = 0;
                        if (SUCCEEDED(contig->Lock(&ptr, &max_len, &cur_len)) && ptr && cur_len > 0) {
                            LONGLONG hns = 0;
                            uint32_t ts = fallback_ts;
                            if (SUCCEEDED(sample->GetSampleTime(&hns)) && hns >= 0) {
                                ts = static_cast<uint32_t>(hns / 10000);
                            }
                            std::unique_ptr<VideoFrame> frame;
                            {
                                std::lock_guard<std::mutex> lock(frame_mu_);
                                if (!free_pool_.empty()) {
                                    frame = std::move(free_pool_.back());
                                    free_pool_.pop_back();
                                }
                            }
                            if (!frame) frame = std::make_unique<VideoFrame>();
                            frame->ts_ms = ts;
                            convert_to_bgra(ptr, cur_len, out_fmt, *frame);
                            contig->Unlock();

                            if (frame->width > 0 && frame->height > 0) {
                                std::lock_guard<std::mutex> lock(frame_mu_);
                                if (ready_queue_.size() >= 8) {
                                    free_pool_.push_back(std::move(ready_queue_.front()));
                                    ready_queue_.pop_front();
                                }
                                ready_queue_.push_back(std::move(frame));
                                frame_cv_.notify_one();
                            } else {
                                std::lock_guard<std::mutex> lock(frame_mu_);
                                free_pool_.push_back(std::move(frame));
                            }
                        }
                        safe_release(contig);
                    }
                }
                safe_release(out_sample);
                safe_release(out_buf);
                if (odb.pSample && !provide) odb.pSample->Release();
            }
        };

        setup_mft();

        while (running_.load()) {
            EncodedPacket pkt;
            {
                std::unique_lock<std::mutex> lock(pkt_mu_);
                pkt_cv_.wait(lock, [&]() {
                    return !running_.load() || reset_requested_.load() || !pkt_queue_.empty();
                });
                if (!running_.load()) break;
                if (reset_requested_.exchange(false)) {
                    pkt_queue_.clear();
                    lock.unlock();
                    if (mft) {
                        mft->ProcessMessage(MFT_MESSAGE_COMMAND_FLUSH, 0);
                        mft->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);
                    }
                    need_keyframe = true;
                    {
                        std::lock_guard<std::mutex> flock(frame_mu_);
                        while (!ready_queue_.empty()) {
                            free_pool_.push_back(std::move(ready_queue_.front()));
                            ready_queue_.pop_front();
                        }
                    }
                    continue;
                }
                pkt = std::move(pkt_queue_.front());
                pkt_queue_.pop_front();
            }

            if (!mft && !setup_mft()) {
                std::this_thread::sleep_for(std::chrono::milliseconds(200));
                continue;
            }
            if (need_keyframe && !pkt.is_keyframe) continue;
            need_keyframe = false;

            IMFMediaBuffer* in_buf = nullptr;
            IMFSample* in_sample = nullptr;
            if (SUCCEEDED(::MFCreateMemoryBuffer(static_cast<DWORD>(pkt.data.size()), &in_buf))) {
                BYTE* dst = nullptr;
                if (SUCCEEDED(in_buf->Lock(&dst, nullptr, nullptr))) {
                    std::memcpy(dst, pkt.data.data(), pkt.data.size());
                    in_buf->Unlock();
                    in_buf->SetCurrentLength(static_cast<DWORD>(pkt.data.size()));
                    if (SUCCEEDED(::MFCreateSample(&in_sample))) {
                        in_sample->AddBuffer(in_buf);
                        in_sample->SetSampleTime(static_cast<LONGLONG>(pkt.ts_ms) * 10000LL);
                        in_sample->SetUINT32(MFSampleExtension_CleanPoint, pkt.is_keyframe ? 1 : 0);
                        HRESULT hr = mft->ProcessInput(0, in_sample, 0);
                        if (hr == MF_E_NOTACCEPTING) {
                            drain_outputs(pkt.ts_ms);
                            mft->ProcessInput(0, in_sample, 0);
                        }
                        drain_outputs(pkt.ts_ms);
                    }
                }
            }
            safe_release(in_sample);
            safe_release(in_buf);
        }

        safe_release(mft);
        if (mf_ok) ::MFShutdown();
        if (SUCCEEDED(co_hr)) ::CoUninitialize();
    }

    void pacer_loop() {
        ::timeBeginPeriod(1);
        using Clock = std::chrono::steady_clock;

        bool synced = false;
        uint32_t base_ts = 0;
        Clock::time_point base_wall {};
        Clock::time_point fps_window_start = Clock::now();
        int fps_frames = 0;

        while (running_.load()) {
            std::unique_ptr<VideoFrame> frame;
            {
                std::unique_lock<std::mutex> lock(frame_mu_);
                frame_cv_.wait(lock, [&]() { return !running_.load() || !ready_queue_.empty(); });
                if (!running_.load()) break;

                // Keep backlog bounded for low latency.
                while (ready_queue_.size() > 6) {
                    free_pool_.push_back(std::move(ready_queue_.front()));
                    ready_queue_.pop_front();
                    synced = false;
                }
                frame = std::move(ready_queue_.front());
                ready_queue_.pop_front();
            }

            if (!frame) continue;

            auto now = Clock::now();
            if (!synced) {
                base_ts = frame->ts_ms;
                base_wall = now + std::chrono::milliseconds(kJitterCushionMs);
                synced = true;
            } else {
                int64_t delta_ms = static_cast<int32_t>(frame->ts_ms - base_ts);
                if (delta_ms < -500 || delta_ms > 2000) {
                    base_ts = frame->ts_ms;
                    base_wall = now + std::chrono::milliseconds(kJitterCushionMs);
                } else {
                    auto target = base_wall + std::chrono::milliseconds(delta_ms);
                    auto diff_ms = std::chrono::duration_cast<std::chrono::milliseconds>(target - now).count();
                    if (diff_ms > 2 && diff_ms < 250) {
                        std::this_thread::sleep_until(target);
                    } else if (diff_ms < -250) {
                        base_ts = frame->ts_ms;
                        base_wall = now + std::chrono::milliseconds(kJitterCushionMs);
                    }
                }
            }

            {
                std::lock_guard<std::mutex> lock(present_mu_);
                present_w_ = frame->width;
                present_h_ = frame->height;
                std::swap(present_bgra_, frame->bgra);
                ++present_seq_;
            }
            disp_w_.store(frame->width);
            disp_h_.store(frame->height);

            {
                std::lock_guard<std::mutex> lock(frame_mu_);
                if (free_pool_.size() < 8) {
                    free_pool_.push_back(std::move(frame));
                }
            }

            ++fps_frames;
            auto fps_now = Clock::now();
            double dt = std::chrono::duration<double>(fps_now - fps_window_start).count();
            if (dt >= 0.8) {
                fps_.store(static_cast<double>(fps_frames) / dt);
                fps_frames = 0;
                fps_window_start = fps_now;
            }

            if (notify_hwnd_) {
                ::PostMessageW(notify_hwnd_, WM_APP_FRAME_READY, 0, 0);
            }
        }
        ::timeEndPeriod(1);
    }

    HWND notify_hwnd_ = nullptr;
    std::atomic<bool> running_{false};
    std::atomic<bool> reset_requested_{false};

    std::mutex pkt_mu_;
    std::condition_variable pkt_cv_;
    std::deque<EncodedPacket> pkt_queue_;

    std::mutex frame_mu_;
    std::condition_variable frame_cv_;
    std::deque<std::unique_ptr<VideoFrame>> ready_queue_;
    std::vector<std::unique_ptr<VideoFrame>> free_pool_;

    std::mutex present_mu_;
    std::vector<uint8_t> present_bgra_;
    int present_w_ = 0;
    int present_h_ = 0;
    uint64_t present_seq_ = 0;

    std::atomic<double> fps_{0.0};
    std::atomic<int> disp_w_{0};
    std::atomic<int> disp_h_{0};

    std::thread decode_thread_;
    std::thread pacer_thread_;
};

// MARK: - HUD Hit Regions & State

enum class HitId {
    None = 0,
    Update,
    Pin,
    Account,
    Speaker,
    PtzToggle,
    Fullscreen,
    VolPlus,
    VolMinus,
    VolMute,
    VolTrack,
    PtzUp,
    PtzDown,
    PtzLeft,
    PtzRight,
    PtzHome,
    PtzP1,
    PtzP2,
    SetupOpenBrowser,
    SetupClose,
};

struct HitZone {
    HitId id = HitId::None;
    D2D1_RECT_F rect {};
};

struct AppState;

// MARK: - Main Application State

struct AppState {
    HWND hwnd = nullptr;
    AppPaths paths;
    FscConfig cfg {};
    FscCloudAuth auth {};
    FscOwspClient* owsp = nullptr;
    FscPtzClient* ptz = nullptr;
    FscSetupServer* setup_srv = nullptr;
    std::unique_ptr<MfH264Decoder> decoder;
    WinAudioPlayer audio;

    // QR Code Setup Portal state
    bool setup_open = false;
    std::string setup_url;
    uint8_t qr_modules[29 * 29] {};
    int qr_size = 0;
    std::string cached_qr_url;
    bool pending_reload_flag = false;
    bool pending_reload_cfg_changed = false;
    FscConfig pending_reload_cfg {};
    FscCloudAuth pending_reload_auth {};
    std::string pending_reload_toast;

    // Direct2D / DirectWrite
    ID2D1Factory* d2d_factory = nullptr;
    IDWriteFactory* dw_factory = nullptr;
    IDWriteTextFormat* tf_hud = nullptr;
    IDWriteTextFormat* tf_small = nullptr;
    IDWriteTextFormat* tf_ptz = nullptr;
    ID2D1HwndRenderTarget* rt = nullptr;
    ID2D1Bitmap* video_bmp = nullptr;
    int bmp_w = 0;
    int bmp_h = 0;
    uint64_t last_frame_seq = 0;
    std::vector<uint8_t> upload_buf;

    // Status / Toast / Presets
    std::mutex ui_mu;
    FscStatus status = FSC_STATUS_IDLE;
    std::string status_msg = "Idle";
    std::string toast_msg;
    bool toast_ok = true;
    std::chrono::steady_clock::time_point toast_until {};
    std::string preset1 = "P1";
    std::string preset2 = "P2";

    // Window / HUD state
    bool fullscreen = false;
    bool always_on_top = false;
    bool hud_visible = true;
    bool volume_open = false;
    bool ptz_open = false;
    bool dragging_vol = false;
    int volume = 100;
    bool muted = false;
    bool configured = false;
    WINDOWPLACEMENT saved_placement {};
    DWORD saved_style = 0;
    std::chrono::steady_clock::time_point last_mouse_move = std::chrono::steady_clock::now();
    POINT last_mouse_pt {-1, -1};
    HitId hover_id = HitId::None;
    HitId pressed_id = HitId::None;
    std::vector<HitZone> hit_zones;
    D2D1_RECT_F vol_track_rect {};
    D2D1_RECT_F vol_popover_rect {};
    D2D1_RECT_F ptz_panel_rect {};

    // PTZ hold-to-pan state
    bool ptz_holding = false;
    bool ptz_repeat_fired = false;
    std::string ptz_cmd;
    std::string ptz_label;

    // Auto-update state
    FscUpdateInfo update_info {};
    bool update_available = false;
    std::atomic<bool> is_updating{false};
    std::atomic<bool> closing{false};

    static std::string get_self_exe_path_utf8() {
        wchar_t buf[MAX_PATH] {};
        DWORD n = ::GetModuleFileNameW(nullptr, buf, MAX_PATH);
        return wide_to_utf8(std::wstring(buf, n));
    }

    static bool verify_pe_magic(const std::string& path_utf8) {
        std::wstring wp = utf8_to_wide(path_utf8);
        HANDLE h = ::CreateFileW(wp.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                                 OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h == INVALID_HANDLE_VALUE) return false;
        char magic[2] {};
        DWORD got = 0;
        BOOL ok = ::ReadFile(h, magic, 2, &got, nullptr);
        ::CloseHandle(h);
        return ok && got == 2 && magic[0] == 'M' && magic[1] == 'Z';
    }

    void start_background_update_check() {
        HWND target = hwnd;
        std::thread([this, target]() {
            for (int i = 0; i < 20; ++i) {
                if (closing.load()) return;
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
            }
            FscUpdateInfo info {};
            fsc_update_check(nullptr, nullptr, "FreeSpotCam.exe", &info);
            if (closing.load() || !info.available) return;
            {
                std::lock_guard<std::mutex> lock(ui_mu);
                update_info = info;
            }
            ::PostMessageW(target, WM_APP_UPDATE_READY, 0, 0);
        }).detach();
    }

    void prompt_and_install_update() {
        if (!update_available || is_updating.load()) return;
        FscUpdateInfo info {};
        {
            std::lock_guard<std::mutex> lock(ui_mu);
            info = update_info;
        }
        std::wstring msg = L"發現 FreeSpotCam 新版本 v" + utf8_to_wide(info.latest_version) +
                           L"\n目前版本：v" + utf8_to_wide(info.current_version);
        if (info.release_notes[0]) {
            msg += L"\n\n更新內容：\n" + utf8_to_wide(info.release_notes);
        }
        msg += L"\n\n是否立即下載更新並自動重啟？";
        if (::MessageBoxW(hwnd, msg.c_str(), L"FreeSpotCam 更新", MB_YESNO | MB_ICONINFORMATION) != IDYES) {
            return;
        }

        is_updating.store(true);
        set_toast("正在下載更新 v" + std::string(info.latest_version) + "...", true);
        ::InvalidateRect(hwnd, nullptr, FALSE);

        HWND target = hwnd;
        std::string url = info.download_url;
        std::thread([this, target, url]() {
            std::string exe_path = get_self_exe_path_utf8();
            std::string new_path = exe_path + ".new";
            struct ProgCtx {
                AppState* app;
                HWND hwnd;
                int last_pct;
            } pctx {this, target, -1};

            char err[256] {};
            int ok = fsc_update_download(
                url.c_str(), new_path.c_str(),
                [](void* ud, uint64_t done, uint64_t total) {
                    auto* p = static_cast<ProgCtx*>(ud);
                    if (total == 0 || p->app->closing.load()) return;
                    int pct = static_cast<int>(std::min<uint64_t>(100, (done * 100) / total));
                    if (pct != p->last_pct) {
                        p->last_pct = pct;
                        p->app->set_toast("下載更新中 " + std::to_string(pct) + "%", true);
                        ::PostMessageW(p->hwnd, WM_APP_TOAST, 0, 0);
                    }
                },
                &pctx, err, sizeof(err));

            if (!ok || !verify_pe_magic(new_path)) {
                ::DeleteFileW(utf8_to_wide(new_path).c_str());
                std::string reason = (err[0] != '\0') ? err : "下載的檔案無效";
                this->is_updating.store(false);
                if (!this->closing.load()) {
                    this->set_toast("更新失敗：" + reason, false);
                    ::PostMessageW(target, WM_APP_TOAST, 0, 0);
                }
                return;
            }

            DWORD pid = ::GetCurrentProcessId();
            wchar_t temp_dir[MAX_PATH] {};
            ::GetTempPathW(MAX_PATH, temp_dir);
            std::wstring bat_path = std::wstring(temp_dir) + L"fsc_update_" + std::to_wstring(pid) + L".cmd";
            std::wstring w_exe = utf8_to_wide(exe_path);
            std::wstring w_new = utf8_to_wide(new_path);

            std::string bat =
                "@echo off\r\n"
                "setlocal\r\n"
                ":wait\r\n"
                "tasklist /FI \"PID eq " + std::to_string(pid) + "\" 2>NUL | find \"" + std::to_string(pid) + "\" >NUL\r\n"
                "if %ERRORLEVEL%==0 (\r\n"
                "  ping -n 1 127.0.0.1 >NUL\r\n"
                "  goto wait\r\n"
                ")\r\n"
                "move /Y \"" + wide_to_utf8(w_new) + "\" \"" + wide_to_utf8(w_exe) + "\" >NUL\r\n"
                "start \"\" \"" + wide_to_utf8(w_exe) + "\"\r\n"
                "del \"%~f0\"\r\n";
            HANDLE hb = ::CreateFileW(bat_path.c_str(), GENERIC_WRITE, 0, nullptr,
                                      CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (hb == INVALID_HANDLE_VALUE) {
                ::DeleteFileW(w_new.c_str());
                this->is_updating.store(false);
                this->set_toast("更新失敗：無法建立更新腳本", false);
                ::PostMessageW(target, WM_APP_TOAST, 0, 0);
                return;
            }
            DWORD written = 0;
            ::WriteFile(hb, bat.data(), static_cast<DWORD>(bat.size()), &written, nullptr);
            ::CloseHandle(hb);

            std::wstring cmdline = L"cmd.exe /C \"" + bat_path + L"\"";
            STARTUPINFOW si {};
            si.cb = sizeof(si);
            si.dwFlags = STARTF_USESHOWWINDOW;
            si.wShowWindow = SW_HIDE;
            PROCESS_INFORMATION pi {};
            if (::CreateProcessW(nullptr, &cmdline[0], nullptr, nullptr, FALSE,
                                 CREATE_NO_WINDOW | DETACHED_PROCESS, nullptr, nullptr, &si, &pi)) {
                ::CloseHandle(pi.hThread);
                ::CloseHandle(pi.hProcess);
                ::PostMessageW(target, WM_APP_UPDATE_DONE, 0, 0);
            } else {
                ::DeleteFileW(bat_path.c_str());
                ::DeleteFileW(w_new.c_str());
                this->is_updating.store(false);
                this->set_toast("更新失敗：無法啟動更新程式", false);
                ::PostMessageW(target, WM_APP_TOAST, 0, 0);
            }
        }).detach();
    }

    void set_toast(const std::string& msg, bool ok) {
        std::lock_guard<std::mutex> lock(ui_mu);
        toast_msg = msg;
        toast_ok = ok;
        toast_until = std::chrono::steady_clock::now() + std::chrono::milliseconds(static_cast<int>(kToastDurationSec * 1000));
    }

    static void on_owsp_status(void* ud, FscStatus st, const char*, int, int, const char* msg) {
        auto* self = static_cast<AppState*>(ud);
        {
            std::lock_guard<std::mutex> lock(self->ui_mu);
            self->status = st;
            self->status_msg = msg ? msg : "";
        }
        if (self->hwnd) ::PostMessageW(self->hwnd, WM_APP_STATUS, 0, 0);
    }

    static void on_owsp_video(void* ud, const uint8_t* data, size_t len, uint32_t ts_ms, int is_key) {
        auto* self = static_cast<AppState*>(ud);
        if (self->decoder) self->decoder->push_packet(data, len, ts_ms, is_key != 0);
    }

    static void on_owsp_audio(void* ud, const uint8_t* data, size_t len, uint32_t) {
        auto* self = static_cast<AppState*>(ud);
        self->audio.push_alaw(data, len);
    }

    static void on_ptz_toast(void* ud, const char* msg, int ok) {
        auto* self = static_cast<AppState*>(ud);
        if (msg) self->set_toast(msg, ok != 0);
        if (self->hwnd) ::PostMessageW(self->hwnd, WM_APP_TOAST, 0, 0);
    }

    static void on_ptz_presets(void* ud, const char* p1, const char* p2) {
        auto* self = static_cast<AppState*>(ud);
        {
            std::lock_guard<std::mutex> lock(self->ui_mu);
            if (p1 && p1[0]) self->preset1 = p1;
            if (p2 && p2[0]) self->preset2 = p2;
        }
        if (self->hwnd) ::PostMessageW(self->hwnd, WM_APP_PRESETS, 0, 0);
    }

    void stop_clients() {
        cancel_ptz_hold(false);
        if (owsp) {
            fsc_owsp_destroy(owsp);
            owsp = nullptr;
        }
        if (ptz) {
            fsc_ptz_destroy(ptz);
            ptz = nullptr;
        }
        if (decoder) decoder->reset_stream();
        ptz_open = false;
    }

    void start_clients() {
        stop_clients();
        cfg.mode = 0; // Always 1080p
        configured = (cfg.sn[0] != '\0' && cfg.uid[0] != '\0');
        if (!configured) {
            std::lock_guard<std::mutex> lock(ui_mu);
            status = FSC_STATUS_IDLE;
            status_msg = "未設定攝影機";
            return;
        }

        FscOwspCallbacks ocbs {};
        ocbs.user_data = this;
        ocbs.on_status = &AppState::on_owsp_status;
        ocbs.on_video_frame = &AppState::on_owsp_video;
        ocbs.on_audio_frame = &AppState::on_owsp_audio;
        owsp = fsc_owsp_create(&cfg, &ocbs);
        fsc_owsp_start(owsp);

        if (auth.enabled) {
            FscPtzCallbacks pcbs {};
            pcbs.user_data = this;
            pcbs.on_toast = &AppState::on_ptz_toast;
            pcbs.on_presets = &AppState::on_ptz_presets;
            ptz = fsc_ptz_create(&auth, cfg.sn, &pcbs);
            if (ptz) fsc_ptz_start(ptz);
        }
    }

    bool ptz_available() const {
        return ptz != nullptr && fsc_ptz_is_enabled(ptz) != 0;
    }

    void begin_ptz_hold(const char* cmd, const char* label) {
        if (!ptz_available() || !hwnd) return;
        ptz_holding = true;
        ptz_repeat_fired = false;
        ptz_cmd = cmd;
        ptz_label = label;
        ::SetTimer(hwnd, TIMER_PTZ_HOLD, kPtzHoldDelayMs, nullptr);
    }

    void cancel_ptz_hold(bool allow_tap) {
        if (!ptz_holding) return;
        ptz_holding = false;
        if (hwnd) ::KillTimer(hwnd, TIMER_PTZ_HOLD);
        if (ptz_available()) {
            if (ptz_repeat_fired) {
                fsc_ptz_stop_and_clear(ptz);
            } else if (allow_tap) {
                fsc_ptz_move(ptz, ptz_cmd.c_str(), kPtzTapAngle, ptz_label.c_str());
            }
        }
        ptz_repeat_fired = false;
    }

    void set_volume(int v, bool persist) {
        volume = clamp_i(v, 0, 100);
        if (volume > 0) muted = false;
        audio.set_volume(volume, muted);
        if (persist) save_ui_prefs(paths.prefs_save, volume, muted);
    }

    void toggle_mute() {
        muted = !muted;
        audio.set_volume(volume, muted);
        save_ui_prefs(paths.prefs_save, volume, muted);
    }

    void toggle_always_on_top() {
        always_on_top = !always_on_top;
        ::SetWindowPos(hwnd, always_on_top ? HWND_TOPMOST : HWND_NOTOPMOST,
                       0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
        set_toast(always_on_top ? "已開啟置頂顯示" : "已關閉置頂顯示", true);
        ::InvalidateRect(hwnd, nullptr, FALSE);
    }

    void toggle_fullscreen() {
        if (!fullscreen) {
            saved_style = static_cast<DWORD>(::GetWindowLongPtrW(hwnd, GWL_STYLE));
            saved_placement.length = sizeof(saved_placement);
            ::GetWindowPlacement(hwnd, &saved_placement);
            MONITORINFO mi {};
            mi.cbSize = sizeof(mi);
            ::GetMonitorInfoW(::MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST), &mi);
            ::SetWindowLongPtrW(hwnd, GWL_STYLE, saved_style & ~WS_OVERLAPPEDWINDOW);
            ::SetWindowPos(hwnd, HWND_TOP,
                           mi.rcMonitor.left, mi.rcMonitor.top,
                           mi.rcMonitor.right - mi.rcMonitor.left,
                           mi.rcMonitor.bottom - mi.rcMonitor.top,
                           SWP_NOOWNERZORDER | SWP_FRAMECHANGED);
            fullscreen = true;
        } else {
            ::SetWindowLongPtrW(hwnd, GWL_STYLE, saved_style);
            ::SetWindowPlacement(hwnd, &saved_placement);
            ::SetWindowPos(hwnd, always_on_top ? HWND_TOPMOST : HWND_NOTOPMOST,
                           0, 0, 0, 0,
                           SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOOWNERZORDER | SWP_FRAMECHANGED);
            fullscreen = false;
        }
        ::InvalidateRect(hwnd, nullptr, FALSE);
    }

    static void on_setup_reload(void* ud, int cfg_changed, const FscConfig* new_cfg, const FscCloudAuth* new_auth, const char* toast) {
        auto* self = static_cast<AppState*>(ud);
        if (!self) return;
        {
            std::lock_guard<std::mutex> lock(self->ui_mu);
            self->pending_reload_flag = true;
            self->pending_reload_cfg_changed = (cfg_changed != 0);
            if (new_cfg) self->pending_reload_cfg = *new_cfg;
            if (new_auth) self->pending_reload_auth = *new_auth;
            self->pending_reload_toast = toast ? toast : "";
        }
        if (self->hwnd && !self->closing.load()) {
            ::PostMessageW(self->hwnd, WM_APP_SETUP_RELOAD, 0, 0);
        }
    }

    static void on_setup_state(void* ud, int running, const char* url) {
        auto* self = static_cast<AppState*>(ud);
        if (!self) return;
        {
            std::lock_guard<std::mutex> lock(self->ui_mu);
            self->setup_open = (running != 0);
            self->setup_url = (running && url) ? url : "";
        }
        if (self->hwnd && !self->closing.load()) {
            ::PostMessageW(self->hwnd, WM_APP_SETUP_STATE, 0, 0);
        }
    }

    void init_setup_portal() {
        if (setup_srv) return;
        FscSetupCallbacks scbs {};
        scbs.user_data = this;
        scbs.on_reload = &AppState::on_setup_reload;
        scbs.on_state_changed = &AppState::on_setup_state;
        setup_srv = fsc_setup_create(8099, paths.config_save.c_str(), paths.auth_save.c_str(), &scbs);
        fsc_setup_update_snapshot(setup_srv, &cfg, &auth, ptz_available() ? 1 : 0);
    }

    void toggle_setup_portal() {
        init_setup_portal();
        cancel_ptz_hold(false);
        if (fsc_setup_is_running(setup_srv)) {
            fsc_setup_stop(setup_srv);
            set_toast("已關閉掃碼設定", true);
        } else {
            fsc_setup_update_snapshot(setup_srv, &cfg, &auth, ptz_available() ? 1 : 0);
            if (!fsc_setup_start(setup_srv)) {
                set_toast("無法啟動掃碼設定伺服器", false);
            }
        }
        ::InvalidateRect(hwnd, nullptr, FALSE);
    }

    void open_setup_in_browser() {
        std::string url;
        {
            std::lock_guard<std::mutex> lock(ui_mu);
            url = setup_url;
        }
        if (!url.empty()) {
            ::ShellExecuteW(nullptr, L"open", utf8_to_wide(url).c_str(), nullptr, nullptr, SW_SHOWNORMAL);
        }
    }

    void open_login_dialog() {
        toggle_setup_portal();
    }

    // MARK: - Direct2D Graphics Resources

    bool init_d2d() {
        if (FAILED(::D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, &d2d_factory))) return false;
        if (FAILED(::DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                                         reinterpret_cast<IUnknown**>(&dw_factory)))) return false;
        dw_factory->CreateTextFormat(L"Segoe UI", nullptr, DWRITE_FONT_WEIGHT_SEMI_BOLD,
                                     DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                                     13.0f, L"zh-TW", &tf_hud);
        dw_factory->CreateTextFormat(L"Segoe UI", nullptr, DWRITE_FONT_WEIGHT_SEMI_BOLD,
                                     DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                                     11.5f, L"zh-TW", &tf_small);
        dw_factory->CreateTextFormat(L"Segoe UI", nullptr, DWRITE_FONT_WEIGHT_BOLD,
                                     DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                                     12.0f, L"zh-TW", &tf_ptz);
        if (tf_hud) {
            tf_hud->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            tf_hud->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
        }
        if (tf_small) {
            tf_small->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
            tf_small->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        }
        if (tf_ptz) {
            tf_ptz->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
            tf_ptz->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        }
        return true;
    }

    void discard_rt() {
        safe_release(video_bmp);
        safe_release(rt);
        bmp_w = 0;
        bmp_h = 0;
    }

    void ensure_rt() {
        if (rt || !hwnd || !d2d_factory) return;
        RECT rc {};
        ::GetClientRect(hwnd, &rc);
        D2D1_SIZE_U sz = D2D1::SizeU(std::max<LONG>(1, rc.right - rc.left),
                                     std::max<LONG>(1, rc.bottom - rc.top));
        D2D1_RENDER_TARGET_PROPERTIES rtp = D2D1::RenderTargetProperties();
        rtp.dpiX = 96.0f;
        rtp.dpiY = 96.0f;
        D2D1_HWND_RENDER_TARGET_PROPERTIES hrtp = D2D1::HwndRenderTargetProperties(hwnd, sz);
        if (SUCCEEDED(d2d_factory->CreateHwndRenderTarget(rtp, hrtp, &rt))) {
            rt->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
            if (bmp_w > 0 && bmp_h > 0 && !upload_buf.empty()) {
                D2D1_BITMAP_PROPERTIES bp = D2D1::BitmapProperties(
                    D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE));
                rt->CreateBitmap(D2D1::SizeU(bmp_w, bmp_h), upload_buf.data(), bmp_w * 4, bp, &video_bmp);
            }
        }
    }

    void cleanup_d2d() {
        discard_rt();
        safe_release(tf_hud);
        safe_release(tf_small);
        safe_release(tf_ptz);
        safe_release(dw_factory);
        safe_release(d2d_factory);
    }

    // MARK: - Vector Icons (matching Mac SF Symbols & Pi SDF icons)

    void draw_icon_pin(ID2D1SolidColorBrush* br, float cx, float cy, float s, bool active) {
        rt->DrawLine(D2D1::Point2F(cx, cy + s * 0.15f), D2D1::Point2F(cx, cy + s * 0.45f), br, 1.8f);
        ID2D1PathGeometry* pg = nullptr;
        if (SUCCEEDED(d2d_factory->CreatePathGeometry(&pg))) {
            ID2D1GeometrySink* sk = nullptr;
            if (SUCCEEDED(pg->Open(&sk))) {
                sk->BeginFigure(D2D1::Point2F(cx - s * 0.24f, cy - s * 0.36f), D2D1_FIGURE_BEGIN_FILLED);
                sk->AddLine(D2D1::Point2F(cx + s * 0.24f, cy - s * 0.36f));
                sk->AddLine(D2D1::Point2F(cx + s * 0.17f, cy - s * 0.02f));
                sk->AddLine(D2D1::Point2F(cx + s * 0.34f, cy + s * 0.14f));
                sk->AddLine(D2D1::Point2F(cx - s * 0.34f, cy + s * 0.14f));
                sk->AddLine(D2D1::Point2F(cx - s * 0.17f, cy - s * 0.02f));
                sk->EndFigure(D2D1_FIGURE_END_CLOSED);
                sk->Close();
                safe_release(sk);
            }
            if (active) rt->FillGeometry(pg, br);
            else rt->DrawGeometry(pg, br, 1.6f);
            safe_release(pg);
        }
    }

    void draw_icon_account(ID2D1SolidColorBrush* br, float cx, float cy, float s) {
        rt->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), s * 0.44f, s * 0.44f), br, 1.6f);
        rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy - s * 0.12f), s * 0.15f, s * 0.15f), br);
        ID2D1PathGeometry* pg = nullptr;
        if (SUCCEEDED(d2d_factory->CreatePathGeometry(&pg))) {
            ID2D1GeometrySink* sk = nullptr;
            if (SUCCEEDED(pg->Open(&sk))) {
                sk->BeginFigure(D2D1::Point2F(cx - s * 0.25f, cy + s * 0.24f), D2D1_FIGURE_BEGIN_HOLLOW);
                sk->AddBezier(D2D1::BezierSegment(
                    D2D1::Point2F(cx - s * 0.16f, cy + s * 0.06f),
                    D2D1::Point2F(cx + s * 0.16f, cy + s * 0.06f),
                    D2D1::Point2F(cx + s * 0.25f, cy + s * 0.24f)));
                sk->EndFigure(D2D1_FIGURE_END_OPEN);
                sk->Close();
                safe_release(sk);
            }
            rt->DrawGeometry(pg, br, 1.8f);
            safe_release(pg);
        }
    }

    void draw_icon_speaker(ID2D1SolidColorBrush* br, float cx, float cy, float s, int vol, bool is_muted) {
        float off = -s * 0.08f;
        ID2D1PathGeometry* pg = nullptr;
        if (SUCCEEDED(d2d_factory->CreatePathGeometry(&pg))) {
            ID2D1GeometrySink* sk = nullptr;
            if (SUCCEEDED(pg->Open(&sk))) {
                sk->BeginFigure(D2D1::Point2F(cx + off - s * 0.28f, cy - s * 0.14f), D2D1_FIGURE_BEGIN_FILLED);
                sk->AddLine(D2D1::Point2F(cx + off - s * 0.12f, cy - s * 0.14f));
                sk->AddLine(D2D1::Point2F(cx + off + s * 0.08f, cy - s * 0.34f));
                sk->AddLine(D2D1::Point2F(cx + off + s * 0.08f, cy + s * 0.34f));
                sk->AddLine(D2D1::Point2F(cx + off - s * 0.12f, cy + s * 0.14f));
                sk->AddLine(D2D1::Point2F(cx + off - s * 0.28f, cy + s * 0.14f));
                sk->EndFigure(D2D1_FIGURE_END_CLOSED);
                sk->Close();
                safe_release(sk);
            }
            rt->FillGeometry(pg, br);
            safe_release(pg);
        }

        if (is_muted || vol <= 0) {
            float x0 = cx + s * 0.16f, x1 = cx + s * 0.38f;
            float y0 = cy - s * 0.12f, y1 = cy + s * 0.12f;
            rt->DrawLine(D2D1::Point2F(x0, y0), D2D1::Point2F(x1, y1), br, 2.0f);
            rt->DrawLine(D2D1::Point2F(x1, y0), D2D1::Point2F(x0, y1), br, 2.0f);
        } else {
            auto draw_arc = [&](float r) {
                ID2D1PathGeometry* ag = nullptr;
                if (SUCCEEDED(d2d_factory->CreatePathGeometry(&ag))) {
                    ID2D1GeometrySink* sk = nullptr;
                    if (SUCCEEDED(ag->Open(&sk))) {
                        float ax = cx + off + s * 0.10f;
                        sk->BeginFigure(D2D1::Point2F(ax + r * 0.6f, cy - r * 0.8f), D2D1_FIGURE_BEGIN_HOLLOW);
                        sk->AddArc(D2D1::ArcSegment(
                            D2D1::Point2F(ax + r * 0.6f, cy + r * 0.8f),
                            D2D1::SizeF(r, r), 0.0f,
                            D2D1_SWEEP_DIRECTION_CLOCKWISE, D2D1_ARC_SIZE_SMALL));
                        sk->EndFigure(D2D1_FIGURE_END_OPEN);
                        sk->Close();
                        safe_release(sk);
                    }
                    rt->DrawGeometry(ag, br, 1.8f);
                    safe_release(ag);
                }
            };
            draw_arc(s * 0.22f);
            if (vol >= 50) draw_arc(s * 0.38f);
        }
    }

    void draw_icon_ptz(ID2D1SolidColorBrush* br, float cx, float cy, float s) {
        float arm = s * 0.34f;
        float tip = s * 0.14f;
        rt->DrawLine(D2D1::Point2F(cx, cy - arm), D2D1::Point2F(cx, cy + arm), br, 1.8f);
        rt->DrawLine(D2D1::Point2F(cx - arm, cy), D2D1::Point2F(cx + arm, cy), br, 1.8f);
        // Up
        rt->DrawLine(D2D1::Point2F(cx - tip, cy - arm + tip), D2D1::Point2F(cx, cy - arm), br, 1.8f);
        rt->DrawLine(D2D1::Point2F(cx + tip, cy - arm + tip), D2D1::Point2F(cx, cy - arm), br, 1.8f);
        // Down
        rt->DrawLine(D2D1::Point2F(cx - tip, cy + arm - tip), D2D1::Point2F(cx, cy + arm), br, 1.8f);
        rt->DrawLine(D2D1::Point2F(cx + tip, cy + arm - tip), D2D1::Point2F(cx, cy + arm), br, 1.8f);
        // Left
        rt->DrawLine(D2D1::Point2F(cx - arm + tip, cy - tip), D2D1::Point2F(cx - arm, cy), br, 1.8f);
        rt->DrawLine(D2D1::Point2F(cx - arm + tip, cy + tip), D2D1::Point2F(cx - arm, cy), br, 1.8f);
        // Right
        rt->DrawLine(D2D1::Point2F(cx + arm - tip, cy - tip), D2D1::Point2F(cx + arm, cy), br, 1.8f);
        rt->DrawLine(D2D1::Point2F(cx + arm - tip, cy + tip), D2D1::Point2F(cx + arm, cy), br, 1.8f);
    }

    void draw_icon_fullscreen(ID2D1SolidColorBrush* br, float cx, float cy, float s, bool is_fs) {
        float o = s * 0.34f;
        float l = s * 0.20f;
        if (!is_fs) {
            // Outward corners
            rt->DrawLine(D2D1::Point2F(cx - o, cy - o + l), D2D1::Point2F(cx - o, cy - o), br, 1.8f);
            rt->DrawLine(D2D1::Point2F(cx - o, cy - o), D2D1::Point2F(cx - o + l, cy - o), br, 1.8f);
            rt->DrawLine(D2D1::Point2F(cx + o - l, cy - o), D2D1::Point2F(cx + o, cy - o), br, 1.8f);
            rt->DrawLine(D2D1::Point2F(cx + o, cy - o), D2D1::Point2F(cx + o, cy - o + l), br, 1.8f);
            rt->DrawLine(D2D1::Point2F(cx - o, cy + o - l), D2D1::Point2F(cx - o, cy + o), br, 1.8f);
            rt->DrawLine(D2D1::Point2F(cx - o, cy + o), D2D1::Point2F(cx - o + l, cy + o), br, 1.8f);
            rt->DrawLine(D2D1::Point2F(cx + o - l, cy + o), D2D1::Point2F(cx + o, cy + o), br, 1.8f);
            rt->DrawLine(D2D1::Point2F(cx + o, cy + o), D2D1::Point2F(cx + o, cy + o - l), br, 1.8f);
        } else {
            // Inward corners
            float i = s * 0.14f;
            rt->DrawLine(D2D1::Point2F(cx - o, cy - i), D2D1::Point2F(cx - i, cy - i), br, 1.8f);
            rt->DrawLine(D2D1::Point2F(cx - i, cy - i), D2D1::Point2F(cx - i, cy - o), br, 1.8f);
            rt->DrawLine(D2D1::Point2F(cx + o, cy - i), D2D1::Point2F(cx + i, cy - i), br, 1.8f);
            rt->DrawLine(D2D1::Point2F(cx + i, cy - i), D2D1::Point2F(cx + i, cy - o), br, 1.8f);
            rt->DrawLine(D2D1::Point2F(cx - o, cy + i), D2D1::Point2F(cx - i, cy + i), br, 1.8f);
            rt->DrawLine(D2D1::Point2F(cx - i, cy + i), D2D1::Point2F(cx - i, cy + o), br, 1.8f);
            rt->DrawLine(D2D1::Point2F(cx + o, cy + i), D2D1::Point2F(cx + i, cy + i), br, 1.8f);
            rt->DrawLine(D2D1::Point2F(cx + i, cy + i), D2D1::Point2F(cx + i, cy + o), br, 1.8f);
        }
    }

    void draw_icon_chevron(ID2D1SolidColorBrush* br, float cx, float cy, float s, int dir) {
        // dir: 0=up, 1=down, 2=left, 3=right
        float d = s * 0.24f;
        D2D1_POINT_2F p0, p1, p2;
        if (dir == 0) {
            p0 = D2D1::Point2F(cx - d, cy + d * 0.5f);
            p1 = D2D1::Point2F(cx, cy - d * 0.5f);
            p2 = D2D1::Point2F(cx + d, cy + d * 0.5f);
        } else if (dir == 1) {
            p0 = D2D1::Point2F(cx - d, cy - d * 0.5f);
            p1 = D2D1::Point2F(cx, cy + d * 0.5f);
            p2 = D2D1::Point2F(cx + d, cy - d * 0.5f);
        } else if (dir == 2) {
            p0 = D2D1::Point2F(cx + d * 0.5f, cy - d);
            p1 = D2D1::Point2F(cx - d * 0.5f, cy);
            p2 = D2D1::Point2F(cx + d * 0.5f, cy + d);
        } else {
            p0 = D2D1::Point2F(cx - d * 0.5f, cy - d);
            p1 = D2D1::Point2F(cx + d * 0.5f, cy);
            p2 = D2D1::Point2F(cx - d * 0.5f, cy + d);
        }
        rt->DrawLine(p0, p1, br, 2.2f);
        rt->DrawLine(p1, p2, br, 2.2f);
    }

    void draw_icon_home(ID2D1SolidColorBrush* br, float cx, float cy, float s) {
        float w = s * 0.34f;
        rt->DrawLine(D2D1::Point2F(cx - w, cy - s * 0.02f), D2D1::Point2F(cx, cy - s * 0.32f), br, 1.8f);
        rt->DrawLine(D2D1::Point2F(cx, cy - s * 0.32f), D2D1::Point2F(cx + w, cy - s * 0.02f), br, 1.8f);
        D2D1_RECT_F body = D2D1::RectF(cx - w * 0.72f, cy - s * 0.04f, cx + w * 0.72f, cy + s * 0.30f);
        rt->DrawRectangle(body, br, 1.6f);
    }

    void draw_icon_update(ID2D1SolidColorBrush* br, float cx, float cy, float s) {
        float a = s * 0.30f;
        rt->DrawLine(D2D1::Point2F(cx, cy - s * 0.36f), D2D1::Point2F(cx, cy + s * 0.14f), br, 2.0f);
        rt->DrawLine(D2D1::Point2F(cx - s * 0.22f, cy - s * 0.06f), D2D1::Point2F(cx, cy + s * 0.16f), br, 2.0f);
        rt->DrawLine(D2D1::Point2F(cx + s * 0.22f, cy - s * 0.06f), D2D1::Point2F(cx, cy + s * 0.16f), br, 2.0f);
        rt->DrawLine(D2D1::Point2F(cx - a, cy + s * 0.32f), D2D1::Point2F(cx + a, cy + s * 0.32f), br, 2.0f);
    }

    // MARK: - Frame Render

    void render() {
        ensure_rt();
        if (!rt) return;

        // Upload newest decoded frame if ready.
        int nw = 0, nh = 0;
        if (decoder && decoder->copy_latest_frame(upload_buf, nw, nh, last_frame_seq)) {
            if (!video_bmp || bmp_w != nw || bmp_h != nh) {
                safe_release(video_bmp);
                D2D1_BITMAP_PROPERTIES bp = D2D1::BitmapProperties(
                    D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE));
                if (SUCCEEDED(rt->CreateBitmap(D2D1::SizeU(nw, nh), upload_buf.data(), nw * 4, bp, &video_bmp))) {
                    bmp_w = nw;
                    bmp_h = nh;
                }
            } else {
                video_bmp->CopyFromMemory(nullptr, upload_buf.data(), nw * 4);
            }
        }

        RECT crc {};
        ::GetClientRect(hwnd, &crc);
        float win_w = static_cast<float>(std::max<LONG>(1, crc.right - crc.left));
        float win_h = static_cast<float>(std::max<LONG>(1, crc.bottom - crc.top));
        UINT dpi = ::GetDpiForWindow(hwnd);
        float sc = (dpi > 0) ? (static_cast<float>(dpi) / 96.0f) : 1.0f;

        rt->BeginDraw();
        rt->Clear(D2D1::ColorF(0.05f, 0.06f, 0.08f, 1.0f));

        // Draw letterboxed video.
        if (video_bmp && bmp_w > 0 && bmp_h > 0) {
            float src_ar = static_cast<float>(bmp_w) / static_cast<float>(bmp_h);
            float dst_ar = win_w / win_h;
            D2D1_RECT_F dst {};
            if (dst_ar > src_ar) {
                float h = win_h;
                float w = h * src_ar;
                dst = D2D1::RectF((win_w - w) * 0.5f, 0.0f, (win_w + w) * 0.5f, h);
            } else {
                float w = win_w;
                float h = w / src_ar;
                dst = D2D1::RectF(0.0f, (win_h - h) * 0.5f, w, (win_h + h) * 0.5f);
            }
            rt->DrawBitmap(video_bmp, dst, 1.0f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
        }

        // Snapshot status/toast.
        FscStatus st;
        std::string st_msg, toast;
        bool toast_ok_local = true;
        bool show_toast = false;
        {
            std::lock_guard<std::mutex> lock(ui_mu);
            st = status;
            st_msg = status_msg;
            if (!toast_msg.empty() && std::chrono::steady_clock::now() < toast_until) {
                toast = toast_msg;
                toast_ok_local = toast_ok;
                show_toast = true;
            }
        }

        // Shared brushes.
        ID2D1SolidColorBrush* br_glass = nullptr;
        ID2D1SolidColorBrush* br_border = nullptr;
        ID2D1SolidColorBrush* br_btn_hov = nullptr;
        ID2D1SolidColorBrush* br_btn_act = nullptr;
        ID2D1SolidColorBrush* br_white = nullptr;
        ID2D1SolidColorBrush* br_dim = nullptr;
        ID2D1SolidColorBrush* br_accent = nullptr;
        ID2D1SolidColorBrush* br_dot = nullptr;
        ID2D1SolidColorBrush* br_track = nullptr;
        ID2D1SolidColorBrush* br_err = nullptr;

        rt->CreateSolidColorBrush(D2D1::ColorF(0.08f, 0.10f, 0.13f, 0.78f), &br_glass);
        rt->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.18f), &br_border);
        rt->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.16f), &br_btn_hov);
        rt->CreateSolidColorBrush(D2D1::ColorF(0.16f, 0.62f, 0.96f, 0.75f), &br_btn_act);
        rt->CreateSolidColorBrush(D2D1::ColorF(0.95f, 0.97f, 1.0f, 1.0f), &br_white);
        rt->CreateSolidColorBrush(D2D1::ColorF(0.75f, 0.80f, 0.88f, 0.85f), &br_dim);
        rt->CreateSolidColorBrush(D2D1::ColorF(0.22f, 0.72f, 0.98f, 1.0f), &br_accent);
        rt->CreateSolidColorBrush(D2D1::ColorF(0.96f, 0.36f, 0.36f, 1.0f), &br_err);
        rt->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.24f), &br_track);
        D2D1_COLOR_F dot_col = (st == FSC_STATUS_CONNECTED) ? D2D1::ColorF(0.22f, 0.88f, 0.45f, 1.0f)
                             : (st == FSC_STATUS_ERROR)     ? D2D1::ColorF(0.95f, 0.32f, 0.32f, 1.0f)
                                                            : D2D1::ColorF(0.98f, 0.75f, 0.22f, 1.0f);
        rt->CreateSolidColorBrush(dot_col, &br_dot);

        // Center placeholder text if no video frame yet.
        if (!video_bmp && tf_hud) {
            std::wstring center_msg = configured
                ? (utf8_to_wide(st_msg.empty() ? "Connecting..." : st_msg) + L"  (1080p LAN)")
                : L"尚未設定攝影機，請點右上角帳號圖示登入";
            tf_hud->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
            rt->DrawTextW(center_msg.c_str(), static_cast<UINT32>(center_msg.size()), tf_hud,
                          D2D1::RectF(20.0f, win_h * 0.45f, win_w - 20.0f, win_h * 0.55f), br_dim);
            tf_hud->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
        }

        // Toast pill at top-center.
        if (show_toast && tf_small) {
            float tw = 220.0f * sc;
            float th = 30.0f * sc;
            D2D1_RECT_F tr = D2D1::RectF((win_w - tw) * 0.5f, 16.0f * sc, (win_w + tw) * 0.5f, 16.0f * sc + th);
            D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(tr, th * 0.5f, th * 0.5f);
            rt->FillRoundedRectangle(rr, br_glass);
            rt->DrawRoundedRectangle(rr, toast_ok_local ? br_border : br_err, 1.0f);
            std::wstring wtoast = utf8_to_wide(toast);
            rt->DrawTextW(wtoast.c_str(), static_cast<UINT32>(wtoast.size()), tf_small, tr,
                          toast_ok_local ? br_white : br_err);
        }

        hit_zones.clear();
        vol_popover_rect = {};
        vol_track_rect = {};
        ptz_panel_rect = {};

        auto draw_pill = [&](const D2D1_RECT_F& r, float radius) {
            D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(r, radius, radius);
            rt->FillRoundedRectangle(rr, br_glass);
            rt->DrawRoundedRectangle(rr, br_border, 1.0f);
        };

        auto draw_icon_btn = [&](HitId id, const D2D1_RECT_F& r, bool active) {
            hit_zones.push_back(HitZone{id, r});
            float rad = 10.0f * sc;
            if (active || hover_id == id || pressed_id == id) {
                D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(r, rad, rad);
                rt->FillRoundedRectangle(rr, active ? br_btn_act : br_btn_hov);
            }
        };

        if (hud_visible || volume_open || ptz_open || st != FSC_STATUS_CONNECTED) {
            const float margin = 16.0f * sc;
            const float bar_h = 38.0f * sc;
            const float btn_sz = 32.0f * sc;

            // --- Top-left status pill: ● 1080p • 15.0 fps ---
            double fps = decoder ? decoder->current_fps() : 0.0;
            wchar_t status_buf[128] {};
            if (st == FSC_STATUS_CONNECTED) {
                std::swprintf(status_buf, 128, L"1080p  •  %.1f fps", fps);
            } else {
                std::wstring wm = utf8_to_wide(st_msg.empty() ? "Connecting..." : st_msg);
                std::swprintf(status_buf, 128, L"%ls", wm.c_str());
            }
            float tl_w = std::max(150.0f * sc, static_cast<float>(std::wcslen(status_buf)) * 8.2f * sc + 38.0f * sc);
            D2D1_RECT_F tl_rect = D2D1::RectF(margin, margin, margin + tl_w, margin + bar_h);
            draw_pill(tl_rect, bar_h * 0.5f);
            rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(tl_rect.left + 16.0f * sc, tl_rect.top + bar_h * 0.5f),
                                          4.5f * sc, 4.5f * sc), br_dot);
            if (tf_hud) {
                tf_hud->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
                D2D1_RECT_F text_r = D2D1::RectF(tl_rect.left + 28.0f * sc, tl_rect.top, tl_rect.right - 12.0f * sc, tl_rect.bottom);
                rt->DrawTextW(status_buf, static_cast<UINT32>(std::wcslen(status_buf)), tf_hud, text_r, br_white);
            }

            // --- Top-right pill: [Update?] [Pin] [Account] ---
            int tr_count = update_available ? 3 : 2;
            float tr_w = btn_sz * tr_count + 4.0f * sc * (tr_count - 1) + 10.0f * sc;
            D2D1_RECT_F tr_rect = D2D1::RectF(win_w - margin - tr_w, margin, win_w - margin, margin + bar_h);
            draw_pill(tr_rect, bar_h * 0.5f);
            float tx = tr_rect.left + 5.0f * sc;
            float ty = tr_rect.top + 3.0f * sc;
            if (update_available) {
                D2D1_RECT_F upd_r = D2D1::RectF(tx, ty, tx + btn_sz, ty + btn_sz);
                ID2D1SolidColorBrush* br_upd = nullptr;
                rt->CreateSolidColorBrush(D2D1::ColorF(0.20f, 0.86f, 0.44f, 1.0f), &br_upd);
                draw_icon_btn(HitId::Update, upd_r, false);
                draw_icon_update(br_upd ? br_upd : br_white, (upd_r.left + upd_r.right) * 0.5f, (upd_r.top + upd_r.bottom) * 0.5f, 18.0f * sc);
                safe_release(br_upd);
                tx += btn_sz + 4.0f * sc;
            }
            D2D1_RECT_F pin_r = D2D1::RectF(tx, ty, tx + btn_sz, ty + btn_sz);
            D2D1_RECT_F acc_r = D2D1::RectF(pin_r.right + 4.0f * sc, pin_r.top,
                                            pin_r.right + 4.0f * sc + btn_sz, pin_r.bottom);
            draw_icon_btn(HitId::Pin, pin_r, always_on_top);
            draw_icon_btn(HitId::Account, acc_r, setup_open);
            draw_icon_pin(br_white, (pin_r.left + pin_r.right) * 0.5f, (pin_r.top + pin_r.bottom) * 0.5f, 18.0f * sc, always_on_top);
            draw_icon_account(br_white, (acc_r.left + acc_r.right) * 0.5f, (acc_r.top + acc_r.bottom) * 0.5f, 18.0f * sc);

            // --- Bottom-center pill: [Speaker] [PTZ?] [Fullscreen] ---
            bool has_ptz = ptz_available();
            int nbtns = has_ptz ? 3 : 2;
            float bc_h = 46.0f * sc;
            float bc_btn = 38.0f * sc;
            float bc_gap = 8.0f * sc;
            float bc_w = 12.0f * sc + nbtns * bc_btn + (nbtns - 1) * bc_gap + 12.0f * sc;
            D2D1_RECT_F bc_rect = D2D1::RectF((win_w - bc_w) * 0.5f, win_h - margin - bc_h,
                                              (win_w + bc_w) * 0.5f, win_h - margin);
            draw_pill(bc_rect, bc_h * 0.5f);

            float bx = bc_rect.left + 12.0f * sc;
            float by = bc_rect.top + (bc_h - bc_btn) * 0.5f;
            D2D1_RECT_F spk_r = D2D1::RectF(bx, by, bx + bc_btn, by + bc_btn);
            draw_icon_btn(HitId::Speaker, spk_r, volume_open);
            draw_icon_speaker(br_white, (spk_r.left + spk_r.right) * 0.5f, (spk_r.top + spk_r.bottom) * 0.5f,
                              20.0f * sc, volume, muted);
            bx += bc_btn + bc_gap;

            if (has_ptz) {
                D2D1_RECT_F ptz_r = D2D1::RectF(bx, by, bx + bc_btn, by + bc_btn);
                draw_icon_btn(HitId::PtzToggle, ptz_r, ptz_open);
                draw_icon_ptz(br_white, (ptz_r.left + ptz_r.right) * 0.5f, (ptz_r.top + ptz_r.bottom) * 0.5f, 20.0f * sc);
                bx += bc_btn + bc_gap;
            }

            D2D1_RECT_F fs_r = D2D1::RectF(bx, by, bx + bc_btn, by + bc_btn);
            draw_icon_btn(HitId::Fullscreen, fs_r, fullscreen);
            draw_icon_fullscreen(br_white, (fs_r.left + fs_r.right) * 0.5f, (fs_r.top + fs_r.bottom) * 0.5f, 19.0f * sc, fullscreen);

            // --- Vertical Volume Popover (above Speaker icon) ---
            if (volume_open) {
                float pw = 54.0f * sc;
                float ph = 200.0f * sc;
                float pcx = (spk_r.left + spk_r.right) * 0.5f;
                vol_popover_rect = D2D1::RectF(pcx - pw * 0.5f, bc_rect.top - 10.0f * sc - ph,
                                               pcx + pw * 0.5f, bc_rect.top - 10.0f * sc);
                draw_pill(vol_popover_rect, 16.0f * sc);

                // Percent text
                wchar_t vbuf[16] {};
                std::swprintf(vbuf, 16, L"%d%%", muted ? 0 : volume);
                if (tf_small) {
                    rt->DrawTextW(vbuf, static_cast<UINT32>(std::wcslen(vbuf)), tf_small,
                                  D2D1::RectF(vol_popover_rect.left, vol_popover_rect.top + 6.0f * sc,
                                              vol_popover_rect.right, vol_popover_rect.top + 26.0f * sc),
                                  br_white);
                }

                // + button
                D2D1_RECT_F plus_r = D2D1::RectF(pcx - 16.0f * sc, vol_popover_rect.top + 28.0f * sc,
                                                 pcx + 16.0f * sc, vol_popover_rect.top + 52.0f * sc);
                draw_icon_btn(HitId::VolPlus, plus_r, false);
                if (tf_ptz) rt->DrawTextW(L"+", 1, tf_ptz, plus_r, br_white);

                // Vertical slider track
                float t_top = vol_popover_rect.top + 58.0f * sc;
                float t_bot = vol_popover_rect.bottom - 62.0f * sc;
                vol_track_rect = D2D1::RectF(pcx - 14.0f * sc, t_top, pcx + 14.0f * sc, t_bot);
                hit_zones.push_back(HitZone{HitId::VolTrack, vol_track_rect});
                rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(pcx - 3.0f * sc, t_top, pcx + 3.0f * sc, t_bot),
                                                           3.0f * sc, 3.0f * sc), br_track);
                float frac = muted ? 0.0f : (static_cast<float>(volume) / 100.0f);
                float knob_y = t_bot - frac * (t_bot - t_top);
                rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(pcx - 3.0f * sc, knob_y, pcx + 3.0f * sc, t_bot),
                                                           3.0f * sc, 3.0f * sc), br_accent);
                rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(pcx, knob_y), 7.0f * sc, 7.0f * sc), br_white);

                // - button
                D2D1_RECT_F minus_r = D2D1::RectF(pcx - 16.0f * sc, vol_popover_rect.bottom - 58.0f * sc,
                                                  pcx + 16.0f * sc, vol_popover_rect.bottom - 34.0f * sc);
                draw_icon_btn(HitId::VolMinus, minus_r, false);
                if (tf_ptz) rt->DrawTextW(L"−", 1, tf_ptz, minus_r, br_white);

                // Mute button
                D2D1_RECT_F mute_r = D2D1::RectF(pcx - 16.0f * sc, vol_popover_rect.bottom - 32.0f * sc,
                                                 pcx + 16.0f * sc, vol_popover_rect.bottom - 6.0f * sc);
                draw_icon_btn(HitId::VolMute, mute_r, muted);
                draw_icon_speaker(muted ? br_err : br_white, pcx, (mute_r.top + mute_r.bottom) * 0.5f, 16.0f * sc, volume, muted);
            }

            // --- Right-side PTZ D-pad (toggleable) ---
            if (has_ptz && ptz_open) {
                float cell = 40.0f * sc;
                float gap = 6.0f * sc;
                float pad = 10.0f * sc;
                float pw = pad * 2 + cell * 3 + gap * 2;
                float ph = pad * 2 + cell * 3 + gap * 2;
                ptz_panel_rect = D2D1::RectF(win_w - margin - pw, (win_h - ph) * 0.5f,
                                             win_w - margin, (win_h + ph) * 0.5f);
                draw_pill(ptz_panel_rect, 18.0f * sc);

                auto cell_rect = [&](int col, int row) {
                    float x = ptz_panel_rect.left + pad + col * (cell + gap);
                    float y = ptz_panel_rect.top + pad + row * (cell + gap);
                    return D2D1::RectF(x, y, x + cell, y + cell);
                };

                D2D1_RECT_F p1_r = cell_rect(0, 0);
                D2D1_RECT_F up_r = cell_rect(1, 0);
                D2D1_RECT_F p2_r = cell_rect(2, 0);
                D2D1_RECT_F lt_r = cell_rect(0, 1);
                D2D1_RECT_F hm_r = cell_rect(1, 1);
                D2D1_RECT_F rt_r = cell_rect(2, 1);
                D2D1_RECT_F dn_r = cell_rect(1, 2);

                draw_icon_btn(HitId::PtzP1, p1_r, false);
                draw_icon_btn(HitId::PtzUp, up_r, false);
                draw_icon_btn(HitId::PtzP2, p2_r, false);
                draw_icon_btn(HitId::PtzLeft, lt_r, false);
                draw_icon_btn(HitId::PtzHome, hm_r, false);
                draw_icon_btn(HitId::PtzRight, rt_r, false);
                draw_icon_btn(HitId::PtzDown, dn_r, false);

                if (tf_ptz) {
                    rt->DrawTextW(L"P1", 2, tf_ptz, p1_r, br_dim);
                    rt->DrawTextW(L"P2", 2, tf_ptz, p2_r, br_dim);
                }
                draw_icon_chevron(br_white, (up_r.left + up_r.right) * 0.5f, (up_r.top + up_r.bottom) * 0.5f, 20.0f * sc, 0);
                draw_icon_chevron(br_white, (dn_r.left + dn_r.right) * 0.5f, (dn_r.top + dn_r.bottom) * 0.5f, 20.0f * sc, 1);
                draw_icon_chevron(br_white, (lt_r.left + lt_r.right) * 0.5f, (lt_r.top + lt_r.bottom) * 0.5f, 20.0f * sc, 2);
                draw_icon_chevron(br_white, (rt_r.left + rt_r.right) * 0.5f, (rt_r.top + rt_r.bottom) * 0.5f, 20.0f * sc, 3);
                draw_icon_home(br_white, (hm_r.left + hm_r.right) * 0.5f, (hm_r.top + hm_r.bottom) * 0.5f, 18.0f * sc);
            }
        }

        // --- Centered QR Code Scan-to-Login Overlay ---
        bool qr_visible = false;
        std::string qr_url_str;
        {
            std::lock_guard<std::mutex> lock(ui_mu);
            qr_visible = setup_open;
            qr_url_str = setup_url;
        }
        if (qr_visible && !qr_url_str.empty()) {
            if (qr_url_str != cached_qr_url) {
                cached_qr_url = qr_url_str;
                qr_size = 0;
                fsc_qr_encode(qr_url_str.c_str(), qr_modules, sizeof(qr_modules), &qr_size);
            }
            float cw = 300.0f * sc;
            float ch = 352.0f * sc;
            D2D1_RECT_F card = D2D1::RectF((win_w - cw) * 0.5f, (win_h - ch) * 0.5f,
                                           (win_w + cw) * 0.5f, (win_h + ch) * 0.5f);
            draw_pill(card, 18.0f * sc);

            if (tf_hud) {
                tf_hud->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
                rt->DrawTextW(L"掃描 QR Code 登入", 13, tf_hud,
                              D2D1::RectF(card.left + 12.0f * sc, card.top + 12.0f * sc,
                                          card.right - 12.0f * sc, card.top + 38.0f * sc),
                              br_accent);
                tf_hud->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
            }

            float qr_box = 210.0f * sc;
            float qx = (win_w - qr_box) * 0.5f;
            float qy = card.top + 44.0f * sc;
            D2D1_RECT_F qbg = D2D1::RectF(qx, qy, qx + qr_box, qy + qr_box);
            ID2D1SolidColorBrush* br_black = nullptr;
            rt->CreateSolidColorBrush(D2D1::ColorF(0.0f, 0.0f, 0.0f, 1.0f), &br_black);
            rt->FillRoundedRectangle(D2D1::RoundedRect(qbg, 8.0f * sc, 8.0f * sc), br_white);

            if (qr_size > 0 && br_black) {
                const int quiet = 4;
                float mod = qr_box / static_cast<float>(qr_size + quiet * 2);
                for (int my = 0; my < qr_size; ++my) {
                    for (int mx = 0; mx < qr_size; ++mx) {
                        if (qr_modules[my * qr_size + mx]) {
                            float rx = qx + (quiet + mx) * mod;
                            float ry = qy + (quiet + my) * mod;
                            rt->FillRectangle(D2D1::RectF(rx, ry, rx + mod + 0.3f, ry + mod + 0.3f), br_black);
                        }
                    }
                }
            }
            safe_release(br_black);

            if (tf_small) {
                std::wstring wurl = utf8_to_wide(qr_url_str);
                rt->DrawTextW(wurl.c_str(), static_cast<UINT32>(wurl.size()), tf_small,
                              D2D1::RectF(card.left + 8.0f * sc, qbg.bottom + 8.0f * sc,
                                          card.right - 8.0f * sc, qbg.bottom + 30.0f * sc),
                              br_white);
                std::wstring whint = L"手機掃碼登入並選擇攝影機，完成後自動關閉";
                if (qr_url_str.find("127.0.0.1") != std::string::npos) {
                    char diag[256] {};
                    fsc_detect_lan_ip_diag(diag, sizeof(diag));
                    if (diag[0] != '\0') whint = utf8_to_wide(diag);
                }
                rt->DrawTextW(whint.c_str(), static_cast<UINT32>(whint.size()), tf_small,
                              D2D1::RectF(card.left + 10.0f * sc, qbg.bottom + 29.0f * sc,
                                          card.right - 10.0f * sc, qbg.bottom + 50.0f * sc),
                              br_dim);
            }

            float by = card.bottom - 42.0f * sc;
            float bw = 112.0f * sc;
            float bh = 30.0f * sc;
            D2D1_RECT_F open_r = D2D1::RectF(card.left + 26.0f * sc, by, card.left + 26.0f * sc + bw, by + bh);
            D2D1_RECT_F cls_r  = D2D1::RectF(card.right - 26.0f * sc - bw, by, card.right - 26.0f * sc, by + bh);
            hit_zones.push_back(HitZone{HitId::SetupOpenBrowser, open_r});
            hit_zones.push_back(HitZone{HitId::SetupClose, cls_r});
            rt->FillRoundedRectangle(D2D1::RoundedRect(open_r, 8.0f * sc, 8.0f * sc),
                                     hover_id == HitId::SetupOpenBrowser ? br_btn_act : br_track);
            rt->FillRoundedRectangle(D2D1::RoundedRect(cls_r, 8.0f * sc, 8.0f * sc),
                                     hover_id == HitId::SetupClose ? br_btn_hov : br_track);
            if (tf_small) {
                rt->DrawTextW(L"瀏覽器開啟", 5, tf_small, open_r, br_white);
                rt->DrawTextW(L"關閉", 2, tf_small, cls_r, br_white);
            }
        }

        safe_release(br_glass);
        safe_release(br_border);
        safe_release(br_btn_hov);
        safe_release(br_btn_act);
        safe_release(br_white);
        safe_release(br_dim);
        safe_release(br_accent);
        safe_release(br_dot);
        safe_release(br_track);
        safe_release(br_err);

        HRESULT hr = rt->EndDraw();
        if (hr == D2DERR_RECREATE_TARGET) {
            discard_rt();
        }
    }

    HitId hit_test(float x, float y) const {
        // Check from top (most recently drawn overlays like popovers) down.
        for (auto it = hit_zones.rbegin(); it != hit_zones.rend(); ++it) {
            const auto& r = it->rect;
            if (x >= r.left && x <= r.right && y >= r.top && y <= r.bottom) return it->id;
        }
        return HitId::None;
    }

    void update_vol_from_y(float y) {
        if (vol_track_rect.bottom <= vol_track_rect.top) return;
        float frac = (vol_track_rect.bottom - y) / (vol_track_rect.bottom - vol_track_rect.top);
        int pct = clamp_i(static_cast<int>(std::lround(frac * 100.0f)), 0, 100);
        set_volume(pct, false);
        ::InvalidateRect(hwnd, nullptr, FALSE);
    }

    static bool is_ptz_dir(HitId id) {
        return id == HitId::PtzUp || id == HitId::PtzDown || id == HitId::PtzLeft || id == HitId::PtzRight;
    }
};

LRESULT CALLBACK main_wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    auto* app = reinterpret_cast<AppState*>(::GetWindowLongPtrW(hwnd, GWLP_USERDATA));

    switch (msg) {
        case WM_NCCREATE: {
            auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
            app = reinterpret_cast<AppState*>(cs->lpCreateParams);
            app->hwnd = hwnd;
            ::SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(app));
            return TRUE;
        }
        case WM_CREATE: {
            BOOL dark = TRUE;
            ::DwmSetWindowAttribute(hwnd, 20 /* DWMWA_USE_IMMERSIVE_DARK_MODE */, &dark, sizeof(dark));
            ::SetTimer(hwnd, TIMER_UI_TICK, 250, nullptr);
            return 0;
        }
        case WM_GETMINMAXINFO: {
            auto* mmi = reinterpret_cast<MINMAXINFO*>(lp);
            mmi->ptMinTrackSize.x = 640;
            mmi->ptMinTrackSize.y = 360;
            return 0;
        }
        case WM_SIZE:
            if (app && app->rt) {
                app->rt->Resize(D2D1::SizeU(std::max<UINT>(1, LOWORD(lp)), std::max<UINT>(1, HIWORD(lp))));
            }
            ::InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        case WM_PAINT: {
            PAINTSTRUCT ps {};
            ::BeginPaint(hwnd, &ps);
            if (app) app->render();
            ::EndPaint(hwnd, &ps);
            return 0;
        }
        case WM_ERASEBKGND:
            return 1;
        case WM_APP_FRAME_READY:
        case WM_APP_STATUS:
        case WM_APP_TOAST:
        case WM_APP_PRESETS:
            ::InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        case WM_APP_UPDATE_READY:
            if (app) {
                app->update_available = true;
                app->hud_visible = true;
                app->last_mouse_move = std::chrono::steady_clock::now();
                std::string ver;
                {
                    std::lock_guard<std::mutex> lock(app->ui_mu);
                    ver = app->update_info.latest_version;
                }
                app->set_toast("有新版 v" + ver + " 可更新", true);
                ::InvalidateRect(hwnd, nullptr, FALSE);
            }
            return 0;
        case WM_APP_UPDATE_DONE:
            ::DestroyWindow(hwnd);
            return 0;
        case WM_APP_SETUP_STATE:
            if (app) {
                bool open_now = false;
                {
                    std::lock_guard<std::mutex> lock(app->ui_mu);
                    open_now = app->setup_open;
                }
                if (open_now) {
                    app->hud_visible = true;
                    app->last_mouse_move = std::chrono::steady_clock::now();
                }
                ::InvalidateRect(hwnd, nullptr, FALSE);
            }
            return 0;
        case WM_APP_SETUP_RELOAD:
            if (app) {
                bool has_r = false, cfg_changed = false;
                FscConfig ncfg {};
                FscCloudAuth nauth {};
                std::string toast;
                {
                    std::lock_guard<std::mutex> lock(app->ui_mu);
                    if (app->pending_reload_flag) {
                        has_r = true;
                        cfg_changed = app->pending_reload_cfg_changed;
                        ncfg = app->pending_reload_cfg;
                        nauth = app->pending_reload_auth;
                        toast = app->pending_reload_toast;
                        app->pending_reload_flag = false;
                    }
                }
                if (has_r) {
                    if (cfg_changed) app->cfg = ncfg;
                    app->auth = nauth;
                    app->paths.config_load = app->paths.config_save;
                    app->paths.auth_load = app->paths.auth_save;
                    app->start_clients();
                    if (app->setup_srv) {
                        fsc_setup_update_snapshot(app->setup_srv, &app->cfg, &app->auth, app->ptz_available() ? 1 : 0);
                    }
                    if (!toast.empty()) app->set_toast(toast, true);
                    ::InvalidateRect(hwnd, nullptr, FALSE);
                }
            }
            return 0;
        case WM_TIMER:
            if (!app) break;
            if (wp == TIMER_UI_TICK) {
                auto elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - app->last_mouse_move).count();
                bool should_hide = (elapsed >= kHudFadeDelaySec) && !app->volume_open && !app->ptz_open && !app->setup_open;
                if (should_hide && app->hud_visible) {
                    app->hud_visible = false;
                    ::InvalidateRect(hwnd, nullptr, FALSE);
                } else {
                    std::lock_guard<std::mutex> lock(app->ui_mu);
                    if (!app->toast_msg.empty() && std::chrono::steady_clock::now() >= app->toast_until) {
                        app->toast_msg.clear();
                        ::InvalidateRect(hwnd, nullptr, FALSE);
                    }
                }
            } else if (wp == TIMER_PTZ_HOLD) {
                if (app->ptz_holding && app->ptz_available()) {
                    if (!app->ptz_repeat_fired) {
                        app->ptz_repeat_fired = true;
                        ::SetTimer(hwnd, TIMER_PTZ_HOLD, kPtzRepeatMs, nullptr);
                    }
                    fsc_ptz_move(app->ptz, app->ptz_cmd.c_str(), kPtzHoldAngle, app->ptz_label.c_str());
                } else {
                    ::KillTimer(hwnd, TIMER_PTZ_HOLD);
                }
            }
            return 0;
        case WM_MOUSEMOVE: {
            if (!app) break;
            int x = GET_X_LPARAM(lp);
            int y = GET_Y_LPARAM(lp);
            if (x != app->last_mouse_pt.x || y != app->last_mouse_pt.y) {
                app->last_mouse_pt = {x, y};
                app->last_mouse_move = std::chrono::steady_clock::now();
                app->hud_visible = true;
            }
            if (app->dragging_vol) {
                app->update_vol_from_y(static_cast<float>(y));
                return 0;
            }
            HitId hit = app->hit_test(static_cast<float>(x), static_cast<float>(y));
            if (hit != app->hover_id) {
                app->hover_id = hit;
                ::InvalidateRect(hwnd, nullptr, FALSE);
            }
            return 0;
        }
        case WM_LBUTTONDOWN: {
            if (!app) break;
            app->last_mouse_move = std::chrono::steady_clock::now();
            app->hud_visible = true;
            float x = static_cast<float>(GET_X_LPARAM(lp));
            float y = static_cast<float>(GET_Y_LPARAM(lp));
            HitId hit = app->hit_test(x, y);
            app->pressed_id = hit;

            if (hit == HitId::VolTrack) {
                app->dragging_vol = true;
                ::SetCapture(hwnd);
                app->update_vol_from_y(y);
                return 0;
            }
            if (AppState::is_ptz_dir(hit)) {
                ::SetCapture(hwnd);
                if (hit == HitId::PtzUp) app->begin_ptz_hold("up", "UP");
                else if (hit == HitId::PtzDown) app->begin_ptz_hold("down", "DOWN");
                else if (hit == HitId::PtzLeft) app->begin_ptz_hold("left", "LEFT");
                else if (hit == HitId::PtzRight) app->begin_ptz_hold("right", "RIGHT");
                ::InvalidateRect(hwnd, nullptr, FALSE);
                return 0;
            }
            // Close volume popover when clicking outside it and outside speaker button.
            if (app->volume_open && hit != HitId::Speaker &&
                hit != HitId::VolPlus && hit != HitId::VolMinus && hit != HitId::VolMute && hit != HitId::VolTrack) {
                bool inside_pop = (x >= app->vol_popover_rect.left && x <= app->vol_popover_rect.right &&
                                   y >= app->vol_popover_rect.top && y <= app->vol_popover_rect.bottom);
                if (!inside_pop) app->volume_open = false;
            }
            ::InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }
        case WM_LBUTTONUP: {
            if (!app) break;
            float x = static_cast<float>(GET_X_LPARAM(lp));
            float y = static_cast<float>(GET_Y_LPARAM(lp));
            HitId hit = app->hit_test(x, y);
            HitId prev = app->pressed_id;
            app->pressed_id = HitId::None;

            if (app->dragging_vol) {
                app->dragging_vol = false;
                ::ReleaseCapture();
                save_ui_prefs(app->paths.prefs_save, app->volume, app->muted);
                return 0;
            }
            if (app->ptz_holding) {
                ::ReleaseCapture();
                app->cancel_ptz_hold(true);
                ::InvalidateRect(hwnd, nullptr, FALSE);
                return 0;
            }
            if (hit == prev && hit != HitId::None) {
                switch (hit) {
                    case HitId::Update: app->prompt_and_install_update(); break;
                    case HitId::Pin: app->toggle_always_on_top(); break;
                    case HitId::Account: app->toggle_setup_portal(); break;
                    case HitId::SetupOpenBrowser: app->open_setup_in_browser(); break;
                    case HitId::SetupClose:
                        if (app->setup_srv) fsc_setup_stop(app->setup_srv);
                        break;
                    case HitId::Speaker: app->volume_open = !app->volume_open; break;
                    case HitId::PtzToggle: app->ptz_open = !app->ptz_open; break;
                    case HitId::Fullscreen: app->toggle_fullscreen(); break;
                    case HitId::VolPlus: app->set_volume(app->volume + 10, true); break;
                    case HitId::VolMinus: app->set_volume(app->volume - 10, true); break;
                    case HitId::VolMute: app->toggle_mute(); break;
                    case HitId::PtzHome:
                        if (app->ptz_available()) fsc_ptz_move(app->ptz, "home", 0, "HOME");
                        break;
                    case HitId::PtzP1:
                        if (app->ptz_available()) fsc_ptz_go_preset(app->ptz, 1);
                        break;
                    case HitId::PtzP2:
                        if (app->ptz_available()) fsc_ptz_go_preset(app->ptz, 2);
                        break;
                    default: break;
                }
            }
            ::InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }
        case WM_CAPTURECHANGED:
            if (app) {
                if (app->dragging_vol) {
                    app->dragging_vol = false;
                    save_ui_prefs(app->paths.prefs_save, app->volume, app->muted);
                }
                if (app->ptz_holding) {
                    app->cancel_ptz_hold(false);
                }
            }
            return 0;
        case WM_KEYDOWN: {
            if (!app) break;
            if (wp == 'F' || wp == VK_F11) {
                app->toggle_fullscreen();
            } else if (wp == VK_ESCAPE) {
                if (app->volume_open) { app->volume_open = false; ::InvalidateRect(hwnd, nullptr, FALSE); }
                else if (app->ptz_open) { app->ptz_open = false; ::InvalidateRect(hwnd, nullptr, FALSE); }
                else if (app->fullscreen) app->toggle_fullscreen();
            } else if (wp == 'T') {
                app->toggle_always_on_top();
            } else if (wp == 'M') {
                app->toggle_mute();
                ::InvalidateRect(hwnd, nullptr, FALSE);
            } else if (wp == VK_UP) {
                app->set_volume(app->volume + 5, true);
                ::InvalidateRect(hwnd, nullptr, FALSE);
            } else if (wp == VK_DOWN) {
                app->set_volume(app->volume - 5, true);
                ::InvalidateRect(hwnd, nullptr, FALSE);
            } else if (wp == 'Q') {
                ::DestroyWindow(hwnd);
            }
            return 0;
        }
        case WM_SYSKEYDOWN:
            if (app && wp == VK_RETURN) {
                app->toggle_fullscreen();
                return 0;
            }
            break;
        case WM_DESTROY:
            ::KillTimer(hwnd, TIMER_UI_TICK);
            ::KillTimer(hwnd, TIMER_PTZ_HOLD);
            if (app) {
                app->closing.store(true);
                if (app->setup_srv) {
                    fsc_setup_destroy(app->setup_srv);
                    app->setup_srv = nullptr;
                }
                app->stop_clients();
                if (app->decoder) app->decoder->stop();
                app->audio.close();
                app->cleanup_d2d();
            }
            ::PostQuitMessage(0);
            return 0;
    }
    return ::DefWindowProcW(hwnd, msg, wp, lp);
}

} // namespace

int WINAPI wWinMain(HINSTANCE hInst, HINSTANCE, PWSTR, int nCmdShow) {
    INITCOMMONCONTROLSEX icc {sizeof(icc), ICC_STANDARD_CLASSES};
    ::InitCommonControlsEx(&icc);
    fsc_global_init();

    AppState app;
    app.paths = resolve_paths();
    load_ui_prefs(app.paths.prefs_save, app.volume, app.muted);

    // Load saved config/auth (leave empty if missing so first-run opens login dialog).
    std::memset(&app.cfg, 0, sizeof(app.cfg));
    std::memset(&app.auth, 0, sizeof(app.auth));
    if (file_exists_w(utf8_to_wide(app.paths.config_load))) {
        fsc_config_init_defaults(&app.cfg);
        fsc_load_config_file(app.paths.config_load.c_str(), &app.cfg);
        app.cfg.mode = 0; // Fixed 1080p
    }
    if (file_exists_w(utf8_to_wide(app.paths.auth_load))) {
        fsc_load_cloud_auth_file(app.paths.auth_load.c_str(), app.cfg.uid, &app.auth);
    }

    if (!app.init_d2d()) {
        ::MessageBoxW(nullptr, L"無法初始化 Direct2D / DirectWrite 繪圖引擎。", L"FreeSpotCam", MB_ICONERROR);
        fsc_global_cleanup();
        return 1;
    }

    WNDCLASSEXW wc {};
    wc.cbSize = sizeof(wc);
    wc.style = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc = main_wnd_proc;
    wc.hInstance = hInst;
    wc.hCursor = ::LoadCursorW(nullptr, IDC_ARROW);
    wc.hIcon = ::LoadIconW(hInst, MAKEINTRESOURCEW(IDI_APP_ICON));
    wc.hIconSm = static_cast<HICON>(::LoadImageW(hInst, MAKEINTRESOURCEW(IDI_APP_ICON), IMAGE_ICON, 16, 16, LR_DEFAULTCOLOR));
    wc.lpszClassName = L"FreeSpotCamMainWindow";
    ::RegisterClassExW(&wc);

    RECT wr {0, 0, 1280, 720};
    ::AdjustWindowRect(&wr, WS_OVERLAPPEDWINDOW, FALSE);
    int ww = wr.right - wr.left;
    int wh = wr.bottom - wr.top;
    RECT wa {};
    ::SystemParametersInfoW(SPI_GETWORKAREA, 0, &wa, 0);
    int wx = wa.left + ((wa.right - wa.left) - ww) / 2;
    int wy = wa.top + ((wa.bottom - wa.top) - wh) / 2;

    HWND hwnd = ::CreateWindowExW(
        0, L"FreeSpotCamMainWindow", L"FreeSpotCam — 1080p",
        WS_OVERLAPPEDWINDOW, wx, wy, ww, wh,
        nullptr, nullptr, hInst, &app);
    if (!hwnd) {
        app.cleanup_d2d();
        fsc_global_cleanup();
        return 1;
    }

    app.audio.open();
    app.audio.set_volume(app.volume, app.muted);
    app.decoder = std::make_unique<MfH264Decoder>(hwnd);
    app.decoder->start();

    ::ShowWindow(hwnd, nCmdShow);
    ::UpdateWindow(hwnd);

    app.start_clients();
    app.init_setup_portal();
    app.start_background_update_check();
    if (!app.configured) {
        ::PostMessageW(hwnd, WM_APP_STATUS, 0, 0);
        app.toggle_setup_portal();
    }

    MSG msg {};
    while (::GetMessageW(&msg, nullptr, 0, 0) > 0) {
        ::TranslateMessage(&msg);
        ::DispatchMessageW(&msg);
    }

    fsc_global_cleanup();
    return 0;
}
