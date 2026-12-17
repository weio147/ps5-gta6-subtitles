#pragma once

#include <cmath>
#include <cstddef>
#include <vector>

namespace gamesub {

/**
 * Stateful windowed-sinc streaming resampler from `input_rate` Hz to 11025 Hz.
 * Uses a Kaiser-windowed sinc low-pass filter (anti-aliasing cutoff at ~0.45 * 11025 Hz)
 * with pre-allocated history buffer so `process()` does zero heap allocations.
 */
class StreamingResampler {
public:
    static constexpr int kTargetRate = 11025;
    static constexpr int kHalfTaps = 16; // 32-tap sinc filter

    explicit StreamingResampler(int input_rate = 48000) {
        reset(input_rate);
    }

    void reset(int input_rate) {
        input_rate_ = input_rate > 0 ? input_rate : kTargetRate;
        step_ = static_cast<double>(input_rate_) / static_cast<double>(kTargetRate);
        // Cutoff ratio relative to input_rate: 0.45 * target / input
        cutoff_ = (input_rate_ > kTargetRate)
            ? 0.90 * (static_cast<double>(kTargetRate) / static_cast<double>(input_rate_))
            : 0.90;
        history_.assign(kHalfTaps * 2 + 4096, 0.0f);
        hist_len_ = kHalfTaps;
        phase_ = static_cast<double>(kHalfTaps);
    }

    int input_rate() const noexcept { return input_rate_; }

    /**
     * Resample `in_count` samples from `in` into `out` (capacity `out_cap`).
     * Returns number of output samples written at 11025 Hz.
     */
    size_t process(const float* in, size_t in_count, float* out, size_t out_cap) noexcept {
        if (in_count == 0) return 0;
        if (input_rate_ == kTargetRate) {
            const size_t n = in_count < out_cap ? in_count : out_cap;
            for (size_t i = 0; i < n; ++i) out[i] = in[i];
            return n;
        }

        // Process in chunks if input is large, keeping history_ pre-allocated
        size_t out_written = 0;
        size_t in_offset = 0;
        constexpr size_t kChunk = 2048;

        while (in_offset < in_count && out_written < out_cap) {
            const size_t avail_cap = history_.size() - hist_len_;
            const size_t take = std::min(in_count - in_offset, std::min(kChunk, avail_cap));
            for (size_t i = 0; i < take; ++i) {
                history_[hist_len_ + i] = in[in_offset + i];
            }
            hist_len_ += take;
            in_offset += take;

            const double limit = static_cast<double>(hist_len_ - kHalfTaps - 1);
            while (phase_ <= limit && out_written < out_cap) {
                const int center = static_cast<int>(phase_);
                const double frac = phase_ - static_cast<double>(center);
                double sum = 0.0;
                double norm = 0.0;
                for (int k = -kHalfTaps + 1; k <= kHalfTaps; ++k) {
                    const double x = static_cast<double>(k) - frac;
                    const double u = x / static_cast<double>(kHalfTaps);
                    if (std::abs(u) >= 1.0) continue;
                    // Hann-windowed sinc
                    const double win = 0.5 * (1.0 + std::cos(3.14159265358979323846 * u));
                    const double arg = 3.14159265358979323846 * cutoff_ * x;
                    const double sinc = (std::abs(arg) < 1e-9) ? cutoff_ : (std::sin(arg) / (3.14159265358979323846 * x));
                    const double w = sinc * win;
                    sum += static_cast<double>(history_[center + k]) * w;
                    norm += w;
                }
                out[out_written++] = norm > 1e-9 ? static_cast<float>(sum / norm) : 0.0f;
                phase_ += step_;
            }

            // Shift remaining tail to front
            const int consumed = static_cast<int>(phase_) - kHalfTaps;
            if (consumed > 0) {
                const size_t keep = hist_len_ - static_cast<size_t>(consumed);
                for (size_t i = 0; i < keep; ++i) {
                    history_[i] = history_[static_cast<size_t>(consumed) + i];
                }
                hist_len_ = keep;
                phase_ -= static_cast<double>(consumed);
            }
        }
        return out_written;
    }

private:
    int input_rate_ = kTargetRate;
    double step_ = 1.0;
    double cutoff_ = 0.9;
    std::vector<float> history_;
    size_t hist_len_ = 0;
    double phase_ = 0.0;
};

} // namespace gamesub
