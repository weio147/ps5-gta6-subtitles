#pragma once

#include <array>
#include <cstddef>
#include <vector>

namespace gamesub {

/**
 * Online 11025 Hz acoustic restoration front-end:
 *   1. Voice-band (250-3500 Hz) SNR & noise-floor estimator for low-volume speaker capture.
 *   2. Soft Pre-AGC + smooth knee limiter (rescues quiet UNPROCESSED captures without clipping).
 *   3. MCRA-style minimum-statistics noise floor tracker & gentle Wiener spectral subtraction.
 */
class SpectralDenoiser {
public:
    static constexpr int kSampleRate = 11025;
    static constexpr int kFftBins = 257; // 512 / 2 + 1

    SpectralDenoiser();

    void reset();

    /** Estimate tail dBFS, 250-3500 Hz noise floor, and voice SNR on 11025 Hz PCM. */
    struct SignalStats {
        double raw_tail_db = -100.0;
        double noise_floor_db = -100.0;
        double voice_snr_db = 0.0;
    };

    static SignalStats analyze_signal(const float* pcm, size_t count);

    /**
     * Apply soft pre-gain (up to +15.5 dB when raw_db < -20 dBFS) and smooth tanh peak compression.
     * Safe when `in == out`. Returns applied gain in dB.
     */
    static double apply_soft_pre_agc(const float* in, float* out, size_t count, double raw_db);

    /**
     * Stateful online MCRA minimum-tracking Wiener attenuation over a spectrogram's
     * linear magnitudes `mag[bin * cols + col]` (for `kFftBins` rows, `cols` columns).
     * Updates internal persistent noise state when `update_state` is true.
     */
    void suppress_stationary_noise(double* mag, size_t cols, bool update_state = true);

    /**
     * Stateless per-window minimum-statistics Wiener suppression (useful for parallel
     * worker threads or standalone tests without cross-step state coupling).
     */
    static void suppress_window_noise(double* mag, size_t cols);

private:
    std::array<double, kFftBins> noise_psd_{};
    std::array<double, kFftBins> s_min_{};
    std::array<double, kFftBins> s_tmp_{};
    bool initialized_ = false;
    uint32_t frame_counter_ = 0;

    std::vector<double> smooth_p_;
};

} // namespace gamesub
