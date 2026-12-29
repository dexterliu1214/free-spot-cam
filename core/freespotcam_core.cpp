#include "freespotcam_core.h"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>
#include <windows.h>
#include <winhttp.h>
#else
#include <arpa/inet.h>
#include <curl/curl.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/types.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <deque>
#include <fstream>
#include <map>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

namespace {

#ifdef _WIN32
using SockFd = SOCKET;
constexpr SockFd kInvalidSock = INVALID_SOCKET;
inline bool sock_is_valid(SockFd fd) { return fd != INVALID_SOCKET; }
inline void close_sock(SockFd fd) { ::closesocket(fd); }
inline void shutdown_sock(SockFd fd) { ::shutdown(fd, SD_BOTH); }
inline std::string last_sock_err() { return "WSA " + std::to_string(::WSAGetLastError()); }
std::atomic<int> g_wsa_refcount{0};
#else
using SockFd = int;
constexpr SockFd kInvalidSock = -1;
inline bool sock_is_valid(SockFd fd) { return fd >= 0; }
inline void close_sock(SockFd fd) { ::close(fd); }
inline void shutdown_sock(SockFd fd) { ::shutdown(fd, SHUT_RDWR); }
inline std::string last_sock_err() { return std::strerror(errno); }
#endif

constexpr uint16_t kDiscoveryPort = 1500;
constexpr uint16_t kDefaultTcpPort = 49000;
constexpr uint32_t kMaxBodyLen = 4 * 1024 * 1024;
constexpr double kKeepaliveIntervalSec = 10.0;
constexpr int kSocketRecvTimeoutSec = 15;
constexpr int kSocketSendTimeoutSec = 5;
constexpr int kConnectTimeoutMs = 5000;

int16_t g_alaw_table[256];
std::atomic<bool> g_alaw_ready{false};

void init_alaw_table() {
    if (g_alaw_ready.load()) return;
    for (int i = 0; i < 256; ++i) {
        uint8_t a = static_cast<uint8_t>(i ^ 0x55);
        int t = (a & 0x0F) << 4;
        int seg = (a & 0x70) >> 4;
        switch (seg) {
            case 0: t += 8; break;
            case 1: t += 0x108; break;
            default:
                t += 0x108;
                t <<= (seg - 1);
                break;
        }
        g_alaw_table[i] = (a & 0x80) ? static_cast<int16_t>(t) : static_cast<int16_t>(-t);
    }
    g_alaw_ready.store(true);
}

void log_core(const std::string& msg) {
    auto now = std::time(nullptr);
    struct tm tm_buf {};
#ifdef _WIN32
    localtime_s(&tm_buf, &now);
#else
    localtime_r(&now, &tm_buf);
#endif
    char ts[32];
    std::strftime(ts, sizeof(ts), "%Y-%m-%d %H:%M:%S", &tm_buf);
    std::fprintf(stderr, "[%s] %s\n", ts, msg.c_str());
    std::fflush(stderr);
}

void copy_cstr(char* dst, size_t dst_size, const std::string& src) {
    if (dst_size == 0) return;
    size_t n = std::min(dst_size - 1, src.size());
    std::memcpy(dst, src.data(), n);
    dst[n] = '\0';
}

std::string to_lower_ascii(std::string s) {
    for (char& c : s) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return s;
}

std::string json_escape(const std::string& s) {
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

bool json_find_value_pos(const std::string& json, const std::string& key, size_t& val_pos) {
    const std::string needle = "\"" + key + "\"";
    size_t pos = 0;
    while ((pos = json.find(needle, pos)) != std::string::npos) {
        size_t after = pos + needle.size();
        while (after < json.size() && std::isspace(static_cast<unsigned char>(json[after]))) {
            ++after;
        }
        if (after < json.size() && json[after] == ':') {
            ++after;
            while (after < json.size() && std::isspace(static_cast<unsigned char>(json[after]))) {
                ++after;
            }
            val_pos = after;
            return true;
        }
        pos = after;
    }
    return false;
}

void append_utf8(std::string& out, uint32_t cp) {
    if (cp <= 0x7F) {
        out.push_back(static_cast<char>(cp));
    } else if (cp <= 0x7FF) {
        out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else if (cp <= 0xFFFF) {
        out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else if (cp <= 0x10FFFF) {
        out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    }
}

bool json_get_string(const std::string& json, const std::string& key, std::string& out) {
    size_t pos = 0;
    if (!json_find_value_pos(json, key, pos)) return false;
    if (pos >= json.size() || json[pos] != '"') return false;
    ++pos;
    std::string result;
    while (pos < json.size()) {
        char c = json[pos++];
        if (c == '\\' && pos < json.size()) {
            char next = json[pos++];
            switch (next) {
                case '"': result.push_back('"'); break;
                case '\\': result.push_back('\\'); break;
                case '/': result.push_back('/'); break;
                case 'n': result.push_back('\n'); break;
                case 'r': result.push_back('\r'); break;
                case 't': result.push_back('\t'); break;
                case 'u':
                    if (pos + 4 <= json.size()) {
                        char hex[5] = {json[pos], json[pos + 1], json[pos + 2], json[pos + 3], '\0'};
                        char* end = nullptr;
                        unsigned long cp = std::strtoul(hex, &end, 16);
                        if (end == hex + 4) {
                            append_utf8(result, static_cast<uint32_t>(cp));
                            pos += 4;
                        }
                    }
                    break;
                default: result.push_back(next); break;
            }
        } else if (c == '"') {
            out = result;
            return true;
        } else {
            result.push_back(c);
        }
    }
    return false;
}

bool json_get_int(const std::string& json, const std::string& key, int& out) {
    size_t pos = 0;
    if (!json_find_value_pos(json, key, pos) || pos >= json.size()) return false;
    if (json[pos] == '"') {
        std::string s;
        if (json_get_string(json, key, s) && !s.empty()) {
            char* end = nullptr;
            long v = std::strtol(s.c_str(), &end, 10);
            if (end && *end == '\0') {
                out = static_cast<int>(v);
                return true;
            }
        }
        return false;
    }
    char* end = nullptr;
    long v = std::strtol(json.c_str() + pos, &end, 10);
    if (end != json.c_str() + pos) {
        out = static_cast<int>(v);
        return true;
    }
    return false;
}

std::vector<uint8_t> rc4_crypt(const std::string& key, const std::string& data) {
    uint8_t state[256];
    for (int i = 0; i < 256; ++i) state[i] = static_cast<uint8_t>(i);
    if (key.empty()) return {};
    int j = 0;
    for (int i = 0; i < 256; ++i) {
        j = (j + state[i] + static_cast<uint8_t>(key[i % key.size()])) & 0xFF;
        std::swap(state[i], state[j]);
    }
    std::vector<uint8_t> out(data.size());
    int i = 0;
    j = 0;
    for (size_t idx = 0; idx < data.size(); ++idx) {
        i = (i + 1) & 0xFF;
        j = (j + state[i]) & 0xFF;
        std::swap(state[i], state[j]);
        out[idx] = static_cast<uint8_t>(data[idx]) ^ state[(state[i] + state[j]) & 0xFF];
    }
    return out;
}

std::string base64_encode(const std::vector<uint8_t>& input) {
    static const char kTable[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve(((input.size() + 2) / 3) * 4);
    size_t i = 0;
    while (i < input.size()) {
        uint32_t a = input[i++];
        uint32_t b = (i < input.size()) ? input[i++] : 0;
        uint32_t c = (i < input.size()) ? input[i++] : 0;
        uint32_t triple = (a << 16) | (b << 8) | c;
        out.push_back(kTable[(triple >> 18) & 0x3F]);
        out.push_back(kTable[(triple >> 12) & 0x3F]);
        out.push_back(kTable[(triple >> 6) & 0x3F]);
        out.push_back(kTable[triple & 0x3F]);
    }
    size_t mod = input.size() % 3;
    if (mod == 1) {
        out[out.size() - 1] = '=';
        out[out.size() - 2] = '=';
    } else if (mod == 2) {
        out[out.size() - 1] = '=';
    }
    return out;
}

std::string derive_password(const std::string& sn, const std::string& uid) {
    return base64_encode(rc4_crypt(sn, uid));
}

inline void write_be32(uint8_t* p, uint32_t v) {
    p[0] = static_cast<uint8_t>((v >> 24) & 0xFF);
    p[1] = static_cast<uint8_t>((v >> 16) & 0xFF);
    p[2] = static_cast<uint8_t>((v >> 8) & 0xFF);
    p[3] = static_cast<uint8_t>(v & 0xFF);
}

inline void write_le32(uint8_t* p, uint32_t v) {
    p[0] = static_cast<uint8_t>(v & 0xFF);
    p[1] = static_cast<uint8_t>((v >> 8) & 0xFF);
    p[2] = static_cast<uint8_t>((v >> 16) & 0xFF);
    p[3] = static_cast<uint8_t>((v >> 24) & 0xFF);
}

inline void write_le16(uint8_t* p, uint16_t v) {
    p[0] = static_cast<uint8_t>(v & 0xFF);
    p[1] = static_cast<uint8_t>((v >> 8) & 0xFF);
}

inline uint32_t read_be32(const uint8_t* p) {
    return (static_cast<uint32_t>(p[0]) << 24) |
           (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8) |
           static_cast<uint32_t>(p[3]);
}

inline uint32_t read_le32(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

inline uint16_t read_le16(const uint8_t* p) {
    return static_cast<uint16_t>(p[0]) |
           (static_cast<uint16_t>(p[1]) << 8);
}

std::vector<uint8_t> build_login_packet(const std::string& passwd, int channel, int mode) {
    std::vector<uint8_t> buf(0x58, 0);
    write_be32(buf.data(), 0x54);
    write_le32(buf.data() + 4, 0);
    write_le16(buf.data() + 8, 0x0028);
    write_le16(buf.data() + 10, 4);
    write_le32(buf.data() + 12, 5);
    write_le16(buf.data() + 0x10, 0x0029);
    write_le16(buf.data() + 0x12, 0x44);
    buf[0x14] = 0;
    const char* user = "admin";
    std::memcpy(buf.data() + 0x15, user, std::strlen(user));
    size_t pw_len = std::min<size_t>(passwd.size(), 16);
    std::memcpy(buf.data() + 0x35, passwd.data(), pw_len);
    write_le32(buf.data() + 0x45, 0);
    if (channel >= 32) {
        write_le32(buf.data() + 0x49, 1u << (channel - 32));
        write_le32(buf.data() + 0x50, 0);
    } else {
        write_le32(buf.data() + 0x49, 0);
        write_le32(buf.data() + 0x50, 1u << channel);
    }
    buf[0x54] = static_cast<uint8_t>(mode & 0xFF);
    buf[0x55] = 2;
    return buf;
}

std::vector<uint8_t> build_keepalive_packet(int channel) {
    std::vector<uint8_t> buf(16, 0);
    write_be32(buf.data(), 0x0C);
    write_le32(buf.data() + 4, 0);
    write_le16(buf.data() + 8, 0x0031);
    write_le16(buf.data() + 10, 4);
    buf[12] = static_cast<uint8_t>(channel & 0xFF);
    return buf;
}

std::vector<uint8_t> build_talk_cmd_packet(uint8_t cmd) {
    std::vector<uint8_t> buf(20, 0);
    write_be32(buf.data(), 16);
    write_le32(buf.data() + 4, 0);
    write_le16(buf.data() + 8, 0x014B);
    write_le16(buf.data() + 10, 8);
    buf[16] = cmd; // byte offset 4 within 8-byte payload (1=start, 2=stop)
    return buf;
}

uint8_t encode_alaw_sample_impl(int16_t pcm) {
    int sample = static_cast<int>(pcm);
    int mask = 0xD5;
    if (sample < 0) {
        sample = -sample;
        mask = 0x55;
    }
    if (sample > 32635) sample = 32635;

    int exponent = 7;
    int exp_mask = 0x4000;
    while (exponent > 0 && (sample & exp_mask) == 0) {
        --exponent;
        exp_mask >>= 1;
    }
    int mantissa = (sample >> ((exponent == 0) ? 4 : (exponent + 3))) & 0x0F;
    return static_cast<uint8_t>(((exponent << 4) | mantissa) ^ mask);
}

bool send_all(SockFd fd, const uint8_t* data, size_t len) {
    int flags = 0;
#ifdef MSG_NOSIGNAL
    flags = MSG_NOSIGNAL;
#endif
    size_t sent = 0;
    while (sent < len) {
#ifdef _WIN32
        int chunk = static_cast<int>(std::min<size_t>(len - sent, 1u << 20));
        int n = ::send(fd, reinterpret_cast<const char*>(data + sent), chunk, flags);
        if (n == SOCKET_ERROR) {
            if (::WSAGetLastError() == WSAEINTR) continue;
            return false;
        }
#else
        ssize_t n = ::send(fd, data + sent, len - sent, flags);
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
#endif
        if (n == 0) return false;
        sent += static_cast<size_t>(n);
    }
    return true;
}

bool recv_exact(SockFd fd, uint8_t* dst, size_t len) {
    size_t got = 0;
    while (got < len) {
#ifdef _WIN32
        int chunk = static_cast<int>(std::min<size_t>(len - got, 1u << 20));
        int n = ::recv(fd, reinterpret_cast<char*>(dst + got), chunk, 0);
        if (n == SOCKET_ERROR) {
            if (::WSAGetLastError() == WSAEINTR) continue;
            return false;
        }
#else
        ssize_t n = ::recv(fd, dst + got, len - got, 0);
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
#endif
        if (n == 0) return false;
        got += static_cast<size_t>(n);
    }
    return true;
}

bool discover_camera(const std::string& sn, std::string& out_ip, int& out_port, double timeout_sec = 3.0) {
    const std::string target_gid = to_lower_ascii(sn);
    SockFd fd = ::socket(AF_INET, SOCK_DGRAM, 0);
    if (!sock_is_valid(fd)) return false;

    int broadcast = 1;
#ifdef _WIN32
    ::setsockopt(fd, SOL_SOCKET, SO_BROADCAST, reinterpret_cast<const char*>(&broadcast), sizeof(broadcast));
#else
    ::setsockopt(fd, SOL_SOCKET, SO_BROADCAST, &broadcast, sizeof(broadcast));
#endif

    struct sockaddr_in bind_addr {};
    bind_addr.sin_family = AF_INET;
    bind_addr.sin_addr.s_addr = htonl(INADDR_ANY);
    bind_addr.sin_port = 0;
    ::bind(fd, reinterpret_cast<struct sockaddr*>(&bind_addr), sizeof(bind_addr));

    std::vector<in_addr> iface_addrs;
    std::vector<in_addr> bcast_addrs;

#ifdef _WIN32
    ULONG buf_len = 16 * 1024;
    std::vector<uint8_t> adapt_buf(buf_len);
    auto* addrs = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(adapt_buf.data());
    ULONG ret = ::GetAdaptersAddresses(
        AF_INET,
        GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER,
        nullptr, addrs, &buf_len);
    if (ret == ERROR_BUFFER_OVERFLOW) {
        adapt_buf.resize(buf_len);
        addrs = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(adapt_buf.data());
        ret = ::GetAdaptersAddresses(
            AF_INET,
            GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER,
            nullptr, addrs, &buf_len);
    }
    if (ret == NO_ERROR) {
        for (auto* aa = addrs; aa != nullptr; aa = aa->Next) {
            if (aa->OperStatus != IfOperStatusUp) continue;
            if (aa->IfType == IF_TYPE_SOFTWARE_LOOPBACK) continue;
            for (auto* ua = aa->FirstUnicastAddress; ua != nullptr; ua = ua->Next) {
                if (!ua->Address.lpSockaddr || ua->Address.lpSockaddr->sa_family != AF_INET) continue;
                auto* sin = reinterpret_cast<struct sockaddr_in*>(ua->Address.lpSockaddr);
                iface_addrs.push_back(sin->sin_addr);
                ULONG mask_val = 0;
                if (::ConvertLengthToIpv4Mask(ua->OnLinkPrefixLength, &mask_val) == NO_ERROR && mask_val != 0) {
                    in_addr ba {};
                    ba.s_addr = (sin->sin_addr.s_addr & mask_val) | (~mask_val);
                    if (ba.s_addr != 0) bcast_addrs.push_back(ba);
                }
            }
        }
    }
#else
    struct ifaddrs* ifa = nullptr;
    if (::getifaddrs(&ifa) == 0) {
        for (struct ifaddrs* p = ifa; p != nullptr; p = p->ifa_next) {
            if (!p->ifa_addr || p->ifa_addr->sa_family != AF_INET) continue;
            if ((p->ifa_flags & IFF_UP) == 0) continue;
            if ((p->ifa_flags & IFF_LOOPBACK) != 0) continue;
            auto* sin = reinterpret_cast<struct sockaddr_in*>(p->ifa_addr);
            iface_addrs.push_back(sin->sin_addr);
            if ((p->ifa_flags & IFF_BROADCAST) != 0 && p->ifa_broadaddr &&
                p->ifa_broadaddr->sa_family == AF_INET) {
                auto* bsin = reinterpret_cast<struct sockaddr_in*>(p->ifa_broadaddr);
                if (bsin->sin_addr.s_addr != 0) {
                    bcast_addrs.push_back(bsin->sin_addr);
                }
            }
        }
        ::freeifaddrs(ifa);
    }
#endif

    auto send_probes = [&]() {
        std::vector<std::string> gids;
        if (!target_gid.empty()) gids.push_back(target_gid);
        gids.push_back("");

        in_addr global_bcast {};
        ::inet_pton(AF_INET, "255.255.255.255", &global_bcast);
        in_addr mcast_addr {};
        ::inet_pton(AF_INET, "235.10.10.10", &mcast_addr);

        for (const auto& gid : gids) {
            uint8_t pkt[36] {};
            write_le16(pkt, 0xA007);
            write_le16(pkt + 2, 0x0020);
            size_t gl = std::min<size_t>(gid.size(), 32);
            std::memcpy(pkt + 4, gid.data(), gl);

            for (const auto& ba : bcast_addrs) {
                struct sockaddr_in dst {};
                dst.sin_family = AF_INET;
                dst.sin_port = htons(kDiscoveryPort);
                dst.sin_addr = ba;
                ::sendto(fd, reinterpret_cast<const char*>(pkt), sizeof(pkt), 0,
                         reinterpret_cast<struct sockaddr*>(&dst), sizeof(dst));
            }
            {
                struct sockaddr_in dst {};
                dst.sin_family = AF_INET;
                dst.sin_port = htons(kDiscoveryPort);
                dst.sin_addr = global_bcast;
                ::sendto(fd, reinterpret_cast<const char*>(pkt), sizeof(pkt), 0,
                         reinterpret_cast<struct sockaddr*>(&dst), sizeof(dst));
            }
            if (iface_addrs.empty()) {
                struct sockaddr_in dst {};
                dst.sin_family = AF_INET;
                dst.sin_port = htons(kDiscoveryPort);
                dst.sin_addr = mcast_addr;
                ::sendto(fd, reinterpret_cast<const char*>(pkt), sizeof(pkt), 0,
                         reinterpret_cast<struct sockaddr*>(&dst), sizeof(dst));
            } else {
                for (const auto& ia : iface_addrs) {
#ifdef _WIN32
                    ::setsockopt(fd, IPPROTO_IP, IP_MULTICAST_IF,
                                 reinterpret_cast<const char*>(&ia), sizeof(ia));
#else
                    ::setsockopt(fd, IPPROTO_IP, IP_MULTICAST_IF, &ia, sizeof(ia));
#endif
                    struct sockaddr_in dst {};
                    dst.sin_family = AF_INET;
                    dst.sin_port = htons(kDiscoveryPort);
                    dst.sin_addr = mcast_addr;
                    ::sendto(fd, reinterpret_cast<const char*>(pkt), sizeof(pkt), 0,
                             reinterpret_cast<struct sockaddr*>(&dst), sizeof(dst));
                }
            }
        }
    };

    auto start = std::chrono::steady_clock::now();
    auto last_probe = start - std::chrono::seconds(10);
    bool found = false;

    while (!found) {
        auto now = std::chrono::steady_clock::now();
        double elapsed = std::chrono::duration<double>(now - start).count();
        if (elapsed >= timeout_sec) break;

        if (std::chrono::duration<double>(now - last_probe).count() >= 0.8) {
            send_probes();
            last_probe = now;
        }

        int wait_ms = static_cast<int>(std::min(0.25, timeout_sec - elapsed) * 1000.0);
        if (wait_ms < 20) wait_ms = 20;

#ifdef _WIN32
        WSAPOLLFD pfd {};
        pfd.fd = fd;
        pfd.events = POLLRDNORM;
        int pr = ::WSAPoll(&pfd, 1, wait_ms);
        if (pr <= 0 || (pfd.revents & POLLRDNORM) == 0) continue;
#else
        struct pollfd pfd {};
        pfd.fd = fd;
        pfd.events = POLLIN;
        int pr = ::poll(&pfd, 1, wait_ms);
        if (pr <= 0 || (pfd.revents & POLLIN) == 0) continue;
#endif

        uint8_t buf[1024];
        struct sockaddr_in src {};
        socklen_t srclen = sizeof(src);
        auto n = ::recvfrom(fd, reinterpret_cast<char*>(buf), sizeof(buf), 0,
                            reinterpret_cast<struct sockaddr*>(&src), &srclen);
        if (n < 40) continue;

        uint16_t cmd = read_le16(buf);
        uint16_t plen = read_le16(buf + 2);
        if (cmd != 0xA008 || plen < 36) continue;

        char gid_raw[33] {};
        std::memcpy(gid_raw, buf + 4, 32);
        gid_raw[32] = '\0';
        std::string dev_gid = to_lower_ascii(std::string(gid_raw));
        if (!target_gid.empty() && !dev_gid.empty() && dev_gid != target_gid) continue;

        uint16_t tcp_port = read_le16(buf + 38);
        char src_ip[INET_ADDRSTRLEN] {};
        ::inet_ntop(AF_INET, &src.sin_addr, src_ip, sizeof(src_ip));
        std::string cam_ip = src_ip;

        if (n > 40) {
            size_t ip_max = std::min<size_t>(static_cast<size_t>(n - 40), 32);
            char ip_buf[33] {};
            std::memcpy(ip_buf, buf + 40, ip_max);
            ip_buf[ip_max] = '\0';
            struct in_addr test_addr {};
            if (::inet_pton(AF_INET, ip_buf, &test_addr) == 1) {
                cam_ip = ip_buf;
            }
        }

        out_ip = cam_ip;
        out_port = (tcp_port > 0) ? static_cast<int>(tcp_port) : static_cast<int>(kDefaultTcpPort);
        found = true;
    }

    close_sock(fd);
    return found;
}

SockFd connect_tcp_with_timeout(const std::string& ip, int port, int timeout_ms) {
    SockFd fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (!sock_is_valid(fd)) return kInvalidSock;

    struct sockaddr_in addr {};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(static_cast<uint16_t>(port));
    if (::inet_pton(AF_INET, ip.c_str(), &addr.sin_addr) != 1) {
        close_sock(fd);
        return kInvalidSock;
    }

#ifdef _WIN32
    u_long nonblock = 1;
    ::ioctlsocket(fd, FIONBIO, &nonblock);
    int rc = ::connect(fd, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr));
    if (rc == SOCKET_ERROR) {
        int err = ::WSAGetLastError();
        if (err != WSAEWOULDBLOCK && err != WSAEINPROGRESS) {
            close_sock(fd);
            return kInvalidSock;
        }
        WSAPOLLFD pfd {};
        pfd.fd = fd;
        pfd.events = POLLWRNORM;
        int pr = ::WSAPoll(&pfd, 1, timeout_ms);
        if (pr <= 0 || (pfd.revents & (POLLERR | POLLHUP))) {
            close_sock(fd);
            return kInvalidSock;
        }
        int so_err = 0;
        int len = sizeof(so_err);
        if (::getsockopt(fd, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&so_err), &len) == SOCKET_ERROR ||
            so_err != 0) {
            close_sock(fd);
            return kInvalidSock;
        }
    }
    nonblock = 0;
    ::ioctlsocket(fd, FIONBIO, &nonblock);

    int one = 1;
    ::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&one), sizeof(one));
    ::setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, reinterpret_cast<const char*>(&one), sizeof(one));

    DWORD rcv_to = static_cast<DWORD>(kSocketRecvTimeoutSec * 1000);
    ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&rcv_to), sizeof(rcv_to));

    DWORD snd_to = static_cast<DWORD>(kSocketSendTimeoutSec * 1000);
    ::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&snd_to), sizeof(snd_to));
#else
    int flags = ::fcntl(fd, F_GETFL, 0);
    ::fcntl(fd, F_SETFL, flags | O_NONBLOCK);

    int rc = ::connect(fd, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr));
    if (rc < 0) {
        if (errno != EINPROGRESS) {
            close_sock(fd);
            return kInvalidSock;
        }
        struct pollfd pfd {};
        pfd.fd = fd;
        pfd.events = POLLOUT;
        int pr = ::poll(&pfd, 1, timeout_ms);
        if (pr <= 0) {
            close_sock(fd);
            return kInvalidSock;
        }
        int so_err = 0;
        socklen_t len = sizeof(so_err);
        if (::getsockopt(fd, SOL_SOCKET, SO_ERROR, &so_err, &len) < 0 || so_err != 0) {
            close_sock(fd);
            return kInvalidSock;
        }
    }

    ::fcntl(fd, F_SETFL, flags);

    int one = 1;
    ::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    ::setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &one, sizeof(one));
#ifdef SO_NOSIGPIPE
    ::setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif

    struct timeval rcv_to {};
    rcv_to.tv_sec = kSocketRecvTimeoutSec;
    rcv_to.tv_usec = 0;
    ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &rcv_to, sizeof(rcv_to));

    struct timeval snd_to {};
    snd_to.tv_sec = kSocketSendTimeoutSec;
    snd_to.tv_usec = 0;
    ::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &snd_to, sizeof(snd_to));
#endif

    return fd;
}

// Patch Annex-B SPS level byte (5.1 -> 4.0) so hardware decoders (e.g. Pi 3 h264_v4l2m2m) accept the stream.
void patch_annexb_sps_level(uint8_t* data, size_t len) {
    size_t i = 0;
    while (i + 4 < len) {
        size_t sc_len = 0;
        if (data[i] == 0 && data[i + 1] == 0) {
            if (data[i + 2] == 1) {
                sc_len = 3;
            } else if (i + 4 < len && data[i + 2] == 0 && data[i + 3] == 1) {
                sc_len = 4;
            }
        }
        if (sc_len == 0) {
            ++i;
            continue;
        }
        size_t nal_start = i + sc_len;
        if (nal_start + 4 <= len) {
            uint8_t nal_type = data[nal_start] & 0x1F;
            if (nal_type == 7 && data[nal_start + 3] > 0x28) {
                data[nal_start + 3] = 0x28;
            }
        }
        i = nal_start + 1;
    }
}

} // namespace

// MARK: - FscOwspClient

struct FscOwspClient {
    FscConfig cfg {};
    FscOwspCallbacks cbs {};
    std::atomic<bool> stop_flag{false};
    std::atomic<bool> connected{false};
    std::atomic<int> mode{0};
    std::atomic<uint64_t> reconnect_epoch{0};

    std::mutex sock_mu;
    SockFd active_sock = kInvalidSock;
    std::thread worker;

    void set_sock(SockFd fd) {
        std::lock_guard<std::mutex> lock(sock_mu);
        active_sock = fd;
    }

    void kick_sock() {
        std::lock_guard<std::mutex> lock(sock_mu);
        if (sock_is_valid(active_sock)) {
            shutdown_sock(active_sock);
        }
    }

    void emit_status(FscStatus status, const std::string& host, int port, int cur_mode, const std::string& msg) {
        if (cbs.on_status) {
            cbs.on_status(cbs.user_data, status, host.c_str(), port, cur_mode, msg.c_str());
        }
    }

    void wait_interruptible(uint64_t expected_epoch, int ms) {
        int elapsed = 0;
        while (elapsed < ms && !stop_flag.load() && reconnect_epoch.load() == expected_epoch) {
            int step = std::min(50, ms - elapsed);
            std::this_thread::sleep_for(std::chrono::milliseconds(step));
            elapsed += step;
        }
    }

    void run() {
        const std::string sn(cfg.sn);
        const std::string uid(cfg.uid);
        if (sn.empty() || uid.empty()) {
            emit_status(FSC_STATUS_IDLE, "", 0, mode.load(), "Not configured");
            return;
        }
        const std::string fixed_ip(cfg.ip);
        const int fixed_port = (cfg.port > 0) ? cfg.port : static_cast<int>(kDefaultTcpPort);
        const std::string passwd = derive_password(sn, uid);
        const std::vector<uint8_t> keepalive = build_keepalive_packet(cfg.channel);
        static const int kBackoffMs[] = {2000, 5000, 10000};

        std::string cached_ip = fixed_ip;
        int cached_port = fixed_port;
        int fail_count = 0;
        std::vector<uint8_t> body_buf;

        while (!stop_flag.load()) {
            const uint64_t epoch = reconnect_epoch.load();
            const int cur_mode = mode.load();

            std::string cam_ip = cached_ip;
            int cam_port = cached_port;

            if (cam_ip.empty()) {
                emit_status(FSC_STATUS_DISCOVERING, "", 0, cur_mode, "Discovering...");
                log_core("Discovering SpotCam " + sn + " on LAN (UDP 1500)...");
                if (!discover_camera(sn, cam_ip, cam_port, 3.0)) {
                    ++fail_count;
                    int delay = kBackoffMs[std::min(fail_count - 1, 2)];
                    emit_status(FSC_STATUS_ERROR, "", 0, cur_mode, "Camera not found");
                    log_core("Camera not found via LAN discovery; retrying in " + std::to_string(delay / 1000) + "s...");
                    wait_interruptible(epoch, delay);
                    continue;
                }
                cached_ip = cam_ip;
                cached_port = cam_port;
                log_core("Discovered camera " + sn + " at " + cam_ip + ":" + std::to_string(cam_port));
            }

            emit_status(FSC_STATUS_CONNECTING, cam_ip, cam_port, cur_mode, "Connecting...");
            log_core("Connecting to " + cam_ip + ":" + std::to_string(cam_port) +
                     " (mode=" + std::to_string(cur_mode) + ", ch=" + std::to_string(cfg.channel) + ")...");

            SockFd fd = connect_tcp_with_timeout(cam_ip, cam_port, kConnectTimeoutMs);
            if (!sock_is_valid(fd)) {
                if (fixed_ip.empty()) cached_ip.clear();
                ++fail_count;
                int delay = kBackoffMs[std::min(fail_count - 1, 2)];
                emit_status(FSC_STATUS_ERROR, cam_ip, cam_port, cur_mode, "Connect failed");
                log_core("TCP connect failed (" + last_sock_err() +
                         "); retrying in " + std::to_string(delay / 1000) + "s...");
                wait_interruptible(epoch, delay);
                continue;
            }

            set_sock(fd);
            bool ok = true;
            bool logged_in = false;
            uint32_t last_video_ts = 0;
            uint32_t last_audio_ts = 0;

            auto login_pkt = build_login_packet(passwd, cfg.channel, cur_mode);
            if (!send_all(fd, login_pkt.data(), login_pkt.size())) {
                log_core("Failed to send OWSP login packet");
                ok = false;
            }

            auto last_keepalive = std::chrono::steady_clock::now();
            uint8_t hdr[8];

            while (ok && !stop_flag.load() && reconnect_epoch.load() == epoch) {
                auto now = std::chrono::steady_clock::now();
                if (std::chrono::duration<double>(now - last_keepalive).count() >= kKeepaliveIntervalSec) {
                    if (!send_all(fd, keepalive.data(), keepalive.size())) {
                        log_core("Keepalive send failed");
                        break;
                    }
                    last_keepalive = now;
                }

                if (!recv_exact(fd, hdr, sizeof(hdr))) {
                    if (!stop_flag.load() && reconnect_epoch.load() == epoch) {
                        log_core("Camera TCP read closed/timed out");
                    }
                    break;
                }

                uint32_t pkt_len = read_be32(hdr);
                if (pkt_len < 4 || pkt_len > kMaxBodyLen) {
                    log_core("Invalid OWSP packet length: " + std::to_string(pkt_len));
                    break;
                }

                size_t body_len = pkt_len - 4;
                body_buf.resize(body_len);
                if (!recv_exact(fd, body_buf.data(), body_len)) {
                    if (!stop_flag.load() && reconnect_epoch.load() == epoch) {
                        log_core("Camera TCP body read interrupted");
                    }
                    break;
                }

                size_t pos = 0;
                while (pos + 4 <= body_len) {
                    uint16_t tlv_type = read_le16(body_buf.data() + pos);
                    uint16_t tlv_len = read_le16(body_buf.data() + pos + 2);
                    pos += 4;

                    uint8_t* val_ptr = body_buf.data() + pos;
                    size_t val_len = tlv_len;

                    if (tlv_type == 0x0064 || tlv_type == 0x0065) {
                        // OWSP tlv_len is uint16 and wraps mod 65536 for >64 KB 1080p I-frames.
                        val_len = body_len - pos;
                        pos = body_len;
                    } else {
                        if (pos + tlv_len > body_len) break;
                        pos += tlv_len;
                    }

                    if (tlv_type == 0x002A) {
                        if (val_len >= 2) {
                            uint16_t result = read_le16(val_ptr);
                            if (result != 1) {
                                log_core("Camera login failed with code " + std::to_string(result));
                                emit_status(FSC_STATUS_ERROR, cam_ip, cam_port, cur_mode, "Login failed");
                                ok = false;
                                break;
                            }
                            logged_in = true;
                            fail_count = 0;
                            connected.store(true);
                            emit_status(FSC_STATUS_CONNECTED, cam_ip, cam_port, cur_mode, "Live");
                            log_core("Direct OWSP login OK (" + cam_ip + ":" + std::to_string(cam_port) +
                                     ", mode=" + std::to_string(cur_mode) + ")");
                        }
                    } else if (tlv_type == 0x0063) {
                        if (val_len >= 12) last_video_ts = read_le32(val_ptr + 8);
                    } else if (tlv_type == 0x0064) {
                        if (!logged_in) {
                            logged_in = true;
                            fail_count = 0;
                            connected.store(true);
                            emit_status(FSC_STATUS_CONNECTED, cam_ip, cam_port, cur_mode, "Live");
                        }
                        patch_annexb_sps_level(val_ptr, val_len);
                        if (cbs.on_video_frame) {
                            cbs.on_video_frame(cbs.user_data, val_ptr, val_len, last_video_ts, 1);
                        }
                    } else if (tlv_type == 0x0065) {
                        if (cbs.on_video_frame) {
                            cbs.on_video_frame(cbs.user_data, val_ptr, val_len, last_video_ts, 0);
                        }
                    } else if (tlv_type == 0x0061) {
                        if (val_len >= 8) last_audio_ts = read_le32(val_ptr + 4);
                    } else if (tlv_type == 0x0062) {
                        if (cbs.on_audio_frame) {
                            cbs.on_audio_frame(cbs.user_data, val_ptr, val_len, last_audio_ts);
                        }
                    }
                }
            }

            connected.store(false);
            set_sock(kInvalidSock);
            close_sock(fd);

            if (stop_flag.load()) break;
            if (reconnect_epoch.load() != epoch) {
                fail_count = 0;
                continue;
            }
            ++fail_count;
            int delay = kBackoffMs[std::min(fail_count - 1, 2)];
            emit_status(FSC_STATUS_ERROR, cam_ip, cam_port, cur_mode, "Reconnecting...");
            log_core("Reconnecting in " + std::to_string(delay / 1000) + "s...");
            wait_interruptible(epoch, delay);
        }
        emit_status(FSC_STATUS_IDLE, "", 0, mode.load(), "Idle");
    }
};

#ifdef _WIN32
static std::wstring utf8_to_wide(const std::string& s) {
    if (s.empty()) return L"";
    int n = ::MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (n <= 0) return L"";
    std::wstring w(static_cast<size_t>(n), L'\0');
    ::MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), &w[0], n);
    return w;
}

static std::string wide_to_utf8(const std::wstring& w) {
    if (w.empty()) return "";
    int n = ::WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return "";
    std::string s(static_cast<size_t>(n), '\0');
    ::WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), &s[0], n, nullptr, nullptr);
    return s;
}

static std::string url_encode_rfc3986(const std::string& s) {
    static const char kHex[] = "0123456789ABCDEF";
    std::string out;
    out.reserve(s.size() * 3);
    for (unsigned char c : s) {
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
            c == '-' || c == '_' || c == '.' || c == '~') {
            out.push_back(static_cast<char>(c));
        } else {
            out.push_back('%');
            out.push_back(kHex[(c >> 4) & 0x0F]);
            out.push_back(kHex[c & 0x0F]);
        }
    }
    return out;
}

static time_t parse_http_date_win(const std::string& date_str) {
    if (date_str.empty()) return 0;
    std::wstring wdate = utf8_to_wide(date_str);
    SYSTEMTIME st {};
    if (!::WinHttpTimeToSystemTime(wdate.c_str(), &st)) return 0;
    FILETIME ft {};
    if (!::SystemTimeToFileTime(&st, &ft)) return 0;
    ULARGE_INTEGER uli {};
    uli.LowPart = ft.dwLowDateTime;
    uli.HighPart = ft.dwHighDateTime;
    constexpr unsigned long long kEpochDiff100ns = 116444736000000000ULL;
    if (uli.QuadPart < kEpochDiff100ns) return 0;
    return static_cast<time_t>((uli.QuadPart - kEpochDiff100ns) / 10000000ULL);
}

static std::string trim_ascii(const std::string& s) {
    size_t b = 0;
    size_t e = s.size();
    while (b < e && (s[b] == ' ' || s[b] == '\t' || s[b] == '\r' || s[b] == '\n' || s[b] == '\0')) ++b;
    while (e > b && (s[e - 1] == ' ' || s[e - 1] == '\t' || s[e - 1] == '\r' || s[e - 1] == '\n' || s[e - 1] == '\0')) --e;
    std::string out;
    out.reserve(e - b);
    for (size_t i = b; i < e; ++i) {
        if (s[i] != '\0') out.push_back(s[i]);
    }
    return out;
}

#ifndef WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_2
#define WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_2 0x00000800
#endif
#ifndef WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_3
#define WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_3 0x00002000
#endif
#ifndef WINHTTP_OPTION_REDIRECT_POLICY
#define WINHTTP_OPTION_REDIRECT_POLICY 88
#endif
#ifndef WINHTTP_OPTION_REDIRECT_POLICY_ALWAYS
#define WINHTTP_OPTION_REDIRECT_POLICY_ALWAYS 2
#endif

static void winhttp_enable_tls(HINTERNET hSession) {
    if (!hSession) return;
    DWORD protos = WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_2 | WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_3;
    if (!::WinHttpSetOption(hSession, WINHTTP_OPTION_SECURE_PROTOCOLS, &protos, sizeof(protos))) {
        protos = WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_2;
        ::WinHttpSetOption(hSession, WINHTTP_OPTION_SECURE_PROTOCOLS, &protos, sizeof(protos));
    }
}

static void winhttp_add_header(HINTERNET hRequest, const std::string& header_line) {
    if (!hRequest || header_line.empty()) return;
    std::wstring w = utf8_to_wide(header_line);
    if (w.empty()) return;
    ::WinHttpAddRequestHeaders(hRequest, w.c_str(), static_cast<DWORD>(-1),
                               WINHTTP_ADDREQ_FLAG_ADD | WINHTTP_ADDREQ_FLAG_REPLACE);
}

struct ParsedUrl {
    bool is_https = true;
    std::string host;
    INTERNET_PORT port = INTERNET_DEFAULT_HTTPS_PORT;
    std::string path = "/";
};

static bool parse_http_url(const std::string& raw_url, ParsedUrl& out) {
    std::string s = trim_ascii(raw_url);
    if (s.empty()) return false;
    out = {};

    std::string lower = to_lower_ascii(s);
    size_t pos = 0;
    if (lower.compare(0, 8, "https://") == 0) {
        out.is_https = true;
        out.port = INTERNET_DEFAULT_HTTPS_PORT;
        pos = 8;
    } else if (lower.compare(0, 7, "http://") == 0) {
        out.is_https = false;
        out.port = INTERNET_DEFAULT_HTTP_PORT;
        pos = 7;
    } else {
        out.is_https = true;
        out.port = INTERNET_DEFAULT_HTTPS_PORT;
    }

    size_t path_pos = s.find_first_of("/?#", pos);
    std::string authority = (path_pos == std::string::npos) ? s.substr(pos) : s.substr(pos, path_pos - pos);
    out.path = (path_pos == std::string::npos) ? "/" : s.substr(path_pos);
    if (out.path.empty()) out.path = "/";
    if (out.path[0] != '/') out.path.insert(out.path.begin(), '/');

    if (authority.empty()) return false;
    if (authority.front() == '[') {
        size_t rb = authority.find(']');
        if (rb == std::string::npos) return false;
        out.host = authority.substr(1, rb - 1);
        if (rb + 1 < authority.size() && authority[rb + 1] == ':') {
            int p = std::atoi(authority.c_str() + rb + 2);
            if (p > 0 && p < 65536) out.port = static_cast<INTERNET_PORT>(p);
        }
    } else {
        size_t colon = authority.rfind(':');
        if (colon != std::string::npos) {
            out.host = authority.substr(0, colon);
            int p = std::atoi(authority.c_str() + colon + 1);
            if (p > 0 && p < 65536) out.port = static_cast<INTERNET_PORT>(p);
        } else {
            out.host = authority;
        }
    }
    return !out.host.empty();
}

static std::string diagnose_dns_win(const std::string& host) {
    struct addrinfo hints {};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    struct addrinfo* res = nullptr;
    int rc = ::getaddrinfo(host.c_str(), nullptr, &hints, &res);
    if (rc != 0 || !res) {
        return "FAIL(" + std::to_string(rc) + ")";
    }
    char ip[INET6_ADDRSTRLEN] {};
    if (res->ai_family == AF_INET) {
        auto* sin = reinterpret_cast<struct sockaddr_in*>(res->ai_addr);
        ::inet_ntop(AF_INET, &sin->sin_addr, ip, sizeof(ip));
    } else if (res->ai_family == AF_INET6) {
        auto* sin6 = reinterpret_cast<struct sockaddr_in6*>(res->ai_addr);
        ::inet_ntop(AF_INET6, &sin6->sin6_addr, ip, sizeof(ip));
    }
    ::freeaddrinfo(res);
    return ip[0] ? ("OK(" + std::string(ip) + ")") : "OK";
}

struct WinHttpSession {
    HINTERNET session = nullptr;
    int proxy_mode = 0; // 0 = AUTOMATIC_PROXY, 1 = IE manual proxy, 2 = NO_PROXY
    std::map<std::string, std::string> cookies;

    void close() {
        if (session) {
            ::WinHttpCloseHandle(session);
            session = nullptr;
        }
    }

    bool init(int mode = 0) {
        if (session && mode == proxy_mode) return true;
        close();
        const wchar_t* ua =
            L"Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 "
            L"(KHTML, like Gecko) Chrome/120.0.0.0 Safari/537.36";

        if (mode == 0) {
            session = ::WinHttpOpen(ua, WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
                                    WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
            if (session) proxy_mode = 0;
        } else if (mode == 1) {
            WINHTTP_CURRENT_USER_IE_PROXY_CONFIG ie {};
            if (::WinHttpGetIEProxyConfigForCurrentUser(&ie)) {
                if (ie.lpszProxy && ie.lpszProxy[0] != L'\0') {
                    session = ::WinHttpOpen(ua, WINHTTP_ACCESS_TYPE_NAMED_PROXY,
                                            ie.lpszProxy,
                                            (ie.lpszProxyBypass && ie.lpszProxyBypass[0]) ? ie.lpszProxyBypass : WINHTTP_NO_PROXY_BYPASS,
                                            0);
                    if (session) proxy_mode = 1;
                }
                if (ie.lpszAutoConfigUrl) ::GlobalFree(ie.lpszAutoConfigUrl);
                if (ie.lpszProxy) ::GlobalFree(ie.lpszProxy);
                if (ie.lpszProxyBypass) ::GlobalFree(ie.lpszProxyBypass);
            }
            if (!session) return false;
        } else if (mode == 2) {
            session = ::WinHttpOpen(ua, WINHTTP_ACCESS_TYPE_NO_PROXY,
                                    WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
            if (session) proxy_mode = 2;
        }

        if (!session) return false;
        ::WinHttpSetTimeouts(session, 10000, 10000, 15000, 15000);
        winhttp_enable_tls(session);
        return true;
    }

    bool init_first_available() {
        for (int m = 0; m < 3; ++m) {
            if (init(m)) return true;
        }
        return false;
    }

    ~WinHttpSession() { close(); }

    std::string build_cookie_header() const {
        std::string out;
        for (const auto& kv : cookies) {
            if (kv.first.empty()) continue;
            if (!out.empty()) out += "; ";
            out += kv.first + "=" + kv.second;
        }
        return out;
    }

    void parse_raw_response_headers(HINTERNET hRequest, std::string& out_date) {
        out_date.clear();
        DWORD bytes = 0;
        ::WinHttpQueryHeaders(hRequest, WINHTTP_QUERY_RAW_HEADERS_CRLF,
                              WINHTTP_HEADER_NAME_BY_INDEX, nullptr, &bytes, WINHTTP_NO_HEADER_INDEX);
        if (::GetLastError() != ERROR_INSUFFICIENT_BUFFER || bytes == 0) return;
        std::wstring raw_w(bytes / sizeof(wchar_t) + 1, L'\0');
        if (!::WinHttpQueryHeaders(hRequest, WINHTTP_QUERY_RAW_HEADERS_CRLF,
                                   WINHTTP_HEADER_NAME_BY_INDEX, &raw_w[0], &bytes, WINHTTP_NO_HEADER_INDEX)) {
            return;
        }
        size_t wlen = wcsnlen(raw_w.c_str(), raw_w.size());
        raw_w.resize(wlen);
        std::string raw = wide_to_utf8(raw_w);

        size_t pos = 0;
        while (pos < raw.size()) {
            size_t eol = raw.find("\r\n", pos);
            std::string line = (eol == std::string::npos) ? raw.substr(pos) : raw.substr(pos, eol - pos);
            pos = (eol == std::string::npos) ? raw.size() : eol + 2;
            size_t colon = line.find(':');
            if (colon == std::string::npos || colon == 0) continue;
            std::string name = to_lower_ascii(trim_ascii(line.substr(0, colon)));
            std::string val = trim_ascii(line.substr(colon + 1));
            if (name == "date" && !val.empty()) {
                out_date = val;
            } else if (name == "set-cookie" && !val.empty()) {
                size_t semi = val.find(';');
                std::string pair = (semi != std::string::npos) ? val.substr(0, semi) : val;
                size_t eq = pair.find('=');
                if (eq != std::string::npos && eq > 0) {
                    std::string k = trim_ascii(pair.substr(0, eq));
                    std::string v = trim_ascii(pair.substr(eq + 1));
                    if (!k.empty()) cookies[k] = v;
                }
            }
        }
    }
};
#endif

// MARK: - FscPtzClient

struct FscPtzClient {
    struct Command {
        bool is_preset = false;
        std::string cmd;
        int angle = 0;
        int preset_index = 0;
        std::string label;
    };

    struct HttpResponse {
        long status = 0;
        std::string body;
        std::string date_header;
        std::string error;
        bool ok = false;
    };

    std::string base_url;
    std::string email;
    std::string password;
    std::string uid;
    std::string cid;
    std::string sn;
    bool is_enabled = false;
    FscPtzCallbacks cbs {};

#ifdef _WIN32
    WinHttpSession http;
    bool http_ready = false;
#else
    CURL* curl = nullptr;
#endif
    bool logged_in = false;

    std::mutex mu;
    std::condition_variable cv;
    std::deque<Command> queue;
    bool stop_flag = false;
    std::thread worker;

    FscPtzClient(const FscCloudAuth& auth, const char* sn_cstr, const FscPtzCallbacks* callbacks)
        : base_url(auth.base_url),
          email(auth.email),
          password(auth.password),
          uid(auth.uid),
          cid(auth.cid),
          sn(sn_cstr ? sn_cstr : ""),
          is_enabled(auth.enabled != 0) {
        if (callbacks) cbs = *callbacks;
        while (!base_url.empty() && base_url.back() == '/') base_url.pop_back();
        if (base_url.empty()) base_url = "https://www.myspotcam.com";
        if (is_enabled) {
#ifdef _WIN32
            http_ready = http.init_first_available();
            if (!http_ready) is_enabled = false;
#else
            curl = curl_easy_init();
            if (curl) {
                curl_easy_setopt(curl, CURLOPT_COOKIEFILE, "");
                curl_easy_setopt(curl, CURLOPT_TIMEOUT, 8L);
                curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 5L);
                curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
                curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 1L);
                curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 2L);
                curl_easy_setopt(curl, CURLOPT_USERAGENT,
                    "Mozilla/5.0 (Macintosh; Intel Mac OS X 10_15_7) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/120.0.0.0 Safari/537.36");
            } else {
                is_enabled = false;
            }
#endif
        }
    }

    ~FscPtzClient() {
        stop();
#ifndef _WIN32
        if (curl) {
            curl_easy_cleanup(curl);
            curl = nullptr;
        }
#endif
    }

    bool client_ready() const {
#ifdef _WIN32
        return http_ready;
#else
        return curl != nullptr;
#endif
    }

#ifndef _WIN32
    static size_t write_cb(char* ptr, size_t size, size_t nmemb, void* userdata) {
        auto* out = static_cast<std::string*>(userdata);
        out->append(ptr, size * nmemb);
        return size * nmemb;
    }

    static size_t header_cb(char* buffer, size_t size, size_t nitems, void* userdata) {
        const size_t total = size * nitems;
        auto* resp = static_cast<HttpResponse*>(userdata);
        std::string line(buffer, total);
        if (line.size() > 5 && to_lower_ascii(line.substr(0, 5)) == "date:") {
            std::string val = line.substr(5);
            while (!val.empty() && (val.front() == ' ' || val.front() == '\t')) val.erase(val.begin());
            while (!val.empty() && (val.back() == '\r' || val.back() == '\n' || val.back() == ' ')) val.pop_back();
            resp->date_header = val;
        }
        return total;
    }
#endif

    std::string url_encode(const std::string& s) {
#ifdef _WIN32
        return url_encode_rfc3986(s);
#else
        if (!curl) return s;
        char* esc = curl_easy_escape(curl, s.c_str(), static_cast<int>(s.size()));
        if (!esc) return s;
        std::string out(esc);
        curl_free(esc);
        return out;
#endif
    }

    time_t parse_date_header(const std::string& date_hdr) {
#ifdef _WIN32
        return parse_http_date_win(date_hdr);
#else
        return curl_getdate(date_hdr.c_str(), nullptr);
#endif
    }

    HttpResponse http_request(const std::string& url, const std::string& method, const std::string& body) {
        HttpResponse resp;
#ifdef _WIN32
        ParsedUrl pu;
        if (!parse_http_url(url, pu)) {
            resp.error = "Invalid URL: " + url;
            log_core("PTZ " + resp.error);
            return resp;
        }

        std::wstring host = utf8_to_wide(pu.host);
        std::wstring path = utf8_to_wide(pu.path);
        std::wstring wmethod = utf8_to_wide(method);
        const int modes[3] = {http.proxy_mode, (http.proxy_mode == 1) ? 0 : 1, (http.proxy_mode == 2) ? 0 : 2};

        for (int attempt = 0; attempt < 3; ++attempt) {
            int mode = modes[attempt];
            if (attempt > 0) {
                if (!http.init(mode)) continue;
                http_ready = true;
                log_core("WinHTTP retrying with proxy mode " + std::to_string(mode) + "...");
            } else if (!http.session) {
                if (!http.init_first_available()) {
                    resp.error = "WinHTTP not initialized";
                    return resp;
                }
                http_ready = true;
            }

            HINTERNET hConnect = ::WinHttpConnect(http.session, host.c_str(), pu.port, 0);
            if (!hConnect) {
                DWORD err = ::GetLastError();
                resp.error = "WinHttpConnect failed (err=" + std::to_string(err) + ")";
                log_core("PTZ " + resp.error);
                continue;
            }

            DWORD flags = pu.is_https ? WINHTTP_FLAG_SECURE : 0;
            HINTERNET hRequest = ::WinHttpOpenRequest(
                hConnect, wmethod.c_str(), path.c_str(), nullptr,
                WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, flags);
            if (!hRequest) {
                DWORD err = ::GetLastError();
                resp.error = "WinHttpOpenRequest failed (err=" + std::to_string(err) + ")";
                ::WinHttpCloseHandle(hConnect);
                log_core("PTZ " + resp.error);
                continue;
            }

            DWORD disable_cookies = WINHTTP_DISABLE_COOKIES;
            ::WinHttpSetOption(hRequest, WINHTTP_OPTION_DISABLE_FEATURE,
                               &disable_cookies, sizeof(disable_cookies));
            DWORD policy = WINHTTP_OPTION_REDIRECT_POLICY_ALWAYS;
            ::WinHttpSetOption(hRequest, WINHTTP_OPTION_REDIRECT_POLICY, &policy, sizeof(policy));

            winhttp_add_header(hRequest, "Referer: " + base_url + "/tc");
            winhttp_add_header(hRequest, "X-Requested-With: XMLHttpRequest");
            if (method == "POST") {
                winhttp_add_header(hRequest, "Content-Type: application/x-www-form-urlencoded");
            }
            std::string cookie_hdr = http.build_cookie_header();
            if (!cookie_hdr.empty()) {
                winhttp_add_header(hRequest, "Cookie: " + cookie_hdr);
            }

            LPVOID opt_data = (method == "POST" && !body.empty())
                                  ? const_cast<char*>(body.data())
                                  : WINHTTP_NO_REQUEST_DATA;
            DWORD opt_len = (method == "POST") ? static_cast<DWORD>(body.size()) : 0;

            BOOL ok = ::WinHttpSendRequest(
                hRequest, WINHTTP_NO_ADDITIONAL_HEADERS, 0,
                opt_data, opt_len, opt_len, 0);
            DWORD last_err = ok ? 0 : ::GetLastError();
            if (ok) {
                ok = ::WinHttpReceiveResponse(hRequest, nullptr);
                if (!ok) last_err = ::GetLastError();
            }

            if (!ok) {
                resp.error = "WinHTTP err=" + std::to_string(last_err);
                if (last_err == 12007) {
                    resp.error += " host=" + pu.host + " dns=" + diagnose_dns_win(pu.host);
                }
                log_core("PTZ " + resp.error);
                ::WinHttpCloseHandle(hRequest);
                ::WinHttpCloseHandle(hConnect);
                continue;
            }

            DWORD status_code = 0;
            DWORD sc_size = sizeof(status_code);
            ::WinHttpQueryHeaders(hRequest, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                                  WINHTTP_HEADER_NAME_BY_INDEX, &status_code, &sc_size, WINHTTP_NO_HEADER_INDEX);
            resp.status = static_cast<long>(status_code);
            resp.error.clear();

            http.parse_raw_response_headers(hRequest, resp.date_header);

            std::vector<char> chunk(16384);
            while (true) {
                DWORD read_bytes = 0;
                if (!::WinHttpReadData(hRequest, chunk.data(), static_cast<DWORD>(chunk.size()), &read_bytes)) break;
                if (read_bytes == 0) break;
                resp.body.append(chunk.data(), read_bytes);
            }

            resp.ok = true;
            ::WinHttpCloseHandle(hRequest);
            ::WinHttpCloseHandle(hConnect);
            return resp;
        }
        return resp;
#else
        if (!curl) {
            resp.error = "libcurl not initialized";
            return resp;
        }

        struct curl_slist* headers = nullptr;
        headers = curl_slist_append(headers, ("Referer: " + base_url + "/tc").c_str());
        headers = curl_slist_append(headers, "X-Requested-With: XMLHttpRequest");
        if (method == "POST") {
            headers = curl_slist_append(headers, "Content-Type: application/x-www-form-urlencoded");
        }

        curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
        curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
        curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, &FscPtzClient::write_cb);
        curl_easy_setopt(curl, CURLOPT_WRITEDATA, &resp.body);
        curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, &FscPtzClient::header_cb);
        curl_easy_setopt(curl, CURLOPT_HEADERDATA, &resp);

        if (method == "POST") {
            curl_easy_setopt(curl, CURLOPT_POST, 1L);
            curl_easy_setopt(curl, CURLOPT_POSTFIELDS, body.c_str());
            curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE, static_cast<long>(body.size()));
        } else {
            curl_easy_setopt(curl, CURLOPT_HTTPGET, 1L);
        }

        CURLcode rc = curl_easy_perform(curl);
        curl_slist_free_all(headers);
        if (rc == CURLE_OK) {
            curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &resp.status);
            resp.ok = true;
        } else {
            resp.error = curl_easy_strerror(rc);
            log_core("PTZ HTTP error: " + resp.error);
        }
        return resp;
#endif
    }

    void resolve_camera_ids() {
        auto list = http_request(base_url + "/myspotcam/myspotcam_json", "POST", "");
        if (!list.ok || list.status != 200) return;
        size_t pos = 0;
        if (!sn.empty()) {
            size_t sn_pos = list.body.find(sn);
            if (sn_pos != std::string::npos) pos = (sn_pos > 16) ? (sn_pos - 16) : 0;
        }
        std::string sub = list.body.substr(pos);
        std::string val;
        if (uid.empty() && json_get_string(sub, "uid", val) && !val.empty()) uid = val;
        if (cid.empty() && json_get_string(sub, "cid", val) && !val.empty()) cid = val;
    }

    bool login() {
        auto gt = http_request(base_url + "/welcome/get_time", "GET", "");
        long srv_ts = static_cast<long>(std::time(nullptr));
        if (!gt.date_header.empty()) {
            time_t parsed = parse_date_header(gt.date_header);
            if (parsed > 0) srv_ts = static_cast<long>(parsed);
        }

        std::string email_enc = url_encode(email);
        std::string pass_enc = url_encode(password);
        std::string form =
            "email=" + email_enc +
            "&user_name=" + email_enc +
            "&password=" + pass_enc +
            "&browser=Chrome%20120&loginRemToken=&time=" + std::to_string(srv_ts) +
            "&mac=000000000000&grecaptcharesponse=&authcode=";

        auto resp = http_request(base_url + "/account/login", "POST", form);
        int result = -999;
        if (!resp.ok || resp.status != 200 || !json_get_int(resp.body, "result", result) || result != 1) {
            log_core("PTZ cloud login failed (HTTP " + std::to_string(resp.status) + ")");
            logged_in = false;
            return false;
        }

        std::string u;
        if (uid.empty() && json_get_string(resp.body, "uid", u) && !u.empty()) uid = u;
        if (cid.empty() || uid.empty()) resolve_camera_ids();
        logged_in = !uid.empty() && !cid.empty();
        if (logged_in) {
            log_core("PTZ cloud login OK (uid=" + uid + ", cid=" + cid + ")");
        }
        return logged_in;
    }

    void fetch_presets_and_notify() {
        if (!logged_in || !cbs.on_presets) return;
        auto chk = http_request(base_url + "/ptzcontrol/check_if_the_camera_pt_eva_by_ucid/" + uid + "/" + cid, "POST", "");
        if (!chk.ok || chk.status != 200) return;
        std::string p1, p2;
        json_get_string(chk.body, "preset_1", p1);
        json_get_string(chk.body, "preset_2", p2);
        cbs.on_presets(cbs.user_data, p1.c_str(), p2.c_str());
    }

    void emit_toast(const std::string& msg, bool ok) {
        if (cbs.on_toast) {
            cbs.on_toast(cbs.user_data, msg.c_str(), ok ? 1 : 0);
        }
    }

    void start() {
        if (!is_enabled || worker.joinable()) return;
        stop_flag = false;
        worker = std::thread(&FscPtzClient::worker_loop, this);
    }

    void stop() {
        {
            std::lock_guard<std::mutex> lock(mu);
            stop_flag = true;
        }
        cv.notify_all();
        if (worker.joinable()) worker.join();
    }

    void enqueue_move(const char* cmd, int angle, const char* label) {
        if (!is_enabled || !cmd) return;
        std::string lbl = label ? label : cmd;
        {
            std::lock_guard<std::mutex> lock(mu);
            if (queue.size() >= 4) queue.pop_front();
            queue.push_back(Command{false, cmd, angle, 0, lbl});
        }
        emit_toast("PTZ: " + lbl + "...", true);
        cv.notify_one();
    }

    void enqueue_stop_and_clear() {
        if (!is_enabled) return;
        {
            std::lock_guard<std::mutex> lock(mu);
            queue.clear();
            queue.push_back(Command{false, "stop", 0, 0, "STOP"});
        }
        emit_toast("PTZ: STOP", true);
        cv.notify_one();
    }

    void enqueue_preset(int index) {
        if (!is_enabled) return;
        std::string lbl = "P" + std::to_string(index);
        {
            std::lock_guard<std::mutex> lock(mu);
            if (queue.size() >= 4) queue.pop_front();
            queue.push_back(Command{true, "", 0, index, lbl});
        }
        emit_toast("PTZ: " + lbl + "...", true);
        cv.notify_one();
    }

    void execute_command(const Command& cmd) {
        if (!logged_in && !login()) {
            emit_toast("PTZ: AUTH ERR", false);
            return;
        }

        std::string url;
        std::string body;
        if (cmd.is_preset) {
            url = base_url + "/ptzcontrol/gopst/" + uid + "/" + cid;
            body = "index=" + std::to_string(cmd.preset_index);
        } else {
            url = base_url + "/ptzcontrol/move/" + uid + "/" + cid;
            body = "cmd=" + cmd.cmd + "&angle=" + std::to_string(cmd.angle);
        }

        auto resp = http_request(url, "POST", body);
        if (resp.ok && (resp.status == 401 || resp.status == 403)) {
            if (!login()) {
                emit_toast("PTZ: AUTH ERR", false);
                return;
            }
            resp = http_request(url, "POST", body);
        }

        if (!resp.ok || resp.status != 200) {
            emit_toast("PTZ: NET ERR", false);
            log_core("PTZ command " + cmd.label + " failed (HTTP " + std::to_string(resp.status) + ")");
            return;
        }

        int result = 0;
        if (json_get_int(resp.body, "result", result)) {
            if (result == 0 || result == 1) {
                emit_toast("PTZ: " + cmd.label + " OK", true);
            } else if (result == -2) {
                emit_toast("PTZ: CAM OFFLINE", false);
            } else {
                emit_toast("PTZ: ERR " + std::to_string(result), false);
            }
        } else {
            emit_toast("PTZ: " + cmd.label + " OK", true);
        }
        log_core("PTZ " + cmd.label + " -> HTTP " + std::to_string(resp.status) + " " + resp.body);
    }

    void worker_loop() {
        if (login()) {
            fetch_presets_and_notify();
        }
        while (true) {
            Command cmd;
            {
                std::unique_lock<std::mutex> lock(mu);
                cv.wait(lock, [&]() { return stop_flag || !queue.empty(); });
                if (stop_flag && queue.empty()) break;
                cmd = queue.front();
                queue.pop_front();
            }
            execute_command(cmd);
        }
    }
};

// MARK: - C API

extern "C" {

void fsc_global_init(void) {
#ifdef _WIN32
    if (g_wsa_refcount.fetch_add(1) == 0) {
        WSADATA wsa {};
        ::WSAStartup(MAKEWORD(2, 2), &wsa);
    }
    init_alaw_table();
#else
    std::signal(SIGPIPE, SIG_IGN);
    init_alaw_table();
    curl_global_init(CURL_GLOBAL_DEFAULT);
#endif
}

void fsc_global_cleanup(void) {
#ifdef _WIN32
    if (g_wsa_refcount.fetch_sub(1) == 1) {
        ::WSACleanup();
    }
#else
    curl_global_cleanup();
#endif
}

static bool read_text_file(const char* path, std::string& out_content) {
    if (!path || !path[0]) return false;
#ifdef _WIN32
    std::wstring wpath = utf8_to_wide(path);
    HANDLE hFile = ::CreateFileW(wpath.c_str(), GENERIC_READ, FILE_SHARE_READ,
                                 nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hFile == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER fsize {};
    if (!::GetFileSizeEx(hFile, &fsize) || fsize.QuadPart < 0 || fsize.QuadPart > 4 * 1024 * 1024) {
        ::CloseHandle(hFile);
        return false;
    }
    out_content.resize(static_cast<size_t>(fsize.QuadPart));
    DWORD total = 0;
    while (total < static_cast<DWORD>(fsize.QuadPart)) {
        DWORD got = 0;
        if (!::ReadFile(hFile, &out_content[total], static_cast<DWORD>(fsize.QuadPart) - total, &got, nullptr)) {
            ::CloseHandle(hFile);
            return false;
        }
        if (got == 0) break;
        total += got;
    }
    out_content.resize(total);
    ::CloseHandle(hFile);
    return true;
#else
    std::ifstream ifs(path);
    if (!ifs) return false;
    std::ostringstream oss;
    oss << ifs.rdbuf();
    out_content = oss.str();
    return true;
#endif
}

void fsc_config_init_defaults(FscConfig* cfg) {
    if (!cfg) return;
    std::memset(cfg, 0, sizeof(*cfg));
    cfg->channel = 0;
    cfg->port = static_cast<int>(kDefaultTcpPort);
    cfg->mode = 0;
}

int fsc_load_config_file(const char* path, FscConfig* cfg) {
    if (!path || !cfg) return 0;
    std::string content;
    if (!read_text_file(path, content)) return 0;

    std::string s;
    int v = 0;
    if (json_get_string(content, "uid", s) && !s.empty()) copy_cstr(cfg->uid, sizeof(cfg->uid), s);
    if (json_get_string(content, "sn", s) && !s.empty()) copy_cstr(cfg->sn, sizeof(cfg->sn), s);
    if (json_get_int(content, "channel", v) && v >= 0 && v < 64) cfg->channel = v;
    if (json_get_string(content, "ip", s) && !s.empty()) copy_cstr(cfg->ip, sizeof(cfg->ip), s);
    if (json_get_int(content, "port", v) && v > 0 && v < 65536) cfg->port = v;
    if (json_get_int(content, "mode", v) && (v == 0 || v == 1)) cfg->mode = v;
    return 1;
}

int fsc_load_cloud_auth_file(const char* path, const char* fallback_uid, FscCloudAuth* auth) {
    if (!auth) return 0;
    std::memset(auth, 0, sizeof(*auth));
    copy_cstr(auth->base_url, sizeof(auth->base_url), "https://www.myspotcam.com");
    if (fallback_uid) copy_cstr(auth->uid, sizeof(auth->uid), fallback_uid);
    if (!path) return 0;

    std::string content;
    if (!read_text_file(path, content)) return 0;

    std::string s;
    if (json_get_string(content, "base_url", s) && !s.empty()) {
        while (!s.empty() && s.back() == '/') s.pop_back();
        copy_cstr(auth->base_url, sizeof(auth->base_url), s);
    }
    if (json_get_string(content, "email", s)) copy_cstr(auth->email, sizeof(auth->email), s);
    if (json_get_string(content, "password", s)) copy_cstr(auth->password, sizeof(auth->password), s);
    if (json_get_string(content, "uid", s) && !s.empty()) copy_cstr(auth->uid, sizeof(auth->uid), s);
    if (json_get_string(content, "cid", s) && !s.empty()) copy_cstr(auth->cid, sizeof(auth->cid), s);
    auth->enabled = (auth->email[0] != '\0' && auth->password[0] != '\0') ? 1 : 0;
    return auth->enabled;
}

#ifdef _WIN32
static void ensure_parent_dirs_win(const std::wstring& file_path) {
    size_t slash = file_path.find_last_of(L"\\/");
    if (slash == std::wstring::npos || slash == 0) return;
    std::wstring dir = file_path.substr(0, slash);
    size_t pos = 0;
    if (dir.size() >= 2 && dir[1] == L':') pos = 3;
    while (pos <= dir.size()) {
        size_t next = dir.find_first_of(L"\\/", pos);
        std::wstring sub = (next == std::wstring::npos) ? dir : dir.substr(0, next);
        if (!sub.empty()) ::CreateDirectoryW(sub.c_str(), nullptr);
        if (next == std::wstring::npos) break;
        pos = next + 1;
    }
}

static int write_file_atomic(const std::string& path, const std::string& data, int /*mode*/) {
    std::wstring wpath = utf8_to_wide(path);
    ensure_parent_dirs_win(wpath);
    std::wstring wtmp = wpath + L".tmp";
    HANDLE hFile = ::CreateFileW(wtmp.c_str(), GENERIC_WRITE, 0, nullptr,
                                 CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hFile == INVALID_HANDLE_VALUE) return 0;
    size_t remaining = data.size();
    const char* ptr = data.data();
    while (remaining > 0) {
        DWORD chunk = static_cast<DWORD>(std::min<size_t>(remaining, 1u << 20));
        DWORD written = 0;
        if (!::WriteFile(hFile, ptr, chunk, &written, nullptr) || written == 0) {
            DWORD err = ::GetLastError();
            ::CloseHandle(hFile);
            ::DeleteFileW(wtmp.c_str());
            ::SetLastError(err);
            return 0;
        }
        ptr += written;
        remaining -= written;
    }
    ::FlushFileBuffers(hFile);
    ::CloseHandle(hFile);
    if (!::MoveFileExW(wtmp.c_str(), wpath.c_str(),
                       MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        DWORD err = ::GetLastError();
        ::DeleteFileW(wtmp.c_str());
        ::SetLastError(err);
        return 0;
    }
    return 1;
}
#else
static void ensure_parent_dirs(const std::string& file_path) {
    size_t slash = file_path.rfind('/');
    if (slash == std::string::npos || slash == 0) return;
    std::string dir = file_path.substr(0, slash);
    std::string cur;
    if (dir[0] == '/') cur = "/";
    size_t pos = (dir[0] == '/') ? 1 : 0;
    while (pos <= dir.size()) {
        size_t next = dir.find('/', pos);
        std::string part = (next == std::string::npos) ? dir.substr(pos) : dir.substr(pos, next - pos);
        if (!part.empty()) {
            if (!cur.empty() && cur.back() != '/') cur.push_back('/');
            cur += part;
            ::mkdir(cur.c_str(), 0755);
        }
        if (next == std::string::npos) break;
        pos = next + 1;
    }
}

static int write_file_atomic(const std::string& path, const std::string& data, mode_t mode) {
    ensure_parent_dirs(path);
    std::string tmp = path + ".tmp";
    int fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC, mode);
    if (fd < 0) return 0;
    if (::fchmod(fd, mode) != 0) {
        ::close(fd);
        ::unlink(tmp.c_str());
        return 0;
    }
    const char* ptr = data.data();
    size_t remaining = data.size();
    while (remaining > 0) {
        ssize_t n = ::write(fd, ptr, remaining);
        if (n < 0) {
            if (errno == EINTR) continue;
            ::close(fd);
            ::unlink(tmp.c_str());
            return 0;
        }
        ptr += n;
        remaining -= static_cast<size_t>(n);
    }
    ::fsync(fd);
    if (::close(fd) != 0) {
        ::unlink(tmp.c_str());
        return 0;
    }
    if (::rename(tmp.c_str(), path.c_str()) != 0) {
        ::unlink(tmp.c_str());
        return 0;
    }
    return 1;
}
#endif

int fsc_save_config_file(const char* path, const FscConfig* cfg) {
    if (!path || !path[0] || !cfg) return 0;
    std::ostringstream oss;
    oss << "{\n"
        << "  \"uid\": \"" << json_escape(cfg->uid) << "\",\n"
        << "  \"sn\": \"" << json_escape(cfg->sn) << "\",\n"
        << "  \"channel\": " << cfg->channel << ",\n"
        << "  \"ip\": \"" << json_escape(cfg->ip) << "\",\n"
        << "  \"port\": " << (cfg->port > 0 ? cfg->port : static_cast<int>(kDefaultTcpPort)) << ",\n"
        << "  \"mode\": " << (cfg->mode ? 1 : 0) << "\n"
        << "}\n";
    return write_file_atomic(path, oss.str(), 0644);
}

int fsc_save_cloud_auth_file(const char* path, const FscCloudAuth* auth) {
    if (!path || !path[0] || !auth) return 0;
    std::string base = auth->base_url[0] ? auth->base_url : "https://www.myspotcam.com";
    while (!base.empty() && base.back() == '/') base.pop_back();
    std::ostringstream oss;
    oss << "{\n"
        << "  \"base_url\": \"" << json_escape(base) << "\",\n"
        << "  \"email\": \"" << json_escape(auth->email) << "\",\n"
        << "  \"password\": \"" << json_escape(auth->password) << "\",\n"
        << "  \"uid\": \"" << json_escape(auth->uid) << "\",\n"
        << "  \"cid\": \"" << json_escape(auth->cid) << "\"\n"
        << "}\n";
    return write_file_atomic(path, oss.str(), 0600);
}

static bool is_usable_lan_ipv4(uint32_t host_order_addr) {
    uint8_t b0 = static_cast<uint8_t>((host_order_addr >> 24) & 0xFF);
    uint8_t b1 = static_cast<uint8_t>((host_order_addr >> 16) & 0xFF);
    if (host_order_addr == 0) return false;
    if (b0 == 127) return false;
    if (b0 == 169 && b1 == 254) return false;
    return true;
}

static std::mutex g_lan_ip_diag_mu;
static std::string g_lan_ip_diag;

static void set_lan_ip_diag(const std::string& diag) {
    std::lock_guard<std::mutex> lock(g_lan_ip_diag_mu);
    g_lan_ip_diag = diag;
}

void fsc_detect_lan_ip_diag(char* out_diag, size_t out_size) {
    if (!out_diag || out_size == 0) return;
    std::lock_guard<std::mutex> lock(g_lan_ip_diag_mu);
    copy_cstr(out_diag, out_size, g_lan_ip_diag);
}

static bool probe_route_lan_ip(std::string& out_ip, std::string* out_diag = nullptr) {
    static const char* kTargets[] = {"8.8.8.8", "192.168.1.1", "10.0.0.1"};
    std::string diag;
    for (const char* target : kTargets) {
        SockFd fd = ::socket(AF_INET, SOCK_DGRAM, 0);
        if (!sock_is_valid(fd)) {
            if (out_diag) diag += "sock=" + last_sock_err() + " ";
            continue;
        }
        struct sockaddr_in dst {};
        dst.sin_family = AF_INET;
        dst.sin_port = htons(53);
        ::inet_pton(AF_INET, target, &dst.sin_addr);
        if (::connect(fd, reinterpret_cast<struct sockaddr*>(&dst), sizeof(dst)) == 0) {
            struct sockaddr_in local {};
            socklen_t len = sizeof(local);
            if (::getsockname(fd, reinterpret_cast<struct sockaddr*>(&local), &len) == 0 &&
                local.sin_family == AF_INET) {
                uint32_t host_ip = ntohl(local.sin_addr.s_addr);
                if (is_usable_lan_ipv4(host_ip)) {
                    char buf[INET_ADDRSTRLEN] {};
                    if (::inet_ntop(AF_INET, &local.sin_addr, buf, sizeof(buf))) {
                        close_sock(fd);
                        out_ip = buf;
                        if (out_diag) *out_diag = "route=OK";
                        return true;
                    }
                } else if (out_diag) {
                    uint8_t* bp = reinterpret_cast<uint8_t*>(&local.sin_addr.s_addr);
                    char tmp[32];
                    std::snprintf(tmp, sizeof(tmp), "rt=%u.%u.%u.%u ", bp[0], bp[1], bp[2], bp[3]);
                    diag += tmp;
                }
            } else if (out_diag) {
                diag += "gsn=" + last_sock_err() + " ";
            }
        } else if (out_diag) {
            diag += "conn=" + last_sock_err() + " ";
        }
        close_sock(fd);
    }
    if (out_diag) *out_diag = diag;
    return false;
}

int fsc_detect_lan_ip(char* out_ip, size_t out_size) {
    if (!out_ip || out_size == 0) return 0;

    std::string diag;

    // Stage 1: OS routing table probe (zero packets sent; selects real default-route LAN/Wi-Fi NIC)
    std::string routed_ip;
    std::string rt_diag;
    if (probe_route_lan_ip(routed_ip, &rt_diag)) {
        set_lan_ip_diag(rt_diag);
        copy_cstr(out_ip, out_size, routed_ip);
        return 1;
    }
    diag += rt_diag;

    std::string preferred_gw_private;
    std::string preferred_private;
    std::string fallback_non_ll;

#ifdef _WIN32
    // Stage 2: Kernel GetIpAddrTable (no Winsock routing, no OperStatus filter, no inet_ntop)
    {
        DWORD sz = 0;
        DWORD gr = ::GetIpAddrTable(nullptr, &sz, FALSE);
        if (gr == ERROR_INSUFFICIENT_BUFFER && sz > 0) {
            std::vector<uint8_t> tbuf(sz);
            auto* tbl = reinterpret_cast<MIB_IPADDRTABLE*>(tbuf.data());
            gr = ::GetIpAddrTable(tbl, &sz, FALSE);
            if (gr == NO_ERROR) {
                std::string k_192, k_10, k_172, k_other;
                for (DWORD i = 0; i < tbl->dwNumEntries; ++i) {
                    const MIB_IPADDRROW& row = tbl->table[i];
#ifdef MIB_IPADDR_DISCONNECTED
                    if (row.wType & MIB_IPADDR_DISCONNECTED) continue;
#endif
#ifdef MIB_IPADDR_DELETED
                    if (row.wType & MIB_IPADDR_DELETED) continue;
#endif
                    const uint8_t* bp = reinterpret_cast<const uint8_t*>(&row.dwAddr);
                    if (bp[0] == 0 || bp[0] == 127) continue;
                    if (bp[0] == 169 && bp[1] == 254) continue;
                    char ipbuf[32];
                    std::snprintf(ipbuf, sizeof(ipbuf), "%u.%u.%u.%u", bp[0], bp[1], bp[2], bp[3]);
                    if (bp[0] == 192 && bp[1] == 168 && k_192.empty()) k_192 = ipbuf;
                    else if (bp[0] == 10 && k_10.empty()) k_10 = ipbuf;
                    else if (bp[0] == 172 && bp[1] >= 16 && bp[1] <= 31 && k_172.empty()) k_172 = ipbuf;
                    else if (k_other.empty()) k_other = ipbuf;
                }
                std::string picked = !k_192.empty() ? k_192 :
                                     !k_10.empty()  ? k_10  :
                                     !k_172.empty() ? k_172 : k_other;
                if (!picked.empty()) {
                    set_lan_ip_diag("tbl=OK");
                    copy_cstr(out_ip, out_size, picked);
                    return 1;
                }
                diag += "tbl=0(n=" + std::to_string(tbl->dwNumEntries) + ") ";
            } else {
                diag += "tbl=" + std::to_string(gr) + " ";
            }
        } else {
            diag += "tbl0=" + std::to_string(gr) + " ";
        }
    }

    // Stage 3: GetAdaptersAddresses with gateway preference
    ULONG buf_len = 16 * 1024;
    std::vector<uint8_t> adapt_buf;
    IP_ADAPTER_ADDRESSES* addrs = nullptr;
    ULONG ret = ERROR_BUFFER_OVERFLOW;
    const ULONG flags = GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST |
                        GAA_FLAG_SKIP_DNS_SERVER | GAA_FLAG_INCLUDE_GATEWAYS;
    for (int i = 0; i < 3 && ret == ERROR_BUFFER_OVERFLOW; ++i) {
        adapt_buf.resize(buf_len);
        addrs = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(adapt_buf.data());
        ret = ::GetAdaptersAddresses(AF_INET, flags, nullptr, addrs, &buf_len);
    }
    if (ret == NO_ERROR && addrs) {
        int count = 0;
        for (auto* aa = addrs; aa != nullptr; aa = aa->Next) {
            if (aa->IfType == IF_TYPE_SOFTWARE_LOOPBACK) continue;
            if (aa->OperStatus != IfOperStatusUp && aa->OperStatus != IfOperStatusUnknown) continue;
            const bool has_gw = (aa->FirstGatewayAddress != nullptr);
            for (auto* ua = aa->FirstUnicastAddress; ua != nullptr; ua = ua->Next) {
                if (!ua->Address.lpSockaddr || ua->Address.lpSockaddr->sa_family != AF_INET) continue;
                auto* sin = reinterpret_cast<struct sockaddr_in*>(ua->Address.lpSockaddr);
                uint32_t addr = ntohl(sin->sin_addr.s_addr);
                if (!is_usable_lan_ipv4(addr)) continue;
                ++count;
                char buf[INET_ADDRSTRLEN] = {};
                if (!::inet_ntop(AF_INET, &sin->sin_addr, buf, sizeof(buf))) continue;

                uint8_t b0 = static_cast<uint8_t>((addr >> 24) & 0xFF);
                uint8_t b1 = static_cast<uint8_t>((addr >> 16) & 0xFF);
                bool is_private = (b0 == 192 && b1 == 168) ||
                                  (b0 == 10) ||
                                  (b0 == 172 && b1 >= 16 && b1 <= 31);

                if (has_gw && is_private && preferred_gw_private.empty()) {
                    preferred_gw_private = buf;
                } else if (is_private && preferred_private.empty()) {
                    preferred_private = buf;
                } else if (fallback_non_ll.empty()) {
                    fallback_non_ll = buf;
                }
            }
        }
        if (count == 0) diag += "gaa=0 ";
    } else {
        diag += "gaa=" + std::to_string(ret) + " ";
    }

    // Stage 4: gethostname + getaddrinfo fallback on Windows
    if (preferred_gw_private.empty() && preferred_private.empty() && fallback_non_ll.empty()) {
        char host[256] {};
        if (::gethostname(host, sizeof(host) - 1) == 0 && host[0] != '\0') {
            struct addrinfo hints {};
            hints.ai_family = AF_INET;
            hints.ai_socktype = SOCK_STREAM;
            struct addrinfo* res = nullptr;
            int gr = ::getaddrinfo(host, nullptr, &hints, &res);
            if (gr == 0 && res) {
                for (auto* p = res; p != nullptr; p = p->ai_next) {
                    auto* sin = reinterpret_cast<struct sockaddr_in*>(p->ai_addr);
                    uint32_t addr = ntohl(sin->sin_addr.s_addr);
                    if (!is_usable_lan_ipv4(addr)) continue;
                    char buf[INET_ADDRSTRLEN] = {};
                    if (::inet_ntop(AF_INET, &sin->sin_addr, buf, sizeof(buf))) {
                        fallback_non_ll = buf;
                        break;
                    }
                }
                ::freeaddrinfo(res);
                if (fallback_non_ll.empty()) diag += "hn=0 ";
            } else {
                diag += "hn_gai=" + std::to_string(gr) + " ";
            }
        } else {
            diag += "hn=" + last_sock_err() + " ";
        }
    }
#else
    struct ifaddrs* ifaddr = nullptr;
    if (::getifaddrs(&ifaddr) != 0 || !ifaddr) {
        set_lan_ip_diag(diag + "ifaddr=FAIL");
        copy_cstr(out_ip, out_size, "127.0.0.1");
        return 0;
    }

    for (struct ifaddrs* ifa = ifaddr; ifa != nullptr; ifa = ifa->ifa_next) {
        if (!ifa->ifa_addr || ifa->ifa_addr->sa_family != AF_INET) continue;
        if (!(ifa->ifa_flags & IFF_UP)) continue;
        if (ifa->ifa_flags & IFF_LOOPBACK) continue;

        auto* sin = reinterpret_cast<struct sockaddr_in*>(ifa->ifa_addr);
        uint32_t addr = ntohl(sin->sin_addr.s_addr);
        if (!is_usable_lan_ipv4(addr)) continue;
        char buf[INET_ADDRSTRLEN] = {};
        if (!::inet_ntop(AF_INET, &sin->sin_addr, buf, sizeof(buf))) continue;

        uint8_t b0 = static_cast<uint8_t>((addr >> 24) & 0xFF);
        uint8_t b1 = static_cast<uint8_t>((addr >> 16) & 0xFF);
        bool is_private = (b0 == 192 && b1 == 168) ||
                          (b0 == 10) ||
                          (b0 == 172 && b1 >= 16 && b1 <= 31);

        if (is_private && preferred_private.empty()) {
            preferred_private = buf;
        } else if (fallback_non_ll.empty()) {
            fallback_non_ll = buf;
        }
    }

    ::freeifaddrs(ifaddr);
#endif

    set_lan_ip_diag(diag);
    if (!preferred_gw_private.empty()) {
        copy_cstr(out_ip, out_size, preferred_gw_private);
        return 1;
    }
    if (!preferred_private.empty()) {
        copy_cstr(out_ip, out_size, preferred_private);
        return 1;
    }
    if (!fallback_non_ll.empty()) {
        copy_cstr(out_ip, out_size, fallback_non_ll);
        return 1;
    }
    copy_cstr(out_ip, out_size, "127.0.0.1");
    return 0;
}

static std::vector<std::string> extract_top_level_json_objects(const std::string& json) {
    std::vector<std::string> objs;
    int depth = 0;
    bool in_str = false;
    bool escaped = false;
    size_t obj_start = std::string::npos;

    for (size_t i = 0; i < json.size(); ++i) {
        char c = json[i];
        if (in_str) {
            if (escaped) {
                escaped = false;
            } else if (c == '\\') {
                escaped = true;
            } else if (c == '"') {
                in_str = false;
            }
            continue;
        }
        if (c == '"') {
            in_str = true;
            continue;
        }
        if (c == '{') {
            if (depth == 0) obj_start = i;
            ++depth;
        } else if (c == '}') {
            if (depth > 0) {
                --depth;
                if (depth == 0 && obj_start != std::string::npos) {
                    objs.push_back(json.substr(obj_start, i - obj_start + 1));
                    obj_start = std::string::npos;
                }
            }
        }
    }
    return objs;
}

int fsc_cloud_login_and_list(const char* base_url,
                             const char* email,
                             const char* password,
                             FscCameraInfo* out_cams,
                             int max_cams,
                             int* out_count,
                             char* out_err,
                             size_t out_err_size) {
    if (out_count) *out_count = 0;
    if (out_err && out_err_size > 0) out_err[0] = '\0';

    if (!email || !email[0] || !password || !password[0]) {
        if (out_err) copy_cstr(out_err, out_err_size, "Email and password are required");
        return 0;
    }

    auto trim_param = [](const char* s) -> std::string {
        if (!s) return "";
        std::string out(s);
        size_t b = 0, e = out.size();
        while (b < e && (out[b] == ' ' || out[b] == '\t' || out[b] == '\r' || out[b] == '\n')) ++b;
        while (e > b && (out[e - 1] == ' ' || out[e - 1] == '\t' || out[e - 1] == '\r' || out[e - 1] == '\n')) --e;
        return out.substr(b, e - b);
    };

    std::string clean_base = trim_param(base_url);
    std::string clean_email = trim_param(email);
    std::string clean_pass = password ? std::string(password) : "";

    FscCloudAuth auth {};
    copy_cstr(auth.base_url, sizeof(auth.base_url),
              !clean_base.empty() ? clean_base : "https://www.myspotcam.com");
    copy_cstr(auth.email, sizeof(auth.email), clean_email);
    copy_cstr(auth.password, sizeof(auth.password), clean_pass);
    auth.enabled = 1;

    FscPtzClient ptz(auth, "", nullptr);
    if (!ptz.is_enabled || !ptz.client_ready()) {
        if (out_err) copy_cstr(out_err, out_err_size, "Failed to initialize HTTP client");
        return 0;
    }

    auto gt = ptz.http_request(ptz.base_url + "/welcome/get_time", "GET", "");
    int64_t srv_ts = static_cast<int64_t>(std::time(nullptr));
    if (!gt.date_header.empty()) {
        time_t parsed = ptz.parse_date_header(gt.date_header);
        if (parsed > 0) srv_ts = static_cast<int64_t>(parsed);
    }

    std::string email_enc = ptz.url_encode(ptz.email);
    std::string pass_enc = ptz.url_encode(ptz.password);
    std::string form =
        "email=" + email_enc +
        "&user_name=" + email_enc +
        "&password=" + pass_enc +
        "&browser=Chrome%20120&loginRemToken=&time=" + std::to_string(srv_ts) +
        "&mac=000000000000&grecaptcharesponse=&authcode=";

    auto login_resp = ptz.http_request(ptz.base_url + "/account/login", "POST", form);
    if (!login_resp.ok) {
        std::string msg = "Network error while contacting SpotCam server";
        if (!login_resp.error.empty()) msg += " (" + login_resp.error + ")";
        if (out_err) copy_cstr(out_err, out_err_size, msg);
        return 0;
    }

    int result = -999;
    if (login_resp.status != 200 || !json_get_int(login_resp.body, "result", result) || result != 1) {
        std::string msg;
        if (json_get_string(login_resp.body, "msg", msg) && !msg.empty()) {
            if (out_err) copy_cstr(out_err, out_err_size, msg);
        } else {
            if (out_err) copy_cstr(out_err, out_err_size, "Login failed (HTTP " + std::to_string(login_resp.status) + ")");
        }
        return 0;
    }

    std::string login_uid;
    json_get_string(login_resp.body, "uid", login_uid);

    auto list_resp = ptz.http_request(ptz.base_url + "/myspotcam/myspotcam_json", "POST", "");
    if (!list_resp.ok || list_resp.status != 200) {
        std::string msg = "Failed to fetch camera list (HTTP " + std::to_string(list_resp.status) + ")";
        if (!list_resp.error.empty()) msg += " [" + list_resp.error + "]";
        if (out_err) copy_cstr(out_err, out_err_size, msg);
        return 0;
    }

    auto objects = extract_top_level_json_objects(list_resp.body);
    int count = 0;
    for (const auto& obj : objects) {
        std::string sn;
        if (!json_get_string(obj, "sn", sn) || sn.empty()) continue;

        if (out_cams && count < max_cams) {
            FscCameraInfo& cam = out_cams[count];
            std::memset(&cam, 0, sizeof(cam));
            copy_cstr(cam.sn, sizeof(cam.sn), sn);

            std::string uid_val;
            if (json_get_string(obj, "uid", uid_val) && !uid_val.empty()) {
                copy_cstr(cam.uid, sizeof(cam.uid), uid_val);
            } else if (!login_uid.empty()) {
                copy_cstr(cam.uid, sizeof(cam.uid), login_uid);
            }

            std::string cid_val;
            if (json_get_string(obj, "cid", cid_val)) {
                copy_cstr(cam.cid, sizeof(cam.cid), cid_val);
            }

            std::string cname_val;
            if (json_get_string(obj, "cname", cname_val) && !cname_val.empty()) {
                copy_cstr(cam.cname, sizeof(cam.cname), cname_val);
            } else {
                copy_cstr(cam.cname, sizeof(cam.cname), sn);
            }

            int pt_en = 0;
            if (json_get_int(obj, "pt_enable", pt_en)) cam.pt_enable = pt_en ? 1 : 0;

            int alive = 1;
            if (json_get_int(obj, "alive", alive)) cam.alive = alive ? 1 : 0;
            else cam.alive = 1;
        }
        ++count;
    }

    if (out_count) *out_count = (out_cams && max_cams > 0) ? std::min(count, max_cams) : count;
    log_core("Cloud login & camera list OK: found " + std::to_string(count) + " camera(s)");
    return 1;
}

void fsc_alaw_decode(const uint8_t* src, int16_t* dst, size_t len) {
    if (!src || !dst || len == 0) return;
    if (!g_alaw_ready.load()) init_alaw_table();
    for (size_t i = 0; i < len; ++i) {
        dst[i] = g_alaw_table[src[i]];
    }
}

uint8_t fsc_alaw_encode_sample(int16_t pcm) {
    return encode_alaw_sample_impl(pcm);
}

void fsc_alaw_encode(const int16_t* src, uint8_t* dst, size_t len) {
    if (!src || !dst || len == 0) return;
    for (size_t i = 0; i < len; ++i) {
        dst[i] = encode_alaw_sample_impl(src[i]);
    }
}

struct FscTalkbackClient {
    SockFd fd = kInvalidSock;
    int channel = 0;
    std::atomic<bool> alive{false};
    std::atomic<bool> stop_flag{false};
    std::mutex send_mu;
    std::chrono::steady_clock::time_point last_keepalive {};
    std::vector<uint8_t> pkt_buf;
    std::thread drain_thread;

    void drain_loop() {
        uint8_t hdr[8];
        std::vector<uint8_t> body;
        while (!stop_flag.load()) {
            if (!recv_exact(fd, hdr, sizeof(hdr))) {
                break;
            }
            uint32_t pkt_len = read_be32(hdr);
            if (pkt_len < 4 || pkt_len > kMaxBodyLen) {
                break;
            }
            size_t body_len = pkt_len - 4;
            body.resize(body_len);
            if (!recv_exact(fd, body.data(), body_len)) {
                break;
            }
        }
        alive.store(false);
    }
};

static void set_err(char* out_err, size_t out_err_size, const std::string& msg) {
    if (out_err && out_err_size > 0) {
        copy_cstr(out_err, out_err_size, msg);
    }
}

FscTalkbackClient* fsc_talkback_open(const FscConfig* cfg,
                                     FscTalkbackFormat* out_fmt,
                                     char* out_err,
                                     size_t out_err_size) {
    if (out_fmt) *out_fmt = {};
    if (!cfg || cfg->sn[0] == '\0' || cfg->uid[0] == '\0') {
        set_err(out_err, out_err_size, "Missing camera sn/uid in config");
        return nullptr;
    }

    const std::string sn(cfg->sn);
    const std::string uid(cfg->uid);
    std::string cam_ip(cfg->ip);
    int cam_port = (cfg->port > 0) ? cfg->port : static_cast<int>(kDefaultTcpPort);

    if (cam_ip.empty()) {
        if (!discover_camera(sn, cam_ip, cam_port, 3.0)) {
            set_err(out_err, out_err_size, "Camera not found on LAN");
            return nullptr;
        }
    }

    SockFd fd = connect_tcp_with_timeout(cam_ip, cam_port, kConnectTimeoutMs);
    if (!sock_is_valid(fd)) {
        set_err(out_err, out_err_size, "TCP connect failed: " + last_sock_err());
        return nullptr;
    }

    // Use sub-stream (mode=1) to minimize downlink traffic on the talkback socket.
    const std::string passwd = derive_password(sn, uid);
    auto login_pkt = build_login_packet(passwd, cfg->channel, 1);
    if (!send_all(fd, login_pkt.data(), login_pkt.size())) {
        close_sock(fd);
        set_err(out_err, out_err_size, "Failed sending OWSP login");
        return nullptr;
    }

    bool logged_in = false;
    bool got_talk_resp = false;
    FscTalkbackFormat fmt {};
    std::vector<uint8_t> body_buf;
    std::string seen_tlvs;
    int seen_count = 0;

    auto wait_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(4);
    uint8_t hdr[8];

    while (std::chrono::steady_clock::now() < wait_deadline) {
        if (!recv_exact(fd, hdr, sizeof(hdr))) {
            break;
        }
        uint32_t pkt_len = read_be32(hdr);
        if (pkt_len < 4 || pkt_len > kMaxBodyLen) {
            break;
        }
        size_t body_len = pkt_len - 4;
        body_buf.resize(body_len);
        if (!recv_exact(fd, body_buf.data(), body_len)) {
            break;
        }

        size_t pos = 0;
        while (pos + 4 <= body_len) {
            uint16_t tlv_type = read_le16(body_buf.data() + pos);
            uint16_t tlv_len = read_le16(body_buf.data() + pos + 2);
            pos += 4;

            const uint8_t* val_ptr = body_buf.data() + pos;
            size_t val_len = tlv_len;
            if (tlv_type == 0x0064 || tlv_type == 0x0065) {
                pos = body_len;
                continue;
            }
            if (pos + tlv_len > body_len) break;
            pos += tlv_len;

            if (seen_count < 16) {
                char hex_tag[12];
                std::snprintf(hex_tag, sizeof(hex_tag), "0x%04X", tlv_type);
                if (!seen_tlvs.empty()) seen_tlvs += ",";
                seen_tlvs += hex_tag;
                ++seen_count;
            }

            if (tlv_type == 0x002A) {
                if (val_len < 2) continue;
                uint16_t result = read_le16(val_ptr);
                if (result != 1) {
                    close_sock(fd);
                    set_err(out_err, out_err_size, "Camera login rejected: " + std::to_string(result));
                    return nullptr;
                }
                logged_in = true;
                auto start_pkt = build_talk_cmd_packet(1);
                if (!send_all(fd, start_pkt.data(), start_pkt.size())) {
                    close_sock(fd);
                    set_err(out_err, out_err_size, "Failed sending startTalking (0x014B)");
                    return nullptr;
                }
                wait_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(4);
                log_core("Talkback: login OK, sent startTalking (0x014B cmd=1) to " +
                         cam_ip + ":" + std::to_string(cam_port));
            } else if (tlv_type == 0x014C) {
                std::string hex_dump;
                for (size_t i = 0; i < val_len && i < 32; ++i) {
                    char hb[4];
                    std::snprintf(hb, sizeof(hb), "%02X ", val_ptr[i]);
                    hex_dump += hb;
                }
                if (val_len >= 2) fmt.result = read_le16(val_ptr);
                if (val_len >= 8) fmt.sample_rate = read_le32(val_ptr + 4);
                if (val_len >= 14) fmt.audio_fmt = read_le16(val_ptr + 12);
                if (val_len >= 16) fmt.channels = read_le16(val_ptr + 14);
                if (val_len >= 20) fmt.bits_per_sample = read_le16(val_ptr + 18);
                log_core("Talkback: onTalkingResp (0x014C) len=" + std::to_string(val_len) +
                         " result=" + std::to_string(fmt.result) +
                         " audio_fmt=" + std::to_string(fmt.audio_fmt) +
                         " ch=" + std::to_string(fmt.channels) +
                         " rate=" + std::to_string(fmt.sample_rate) +
                         " bits=" + std::to_string(fmt.bits_per_sample) +
                         " hex=[" + hex_dump + "]");
                got_talk_resp = true;
                break;
            }
        }
        if (got_talk_resp) break;
    }

    if (!logged_in) {
        close_sock(fd);
        set_err(out_err, out_err_size, "Timed out waiting for login response (0x002A); seen=" + seen_tlvs);
        return nullptr;
    }
    if (!got_talk_resp) {
        close_sock(fd);
        set_err(out_err, out_err_size, "Timed out waiting for onTalkingResp (0x014C); seen=" + seen_tlvs);
        return nullptr;
    }
    if (out_fmt) *out_fmt = fmt;
    if (fmt.result != 1) {
        auto stop_pkt = build_talk_cmd_packet(2);
        send_all(fd, stop_pkt.data(), stop_pkt.size());
        close_sock(fd);
        set_err(out_err, out_err_size, "Talkback rejected by camera: result=" + std::to_string(fmt.result));
        return nullptr;
    }

    auto* c = new FscTalkbackClient();
    c->fd = fd;
    c->channel = cfg->channel;
    c->alive.store(true);
    c->stop_flag.store(false);
    c->last_keepalive = std::chrono::steady_clock::now();
    c->drain_thread = std::thread(&FscTalkbackClient::drain_loop, c);
    return c;
}

int fsc_talkback_send_audio(FscTalkbackClient* client,
                            const uint8_t* data,
                            size_t len,
                            uint32_t timestamp_ms) {
    if (!client || !data || len == 0 || len > 65500) return 0;
    if (!client->alive.load() || client->stop_flag.load()) return 0;

    std::lock_guard<std::mutex> lock(client->send_mu);
    if (!sock_is_valid(client->fd) || !client->alive.load()) return 0;

    auto now = std::chrono::steady_clock::now();
    if (std::chrono::duration<double>(now - client->last_keepalive).count() >= 25.0) {
        auto ka = build_keepalive_packet(client->channel);
        if (!send_all(client->fd, ka.data(), ka.size())) {
            client->alive.store(false);
            return 0;
        }
        client->last_keepalive = now;
    }

    const size_t total_size = 24 + len;
    client->pkt_buf.resize(total_size);
    uint8_t* p = client->pkt_buf.data();
    write_be32(p, static_cast<uint32_t>(20 + len));
    write_le32(p + 4, 0);
    write_le16(p + 8, 0x0061);
    write_le16(p + 10, 8);
    p[12] = static_cast<uint8_t>((client->channel + 1) & 0xFF);
    p[13] = 0;
    p[14] = 0;
    p[15] = 0;
    write_le32(p + 16, timestamp_ms);
    write_le16(p + 20, 0x0062);
    write_le16(p + 22, static_cast<uint16_t>(len & 0xFFFF));
    std::memcpy(p + 24, data, len);

    if (!send_all(client->fd, p, total_size)) {
        client->alive.store(false);
        return 0;
    }
    return 1;
}

int fsc_talkback_is_alive(const FscTalkbackClient* client) {
    return (client && client->alive.load() && !client->stop_flag.load()) ? 1 : 0;
}

void fsc_talkback_close(FscTalkbackClient* client) {
    if (!client) return;
    client->stop_flag.store(true);
    {
        std::lock_guard<std::mutex> lock(client->send_mu);
        if (sock_is_valid(client->fd)) {
            auto stop_pkt = build_talk_cmd_packet(2);
            send_all(client->fd, stop_pkt.data(), stop_pkt.size());
        }
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(60));
    if (sock_is_valid(client->fd)) {
        shutdown_sock(client->fd);
    }
    if (client->drain_thread.joinable()) {
        client->drain_thread.join();
    }
    if (sock_is_valid(client->fd)) {
        close_sock(client->fd);
        client->fd = kInvalidSock;
    }
    client->alive.store(false);
    delete client;
}

FscOwspClient* fsc_owsp_create(const FscConfig* cfg, const FscOwspCallbacks* cbs) {
    auto* c = new FscOwspClient();
    if (cfg) c->cfg = *cfg;
    else fsc_config_init_defaults(&c->cfg);
    if (cbs) c->cbs = *cbs;
    c->mode.store(c->cfg.mode ? 1 : 0);
    return c;
}

void fsc_owsp_start(FscOwspClient* client) {
    if (!client || client->worker.joinable()) return;
    client->stop_flag.store(false);
    client->worker = std::thread(&FscOwspClient::run, client);
}

void fsc_owsp_stop(FscOwspClient* client) {
    if (!client) return;
    client->stop_flag.store(true);
    client->kick_sock();
    if (client->worker.joinable()) client->worker.join();
}

void fsc_owsp_destroy(FscOwspClient* client) {
    if (!client) return;
    fsc_owsp_stop(client);
    delete client;
}

void fsc_owsp_switch_mode(FscOwspClient* client, int mode) {
    if (!client) return;
    client->mode.store(mode ? 1 : 0);
    client->reconnect_epoch.fetch_add(1);
    client->kick_sock();
}

void fsc_owsp_reconnect(FscOwspClient* client) {
    if (!client) return;
    client->reconnect_epoch.fetch_add(1);
    client->kick_sock();
}

int fsc_owsp_get_mode(const FscOwspClient* client) {
    return client ? client->mode.load() : 0;
}

int fsc_owsp_is_connected(const FscOwspClient* client) {
    return client ? (client->connected.load() ? 1 : 0) : 0;
}

FscPtzClient* fsc_ptz_create(const FscCloudAuth* auth, const char* sn, const FscPtzCallbacks* cbs) {
    if (!auth) return nullptr;
    return new FscPtzClient(*auth, sn, cbs);
}

void fsc_ptz_start(FscPtzClient* client) {
    if (client) client->start();
}

void fsc_ptz_stop(FscPtzClient* client) {
    if (client) client->stop();
}

void fsc_ptz_destroy(FscPtzClient* client) {
    delete client;
}

int fsc_ptz_is_enabled(const FscPtzClient* client) {
    return (client && client->is_enabled) ? 1 : 0;
}

void fsc_ptz_move(FscPtzClient* client, const char* cmd, int angle, const char* label) {
    if (client) client->enqueue_move(cmd, angle, label);
}

void fsc_ptz_stop_and_clear(FscPtzClient* client) {
    if (client) client->enqueue_stop_and_clear();
}

void fsc_ptz_go_preset(FscPtzClient* client, int index) {
    if (client) client->enqueue_preset(index);
}

int fsc_ptz_self_test(const FscCloudAuth* auth, const char* sn) {
    if (!auth || !auth->enabled) {
        std::printf("{\"login_ok\":false,\"error\":\"cloud_auth_missing\"}\n");
        std::fflush(stdout);
        return 1;
    }
    FscPtzClient ptz(*auth, sn, nullptr);
    if (!ptz.is_enabled) {
        std::printf("{\"login_ok\":false,\"error\":\"curl_init_failed\"}\n");
        std::fflush(stdout);
        return 1;
    }
    bool login_ok = ptz.login();
    bool pt_ok = false;
    long move_http = 0;
    std::string move_body;
    if (login_ok) {
        auto chk = ptz.http_request(
            ptz.base_url + "/ptzcontrol/check_if_the_camera_pt_eva_by_ucid/" + ptz.uid + "/" + ptz.cid,
            "POST", "");
        int chk_res = -999;
        if (chk.ok && chk.status == 200 && json_get_int(chk.body, "result", chk_res) && chk_res == 1) {
            pt_ok = true;
        }
        auto mv = ptz.http_request(
            ptz.base_url + "/ptzcontrol/move/" + ptz.uid + "/" + ptz.cid,
            "POST", "cmd=stop&angle=0");
        move_http = mv.status;
        move_body = mv.body;
    }
    std::printf(
        "{\"login_ok\":%s,\"uid\":\"%s\",\"cid\":\"%s\",\"pt_ok\":%s,\"move_http\":%ld,\"move_body\":\"%s\"}\n",
        login_ok ? "true" : "false",
        json_escape(ptz.uid).c_str(),
        json_escape(ptz.cid).c_str(),
        pt_ok ? "true" : "false",
        move_http,
        json_escape(move_body).c_str());
    std::fflush(stdout);
    return (login_ok && move_http == 200) ? 0 : 1;
}

// MARK: - GitHub Releases Auto-Update

static void parse_semver_triple(const char* ver, int& maj, int& min, int& pat) {
    maj = 0; min = 0; pat = 0;
    if (!ver) return;
    while (*ver == ' ' || *ver == '\t') ++ver;
    if (*ver == 'v' || *ver == 'V') ++ver;
    char* end = nullptr;
    maj = static_cast<int>(std::strtol(ver, &end, 10));
    if (end && *end == '.') {
        ver = end + 1;
        min = static_cast<int>(std::strtol(ver, &end, 10));
        if (end && *end == '.') {
            ver = end + 1;
            pat = static_cast<int>(std::strtol(ver, &end, 10));
        }
    }
}

static std::string strip_version_prefix(const std::string& raw) {
    size_t i = 0;
    while (i < raw.size() && (raw[i] == ' ' || raw[i] == '\t' || raw[i] == '\r' || raw[i] == '\n')) ++i;
    if (i < raw.size() && (raw[i] == 'v' || raw[i] == 'V')) ++i;
    size_t end = raw.size();
    while (end > i && (raw[end - 1] == ' ' || raw[end - 1] == '\t' || raw[end - 1] == '\r' || raw[end - 1] == '\n')) --end;
    return raw.substr(i, end - i);
}

static bool extract_json_array(const std::string& json, const std::string& key, std::string& out_arr) {
    size_t pos = 0;
    if (!json_find_value_pos(json, key, pos) || pos >= json.size() || json[pos] != '[') return false;
    int depth = 0;
    bool in_str = false;
    bool escaped = false;
    for (size_t i = pos; i < json.size(); ++i) {
        char c = json[i];
        if (in_str) {
            if (escaped) escaped = false;
            else if (c == '\\') escaped = true;
            else if (c == '"') in_str = false;
            continue;
        }
        if (c == '"') {
            in_str = true;
            continue;
        }
        if (c == '[') {
            ++depth;
        } else if (c == ']') {
            --depth;
            if (depth == 0) {
                out_arr = json.substr(pos, i - pos + 1);
                return true;
            }
        }
    }
    return false;
}

static bool json_get_top_level_string(const std::string& json, const std::string& key, std::string& out) {
    const std::string needle = "\"" + key + "\"";
    int depth = 0;
    bool in_str = false;
    bool escaped = false;
    for (size_t i = 0; i < json.size(); ++i) {
        char c = json[i];
        if (in_str) {
            if (escaped) escaped = false;
            else if (c == '\\') escaped = true;
            else if (c == '"') in_str = false;
            continue;
        }
        if (c == '{' || c == '[') {
            ++depth;
            continue;
        }
        if (c == '}' || c == ']') {
            if (depth > 0) --depth;
            continue;
        }
        if (c == '"') {
            if (depth == 1 && i + needle.size() <= json.size() &&
                json.compare(i, needle.size(), needle) == 0) {
                size_t after = i + needle.size();
                while (after < json.size() && std::isspace(static_cast<unsigned char>(json[after]))) ++after;
                if (after < json.size() && json[after] == ':') {
                    return json_get_string(json.substr(i), key, out);
                }
            }
            in_str = true;
        }
    }
    return false;
}

#ifdef _WIN32
#ifndef WINHTTP_OPTION_REDIRECT_POLICY
#define WINHTTP_OPTION_REDIRECT_POLICY 88
#endif
#ifndef WINHTTP_OPTION_REDIRECT_POLICY_ALWAYS
#define WINHTTP_OPTION_REDIRECT_POLICY_ALWAYS 2
#endif

static bool winhttp_simple_get_string(const std::string& url,
                                      const std::string& user_agent,
                                      const std::string& accept,
                                      long& out_status,
                                      std::string& out_body,
                                      std::string& out_err) {
    out_status = 0;
    out_body.clear();
    out_err.clear();

    ParsedUrl pu;
    if (!parse_http_url(url, pu)) {
        out_err = "Invalid update URL";
        return false;
    }

    WinHttpSession hs;
    std::wstring host = utf8_to_wide(pu.host);
    std::wstring path = utf8_to_wide(pu.path);

    for (int mode = 0; mode < 3; ++mode) {
        if (!hs.init(mode)) continue;
        HINTERNET hConnect = ::WinHttpConnect(hs.session, host.c_str(), pu.port, 0);
        if (!hConnect) {
            out_err = "WinHttpConnect failed (err=" + std::to_string(::GetLastError()) + ")";
            continue;
        }

        DWORD flags = pu.is_https ? WINHTTP_FLAG_SECURE : 0;
        HINTERNET hRequest = ::WinHttpOpenRequest(hConnect, L"GET", path.c_str(), nullptr,
                                                  WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, flags);
        if (!hRequest) {
            out_err = "WinHttpOpenRequest failed (err=" + std::to_string(::GetLastError()) + ")";
            ::WinHttpCloseHandle(hConnect);
            continue;
        }

        DWORD policy = WINHTTP_OPTION_REDIRECT_POLICY_ALWAYS;
        ::WinHttpSetOption(hRequest, WINHTTP_OPTION_REDIRECT_POLICY, &policy, sizeof(policy));

        winhttp_add_header(hRequest, "Accept: " + accept);
        winhttp_add_header(hRequest, "User-Agent: " + user_agent);

        BOOL ok = ::WinHttpSendRequest(hRequest, WINHTTP_NO_ADDITIONAL_HEADERS, 0,
                                       WINHTTP_NO_REQUEST_DATA, 0, 0, 0);
        DWORD last_err = ok ? 0 : ::GetLastError();
        if (ok) {
            ok = ::WinHttpReceiveResponse(hRequest, nullptr);
            if (!ok) last_err = ::GetLastError();
        }
        if (!ok) {
            out_err = "WinHTTP err=" + std::to_string(last_err);
            if (last_err == 12007) {
                out_err += " host=" + pu.host + " dns=" + diagnose_dns_win(pu.host);
            }
            ::WinHttpCloseHandle(hRequest);
            ::WinHttpCloseHandle(hConnect);
            continue;
        }

        DWORD status = 0;
        DWORD sc_sz = sizeof(status);
        ::WinHttpQueryHeaders(hRequest, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                              WINHTTP_HEADER_NAME_BY_INDEX, &status, &sc_sz, WINHTTP_NO_HEADER_INDEX);
        out_status = static_cast<long>(status);
        out_err.clear();

        std::vector<char> chunk(16384);
        while (true) {
            DWORD read_bytes = 0;
            if (!::WinHttpReadData(hRequest, chunk.data(), static_cast<DWORD>(chunk.size()), &read_bytes) || read_bytes == 0) break;
            out_body.append(chunk.data(), read_bytes);
            if (out_body.size() > 2 * 1024 * 1024) break;
        }

        ::WinHttpCloseHandle(hRequest);
        ::WinHttpCloseHandle(hConnect);
        return true;
    }
    return false;
}

static bool winhttp_download_file(const std::string& url,
                                  const std::string& dest_path,
                                  const std::string& user_agent,
                                  FscDownloadProgressCb progress_cb,
                                  void* user_data,
                                  std::string& out_err) {
    out_err.clear();
    ParsedUrl pu;
    if (!parse_http_url(url, pu)) {
        out_err = "Invalid download URL";
        return false;
    }

    WinHttpSession hs;
    std::wstring host = utf8_to_wide(pu.host);
    std::wstring path = utf8_to_wide(pu.path);

    HINTERNET hConnect = nullptr;
    HINTERNET hRequest = nullptr;
    bool got_response = false;
    for (int mode = 0; mode < 3; ++mode) {
        if (!hs.init(mode)) continue;
        ::WinHttpSetTimeouts(hs.session, 15000, 15000, 30000, 180000);
        hConnect = ::WinHttpConnect(hs.session, host.c_str(), pu.port, 0);
        if (!hConnect) {
            out_err = "WinHttpConnect failed (err=" + std::to_string(::GetLastError()) + ")";
            continue;
        }
        DWORD flags = pu.is_https ? WINHTTP_FLAG_SECURE : 0;
        hRequest = ::WinHttpOpenRequest(hConnect, L"GET", path.c_str(), nullptr,
                                        WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, flags);
        if (!hRequest) {
            out_err = "WinHttpOpenRequest failed (err=" + std::to_string(::GetLastError()) + ")";
            ::WinHttpCloseHandle(hConnect);
            hConnect = nullptr;
            continue;
        }
        DWORD policy = WINHTTP_OPTION_REDIRECT_POLICY_ALWAYS;
        ::WinHttpSetOption(hRequest, WINHTTP_OPTION_REDIRECT_POLICY, &policy, sizeof(policy));
        winhttp_add_header(hRequest, "User-Agent: " + user_agent);
        winhttp_add_header(hRequest, "Accept: application/octet-stream");

        BOOL ok = ::WinHttpSendRequest(hRequest, WINHTTP_NO_ADDITIONAL_HEADERS, 0,
                                       WINHTTP_NO_REQUEST_DATA, 0, 0, 0);
        DWORD last_err = ok ? 0 : ::GetLastError();
        if (ok) {
            ok = ::WinHttpReceiveResponse(hRequest, nullptr);
            if (!ok) last_err = ::GetLastError();
        }
        if (ok) {
            got_response = true;
            out_err.clear();
            break;
        }
        out_err = "WinHTTP err=" + std::to_string(last_err);
        if (last_err == 12007) {
            out_err += " host=" + pu.host + " dns=" + diagnose_dns_win(pu.host);
        }
        ::WinHttpCloseHandle(hRequest);
        ::WinHttpCloseHandle(hConnect);
        hRequest = nullptr;
        hConnect = nullptr;
    }
    if (!got_response) return false;

    DWORD status = 0;
    DWORD sc_sz = sizeof(status);
    ::WinHttpQueryHeaders(hRequest, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                          WINHTTP_HEADER_NAME_BY_INDEX, &status, &sc_sz, WINHTTP_NO_HEADER_INDEX);
    if (status != 200) {
        out_err = "HTTP " + std::to_string(status);
        ::WinHttpCloseHandle(hRequest);
        ::WinHttpCloseHandle(hConnect);
        return false;
    }

    uint64_t total_bytes = 0;
    DWORD cl_bytes = 0;
    ::WinHttpQueryHeaders(hRequest, WINHTTP_QUERY_CONTENT_LENGTH,
                          WINHTTP_HEADER_NAME_BY_INDEX, nullptr, &cl_bytes, WINHTTP_NO_HEADER_INDEX);
    if (::GetLastError() == ERROR_INSUFFICIENT_BUFFER && cl_bytes > 0) {
        std::wstring clbuf(cl_bytes / sizeof(wchar_t) + 1, L'\0');
        if (::WinHttpQueryHeaders(hRequest, WINHTTP_QUERY_CONTENT_LENGTH,
                                  WINHTTP_HEADER_NAME_BY_INDEX, &clbuf[0], &cl_bytes, WINHTTP_NO_HEADER_INDEX)) {
            total_bytes = std::wcstoull(clbuf.c_str(), nullptr, 10);
        }
    }

    std::wstring wdest = utf8_to_wide(dest_path);
    ensure_parent_dirs_win(wdest);
    std::wstring wtmp = wdest + L".tmp";
    HANDLE hFile = ::CreateFileW(wtmp.c_str(), GENERIC_WRITE, 0, nullptr,
                                 CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hFile == INVALID_HANDLE_VALUE) {
        out_err = "Failed to open destination file";
        ::WinHttpCloseHandle(hRequest);
        ::WinHttpCloseHandle(hConnect);
        return false;
    }

    uint64_t downloaded = 0;
    uint64_t last_report = 0;
    std::vector<char> buf(65536);
    bool write_ok = true;
    while (true) {
        DWORD read_bytes = 0;
        if (!::WinHttpReadData(hRequest, buf.data(), static_cast<DWORD>(buf.size()), &read_bytes)) {
            write_ok = false;
            out_err = "Download read interrupted";
            break;
        }
        if (read_bytes == 0) break;
        DWORD written = 0;
        if (!::WriteFile(hFile, buf.data(), read_bytes, &written, nullptr) || written != read_bytes) {
            write_ok = false;
            out_err = "Disk write failed";
            break;
        }
        downloaded += read_bytes;
        if (progress_cb && (downloaded - last_report >= 65536 || (total_bytes > 0 && downloaded >= total_bytes))) {
            progress_cb(user_data, downloaded, total_bytes);
            last_report = downloaded;
        }
    }

    ::FlushFileBuffers(hFile);
    ::CloseHandle(hFile);
    ::WinHttpCloseHandle(hRequest);
    ::WinHttpCloseHandle(hConnect);

    if (!write_ok || downloaded == 0) {
        ::DeleteFileW(wtmp.c_str());
        if (out_err.empty()) out_err = "Empty download";
        return false;
    }
    if (!::MoveFileExW(wtmp.c_str(), wdest.c_str(),
                       MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        ::DeleteFileW(wtmp.c_str());
        out_err = "Failed to finalize download file";
        return false;
    }
    if (progress_cb) progress_cb(user_data, downloaded, total_bytes > 0 ? total_bytes : downloaded);
    return true;
}
#else
struct CurlDownloadCtx {
    int fd = -1;
    uint64_t downloaded = 0;
    uint64_t last_report = 0;
    FscDownloadProgressCb progress_cb = nullptr;
    void* user_data = nullptr;
};

static size_t curl_update_write_cb(char* ptr, size_t size, size_t nmemb, void* userdata) {
    auto* ctx = static_cast<CurlDownloadCtx*>(userdata);
    const size_t total = size * nmemb;
    size_t written = 0;
    while (written < total) {
        ssize_t n = ::write(ctx->fd, ptr + written, total - written);
        if (n < 0) {
            if (errno == EINTR) continue;
            return 0;
        }
        written += static_cast<size_t>(n);
    }
    ctx->downloaded += total;
    return total;
}

static int curl_update_xfer_cb(void* clientp, curl_off_t dltotal, curl_off_t dlnow, curl_off_t, curl_off_t) {
    auto* ctx = static_cast<CurlDownloadCtx*>(clientp);
    if (ctx->progress_cb && dlnow >= 0) {
        uint64_t cur = static_cast<uint64_t>(dlnow);
        uint64_t tot = (dltotal > 0) ? static_cast<uint64_t>(dltotal) : 0;
        if (cur - ctx->last_report >= 65536 || (tot > 0 && cur >= tot)) {
            ctx->progress_cb(ctx->user_data, cur, tot);
            ctx->last_report = cur;
        }
    }
    return 0;
}

static bool curl_simple_get_string(const std::string& url,
                                   const std::string& user_agent,
                                   const std::string& accept,
                                   long& out_status,
                                   std::string& out_body,
                                   std::string& out_err) {
    out_status = 0;
    out_body.clear();
    out_err.clear();
    CURL* curl = curl_easy_init();
    if (!curl) {
        out_err = "Failed to initialize libcurl";
        return false;
    }

    struct curl_slist* headers = nullptr;
    headers = curl_slist_append(headers, ("Accept: " + accept).c_str());

    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(curl, CURLOPT_USERAGENT, user_agent.c_str());
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_MAXREDIRS, 10L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 8L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 15L);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 1L);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 2L);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, &FscPtzClient::write_cb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &out_body);

    CURLcode rc = curl_easy_perform(curl);
    curl_slist_free_all(headers);
    if (rc != CURLE_OK) {
        out_err = curl_easy_strerror(rc);
        curl_easy_cleanup(curl);
        return false;
    }
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &out_status);
    curl_easy_cleanup(curl);
    return true;
}

static bool curl_download_file(const std::string& url,
                               const std::string& dest_path,
                               const std::string& user_agent,
                               FscDownloadProgressCb progress_cb,
                               void* user_data,
                               std::string& out_err) {
    out_err.clear();
    ensure_parent_dirs(dest_path);
    std::string tmp = dest_path + ".tmp";
    int fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0755);
    if (fd < 0) {
        out_err = std::strerror(errno);
        return false;
    }

    CURL* curl = curl_easy_init();
    if (!curl) {
        ::close(fd);
        ::unlink(tmp.c_str());
        out_err = "Failed to initialize libcurl";
        return false;
    }

    CurlDownloadCtx ctx;
    ctx.fd = fd;
    ctx.progress_cb = progress_cb;
    ctx.user_data = user_data;

    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_USERAGENT, user_agent.c_str());
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_MAXREDIRS, 10L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 10L);
    curl_easy_setopt(curl, CURLOPT_LOW_SPEED_LIMIT, 1024L);
    curl_easy_setopt(curl, CURLOPT_LOW_SPEED_TIME, 30L);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 1L);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 2L);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, &curl_update_write_cb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &ctx);
    curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, &curl_update_xfer_cb);
    curl_easy_setopt(curl, CURLOPT_XFERINFODATA, &ctx);

    CURLcode rc = curl_easy_perform(curl);
    long status = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status);
    curl_easy_cleanup(curl);

    ::fsync(fd);
    ::close(fd);

    if (rc != CURLE_OK) {
        ::unlink(tmp.c_str());
        out_err = curl_easy_strerror(rc);
        return false;
    }
    if (status != 200) {
        ::unlink(tmp.c_str());
        out_err = "HTTP " + std::to_string(status);
        return false;
    }
    if (ctx.downloaded == 0) {
        ::unlink(tmp.c_str());
        out_err = "Empty download";
        return false;
    }
    if (::rename(tmp.c_str(), dest_path.c_str()) != 0) {
        ::unlink(tmp.c_str());
        out_err = std::strerror(errno);
        return false;
    }
    if (progress_cb) progress_cb(user_data, ctx.downloaded, ctx.downloaded);
    return true;
}
#endif

const char* fsc_app_version(void) {
    return FSC_APP_VERSION;
}

const char* fsc_github_repo(void) {
    const char* env_repo = std::getenv("FSC_GITHUB_REPO");
    if (env_repo && env_repo[0] != '\0') return env_repo;
    return FSC_GITHUB_REPO;
}

int fsc_compare_versions(const char* a, const char* b) {
    int amaj = 0, amin = 0, apat = 0;
    int bmaj = 0, bmin = 0, bpat = 0;
    parse_semver_triple(a, amaj, amin, apat);
    parse_semver_triple(b, bmaj, bmin, bpat);
    if (amaj != bmaj) return (amaj > bmaj) ? 1 : -1;
    if (amin != bmin) return (amin > bmin) ? 1 : -1;
    if (apat != bpat) return (apat > bpat) ? 1 : -1;
    return 0;
}

int fsc_update_check(const char* repo,
                     const char* current_version,
                     const char* asset_name,
                     FscUpdateInfo* out_info) {
    if (!out_info) return 0;
    std::memset(out_info, 0, sizeof(*out_info));

    std::string use_repo = (repo && repo[0] != '\0') ? repo : fsc_github_repo();
    std::string cur_ver = strip_version_prefix((current_version && current_version[0] != '\0')
                                                   ? current_version
                                                   : fsc_app_version());
    std::string want_asset = (asset_name && asset_name[0] != '\0') ? asset_name : "";

    copy_cstr(out_info->current_version, sizeof(out_info->current_version), cur_ver);
    copy_cstr(out_info->asset_name, sizeof(out_info->asset_name), want_asset);

    std::string api_url;
    const char* env_api = std::getenv("FSC_UPDATE_API_URL");
    if (env_api && env_api[0] != '\0') {
        api_url = env_api;
    } else {
        api_url = "https://api.github.com/repos/" + use_repo + "/releases/latest";
    }

    const std::string ua = "FreeSpotCam/" + cur_ver;
    long status = 0;
    std::string body;
    std::string err;
#ifdef _WIN32
    bool ok = winhttp_simple_get_string(api_url, ua, "application/vnd.github+json", status, body, err);
#else
    bool ok = curl_simple_get_string(api_url, ua, "application/vnd.github+json", status, body, err);
#endif
    if (!ok) {
        copy_cstr(out_info->error, sizeof(out_info->error), err);
        return 0;
    }
    if (status == 404) {
        copy_cstr(out_info->error, sizeof(out_info->error), "No published releases yet");
        return 0;
    }
    if (status != 200) {
        copy_cstr(out_info->error, sizeof(out_info->error), "HTTP " + std::to_string(status));
        return 0;
    }

    std::string tag, html_url, notes;
    if (!json_get_top_level_string(body, "tag_name", tag) || tag.empty()) {
        copy_cstr(out_info->error, sizeof(out_info->error), "Invalid release JSON (missing tag_name)");
        return 0;
    }
    std::string latest_ver = strip_version_prefix(tag);
    json_get_top_level_string(body, "html_url", html_url);
    json_get_top_level_string(body, "body", notes);
    if (notes.size() > 480) notes = notes.substr(0, 480) + "...";

    copy_cstr(out_info->latest_version, sizeof(out_info->latest_version), latest_ver);
    copy_cstr(out_info->html_url, sizeof(out_info->html_url), html_url);
    copy_cstr(out_info->release_notes, sizeof(out_info->release_notes), notes);

    std::string dl_url;
    std::string assets_arr;
    if (!want_asset.empty() && extract_json_array(body, "assets", assets_arr)) {
        auto objects = extract_top_level_json_objects(assets_arr);
        for (const auto& obj : objects) {
            std::string name, url;
            if (json_get_string(obj, "name", name) && name == want_asset) {
                if (json_get_string(obj, "browser_download_url", url) && !url.empty()) {
                    dl_url = url;
                    break;
                }
            }
        }
    }
    copy_cstr(out_info->download_url, sizeof(out_info->download_url), dl_url);

    int cmp = fsc_compare_versions(latest_ver.c_str(), cur_ver.c_str());
    if (cmp > 0 && !dl_url.empty()) {
        out_info->available = 1;
    } else {
        out_info->available = 0;
    }
    return 1;
}

int fsc_update_download(const char* url,
                        const char* dest_path,
                        FscDownloadProgressCb progress_cb,
                        void* user_data,
                        char* out_err,
                        size_t out_err_size) {
    if (out_err && out_err_size > 0) out_err[0] = '\0';
    if (!url || !url[0] || !dest_path || !dest_path[0]) {
        if (out_err) copy_cstr(out_err, out_err_size, "Invalid download arguments");
        return 0;
    }
    std::string ua = std::string("FreeSpotCam/") + fsc_app_version();
    std::string err;
#ifdef _WIN32
    bool ok = winhttp_download_file(url, dest_path, ua, progress_cb, user_data, err);
#else
    bool ok = curl_download_file(url, dest_path, ua, progress_cb, user_data, err);
#endif
    if (!ok && out_err) copy_cstr(out_err, out_err_size, err);
    return ok ? 1 : 0;
}

} // extern "C"

// MARK: - Self-Contained QR Code Encoder (ISO/IEC 18004 Version 3-M, 29x29)

namespace {

uint8_t qr_gf256_mul(uint8_t a, uint8_t b) {
    uint8_t res = 0;
    for (int i = 0; i < 8; ++i) {
        if (b & 1) res ^= a;
        bool hi = (a & 0x80) != 0;
        a <<= 1;
        if (hi) a ^= 0x1D;
        b >>= 1;
    }
    return res;
}

std::vector<uint8_t> qr_rs_remainder(const std::vector<uint8_t>& data, int degree) {
    std::vector<uint8_t> gen(static_cast<size_t>(degree), 0);
    gen[static_cast<size_t>(degree - 1)] = 1;
    uint8_t root = 1;
    for (int i = 0; i < degree; ++i) {
        for (int j = 0; j < degree; ++j) {
            gen[static_cast<size_t>(j)] = qr_gf256_mul(gen[static_cast<size_t>(j)], root);
            if (j + 1 < degree) gen[static_cast<size_t>(j)] ^= gen[static_cast<size_t>(j + 1)];
        }
        root = qr_gf256_mul(root, 0x02);
    }
    std::vector<uint8_t> rem(static_cast<size_t>(degree), 0);
    for (uint8_t b : data) {
        uint8_t factor = b ^ rem[0];
        std::memmove(rem.data(), rem.data() + 1, static_cast<size_t>(degree - 1));
        rem[static_cast<size_t>(degree - 1)] = 0;
        for (int j = 0; j < degree; ++j) {
            rem[static_cast<size_t>(j)] ^= qr_gf256_mul(gen[static_cast<size_t>(j)], factor);
        }
    }
    return rem;
}

bool qr_mask_bit(int mask, int x, int y) {
    switch (mask) {
        case 0: return ((x + y) % 2) == 0;
        case 1: return (y % 2) == 0;
        case 2: return (x % 3) == 0;
        case 3: return ((x + y) % 3) == 0;
        case 4: return (((y / 2) + (x / 3)) % 2) == 0;
        case 5: return ((x * y) % 2 + (x * y) % 3) == 0;
        case 6: return (((x * y) % 2 + (x * y) % 3) % 2) == 0;
        case 7: return (((x + y) % 2 + (x * y) % 3) % 2) == 0;
        default: return false;
    }
}

void qr_draw_format_bits(std::vector<uint8_t>& mod, int size, int mask) {
    uint32_t data = static_cast<uint32_t>((0u << 3) | (mask & 7));
    uint32_t rem = data;
    for (int i = 0; i < 10; ++i) {
        rem = (rem << 1) ^ ((rem >> 9) * 0x537u);
    }
    uint32_t bits = ((data << 10) | rem) ^ 0x5412u;
    auto setm = [&](int x, int y, bool v) {
        mod[static_cast<size_t>(y * size + x)] = v ? 1 : 0;
    };
    for (int i = 0; i <= 5; ++i) setm(8, i, ((bits >> i) & 1u) != 0);
    setm(8, 7, ((bits >> 6) & 1u) != 0);
    setm(8, 8, ((bits >> 7) & 1u) != 0);
    setm(7, 8, ((bits >> 8) & 1u) != 0);
    for (int i = 9; i < 15; ++i) setm(14 - i, 8, ((bits >> i) & 1u) != 0);
    for (int i = 0; i < 8; ++i) setm(size - 1 - i, 8, ((bits >> i) & 1u) != 0);
    for (int i = 8; i < 15; ++i) setm(8, size - 15 + i, ((bits >> i) & 1u) != 0);
    setm(8, size - 8, true);
}

int qr_finder_penalty(const std::array<int, 7>& hist) {
    int n = hist[1];
    bool core = (n > 0 && hist[2] == n && hist[3] == 3 * n && hist[4] == n && hist[5] == n);
    int count = 0;
    if (core && hist[0] >= 4 * n && hist[6] >= n) ++count;
    if (core && hist[6] >= 4 * n && hist[0] >= n) ++count;
    return count;
}

int qr_penalty_score(const std::vector<uint8_t>& mod, int size) {
    int penalty = 0;
    auto getm = [&](int x, int y) { return mod[static_cast<size_t>(y * size + x)] != 0; };
    for (int y = 0; y < size; ++y) {
        bool run_color = false;
        int run_x = 0;
        std::array<int, 7> hist {};
        auto push_run = [&](int len) {
            for (int i = 6; i > 0; --i) hist[i] = hist[i - 1];
            hist[0] = len;
        };
        for (int x = 0; x < size; ++x) {
            bool c = getm(x, y);
            if (c == run_color) {
                ++run_x;
                if (run_x == 5) penalty += 3;
                else if (run_x > 5) penalty += 1;
            } else {
                push_run(run_x);
                if (!run_color) penalty += 40 * qr_finder_penalty(hist);
                run_color = c;
                run_x = 1;
            }
        }
        push_run(run_x);
        if (run_color) push_run(0);
        penalty += 40 * qr_finder_penalty(hist);
    }
    for (int x = 0; x < size; ++x) {
        bool run_color = false;
        int run_y = 0;
        std::array<int, 7> hist {};
        auto push_run = [&](int len) {
            for (int i = 6; i > 0; --i) hist[i] = hist[i - 1];
            hist[0] = len;
        };
        for (int y = 0; y < size; ++y) {
            bool c = getm(x, y);
            if (c == run_color) {
                ++run_y;
                if (run_y == 5) penalty += 3;
                else if (run_y > 5) penalty += 1;
            } else {
                push_run(run_y);
                if (!run_color) penalty += 40 * qr_finder_penalty(hist);
                run_color = c;
                run_y = 1;
            }
        }
        push_run(run_y);
        if (run_color) push_run(0);
        penalty += 40 * qr_finder_penalty(hist);
    }
    for (int y = 0; y < size - 1; ++y) {
        for (int x = 0; x < size - 1; ++x) {
            bool c = getm(x, y);
            if (c == getm(x + 1, y) && c == getm(x, y + 1) && c == getm(x + 1, y + 1)) penalty += 3;
        }
    }
    int dark = 0;
    for (uint8_t v : mod) dark += (v != 0) ? 1 : 0;
    int total = size * size;
    int k = (std::abs(dark * 20 - total * 10) + total - 1) / total - 1;
    if (k > 0) penalty += k * 10;
    return penalty;
}

// MARK: - Cross-Platform Phone Web Setup Portal

std::string setup_url_decode(const std::string& in) {
    std::string out;
    out.reserve(in.size());
    auto hex_val = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    for (size_t i = 0; i < in.size(); ++i) {
        if (in[i] == '+') {
            out.push_back(' ');
        } else if (in[i] == '%' && i + 2 < in.size()) {
            int hi = hex_val(in[i + 1]);
            int lo = hex_val(in[i + 2]);
            if (hi >= 0 && lo >= 0) {
                out.push_back(static_cast<char>((hi << 4) | lo));
                i += 2;
            } else {
                out.push_back(in[i]);
            }
        } else {
            out.push_back(in[i]);
        }
    }
    return out;
}

std::string setup_form_get(const std::string& body, const std::string& key) {
    size_t pos = 0;
    while (pos <= body.size()) {
        size_t amp = body.find('&', pos);
        std::string pair = (amp == std::string::npos) ? body.substr(pos) : body.substr(pos, amp - pos);
        size_t eq = pair.find('=');
        if (eq != std::string::npos && pair.substr(0, eq) == key) {
            return setup_url_decode(pair.substr(eq + 1));
        }
        if (amp == std::string::npos) break;
        pos = amp + 1;
    }
    return "";
}

std::string setup_extract_field(const std::string& body, const std::string& content_type, const std::string& key) {
    std::string trimmed = body;
    while (!trimmed.empty() && std::isspace(static_cast<unsigned char>(trimmed.front()))) trimmed.erase(trimmed.begin());
    if (content_type.find("json") != std::string::npos || (!trimmed.empty() && trimmed.front() == '{')) {
        std::string val;
        if (json_get_string(trimmed, key, val)) return val;
        return "";
    }
    return setup_form_get(body, key);
}

void remove_file_portable(const std::string& path) {
    if (path.empty()) return;
#ifdef _WIN32
    ::DeleteFileW(utf8_to_wide(path).c_str());
#else
    ::unlink(path.c_str());
#endif
}

const char kUnifiedSetupHtml[] = R"HTML(<!DOCTYPE html>
<html lang="zh-Hant">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1,maximum-scale=1">
<title>FreeSpotCam 掃碼設定</title>
<style>
  *{box-sizing:border-box}
  body{margin:0;padding:18px;font-family:-apple-system,BlinkMacSystemFont,"Segoe UI",Roboto,sans-serif;background:#0f141c;color:#f1f5f9;min-height:100vh}
  .card{max-width:440px;margin:0 auto;background:#1a2230;border:1px solid #2c3a4f;border-radius:16px;padding:20px;box-shadow:0 12px 32px rgba(0,0,0,.45)}
  h1{margin:0 0 6px;font-size:20px;font-weight:700}
  .sub{margin:0 0 16px;color:#94a3b8;font-size:13px;line-height:1.45}
  .status{background:#111827;border:1px solid #2b394e;border-radius:10px;padding:11px 13px;font-size:13px;margin-bottom:16px;line-height:1.5}
  label{display:block;font-size:13px;color:#cbd5e1;margin:10px 0 5px;font-weight:600}
  input,select{width:100%;padding:12px;border-radius:10px;border:1px solid #334155;background:#0f172a;color:#f8fafc;font-size:16px;outline:none}
  input:focus,select:focus{border-color:#38bdf8}
  button{width:100%;margin-top:14px;padding:13px;border:0;border-radius:10px;font-size:16px;font-weight:600;cursor:pointer;color:#fff;background:#0284c7}
  button:disabled{opacity:.5;cursor:not-allowed}
  .btn-ok{background:#16a34a}
  .btn-sub{background:#475569}
  .btn-danger{background:#dc2626;margin-top:10px}
  .msg{margin-top:12px;font-size:13px;min-height:18px;line-height:1.4}
  .ok{color:#4ade80}.err{color:#f87171}.info{color:#93c5fd}
  details{margin-top:12px}
  summary{color:#94a3b8;font-size:13px;cursor:pointer;user-select:none}
  hr{border:0;border-top:1px solid #2c3a4f;margin:18px 0}
  .hidden{display:none}
</style>
</head>
<body>
<div class="card">
  <h1>FreeSpotCam 掃碼設定</h1>
  <p class="sub">使用 SpotCam 一般版帳號登入，選擇攝影機後會自動儲存並切換為 1080p 區網直連畫面。</p>
  <div id="status" class="status">讀取目前狀態中…</div>

  <form id="loginForm">
    <label for="email">帳號 (Email)</label>
    <input id="email" type="email" autocomplete="username" placeholder="name@example.com" required>
    <label for="password">密碼</label>
    <input id="password" type="password" autocomplete="current-password" placeholder="輸入 SpotCam 密碼" required>
    <details>
      <summary>進階設定（伺服器網址）</summary>
      <label for="baseUrl">伺服器</label>
      <input id="baseUrl" type="url" value="https://www.myspotcam.com">
    </details>
    <button id="loginBtn" type="submit">登入並讀取攝影機</button>
  </form>

  <div id="loginMsg" class="msg"></div>

  <div id="camSection" class="hidden">
    <hr>
    <label for="camSelect">選擇攝影機</label>
    <select id="camSelect"></select>
    <button id="saveBtn" class="btn-ok" type="button">儲存並切換播放</button>
    <div id="saveMsg" class="msg"></div>
  </div>

  <details>
    <summary>進階：離線／手動輸入攝影機（SN / UID）</summary>
    <form id="manualForm">
      <label for="manualSn">攝影機序號 (SN)</label>
      <input id="manualSn" type="text" placeholder="例如 YOUR_CAMERA_SN" required>
      <label for="manualUid">UID</label>
      <input id="manualUid" type="text" placeholder="例如 YOUR_UID" required>
      <label for="manualIp">區網 IP（可留空自動探索）</label>
      <input id="manualIp" type="text" placeholder="例如 192.168.1.50">
      <button id="manualBtn" class="btn-sub" type="submit">儲存手動設定</button>
    </form>
    <div id="manualMsg" class="msg"></div>
  </details>

  <div id="logoutSection" class="hidden">
    <hr>
    <button id="logoutBtn" class="btn-danger" type="button">登出目前帳號</button>
  </div>
</div>
<script>
const statusEl = document.getElementById('status');
const loginForm = document.getElementById('loginForm');
const loginBtn = document.getElementById('loginBtn');
const loginMsg = document.getElementById('loginMsg');
const camSection = document.getElementById('camSection');
const camSelect = document.getElementById('camSelect');
const saveBtn = document.getElementById('saveBtn');
const saveMsg = document.getElementById('saveMsg');
const manualForm = document.getElementById('manualForm');
const manualBtn = document.getElementById('manualBtn');
const manualMsg = document.getElementById('manualMsg');
const logoutSection = document.getElementById('logoutSection');
const logoutBtn = document.getElementById('logoutBtn');
const emailEl = document.getElementById('email');
const passEl = document.getElementById('password');
const baseUrlEl = document.getElementById('baseUrl');
const manualSnEl = document.getElementById('manualSn');
const manualUidEl = document.getElementById('manualUid');
const manualIpEl = document.getElementById('manualIp');

let currentSn = '';

function setMsg(el, text, cls) {
  el.textContent = text || '';
  el.className = 'msg ' + (cls || '');
}

function esc(s) {
  return String(s || '').replace(/[&<>"']/g, c => ({'&':'&amp;','<':'&lt;','>':'&gt;','"':'&quot;',"'":'&#39;'}[c]));
}

async function loadStatus() {
  try {
    const r = await fetch('/api/status');
    const d = await r.json();
    currentSn = d.sn || '';
    if (d.email && !emailEl.value) emailEl.value = d.email;
    if (d.sn && !manualSnEl.value) manualSnEl.value = d.sn;
    if (d.uid && !manualUidEl.value) manualUidEl.value = d.uid;
    if (d.logged_in) {
      statusEl.innerHTML = '已登入：<b>' + esc(d.email) + '</b><br>目前攝影機：<b>' + esc(d.sn) + '</b>' + (d.ptz_enabled ? ' (PTZ 啟用)' : '');
      logoutSection.classList.remove('hidden');
    } else if (d.sn) {
      statusEl.innerHTML = '目前攝影機：<b>' + esc(d.sn) + '</b>（尚未登入雲端 PTZ）';
      logoutSection.classList.add('hidden');
    } else {
      statusEl.textContent = '尚未設定 SpotCam 攝影機';
      logoutSection.classList.add('hidden');
    }
  } catch (e) {
    statusEl.textContent = '無法讀取狀態：' + e.message;
  }
}

loginForm.addEventListener('submit', async (ev) => {
  ev.preventDefault();
  loginBtn.disabled = true;
  setMsg(loginMsg, '正在登入 SpotCam 雲端…', 'info');
  setMsg(saveMsg, '', '');
  try {
    const r = await fetch('/api/login', {
      method: 'POST',
      headers: {'Content-Type': 'application/json'},
      body: JSON.stringify({
        email: emailEl.value.trim(),
        password: passEl.value,
        base_url: baseUrlEl.value.trim()
      })
    });
    const d = await r.json();
    if (!d.ok) {
      setMsg(loginMsg, d.error || '登入失敗', 'err');
      camSection.classList.add('hidden');
      return;
    }
    const cams = d.cameras || [];
    if (cams.length === 0) {
      setMsg(loginMsg, '登入成功，但此帳號找不到攝影機', 'err');
      camSection.classList.add('hidden');
      return;
    }
    camSelect.innerHTML = '';
    cams.forEach(c => {
      const opt = document.createElement('option');
      opt.value = c.sn;
      opt.textContent = (c.cname || c.sn) + ' (' + c.sn + ')' + (c.pt_enable ? ' • PTZ' : '') + (c.alive ? '' : ' [離線]');
      if (c.sn === currentSn) opt.selected = true;
      camSelect.appendChild(opt);
    });
    camSection.classList.remove('hidden');
    setMsg(loginMsg, '登入成功，共找到 ' + cams.length + ' 台攝影機', 'ok');
  } catch (e) {
    setMsg(loginMsg, '連線失敗：' + e.message, 'err');
  } finally {
    loginBtn.disabled = false;
  }
});

saveBtn.addEventListener('click', async () => {
  saveBtn.disabled = true;
  setMsg(saveMsg, '正在儲存並重新連線…', 'info');
  try {
    const r = await fetch('/api/select', {
      method: 'POST',
      headers: {'Content-Type': 'application/json'},
      body: JSON.stringify({sn: camSelect.value})
    });
    const d = await r.json();
    if (!d.ok) {
      setMsg(saveMsg, d.error || '儲存失敗', 'err');
      saveBtn.disabled = false;
      return;
    }
    setMsg(saveMsg, '已儲存 ' + (d.cname || d.sn) + '！畫面切換中，此網頁將於 3 秒後自動關閉。', 'ok');
    loadStatus();
  } catch (e) {
    setMsg(saveMsg, '儲存失敗：' + e.message, 'err');
    saveBtn.disabled = false;
  }
});

manualForm.addEventListener('submit', async (ev) => {
  ev.preventDefault();
  manualBtn.disabled = true;
  setMsg(manualMsg, '正在儲存手動設定…', 'info');
  try {
    const r = await fetch('/api/manual', {
      method: 'POST',
      headers: {'Content-Type': 'application/json'},
      body: JSON.stringify({
        sn: manualSnEl.value.trim(),
        uid: manualUidEl.value.trim(),
        ip: manualIpEl.value.trim()
      })
    });
    const d = await r.json();
    if (!d.ok) {
      setMsg(manualMsg, d.error || '儲存失敗', 'err');
      return;
    }
    setMsg(manualMsg, '已儲存 ' + d.sn + '！畫面切換中，此網頁將於 3 秒後自動關閉。', 'ok');
    loadStatus();
  } catch (e) {
    setMsg(manualMsg, '儲存失敗：' + e.message, 'err');
  } finally {
    manualBtn.disabled = false;
  }
});

logoutBtn.addEventListener('click', async () => {
  if (!confirm('確定要登出目前帳號並移除本機 cloud_auth.json 嗎？')) return;
  logoutBtn.disabled = true;
  try {
    const r = await fetch('/api/logout', {method: 'POST'});
    const d = await r.json();
    if (d.ok) {
      setMsg(loginMsg, '已登出目前帳號', 'info');
      camSection.classList.add('hidden');
      loadStatus();
    }
  } finally {
    logoutBtn.disabled = false;
  }
});

loadStatus();
</script>
</body>
</html>
)HTML";

} // namespace

struct FscSetupServer {
    int base_port = 8099;
    int bound_port = 8099;
    std::string cfg_save_path;
    std::string auth_save_path;
    FscSetupCallbacks cbs {};

    std::atomic<bool> stop_flag{false};
    std::atomic<bool> running{false};
    mutable std::mutex mu;
    SockFd listen_fd = kInvalidSock;
    std::thread worker;

    std::string lan_ip = "127.0.0.1";
    FscConfig cur_cfg {};
    FscCloudAuth cur_auth {};
    bool cur_ptz_enabled = false;

    std::string pending_base_url;
    std::string pending_email;
    std::string pending_password;
    std::vector<FscCameraInfo> pending_cams;

    bool auto_stop_pending = false;
    std::chrono::steady_clock::time_point auto_stop_at {};

    void notify_state(bool is_run) {
        if (!cbs.on_state_changed) return;
        std::string url;
        if (is_run) {
            std::lock_guard<std::mutex> lock(mu);
            url = "http://" + (lan_ip.empty() ? "127.0.0.1" : lan_ip) + ":" + std::to_string(bound_port);
        }
        cbs.on_state_changed(cbs.user_data, is_run ? 1 : 0, url.c_str());
    }

    void refresh_lan_ip() {
        char buf[64] {};
        fsc_detect_lan_ip(buf, sizeof(buf));
        std::lock_guard<std::mutex> lock(mu);
        lan_ip = buf[0] ? buf : "127.0.0.1";
    }

    bool start() {
        if (running.load()) return true;
        if (worker.joinable()) worker.join();
        refresh_lan_ip();
        stop_flag.store(false);
        {
            std::lock_guard<std::mutex> lock(mu);
            auto_stop_pending = false;
        }

        SockFd fd = kInvalidSock;
        int chosen_port = base_port;
        for (int p = base_port; p <= base_port + 10; ++p) {
            if (p <= 0 || p >= 65536) continue;
            SockFd cand = ::socket(AF_INET, SOCK_STREAM, 0);
            if (!sock_is_valid(cand)) continue;
            int yes = 1;
#ifdef _WIN32
            ::setsockopt(cand, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&yes), sizeof(yes));
#else
            ::setsockopt(cand, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
#endif
            struct sockaddr_in addr {};
            addr.sin_family = AF_INET;
            addr.sin_addr.s_addr = htonl(INADDR_ANY);
            addr.sin_port = htons(static_cast<uint16_t>(p));
            if (::bind(cand, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) == 0 &&
                ::listen(cand, 8) == 0) {
                fd = cand;
                chosen_port = p;
                break;
            }
            close_sock(cand);
        }
        if (!sock_is_valid(fd)) {
            log_core("SetupServer failed to bind ports " + std::to_string(base_port) + "-" + std::to_string(base_port + 10));
            return false;
        }

#ifdef _WIN32
        u_long nb = 1;
        ::ioctlsocket(fd, FIONBIO, &nb);
#else
        int fl = ::fcntl(fd, F_GETFL, 0);
        if (fl >= 0) ::fcntl(fd, F_SETFL, fl | O_NONBLOCK);
#endif
        {
            std::lock_guard<std::mutex> lock(mu);
            listen_fd = fd;
            bound_port = chosen_port;
        }
        running.store(true);
        worker = std::thread(&FscSetupServer::serve_loop, this);
        log_core("QR Setup portal started at http://" + lan_ip + ":" + std::to_string(chosen_port));
        notify_state(true);
        return true;
    }

    void stop() {
        stop_flag.store(true);
        SockFd fd = kInvalidSock;
        {
            std::lock_guard<std::mutex> lock(mu);
            fd = listen_fd;
            listen_fd = kInvalidSock;
            auto_stop_pending = false;
        }
        if (sock_is_valid(fd)) close_sock(fd);
        if (worker.joinable() && std::this_thread::get_id() != worker.get_id()) {
            worker.join();
        }
        bool was = running.exchange(false);
        if (was) notify_state(false);
    }

    static void send_http(SockFd cfd, int status, const char* status_text,
                          const char* content_type, const std::string& body) {
        std::ostringstream oss;
        oss << "HTTP/1.1 " << status << " " << status_text << "\r\n"
            << "Content-Type: " << content_type << "\r\n"
            << "Content-Length: " << body.size() << "\r\n"
            << "Cache-Control: no-store\r\n"
            << "Connection: close\r\n\r\n";
        std::string hdr = oss.str();
        send_all(cfd, reinterpret_cast<const uint8_t*>(hdr.data()), hdr.size());
        if (!body.empty()) {
            send_all(cfd, reinterpret_cast<const uint8_t*>(body.data()), body.size());
        }
    }

    static void graceful_close_client(SockFd cfd) {
#ifdef _WIN32
        ::shutdown(cfd, SD_SEND);
        DWORD drain_tv = 150;
        ::setsockopt(cfd, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&drain_tv), sizeof(drain_tv));
#else
        ::shutdown(cfd, SHUT_WR);
        struct timeval drain_tv {0, 150000};
        ::setsockopt(cfd, SOL_SOCKET, SO_RCVTIMEO, &drain_tv, sizeof(drain_tv));
#endif
        char drain_buf[256];
        size_t total = 0;
        while (total < 1024) {
            auto n = ::recv(cfd, drain_buf, sizeof(drain_buf), 0);
            if (n <= 0) break;
            total += static_cast<size_t>(n);
        }
        close_sock(cfd);
    }

    static std::string last_os_error_str() {
#ifdef _WIN32
        return "err=" + std::to_string(::GetLastError());
#else
        return "errno=" + std::to_string(errno);
#endif
    }

    void serve_loop() {
        bool auto_closed = false;
        while (!stop_flag.load()) {
            SockFd lfd = kInvalidSock;
            {
                std::lock_guard<std::mutex> lock(mu);
                lfd = listen_fd;
                if (auto_stop_pending && std::chrono::steady_clock::now() >= auto_stop_at) {
                    auto_stop_pending = false;
                    auto_closed = true;
                    break;
                }
            }
            if (!sock_is_valid(lfd)) break;

#ifdef _WIN32
            WSAPOLLFD pfd {};
            pfd.fd = lfd;
            pfd.events = POLLRDNORM;
            int prc = ::WSAPoll(&pfd, 1, 200);
            if (prc <= 0 || !(pfd.revents & POLLRDNORM)) continue;
#else
            struct pollfd pfd {};
            pfd.fd = lfd;
            pfd.events = POLLIN;
            int prc = ::poll(&pfd, 1, 200);
            if (prc <= 0 || !(pfd.revents & POLLIN)) continue;
#endif
            struct sockaddr_in cli {};
            socklen_t cli_len = sizeof(cli);
            SockFd cfd = ::accept(lfd, reinterpret_cast<struct sockaddr*>(&cli), &cli_len);
            if (!sock_is_valid(cfd)) continue;

            handle_client(cfd);
            graceful_close_client(cfd);
        }

        if (auto_closed) {
            SockFd fd = kInvalidSock;
            {
                std::lock_guard<std::mutex> lock(mu);
                fd = listen_fd;
                listen_fd = kInvalidSock;
            }
            if (sock_is_valid(fd)) close_sock(fd);
            running.store(false);
            log_core("QR Setup portal auto-closed after configuration");
            notify_state(false);
        } else {
            running.store(false);
        }
    }

    void handle_client(SockFd cfd) {
#ifdef _WIN32
        // Winsock2 accept() inherits non-blocking mode from listen_fd; restore blocking mode
        // so SO_RCVTIMEO/SO_SNDTIMEO apply and split TCP POST headers/body do not fail with WSAEWOULDBLOCK.
        u_long nb = 0;
        ::ioctlsocket(cfd, FIONBIO, &nb);
        int one = 1;
        ::setsockopt(cfd, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&one), sizeof(one));
        DWORD tv = 5000;
        ::setsockopt(cfd, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&tv), sizeof(tv));
        ::setsockopt(cfd, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&tv), sizeof(tv));
#else
        int fl = ::fcntl(cfd, F_GETFL, 0);
        if (fl >= 0 && (fl & O_NONBLOCK)) ::fcntl(cfd, F_SETFL, fl & ~O_NONBLOCK);
        int one = 1;
        ::setsockopt(cfd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
#ifdef SO_NOSIGPIPE
        ::setsockopt(cfd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
        struct timeval tv {5, 0};
        ::setsockopt(cfd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        ::setsockopt(cfd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
#endif
        std::string req;
        req.reserve(4096);
        char buf[2048];
        size_t header_end = std::string::npos;
        size_t content_len = 0;
        bool sent_100_continue = false;

        while (req.size() < 65536) {
            auto n = ::recv(cfd, buf, sizeof(buf), 0);
            if (n < 0) {
#ifdef _WIN32
                if (::WSAGetLastError() == WSAEINTR) continue;
#else
                if (errno == EINTR) continue;
#endif
                break;
            }
            if (n == 0) break;
            req.append(buf, static_cast<size_t>(n));
            if (header_end == std::string::npos) {
                header_end = req.find("\r\n\r\n");
                if (header_end != std::string::npos) {
                    std::string lower_hdr = to_lower_ascii(req.substr(0, header_end));
                    size_t cl_pos = lower_hdr.find("content-length:");
                    if (cl_pos != std::string::npos) {
                        cl_pos += 15;
                        while (cl_pos < lower_hdr.size() && (lower_hdr[cl_pos] == ' ' || lower_hdr[cl_pos] == '\t')) ++cl_pos;
                        content_len = static_cast<size_t>(std::strtoul(lower_hdr.c_str() + cl_pos, nullptr, 10));
                        if (content_len > 32768) content_len = 32768;
                    }
                    if (!sent_100_continue &&
                        lower_hdr.find("expect:") != std::string::npos &&
                        lower_hdr.find("100-continue") != std::string::npos &&
                        req.size() < header_end + 4 + content_len) {
                        static const char kCont[] = "HTTP/1.1 100 Continue\r\n\r\n";
                        send_all(cfd, reinterpret_cast<const uint8_t*>(kCont), sizeof(kCont) - 1);
                        sent_100_continue = true;
                    }
                }
            }
            if (header_end != std::string::npos && req.size() >= header_end + 4 + content_len) break;
        }
        if (header_end == std::string::npos) return;

        std::string headers = req.substr(0, header_end);
        std::string body = (req.size() >= header_end + 4) ? req.substr(header_end + 4, content_len) : "";

        size_t line_end = headers.find("\r\n");
        std::string req_line = (line_end == std::string::npos) ? headers : headers.substr(0, line_end);
        std::istringstream iss(req_line);
        std::string method, path;
        iss >> method >> path;
        size_t qpos = path.find('?');
        if (qpos != std::string::npos) path = path.substr(0, qpos);

        std::string lower_hdrs = to_lower_ascii(headers);
        std::string content_type;
        size_t ct_pos = lower_hdrs.find("content-type:");
        if (ct_pos != std::string::npos) {
            size_t nl = lower_hdrs.find("\r\n", ct_pos);
            content_type = lower_hdrs.substr(ct_pos + 13, (nl == std::string::npos ? lower_hdrs.size() : nl) - (ct_pos + 13));
        }

        if (method == "GET" && (path == "/" || path == "/index.html")) {
            send_http(cfd, 200, "OK", "text/html; charset=utf-8", kUnifiedSetupHtml);
            return;
        }
        if (method == "GET" && path == "/api/status") {
            FscConfig cfg {};
            FscCloudAuth auth {};
            bool ptz_on = false;
            std::string ip;
            {
                std::lock_guard<std::mutex> lock(mu);
                cfg = cur_cfg;
                auth = cur_auth;
                ptz_on = cur_ptz_enabled;
                ip = lan_ip;
            }
            std::ostringstream out;
            out << "{\"logged_in\":" << (auth.enabled ? "true" : "false")
                << ",\"email\":\"" << json_escape(auth.email) << "\""
                << ",\"sn\":\"" << json_escape(cfg.sn) << "\""
                << ",\"uid\":\"" << json_escape(cfg.uid) << "\""
                << ",\"cid\":\"" << json_escape(auth.cid) << "\""
                << ",\"ptz_enabled\":" << (ptz_on ? "true" : "false")
                << ",\"lan_ip\":\"" << json_escape(ip) << "\"}";
            send_http(cfd, 200, "OK", "application/json; charset=utf-8", out.str());
            return;
        }
        if (method == "POST" && path == "/api/login") {
            std::string email = setup_extract_field(body, content_type, "email");
            std::string password = setup_extract_field(body, content_type, "password");
            std::string base_url = setup_extract_field(body, content_type, "base_url");
            if (base_url.empty()) base_url = "https://www.myspotcam.com";
            while (!base_url.empty() && base_url.back() == '/') base_url.pop_back();

            constexpr int kMaxCams = 64;
            FscCameraInfo cams[kMaxCams] {};
            int count = 0;
            char err[512] {};
            int ok = fsc_cloud_login_and_list(base_url.c_str(), email.c_str(), password.c_str(),
                                              cams, kMaxCams, &count, err, sizeof(err));
            if (!ok) {
                std::string resp = std::string("{\"ok\":false,\"error\":\"") + json_escape(err) + "\"}";
                send_http(cfd, 200, "OK", "application/json; charset=utf-8", resp);
                return;
            }
            {
                std::lock_guard<std::mutex> lock(mu);
                pending_base_url = base_url;
                pending_email = email;
                pending_password = password;
                pending_cams.assign(cams, cams + count);
            }
            std::ostringstream out;
            out << "{\"ok\":true,\"cameras\":[";
            for (int i = 0; i < count; ++i) {
                if (i > 0) out << ",";
                out << "{\"sn\":\"" << json_escape(cams[i].sn) << "\""
                    << ",\"uid\":\"" << json_escape(cams[i].uid) << "\""
                    << ",\"cid\":\"" << json_escape(cams[i].cid) << "\""
                    << ",\"cname\":\"" << json_escape(cams[i].cname) << "\""
                    << ",\"pt_enable\":" << (cams[i].pt_enable ? "true" : "false")
                    << ",\"alive\":" << (cams[i].alive ? "true" : "false") << "}";
            }
            out << "]}";
            send_http(cfd, 200, "OK", "application/json; charset=utf-8", out.str());
            return;
        }
        if (method == "POST" && path == "/api/select") {
            std::string req_sn = setup_extract_field(body, content_type, "sn");
            FscCameraInfo chosen {};
            FscConfig new_cfg {};
            FscCloudAuth new_auth {};
            bool found = false;
            {
                std::lock_guard<std::mutex> lock(mu);
                for (const auto& c : pending_cams) {
                    if (req_sn == c.sn) {
                        chosen = c;
                        found = true;
                        break;
                    }
                }
                if (found) {
                    fsc_config_init_defaults(&new_cfg);
                    copy_cstr(new_cfg.uid, sizeof(new_cfg.uid), chosen.uid);
                    copy_cstr(new_cfg.sn, sizeof(new_cfg.sn), chosen.sn);
                    new_cfg.channel = 0;
                    new_cfg.ip[0] = '\0';
                    new_cfg.port = 49000;
                    new_cfg.mode = 0;

                    std::memset(&new_auth, 0, sizeof(new_auth));
                    copy_cstr(new_auth.base_url, sizeof(new_auth.base_url), pending_base_url);
                    copy_cstr(new_auth.email, sizeof(new_auth.email), pending_email);
                    copy_cstr(new_auth.password, sizeof(new_auth.password), pending_password);
                    copy_cstr(new_auth.uid, sizeof(new_auth.uid), chosen.uid);
                    copy_cstr(new_auth.cid, sizeof(new_auth.cid), chosen.cid);
                    new_auth.enabled = 1;
                }
            }
            if (!found) {
                send_http(cfd, 400, "Bad Request", "application/json; charset=utf-8",
                          "{\"ok\":false,\"error\":\"Please login first or select a valid camera\"}");
                return;
            }
            if (!fsc_save_cloud_auth_file(auth_save_path.c_str(), &new_auth)) {
                std::string err = "Failed to save cloud_auth.json (" + last_os_error_str() + ")";
                send_http(cfd, 500, "Internal Server Error", "application/json; charset=utf-8",
                          std::string("{\"ok\":false,\"error\":\"") + json_escape(err) + "\"}");
                return;
            }
            if (!fsc_save_config_file(cfg_save_path.c_str(), &new_cfg)) {
                std::string err = "Failed to save config.json (" + last_os_error_str() + ")";
                send_http(cfd, 500, "Internal Server Error", "application/json; charset=utf-8",
                          std::string("{\"ok\":false,\"error\":\"") + json_escape(err) + "\"}");
                return;
            }
            {
                std::lock_guard<std::mutex> lock(mu);
                cur_cfg = new_cfg;
                cur_auth = new_auth;
                cur_ptz_enabled = true;
                auto_stop_pending = true;
                auto_stop_at = std::chrono::steady_clock::now() + std::chrono::seconds(3);
            }
            std::string resp = std::string("{\"ok\":true,\"sn\":\"") + json_escape(chosen.sn) +
                               "\",\"cname\":\"" + json_escape(chosen.cname) + "\"}";
            send_http(cfd, 200, "OK", "application/json; charset=utf-8", resp);
            if (cbs.on_reload) {
                cbs.on_reload(cbs.user_data, 1, &new_cfg, &new_auth, "LOGIN SAVED OK");
            }
            return;
        }
        if (method == "POST" && path == "/api/manual") {
            std::string sn = setup_extract_field(body, content_type, "sn");
            std::string uid = setup_extract_field(body, content_type, "uid");
            std::string ip = setup_extract_field(body, content_type, "ip");
            if (sn.empty() || uid.empty()) {
                send_http(cfd, 400, "Bad Request", "application/json; charset=utf-8",
                          "{\"ok\":false,\"error\":\"SN and UID are required\"}");
                return;
            }
            FscConfig new_cfg {};
            fsc_config_init_defaults(&new_cfg);
            copy_cstr(new_cfg.sn, sizeof(new_cfg.sn), sn);
            copy_cstr(new_cfg.uid, sizeof(new_cfg.uid), uid);
            copy_cstr(new_cfg.ip, sizeof(new_cfg.ip), ip);
            new_cfg.channel = 0;
            new_cfg.port = 49000;
            new_cfg.mode = 0;
            if (!fsc_save_config_file(cfg_save_path.c_str(), &new_cfg)) {
                std::string err = "Failed to save config.json (" + last_os_error_str() + ")";
                send_http(cfd, 500, "Internal Server Error", "application/json; charset=utf-8",
                          std::string("{\"ok\":false,\"error\":\"") + json_escape(err) + "\"}");
                return;
            }
            FscCloudAuth keep_auth {};
            {
                std::lock_guard<std::mutex> lock(mu);
                cur_cfg = new_cfg;
                keep_auth = cur_auth;
                auto_stop_pending = true;
                auto_stop_at = std::chrono::steady_clock::now() + std::chrono::seconds(3);
            }
            send_http(cfd, 200, "OK", "application/json; charset=utf-8",
                      std::string("{\"ok\":true,\"sn\":\"") + json_escape(sn) + "\"}");
            if (cbs.on_reload) {
                cbs.on_reload(cbs.user_data, 1, &new_cfg, &keep_auth, "CONFIG SAVED OK");
            }
            return;
        }
        if (method == "POST" && path == "/api/logout") {
            remove_file_portable(auth_save_path);
            FscConfig cfg_copy {};
            FscCloudAuth empty_auth {};
            {
                std::lock_guard<std::mutex> lock(mu);
                std::memset(&cur_auth, 0, sizeof(cur_auth));
                cur_ptz_enabled = false;
                pending_cams.clear();
                pending_password.clear();
                cfg_copy = cur_cfg;
            }
            send_http(cfd, 200, "OK", "application/json; charset=utf-8", "{\"ok\":true}");
            if (cbs.on_reload) {
                cbs.on_reload(cbs.user_data, 0, &cfg_copy, &empty_auth, "SIGNED OUT");
            }
            return;
        }
        send_http(cfd, 404, "Not Found", "application/json; charset=utf-8", "{\"ok\":false,\"error\":\"Not found\"}");
    }
};

extern "C" {

int fsc_qr_encode(const char* text, uint8_t* out_modules, size_t max_modules, int* out_size) {
    constexpr int kSize = 29;
    constexpr int kDataBytes = 44;
    constexpr int kEcBytes = 26;
    if (!text || !out_modules || max_modules < static_cast<size_t>(kSize * kSize)) return 0;
    size_t len = std::strlen(text);
    if (len == 0 || len > 42) return 0;

    std::vector<uint8_t> bits;
    bits.reserve(kDataBytes * 8);
    auto append_bits = [&](uint32_t val, int n) {
        for (int i = n - 1; i >= 0; --i) bits.push_back(static_cast<uint8_t>((val >> i) & 1u));
    };
    append_bits(0x4, 4);
    append_bits(static_cast<uint32_t>(len), 8);
    for (size_t i = 0; i < len; ++i) append_bits(static_cast<unsigned char>(text[i]), 8);
    int term = std::min(4, kDataBytes * 8 - static_cast<int>(bits.size()));
    append_bits(0, term);
    while (bits.size() % 8 != 0) bits.push_back(0);

    std::vector<uint8_t> codewords(kDataBytes, 0);
    size_t n_data = bits.size() / 8;
    for (size_t i = 0; i < n_data; ++i) {
        uint8_t b = 0;
        for (int j = 0; j < 8; ++j) b = static_cast<uint8_t>((b << 1) | bits[i * 8 + j]);
        codewords[i] = b;
    }
    for (size_t i = n_data; i < kDataBytes; ++i) {
        codewords[i] = ((i - n_data) % 2 == 0) ? 0xEC : 0x11;
    }
    std::vector<uint8_t> ec = qr_rs_remainder(codewords, kEcBytes);
    codewords.insert(codewords.end(), ec.begin(), ec.end());

    std::vector<uint8_t> base(kSize * kSize, 0);
    std::vector<uint8_t> is_func(kSize * kSize, 0);
    auto set_func = [&](int x, int y, bool dark) {
        if (x < 0 || y < 0 || x >= kSize || y >= kSize) return;
        base[static_cast<size_t>(y * kSize + x)] = dark ? 1 : 0;
        is_func[static_cast<size_t>(y * kSize + x)] = 1;
    };
    for (int i = 0; i < kSize; ++i) {
        set_func(6, i, (i % 2) == 0);
        set_func(i, 6, (i % 2) == 0);
    }
    auto draw_finder = [&](int cx, int cy) {
        for (int dy = -4; dy <= 4; ++dy) {
            for (int dx = -4; dx <= 4; ++dx) {
                int dist = std::max(std::abs(dx), std::abs(dy));
                set_func(cx + dx, cy + dy, (dist != 2 && dist != 4));
            }
        }
    };
    draw_finder(3, 3);
    draw_finder(kSize - 4, 3);
    draw_finder(3, kSize - 4);
    for (int dy = -2; dy <= 2; ++dy) {
        for (int dx = -2; dx <= 2; ++dx) {
            set_func(22 + dx, 22 + dy, std::max(std::abs(dx), std::abs(dy)) != 1);
        }
    }
    for (int i = 0; i <= 5; ++i) set_func(8, i, false);
    set_func(8, 7, false); set_func(8, 8, false); set_func(7, 8, false);
    for (int i = 9; i < 15; ++i) set_func(14 - i, 8, false);
    for (int i = 0; i < 8; ++i) set_func(kSize - 1 - i, 8, false);
    for (int i = 8; i < 15; ++i) set_func(8, kSize - 15 + i, false);
    set_func(8, kSize - 8, true);

    size_t bit_idx = 0;
    const size_t total_bits = codewords.size() * 8;
    for (int right = kSize - 1; right >= 1; right -= 2) {
        if (right == 6) right = 5;
        for (int vert = 0; vert < kSize; ++vert) {
            for (int j = 0; j < 2; ++j) {
                int x = right - j;
                bool upward = ((right + 1) & 2) == 0;
                int y = upward ? (kSize - 1 - vert) : vert;
                if (!is_func[static_cast<size_t>(y * kSize + x)] && bit_idx < total_bits) {
                    bool dark = ((codewords[bit_idx >> 3] >> (7 - (bit_idx & 7))) & 1u) != 0;
                    base[static_cast<size_t>(y * kSize + x)] = dark ? 1 : 0;
                    ++bit_idx;
                }
            }
        }
    }

    int best_penalty = 0x7FFFFFFF;
    std::vector<uint8_t> best_mod;
    for (int mask = 0; mask < 8; ++mask) {
        std::vector<uint8_t> cand = base;
        for (int y = 0; y < kSize; ++y) {
            for (int x = 0; x < kSize; ++x) {
                size_t idx = static_cast<size_t>(y * kSize + x);
                if (!is_func[idx] && qr_mask_bit(mask, x, y)) cand[idx] ^= 1;
            }
        }
        qr_draw_format_bits(cand, kSize, mask);
        int score = qr_penalty_score(cand, kSize);
        if (score < best_penalty) {
            best_penalty = score;
            best_mod = std::move(cand);
        }
    }

    std::memcpy(out_modules, best_mod.data(), static_cast<size_t>(kSize * kSize));
    if (out_size) *out_size = kSize;
    return 1;
}

FscSetupServer* fsc_setup_create(int base_port,
                                 const char* cfg_save_path,
                                 const char* auth_save_path,
                                 const FscSetupCallbacks* cbs) {
    auto* s = new FscSetupServer();
    s->base_port = (base_port > 0 && base_port < 65536) ? base_port : 8099;
    s->bound_port = s->base_port;
    s->cfg_save_path = cfg_save_path ? cfg_save_path : "config.json";
    s->auth_save_path = auth_save_path ? auth_save_path : "cloud_auth.json";
    if (cbs) s->cbs = *cbs;
    return s;
}

void fsc_setup_update_snapshot(FscSetupServer* srv,
                               const FscConfig* cfg,
                               const FscCloudAuth* auth,
                               int ptz_enabled) {
    if (!srv) return;
    std::lock_guard<std::mutex> lock(srv->mu);
    if (cfg) srv->cur_cfg = *cfg;
    if (auth) srv->cur_auth = *auth;
    srv->cur_ptz_enabled = (ptz_enabled != 0);
}

int fsc_setup_start(FscSetupServer* srv) {
    return (srv && srv->start()) ? 1 : 0;
}

void fsc_setup_stop(FscSetupServer* srv) {
    if (srv) srv->stop();
}

void fsc_setup_destroy(FscSetupServer* srv) {
    if (!srv) return;
    srv->stop();
    delete srv;
}

int fsc_setup_is_running(const FscSetupServer* srv) {
    return (srv && srv->running.load()) ? 1 : 0;
}

int fsc_setup_get_url(const FscSetupServer* srv, char* out_url, size_t out_size) {
    if (!srv || !out_url || out_size == 0) return 0;
    std::lock_guard<std::mutex> lock(srv->mu);
    std::string u = "http://" + (srv->lan_ip.empty() ? "127.0.0.1" : srv->lan_ip) +
                    ":" + std::to_string(srv->bound_port);
    copy_cstr(out_url, out_size, u);
    return 1;
}

} // extern "C"
