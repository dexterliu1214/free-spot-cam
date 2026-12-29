#ifndef FSC_AEC_H
#define FSC_AEC_H

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>

class FscAecProcessor {
public:
    explicit FscAecProcessor(const char* shm_path = nullptr, const char* tag = "aec");
    ~FscAecProcessor();

    FscAecProcessor(const FscAecProcessor&) = delete;
    FscAecProcessor& operator=(const FscAecProcessor&) = delete;

    bool is_ref_active();
    void reset_if_idle();
    void process(int16_t* mic_pcm_8k, size_t n_samples);

    /* Diagnostic telemetry for tests/logging. */
    int last_lag_ms() const;
    float last_corr() const;
    float last_erle_db() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

#endif /* FSC_AEC_H */
