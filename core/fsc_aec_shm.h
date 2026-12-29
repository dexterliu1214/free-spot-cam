#ifndef FSC_AEC_SHM_H
#define FSC_AEC_SHM_H

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <ctime>
#include <string>

#ifndef _WIN32
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace fsc_aec {

constexpr const char* kDefaultShmPath = "/dev/shm/fsc_aec_ref.shm";
constexpr uint32_t kShmMagic = 0x46534341u; // "FSCA"
constexpr uint32_t kShmVersion = 1u;
constexpr uint32_t kSampleRate = 8000u;
constexpr size_t kRingSamples = 32768u; // power of 2 (~4.096s at 8 kHz)
constexpr size_t kRingMask = kRingSamples - 1u;

struct alignas(64) ShmBuffer {
    uint32_t magic;
    uint32_t version;
    uint32_t sample_rate;
    uint32_t ring_size;
    std::atomic<uint32_t> active;
    std::atomic<uint32_t> session_id;
    std::atomic<uint64_t> total_samples;
    std::atomic<uint64_t> last_write_mono_ms;
    int16_t ring[kRingSamples];
};

inline uint64_t mono_ms() {
#ifndef _WIN32
    struct timespec ts {};
    ::clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<uint64_t>(ts.tv_sec) * 1000ULL +
           static_cast<uint64_t>(ts.tv_nsec) / 1000000ULL;
#else
    return 0;
#endif
}

class RefWriter {
public:
    RefWriter() = default;
    ~RefWriter() { close(); }

    RefWriter(const RefWriter&) = delete;
    RefWriter& operator=(const RefWriter&) = delete;

    bool open(const std::string& path = kDefaultShmPath) {
#ifdef _WIN32
        (void)path;
        return false;
#else
        close();
        fd_ = ::open(path.c_str(), O_RDWR | O_CREAT, 0666);
        if (fd_ < 0) return false;
        ::fchmod(fd_, 0666);
        const size_t sz = sizeof(ShmBuffer);
        if (::ftruncate(fd_, static_cast<off_t>(sz)) != 0) {
            ::close(fd_);
            fd_ = -1;
            return false;
        }
        void* p = ::mmap(nullptr, sz, PROT_READ | PROT_WRITE, MAP_SHARED, fd_, 0);
        if (p == MAP_FAILED) {
            ::close(fd_);
            fd_ = -1;
            return false;
        }
        shm_ = static_cast<ShmBuffer*>(p);
        if (shm_->magic != kShmMagic || shm_->version != kShmVersion ||
            shm_->ring_size != kRingSamples) {
            std::memset(static_cast<void*>(shm_), 0, sizeof(ShmBuffer));
            shm_->magic = kShmMagic;
            shm_->version = kShmVersion;
            shm_->sample_rate = kSampleRate;
            shm_->ring_size = static_cast<uint32_t>(kRingSamples);
        }
        std::atomic_thread_fence(std::memory_order_release);
        shm_->active.store(0, std::memory_order_relaxed);
        std::memset(shm_->ring, 0, sizeof(shm_->ring));
        shm_->total_samples.store(0, std::memory_order_relaxed);
        shm_->session_id.fetch_add(1, std::memory_order_acq_rel);
        shm_->last_write_mono_ms.store(mono_ms(), std::memory_order_relaxed);
        shm_->active.store(1, std::memory_order_release);
        return true;
#endif
    }

    void write_samples(const int16_t* pcm, size_t count) {
#ifndef _WIN32
        if (!shm_ || !pcm || count == 0) return;
        uint64_t pos = shm_->total_samples.load(std::memory_order_relaxed);
        for (size_t i = 0; i < count; ++i) {
            shm_->ring[(pos + i) & kRingMask] = pcm[i];
        }
        std::atomic_thread_fence(std::memory_order_release);
        shm_->total_samples.store(pos + count, std::memory_order_release);
        shm_->last_write_mono_ms.store(mono_ms(), std::memory_order_relaxed);
        shm_->active.store(1, std::memory_order_release);
#else
        (void)pcm;
        (void)count;
#endif
    }

    void close() {
#ifndef _WIN32
        if (shm_) {
            shm_->active.store(0, std::memory_order_release);
            ::munmap(shm_, sizeof(ShmBuffer));
            shm_ = nullptr;
        }
        if (fd_ >= 0) {
            ::close(fd_);
            fd_ = -1;
        }
#endif
    }

    bool is_open() const { return shm_ != nullptr; }

private:
    int fd_ = -1;
    ShmBuffer* shm_ = nullptr;
};

} // namespace fsc_aec

#endif /* FSC_AEC_SHM_H */
