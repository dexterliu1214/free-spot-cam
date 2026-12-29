#ifndef FREESPOTCAM_CORE_H
#define FREESPOTCAM_CORE_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#ifndef FSC_APP_VERSION
#define FSC_APP_VERSION "2.0.0"
#endif

#ifndef FSC_GITHUB_REPO
#define FSC_GITHUB_REPO "dexterliu1214/free-spot-cam"
#endif

typedef struct FscConfig {
    char uid[64];
    char sn[64];
    int channel;
    char ip[64];
    int port;
    int mode; /* 0 = 1080p main stream, 1 = 360p sub-stream */
} FscConfig;

typedef struct FscCloudAuth {
    char base_url[128];
    char email[128];
    char password[128];
    char uid[64];
    char cid[64];
    int enabled;
} FscCloudAuth;

typedef struct FscCameraInfo {
    char sn[64];
    char uid[64];
    char cid[64];
    char cname[128];
    int pt_enable;
    int alive;
} FscCameraInfo;

typedef enum FscStatus {
    FSC_STATUS_IDLE = 0,
    FSC_STATUS_DISCOVERING = 1,
    FSC_STATUS_CONNECTING = 2,
    FSC_STATUS_CONNECTED = 3,
    FSC_STATUS_ERROR = 4
} FscStatus;

typedef struct FscOwspCallbacks {
    void* user_data;
    void (*on_status)(void* user_data, FscStatus status, const char* host, int port, int mode, const char* msg);
    /* Annex-B H.264 frame (SPS Level already patched to <= 4.0 on keyframes). */
    void (*on_video_frame)(void* user_data, const uint8_t* data, size_t len, uint32_t timestamp_ms, int is_keyframe);
    /* Raw G.711 A-law audio frame (8000 Hz mono). */
    void (*on_audio_frame)(void* user_data, const uint8_t* data, size_t len, uint32_t timestamp_ms);
} FscOwspCallbacks;

typedef struct FscPtzCallbacks {
    void* user_data;
    void (*on_toast)(void* user_data, const char* message, int ok);
    void (*on_presets)(void* user_data, const char* preset1, const char* preset2);
} FscPtzCallbacks;

typedef struct FscOwspClient FscOwspClient;
typedef struct FscPtzClient FscPtzClient;

/* Global init/cleanup (SIGPIPE ignore, A-law LUT, libcurl global init). */
void fsc_global_init(void);
void fsc_global_cleanup(void);

/* Config & cloud auth loaders/savers (zero external JSON dependency). */
void fsc_config_init_defaults(FscConfig* cfg);
int fsc_load_config_file(const char* path, FscConfig* cfg);
int fsc_load_cloud_auth_file(const char* path, const char* fallback_uid, FscCloudAuth* auth);
int fsc_save_config_file(const char* path, const FscConfig* cfg);
int fsc_save_cloud_auth_file(const char* path, const FscCloudAuth* auth);
int fsc_detect_lan_ip(char* out_ip, size_t out_size);
void fsc_detect_lan_ip_diag(char* out_diag, size_t out_size);

/* Cloud login & camera list (libcurl). Returns 1 on success, 0 on failure. */
int fsc_cloud_login_and_list(const char* base_url,
                             const char* email,
                             const char* password,
                             FscCameraInfo* out_cams,
                             int max_cams,
                             int* out_count,
                             char* out_err,
                             size_t out_err_size);

/* ITU-T G.711 A-law <-> 16-bit signed linear PCM codecs. */
void fsc_alaw_decode(const uint8_t* src, int16_t* dst, size_t len);
uint8_t fsc_alaw_encode_sample(int16_t pcm);
void fsc_alaw_encode(const int16_t* src, uint8_t* dst, size_t len);

/* Direct LAN OWSP two-way audio (talkback) client. */
typedef struct FscTalkbackFormat {
    uint16_t result;
    uint16_t audio_fmt;
    uint16_t channels;
    uint32_t sample_rate;
    uint16_t bits_per_sample;
} FscTalkbackFormat;

typedef struct FscTalkbackClient FscTalkbackClient;

FscTalkbackClient* fsc_talkback_open(const FscConfig* cfg,
                                     FscTalkbackFormat* out_fmt,
                                     char* out_err,
                                     size_t out_err_size);
int fsc_talkback_send_audio(FscTalkbackClient* client,
                            const uint8_t* data,
                            size_t len,
                            uint32_t timestamp_ms);
int fsc_talkback_is_alive(const FscTalkbackClient* client);
void fsc_talkback_close(FscTalkbackClient* client);

/* Direct LAN OWSP streaming client. */
FscOwspClient* fsc_owsp_create(const FscConfig* cfg, const FscOwspCallbacks* cbs);
void fsc_owsp_start(FscOwspClient* client);
void fsc_owsp_stop(FscOwspClient* client);
void fsc_owsp_destroy(FscOwspClient* client);
void fsc_owsp_switch_mode(FscOwspClient* client, int mode);
void fsc_owsp_reconnect(FscOwspClient* client);
int fsc_owsp_get_mode(const FscOwspClient* client);
int fsc_owsp_is_connected(const FscOwspClient* client);

/* Async SpotCam Cloud PTZ client (libcurl). */
FscPtzClient* fsc_ptz_create(const FscCloudAuth* auth, const char* sn, const FscPtzCallbacks* cbs);
void fsc_ptz_start(FscPtzClient* client);
void fsc_ptz_stop(FscPtzClient* client);
void fsc_ptz_destroy(FscPtzClient* client);
int fsc_ptz_is_enabled(const FscPtzClient* client);
void fsc_ptz_move(FscPtzClient* client, const char* cmd, int angle, const char* label);
void fsc_ptz_stop_and_clear(FscPtzClient* client);
void fsc_ptz_go_preset(FscPtzClient* client, int index);
int fsc_ptz_self_test(const FscCloudAuth* auth, const char* sn);

/* GitHub Releases auto-update support. */
typedef struct FscUpdateInfo {
    int available;
    char current_version[32];
    char latest_version[32];
    char asset_name[128];
    char download_url[512];
    char html_url[256];
    char release_notes[512];
    char error[256];
} FscUpdateInfo;

typedef void (*FscDownloadProgressCb)(void* user_data, uint64_t downloaded, uint64_t total);

const char* fsc_app_version(void);
const char* fsc_github_repo(void);
int fsc_compare_versions(const char* a, const char* b);
int fsc_update_check(const char* repo,
                     const char* current_version,
                     const char* asset_name,
                     FscUpdateInfo* out_info);
int fsc_update_download(const char* url,
                        const char* dest_path,
                        FscDownloadProgressCb progress_cb,
                        void* user_data,
                        char* out_err,
                        size_t out_err_size);

/* Self-contained QR Code encoder (ISO/IEC 18004 Version 3-M, 29x29).
   out_modules must hold at least 29*29 = 841 bytes (1=dark, 0=light).
   Returns 1 on success, 0 on error. */
int fsc_qr_encode(const char* text, uint8_t* out_modules, size_t max_modules, int* out_size);

/* Cross-platform embedded Phone Web Setup Portal (POSIX + Winsock2). */
typedef struct FscSetupCallbacks {
    void* user_data;
    void (*on_reload)(void* user_data, int config_changed,
                      const FscConfig* new_cfg, const FscCloudAuth* new_auth,
                      const char* toast);
    void (*on_state_changed)(void* user_data, int running, const char* url);
} FscSetupCallbacks;

typedef struct FscSetupServer FscSetupServer;

FscSetupServer* fsc_setup_create(int base_port,
                                 const char* cfg_save_path,
                                 const char* auth_save_path,
                                 const FscSetupCallbacks* cbs);
void fsc_setup_update_snapshot(FscSetupServer* srv,
                               const FscConfig* cfg,
                               const FscCloudAuth* auth,
                               int ptz_enabled);
int fsc_setup_start(FscSetupServer* srv);
void fsc_setup_stop(FscSetupServer* srv);
void fsc_setup_destroy(FscSetupServer* srv);
int fsc_setup_is_running(const FscSetupServer* srv);
int fsc_setup_get_url(const FscSetupServer* srv, char* out_url, size_t out_size);

#ifdef __cplusplus
}
#endif

#endif /* FREESPOTCAM_CORE_H */
