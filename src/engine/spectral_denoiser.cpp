#include "spectral_denoiser.hpp"

#include <algorithm>
#include <cmath>

namespace gamesub {

namespace {
struct BandpassBiquad {
    double b0 = 1, b1 = 0, b2 = 0, a1 = 0, a2 = 0;
    double z1 = 0, z2 = 0;

    static BandpassBiquad highpass(double sr, double fc) {
        constexpr double q = 0.70710678;
        const double w0 = 2.0 * 3.14159265358979323846 * fc / sr;
        const double cw = std::cos(w0), sw = std::sin(w0);
        const double alpha = sw / (2.0 * q);
        const double a0 = 1.0 + alpha;
        return {(1.0 + cw) * 0.5 / a0, -(1.0 + cw) / a0, (1.0 + cw) * 0.5 / a0,
                (-2.0 * cw) / a0, (1.0 - alpha) / a0, 0.0, 0.0};
    }

    static BandpassBiquad lowpass(double sr, double fc) {
        constexpr double q = 0.70710678;
        const double w0 = 2.0 * 3.14159265358979323846 * fc / sr;
        const double cw = std::cos(w0), sw = std::sin(w0);
        const double alpha = sw / (2.0 * q);
        const double a0 = 1.0 + alpha;
        return {(1.0 - cw) * 0.5 / a0, (1.0 - cw) / a0, (1.0 - cw) * 0.5 / a0,
                (-2.0 * cw) / a0, (1.0 - alpha) / a0, 0.0, 0.0};
    }

    inline double step(double x) noexcept {
        const double y = b0 * x + z1;
        z1 = b1 * x - a1 * y + z2;
        z2 = b2 * x - a2 * y;
        return y;
    }
};
} // namespace

SpectralDenoiser::SpectralDenoiser() {
    reset();
}

void SpectralDenoiser::reset() {
    noise_psd_.fill(0.0);
    s_min_.fill(0.0);
    s_tmp_.fill(0.0);
    initialized_ = false;
    frame_counter_ = 0;
}

SpectralDenoiser::SignalStats SpectralDenoiser::analyze_signal(const float* pcm, size_t count) {
    SignalStats stats;
    if (!pcm || count == 0) return stats;

    // 1. Raw tail RMS over last 0.35s
    const size_t tail_n = std::min<size_t>(count, static_cast<size_t>(0.35 * kSampleRate));
    const float* tail = pcm + (count - tail_n);
    double sum_sq = 0.0;
    for (size_t i = 0; i < tail_n; ++i) {
        const double s = static_cast<double>(tail[i]);
        sum_sq += s * s;
    }
    stats.raw_tail_db = 20.0 * std::log10(std::max(1e-5, std::sqrt(sum_sq / static_cast<double>(tail_n))));

    // 2. Voice-band (250-3500 Hz) frame RMS distribution over up to last 2.35s
    const size_t inspect_n = std::min<size_t>(count, static_cast<size_t>(2.35 * kSampleRate));
    const float* base = pcm + (count - inspect_n);
    constexpr size_t kFrame = 440; // ~40ms @ 11025 Hz
    const size_t n_frames = inspect_n / kFrame;
    if (n_frames < 4) {
        stats.noise_floor_db = stats.raw_tail_db;
        stats.voice_snr_db = 0.0;
        return stats;
    }

    BandpassBiquad hp = BandpassBiquad::highpass(kSampleRate, 250.0);
    BandpassBiquad lp = BandpassBiquad::lowpass(kSampleRate, 3500.0);
    std::vector<double> frame_dbs;
    frame_dbs.reserve(n_frames);
    double tail_voice_max = -120.0;

    for (size_t fi = 0; fi < n_frames; ++fi) {
        const float* p = base + fi * kFrame;
        double e = 0.0;
        for (size_t j = 0; j < kFrame; ++j) {
            const double v = lp.step(hp.step(static_cast<double>(p[j])));
            e += v * v;
        }
        const double db = 10.0 * std::log10(std::max(1e-10, e / static_cast<double>(kFrame)));
        frame_dbs.push_back(db);
        if (fi >= (n_frames > 10 ? n_frames - 10 : 0)) {
            if (db > tail_voice_max) tail_voice_max = db;
        }
    }

    std::sort(frame_dbs.begin(), frame_dbs.end());
    const size_t floor_idx = std::min(n_frames - 1, std::max<size_t>(0, n_frames * 15 / 100));
    const size_t peak_idx = std::min(n_frames - 1, n_frames * 90 / 100);
    stats.noise_floor_db = frame_dbs[floor_idx];
    const double speech_db = std::max(frame_dbs[peak_idx], tail_voice_max);
    stats.voice_snr_db = std::max(0.0, speech_db - stats.noise_floor_db);
    return stats;
}

double SpectralDenoiser::apply_soft_pre_agc(const float* in, float* out, size_t count, double raw_db) {
    if (!in || !out || count == 0) return 0.0;
    // Target nominal RMS ~ -20 dBFS (0.10). Only boost quiet captures (up to +15.5 dB = 6.0x).
    const double cur_rms = std::pow(10.0, raw_db / 20.0);
    const double gain = std::clamp(0.10 / std::max(cur_rms, 1e-4), 1.0, 6.0);
    const float gf = static_cast<float>(gain);

    if (std::abs(gf - 1.0f) < 1e-3f) {
        if (in != out) {
            std::copy(in, in + count, out);
        }
        for (size_t i = 0; i < count; ++i) {
            const float x = out[i];
            const float ax = std::abs(x);
            if (ax > 0.78f) {
                const float y = 0.78f + 0.21f * std::tanh((ax - 0.78f) / 0.21f);
                out[i] = std::copysign(y, x);
            }
        }
        return 0.0;
    }

    for (size_t i = 0; i < count; ++i) {
        const float x = in[i] * gf;
        const float ax = std::abs(x);
        if (ax > 0.72f) {
            const float y = 0.72f + 0.25f * std::tanh((ax - 0.72f) / 0.25f);
            out[i] = std::copysign(y, x);
        } else {
            out[i] = x;
        }
    }
    return 20.0 * std::log10(gain);
}

void SpectralDenoiser::suppress_stationary_noise(double* mag, size_t cols, bool update_state) {
    if (!mag || cols < 8) return;

    smooth_p_.resize(static_cast<size_t>(kFftBins) * cols);
    for (int f = 0; f < kFftBins; ++f) {
        const double* row = mag + static_cast<size_t>(f) * cols;
        double s = row[0] * row[0];
        for (size_t c = 0; c < cols; ++c) {
            const double p = row[c] * row[c];
            s = 0.78 * s + 0.22 * p;
            smooth_p_[static_cast<size_t>(f) * cols + c] = s;
        }
    }

    // Track per-bin lower-percentile baseline combined with stateful minimum tracker
    std::vector<double> bin_vals(cols);
    for (int f = 0; f < kFftBins; ++f) {
        const double* sp_row = &smooth_p_[static_cast<size_t>(f) * cols];
        std::copy(sp_row, sp_row + cols, bin_vals.begin());
        const size_t q_idx = std::min(cols - 1, std::max<size_t>(1, cols * 16 / 100));
        std::nth_element(bin_vals.begin(), bin_vals.begin() + q_idx, bin_vals.end());
        const double win_noise = bin_vals[q_idx] * 1.25;

        double noise_est = win_noise;
        if (update_state) {
            if (!initialized_) {
                noise_psd_[f] = win_noise;
                s_min_[f] = win_noise;
                s_tmp_[f] = win_noise;
            } else {
                // Slow MCRA-style envelope tracking toward current stationary baseline
                const double rate = (win_noise < noise_psd_[f]) ? 0.35 : 0.08;
                noise_psd_[f] = (1.0 - rate) * noise_psd_[f] + rate * win_noise;
                if (frame_counter_ % 12u == 0u) {
                    s_min_[f] = std::min(s_tmp_[f], win_noise);
                    s_tmp_[f] = win_noise;
                } else {
                    s_min_[f] = std::min(s_min_[f], win_noise);
                    s_tmp_[f] = std::min(s_tmp_[f], win_noise);
                }
            }
            noise_est = std::max(win_noise, 0.7 * noise_psd_[f] + 0.3 * s_min_[f]);
        }

        double* row = mag + static_cast<size_t>(f) * cols;
        // Skip ultra-low sub-bass < 100 Hz (bins 0..4) where HPF already cleared
        if (f <= 3) continue;
        for (size_t c = 0; c < cols; ++c) {
            const double p_inst = sp_row[c];
            const double ratio = noise_est / (p_inst + 1e-18);
            const double gain = std::clamp(1.0 - 0.85 * ratio, 0.16, 1.0);
            row[c] *= gain;
        }
    }

    if (update_state) {
        initialized_ = true;
        ++frame_counter_;
    }
}

void SpectralDenoiser::suppress_window_noise(double* mag, size_t cols) {
    if (!mag || cols < 8) return;
    std::vector<double> smoothed(cols);
    std::vector<double> sorted_p(cols);
    for (int f = 4; f < kFftBins; ++f) {
        double* row = mag + static_cast<size_t>(f) * cols;
        double s = row[0] * row[0];
        for (size_t c = 0; c < cols; ++c) {
            const double p = row[c] * row[c];
            s = 0.78 * s + 0.22 * p;
            smoothed[c] = s;
            sorted_p[c] = s;
        }
        const size_t q_idx = std::min(cols - 1, std::max<size_t>(1, cols * 16 / 100));
        std::nth_element(sorted_p.begin(), sorted_p.begin() + q_idx, sorted_p.end());
        const double noise_est = sorted_p[q_idx] * 1.25;
        for (size_t c = 0; c < cols; ++c) {
            const double ratio = noise_est / (smoothed[c] + 1e-18);
            const double gain = std::clamp(1.0 - 0.85 * ratio, 0.16, 1.0);
            row[c] *= gain;
        }
    }
}

} // namespace gamesub
