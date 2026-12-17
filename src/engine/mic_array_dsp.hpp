#pragma once

#include "resampler.hpp"
#include "ring_buffer.hpp"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace gamesub {

enum class MicPolicy : int {
    AUTO_ADAPTIVE = 0,
    TOP_OR_BACK_ONLY = 1,
    BOTTOM_ONLY = 2,
    SAFE_MONO = 3
};

struct MicArrayTelemetry {
    int physical_channels = 1;
    int effective_channels = 1;
    bool fake_stereo_detected = false;
    uint32_t dead_channel_mask = 0;
    uint32_t mirror_channel_mask = 0;
    int primary_channel = 0;
    std::array<double, 4> channel_dbfs{{-100.0, -100.0, -100.0, -100.0}};
    std::array<double, 4> channel_snr_db{{0.0, 0.0, 0.0, 0.0}};
    double estimated_tau_samples = 0.0;
    double estimated_tau_ms = 0.0;
    double mean_coherence = 0.0;
    double ring_fill_ratio = 0.0;
    int view_count = 0;
};

struct AudioView {
    const char* name = "Ch0"; // "Beam", "Coh", "Ch0", "Ch1", etc.
    std::vector<float> pcm_11k;
};

/**
 * Multi-microphone real-time front-end (runs safely across 1..4 physical channels @ 16..48 kHz):
 *   - Lock-free SPSC raw interleaved ingestion from audio capture thread.
 *   - 80 Hz DC + table-thump high-pass guard per physical channel.
 *   - Fake-stereo (HAL duplicate mirror) and dead/silenced channel real-time detection & deduplication.
 *   - 48 kHz GCC-PHAT sub-sample time-delay estimation + fractional delay-and-sum beamforming (View_Beam).
 *   - Direct-to-reverberant cross-spectral coherence dereverberation (View_Coh).
 *   - Per-channel independent windowed-sinc resampling to 11025 Hz sliding windows (6.0s capacity).
 */
class MicArrayDsp {
public:
    static constexpr int kMaxChannels = 4;
    static constexpr int kTargetRate = 11025;
    static constexpr double kMaxWindowSec = 5.0;
    static constexpr size_t kMaxWindow11k = 55125; // 5.0s @ 11025 Hz
    static constexpr int kStftSize = 1024;
    static constexpr int kStftHop = 512;

    MicArrayDsp(int input_rate, int channels);

    void configure(int input_rate, int channels, MicPolicy policy, double mic_gain);
    void set_policy(MicPolicy policy) noexcept;
    void set_mic_gain(double mic_gain) noexcept;
    void reset();

    int input_rate() const noexcept { return input_rate_; }
    int channels() const noexcept { return channels_; }

    /** Lock-free real-time safe audio capture ingestion (interleaved frames * channels). */
    void push_interleaved_pcm16(const int16_t* pcm, size_t frames);
    void push_interleaved_float(const float* pcm, size_t frames);

    /**
     * Drain lock-free ring buffer on worker thread, run 80 Hz HPF, mirror check,
     * GCC-PHAT alignment, coherence masking, and update 11025 Hz sliding windows.
     */
    void process_pending();

    size_t available_samples() const noexcept { return main_len_; }
    size_t available_view_samples(bool is_beam) const noexcept { return is_beam ? beam_len_ : main_len_; }
    MicArrayTelemetry telemetry() const noexcept { return telemetry_; }

    /**
     * Extract trailing `window_samples` (clamped by available_samples) of active views,
     * ordered by quality:
     *   [Beam (if multi-mic), Coh (if multi-mic), Best Raw Channel, Second Best Raw Channel].
     */
    void snapshot_views(size_t window_samples, std::vector<AudioView>& out_views) const;

private:
    struct HpfBiquad {
        double b0 = 1, b1 = 0, b2 = 0, a1 = 0, a2 = 0;
        double z1 = 0, z2 = 0;
        void init_highpass(double sr, double fc);
        void init_bandpass_300_3500(double sr);
        inline double step(double x) noexcept {
            const double y = b0 * x + z1;
            z1 = b1 * x - a1 * y + z2;
            z2 = b2 * x - a2 * y;
            return y;
        }
        void reset() noexcept { z1 = z2 = 0.0; }
    };

    int input_rate_ = 48000;
    int channels_ = 1;
    std::atomic<int> policy_{static_cast<int>(MicPolicy::AUTO_ADAPTIVE)};
    std::atomic<double> mic_gain_{1.0};

    // Lock-free interleaved sample ring (~2.5s @ input_rate)
    SpscRingBuffer raw_ring_;

    // Per-channel state (worker thread only)
    std::array<HpfBiquad, kMaxChannels> hpf80_a_{};
    std::array<HpfBiquad, kMaxChannels> hpf80_b_{};
    std::array<HpfBiquad, kMaxChannels> vbp_hp_{};
    std::array<HpfBiquad, kMaxChannels> vbp_lp_{};
    std::array<StreamingResampler, kMaxChannels> ch_resamplers_;
    StreamingResampler beam_resampler_;
    StreamingResampler coh_resampler_;

    // Rolling channel metrics (exponential moving stats at input_rate)
    std::array<double, kMaxChannels> ch_pwr_ema_{};
    std::array<double, kMaxChannels> ch_voice_pwr_ema_{};
    std::array<double, kMaxChannels> ch_noise_floor_ema_{};
    double pair_cross_ema_[kMaxChannels][kMaxChannels]{};
    double pair_diff_ema_[kMaxChannels][kMaxChannels]{};

    // STFT / GCC-PHAT state at input_rate
    std::array<std::vector<float>, kMaxChannels> ch_in_fifo_;
    std::vector<float> coh_ola_;
    size_t in_fifo_len_ = 0;
    std::array<double, kStftSize> sqrt_hann_{};
    std::array<double, kStftSize / 2> fft_cos_{};
    std::array<double, kStftSize / 2> fft_sin_{};
    std::array<std::vector<double>, kMaxChannels> s_cross_re_;
    std::array<std::vector<double>, kMaxChannels> s_cross_im_;
    std::array<std::vector<double>, kMaxChannels> p_auto_;
    std::array<double, kMaxChannels> tau_smooth_{};
    int sticky_ref_ch_ = 0;
    double mean_coh_ema_ = 0.0;

    // Output sliding windows at 11025 Hz
    std::array<std::vector<float>, kMaxChannels> win_ch_11k_;
    std::array<size_t, kMaxChannels> ch_len_{};
    std::vector<float> win_beam_11k_;
    std::vector<float> win_coh_11k_;
    size_t beam_len_ = 0;
    size_t coh_len_ = 0;
    size_t main_len_ = 0;

    // Telemetry + active channel topology
    MicArrayTelemetry telemetry_{};
    std::vector<int> unique_active_chs_;

    // Pre-allocated scratch for process_pending()
    std::vector<float> pop_interleaved_;
    std::array<std::vector<float>, kMaxChannels> ch_block_;
    std::vector<float> beam_block_;
    std::vector<float> coh_block_;
    std::vector<float> resamp_tmp_;

    void init_tables();
    void update_channel_topology();
    void process_input_block(size_t frames);
    void run_gcc_phat_and_beam(size_t frames);
    void append_to_ring11k(std::vector<float>& dst, size_t& cur_len, const float* src, size_t count);
    static void fft_complex(std::array<double, kStftSize>& re, std::array<double, kStftSize>& im,
                            const std::array<double, kStftSize / 2>& cos_tbl,
                            const std::array<double, kStftSize / 2>& sin_tbl, bool inverse) noexcept;
};

} // namespace gamesub
