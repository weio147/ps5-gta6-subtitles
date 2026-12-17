#include "mic_array_dsp.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace gamesub {

namespace {
constexpr double kPi = 3.1415926535897932384626433832795;

size_t recommended_raw_ring_cap(int input_rate, int channels) {
    const size_t sr = static_cast<size_t>(std::max(16000, input_rate));
    const size_t ch = static_cast<size_t>(std::clamp(channels, 1, MicArrayDsp::kMaxChannels));
    // 2.5 seconds of interleaved raw float samples
    return sr * ch * 5 / 2;
}
} // namespace

void MicArrayDsp::HpfBiquad::init_highpass(double sr, double fc) {
    if (sr <= fc * 2.2) {
        b0 = 1.0; b1 = b2 = a1 = a2 = z1 = z2 = 0.0;
        return;
    }
    constexpr double q = 0.70710678;
    const double w0 = 2.0 * kPi * fc / sr;
    const double cw = std::cos(w0), sw = std::sin(w0);
    const double alpha = sw / (2.0 * q);
    const double a0 = 1.0 + alpha;
    b0 = (1.0 + cw) * 0.5 / a0;
    b1 = -(1.0 + cw) / a0;
    b2 = (1.0 + cw) * 0.5 / a0;
    a1 = (-2.0 * cw) / a0;
    a2 = (1.0 - alpha) / a0;
    z1 = z2 = 0.0;
}

void MicArrayDsp::HpfBiquad::init_bandpass_300_3500(double sr) {
    // Cascade helper unused cleanly; separate HP+LP stored outside if needed
    init_highpass(sr, 300.0);
}

MicArrayDsp::MicArrayDsp(int input_rate, int channels)
    : raw_ring_(recommended_raw_ring_cap(input_rate, channels)) {
    init_tables();
    configure(input_rate, channels, MicPolicy::AUTO_ADAPTIVE, 1.0);
}

void MicArrayDsp::init_tables() {
    for (int i = 0; i < kStftSize; ++i) {
        const double h = 0.5 * (1.0 - std::cos(2.0 * kPi * static_cast<double>(i) / static_cast<double>(kStftSize)));
        sqrt_hann_[i] = std::sqrt(h);
    }
    for (int i = 0; i < kStftSize / 2; ++i) {
        const double ang = -2.0 * kPi * static_cast<double>(i) / static_cast<double>(kStftSize);
        fft_cos_[i] = std::cos(ang);
        fft_sin_[i] = std::sin(ang);
    }
}

void MicArrayDsp::configure(int input_rate, int channels, MicPolicy policy, double mic_gain) {
    input_rate_ = std::clamp(input_rate, 8000, 192000);
    channels_ = std::clamp(channels, 1, kMaxChannels);
    policy_.store(static_cast<int>(policy), std::memory_order_relaxed);
    mic_gain_.store(std::clamp(mic_gain, 0.1, 10.0), std::memory_order_relaxed);

    const size_t desired_cap = recommended_raw_ring_cap(input_rate_, channels_);
    if (raw_ring_.capacity() < desired_cap) {
        raw_ring_.resize(desired_cap);
    }
    pop_interleaved_.resize(8192 * static_cast<size_t>(channels_));
    resamp_tmp_.resize(8192);
    for (int c = 0; c < kMaxChannels; ++c) {
        ch_resamplers_[c].reset(input_rate_);
        win_ch_11k_[c].assign(kMaxWindow11k, 0.0f);
        ch_in_fifo_[c].reserve(kStftSize * 4);
        ch_block_[c].reserve(8192);
        s_cross_re_[c].assign(kStftSize / 2 + 1, 0.0);
        s_cross_im_[c].assign(kStftSize / 2 + 1, 0.0);
        p_auto_[c].assign(kStftSize / 2 + 1, 1e-9);
    }
    beam_resampler_.reset(input_rate_);
    coh_resampler_.reset(input_rate_);
    win_beam_11k_.assign(kMaxWindow11k, 0.0f);
    win_coh_11k_.assign(kMaxWindow11k, 0.0f);
    reset();
}

void MicArrayDsp::set_policy(MicPolicy policy) noexcept {
    policy_.store(static_cast<int>(policy), std::memory_order_relaxed);
}

void MicArrayDsp::set_mic_gain(double mic_gain) noexcept {
    mic_gain_.store(std::clamp(mic_gain, 0.1, 10.0), std::memory_order_relaxed);
}

void MicArrayDsp::reset() {
    raw_ring_.clear();
    in_fifo_len_ = 0;
    main_len_ = 0;
    beam_len_ = 0;
    coh_len_ = 0;
    ch_len_.fill(0);
    sticky_ref_ch_ = 0;
    mean_coh_ema_ = 0.0;
    coh_ola_.assign(kStftSize, 0.0f);

    for (int c = 0; c < kMaxChannels; ++c) {
        hpf80_a_[c].init_highpass(input_rate_, 80.0);
        hpf80_b_[c].init_highpass(input_rate_, 80.0);
        vbp_hp_[c].init_highpass(input_rate_, 300.0);
        // Reuse vbp_lp_ as a 1st-order low-pass or 2nd-order HP; keep clean 2nd-order LP here:
        const double sr = static_cast<double>(input_rate_);
        const double fc = std::min(3500.0, sr * 0.42);
        constexpr double q = 0.70710678;
        const double w0 = 2.0 * kPi * fc / sr;
        const double cw = std::cos(w0), sw = std::sin(w0);
        const double alpha = sw / (2.0 * q);
        const double a0 = 1.0 + alpha;
        vbp_lp_[c].b0 = (1.0 - cw) * 0.5 / a0;
        vbp_lp_[c].b1 = (1.0 - cw) / a0;
        vbp_lp_[c].b2 = (1.0 - cw) * 0.5 / a0;
        vbp_lp_[c].a1 = (-2.0 * cw) / a0;
        vbp_lp_[c].a2 = (1.0 - alpha) / a0;
        vbp_lp_[c].z1 = vbp_lp_[c].z2 = 0.0;

        ch_resamplers_[c].reset(input_rate_);
        ch_in_fifo_[c].clear();
        ch_pwr_ema_[c] = 1e-12;
        ch_voice_pwr_ema_[c] = 1e-12;
        ch_noise_floor_ema_[c] = 1e-10;
        tau_smooth_[c] = 0.0;
        std::fill(s_cross_re_[c].begin(), s_cross_re_[c].end(), 0.0);
        std::fill(s_cross_im_[c].begin(), s_cross_im_[c].end(), 0.0);
        std::fill(p_auto_[c].begin(), p_auto_[c].end(), 1e-9);
        std::fill(win_ch_11k_[c].begin(), win_ch_11k_[c].end(), 0.0f);
    }
    for (int i = 0; i < kMaxChannels; ++i) {
        for (int j = 0; j < kMaxChannels; ++j) {
            pair_cross_ema_[i][j] = 0.0;
            pair_diff_ema_[i][j] = 0.0;
        }
    }
    beam_resampler_.reset(input_rate_);
    coh_resampler_.reset(input_rate_);
    std::fill(win_beam_11k_.begin(), win_beam_11k_.end(), 0.0f);
    std::fill(win_coh_11k_.begin(), win_coh_11k_.end(), 0.0f);

    telemetry_ = {};
    telemetry_.physical_channels = channels_;
    telemetry_.effective_channels = 1;
    unique_active_chs_.assign(1, 0);
}

void MicArrayDsp::push_interleaved_pcm16(const int16_t* pcm, size_t frames) {
    if (!pcm || frames == 0) return;
    constexpr size_t kChunkSamples = 1024;
    float tmp[kChunkSamples];
    const float gain = static_cast<float>(mic_gain_.load(std::memory_order_relaxed)) / 32768.0f;
    const size_t total = frames * static_cast<size_t>(channels_);
    size_t off = 0;
    while (off < total) {
        const size_t n = std::min(kChunkSamples, total - off);
        for (size_t i = 0; i < n; ++i) {
            tmp[i] = static_cast<float>(pcm[off + i]) * gain;
        }
        raw_ring_.push(tmp, n);
        off += n;
    }
}

void MicArrayDsp::push_interleaved_float(const float* pcm, size_t frames) {
    if (!pcm || frames == 0) return;
    const float gain = static_cast<float>(mic_gain_.load(std::memory_order_relaxed));
    const size_t total = frames * static_cast<size_t>(channels_);
    if (std::abs(gain - 1.0f) < 1e-4f) {
        raw_ring_.push(pcm, total);
        return;
    }
    constexpr size_t kChunkSamples = 1024;
    float tmp[kChunkSamples];
    size_t off = 0;
    while (off < total) {
        const size_t n = std::min(kChunkSamples, total - off);
        for (size_t i = 0; i < n; ++i) {
            tmp[i] = pcm[off + i] * gain;
        }
        raw_ring_.push(tmp, n);
        off += n;
    }
}

void MicArrayDsp::fft_complex(
    std::array<double, kStftSize>& re,
    std::array<double, kStftSize>& im,
    const std::array<double, kStftSize / 2>& cos_tbl,
    const std::array<double, kStftSize / 2>& sin_tbl,
    bool inverse) noexcept {
    for (int i = 1, j = 0; i < kStftSize; ++i) {
        int bit = kStftSize >> 1;
        for (; j & bit; bit >>= 1) j ^= bit;
        j ^= bit;
        if (i < j) {
            std::swap(re[i], re[j]);
            std::swap(im[i], im[j]);
        }
    }
    const double im_sign = inverse ? -1.0 : 1.0;
    for (int len = 2; len <= kStftSize; len <<= 1) {
        const int half = len >> 1;
        const int step = kStftSize / len;
        for (int i = 0; i < kStftSize; i += len) {
            for (int j = 0; j < half; ++j) {
                const int tw = j * step;
                const double wr = cos_tbl[tw];
                const double wi = im_sign * sin_tbl[tw];
                const int u = i + j;
                const int v = u + half;
                const double tr = re[v] * wr - im[v] * wi;
                const double ti = re[v] * wi + im[v] * wr;
                re[v] = re[u] - tr;
                im[v] = im[u] - ti;
                re[u] += tr;
                im[u] += ti;
            }
        }
    }
    if (inverse) {
        const double inv_n = 1.0 / static_cast<double>(kStftSize);
        for (int i = 0; i < kStftSize; ++i) {
            re[i] *= inv_n;
            im[i] *= inv_n;
        }
    }
}

void MicArrayDsp::append_to_ring11k(std::vector<float>& dst, size_t& cur_len, const float* src, size_t count) {
    if (count == 0) return;
    if (count >= kMaxWindow11k) {
        std::memcpy(dst.data(), src + (count - kMaxWindow11k), kMaxWindow11k * sizeof(float));
        cur_len = kMaxWindow11k;
        return;
    }
    if (cur_len + count <= kMaxWindow11k) {
        std::memcpy(dst.data() + cur_len, src, count * sizeof(float));
        cur_len += count;
    } else {
        const size_t shift = (cur_len + count) - kMaxWindow11k;
        const size_t keep = cur_len - shift;
        std::memmove(dst.data(), dst.data() + shift, keep * sizeof(float));
        std::memcpy(dst.data() + keep, src, count * sizeof(float));
        cur_len = kMaxWindow11k;
    }
}

void MicArrayDsp::update_channel_topology() {
    telemetry_.physical_channels = channels_;
    double max_db = -120.0;
    for (int c = 0; c < channels_; ++c) {
        const double rms = std::sqrt(std::max(1e-12, ch_pwr_ema_[c]));
        const double db = 20.0 * std::log10(std::max(1e-5, rms));
        telemetry_.channel_dbfs[c] = db;
        const double v_db = 10.0 * std::log10(std::max(1e-12, ch_voice_pwr_ema_[c]));
        const double n_db = 10.0 * std::log10(std::max(1e-12, ch_noise_floor_ema_[c]));
        telemetry_.channel_snr_db[c] = std::max(0.0, v_db - n_db);
        if (db > max_db) max_db = db;
    }

    uint32_t dead = 0;
    uint32_t mirror = 0;
    for (int c = 0; c < channels_; ++c) {
        if (telemetry_.channel_dbfs[c] < -82.0 && max_db > -66.0) {
            dead |= (1u << c);
        }
    }

    const MicPolicy pol = static_cast<MicPolicy>(policy_.load(std::memory_order_relaxed));
    unique_active_chs_.clear();

    if (channels_ == 1 || pol == MicPolicy::SAFE_MONO || pol == MicPolicy::BOTTOM_ONLY) {
        unique_active_chs_.push_back(0);
    } else if (pol == MicPolicy::TOP_OR_BACK_ONLY) {
        const int target = ((dead & (1u << 1)) == 0) ? 1 : 0;
        unique_active_chs_.push_back(target);
    } else {
        // Deduplicate fake stereo / identical HAL mirrors among live channels
        for (int c = 0; c < channels_; ++c) {
            if (dead & (1u << c)) continue;
            bool is_mirror = false;
            for (int kept : unique_active_chs_) {
                const double denom = std::sqrt(std::max(1e-18, ch_pwr_ema_[kept] * ch_pwr_ema_[c]));
                const double rho = pair_cross_ema_[kept][c] / denom;
                const double nmse = pair_diff_ema_[kept][c] / std::max(1e-18, ch_pwr_ema_[kept]);
                if (ch_pwr_ema_[kept] > 1e-10 && rho > 0.996 && nmse < 2e-3) {
                    is_mirror = true;
                    break;
                }
            }
            if (is_mirror) {
                mirror |= (1u << c);
            } else {
                unique_active_chs_.push_back(c);
            }
        }
        if (unique_active_chs_.empty()) {
            unique_active_chs_.push_back(0);
        }
    }

    // Sort active unique channels by voice-band SNR descending (with 2.5 dB stickiness for ref)
    std::sort(unique_active_chs_.begin(), unique_active_chs_.end(), [&](int a, int b) {
        return telemetry_.channel_snr_db[a] > telemetry_.channel_snr_db[b];
    });
    if (!unique_active_chs_.empty()) {
        const int top = unique_active_chs_[0];
        if (std::find(unique_active_chs_.begin(), unique_active_chs_.end(), sticky_ref_ch_) == unique_active_chs_.end() ||
            telemetry_.channel_snr_db[top] > telemetry_.channel_snr_db[sticky_ref_ch_] + 2.5) {
            sticky_ref_ch_ = top;
        }
    }

    telemetry_.dead_channel_mask = dead;
    telemetry_.mirror_channel_mask = mirror;
    telemetry_.fake_stereo_detected = (mirror != 0);
    telemetry_.effective_channels = static_cast<int>(unique_active_chs_.size());
    telemetry_.primary_channel = sticky_ref_ch_;
}

void MicArrayDsp::run_gcc_phat_and_beam(size_t frames) {
    const int ref = sticky_ref_ch_;
    const int companions = static_cast<int>(unique_active_chs_.size()) - 1;
    if (companions <= 0) return;

    // Append channel samples to 48kHz STFT FIFOs
    for (int c : unique_active_chs_) {
        const auto& src = ch_block_[c];
        ch_in_fifo_[c].insert(ch_in_fifo_[c].end(), src.begin(), src.begin() + frames);
    }

    const int max_tau = std::clamp(static_cast<int>(std::llround(0.00062 * input_rate_)), 6, 36);
    const int bin_lo = std::max(1, static_cast<int>(std::floor(250.0 * kStftSize / input_rate_)));
    const int bin_hi = std::min(kStftSize / 2, static_cast<int>(std::ceil(5500.0 * kStftSize / input_rate_)));
    constexpr int kRfftBins = kStftSize / 2 + 1;

    beam_block_.clear();
    coh_block_.clear();

    std::array<double, kStftSize> re_ref{}, im_ref{}, re_k{}, im_k{}, re_p{}, im_p{};
    std::array<double, kRfftBins> coh_gain{};
    coh_gain.fill(0.65);

    size_t consumed = 0;
    while (ch_in_fifo_[ref].size() - consumed >= static_cast<size_t>(kStftSize)) {
        // Compute reference spectrum
        double frame_energy = 0.0;
        for (int i = 0; i < kStftSize; ++i) {
            const double s = ch_in_fifo_[ref][consumed + i];
            frame_energy += s * s;
            re_ref[i] = s * sqrt_hann_[i];
            im_ref[i] = 0.0;
        }
        const double frame_db = 10.0 * std::log10(std::max(1e-12, frame_energy / kStftSize));
        fft_complex(re_ref, im_ref, fft_cos_, fft_sin_, false);
        for (int f = 0; f < kRfftBins; ++f) {
            const double pr = re_ref[f] * re_ref[f] + im_ref[f] * im_ref[f];
            p_auto_[ref][f] = 0.80 * p_auto_[ref][f] + 0.20 * pr;
        }

        // Accumulate aligned frequency-domain beam & coherence using companion #1
        std::array<double, kRfftBins> beam_re{}, beam_im{};
        for (int f = 0; f < kRfftBins; ++f) {
            beam_re[f] = re_ref[f];
            beam_im[f] = im_ref[f];
        }

        int valid_companions = 0;
        int first_comp = -1;
        for (int u : unique_active_chs_) {
            if (u == ref) continue;
            if (first_comp < 0) first_comp = u;
            for (int i = 0; i < kStftSize; ++i) {
                re_k[i] = ch_in_fifo_[u][consumed + i] * sqrt_hann_[i];
                im_k[i] = 0.0;
            }
            fft_complex(re_k, im_k, fft_cos_, fft_sin_, false);

            re_p.fill(0.0);
            im_p.fill(0.0);
            for (int f = bin_lo; f <= bin_hi; ++f) {
                const double xr = re_ref[f], xi = im_ref[f];
                const double yr = re_k[f], yi = im_k[f];
                const double cr = xr * yr + xi * yi;
                const double ci = xi * yr - xr * yi;
                s_cross_re_[u][f] = 0.80 * s_cross_re_[u][f] + 0.20 * cr;
                s_cross_im_[u][f] = 0.80 * s_cross_im_[u][f] + 0.20 * ci;
                const double py = yr * yr + yi * yi;
                p_auto_[u][f] = 0.80 * p_auto_[u][f] + 0.20 * py;

                const double sr = s_cross_re_[u][f];
                const double si = s_cross_im_[u][f];
                const double mag = std::sqrt(sr * sr + si * si) + 1e-12;
                const double csq = sr * sr + si * si;
                const double gamma2 = std::clamp(csq / (p_auto_[ref][f] * p_auto_[u][f] + 1e-12), 0.0, 1.0);
                // Hannan-Thomson coherence-weighted PHAT: zeroes random-phase empty bins, sharpens coherent formants
                const double w = (gamma2 * gamma2) / mag;
                re_p[f] = sr * w;
                im_p[f] = si * w;
                if (f > 0 && f < kStftSize / 2) {
                    re_p[kStftSize - f] = re_p[f];
                    im_p[kStftSize - f] = -im_p[f];
                }
            }

            if (frame_db > -68.0) {
                fft_complex(re_p, im_p, fft_cos_, fft_sin_, true);
                double best_pk = -1.0;
                int best_lag = 0;
                double sum_abs = 0.0;
                for (int lag = -max_tau; lag <= max_tau; ++lag) {
                    const int idx = (lag + kStftSize) & (kStftSize - 1);
                    const double v = re_p[idx];
                    sum_abs += std::abs(v);
                    if (v > best_pk) {
                        best_pk = v;
                        best_lag = lag;
                    }
                }
                const double med_floor = std::max(1e-9, sum_abs / (2 * max_tau + 1));
                if (best_pk > 2.2 * med_floor) {
                    // Parabolic sub-sample peak refinement
                    const double y0 = re_p[(best_lag - 1 + kStftSize) & (kStftSize - 1)];
                    const double y1 = best_pk;
                    const double y2 = re_p[(best_lag + 1 + kStftSize) & (kStftSize - 1)];
                    const double denom = y0 - 2.0 * y1 + y2;
                    double frac = 0.0;
                    if (std::abs(denom) > 1e-9) {
                        frac = std::clamp(0.5 * (y0 - y2) / denom, -0.5, 0.5);
                    }
                    const double est_tau = std::clamp(static_cast<double>(best_lag) + frac,
                                                      -static_cast<double>(max_tau),
                                                      static_cast<double>(max_tau));
                    tau_smooth_[u] += 0.22 * (est_tau - tau_smooth_[u]);
                }
            }

            // Phase-shift X_u by +tau_smooth_[u] in frequency domain and add to beam
            const double phase_step = 2.0 * kPi * tau_smooth_[u] / static_cast<double>(kStftSize);
            for (int f = 0; f < kRfftBins; ++f) {
                const double theta = phase_step * static_cast<double>(f);
                const double pr = std::cos(theta);
                const double pi = std::sin(theta);
                const double ar = re_k[f] * pr - im_k[f] * pi;
                const double ai = re_k[f] * pi + im_k[f] * pr;
                beam_re[f] += ar;
                beam_im[f] += ai;
            }

            if (u == first_comp) {
                double coh_num = 0.0;
                double coh_den = 0.0;
                for (int f = bin_lo; f <= bin_hi; ++f) {
                    const double cr = s_cross_re_[u][f];
                    const double ci = s_cross_im_[u][f];
                    const double csq = cr * cr + ci * ci;
                    const double denom = p_auto_[ref][f] * p_auto_[u][f] + 1e-12;
                    const double gamma2 = std::clamp(csq / denom, 0.0, 1.0);
                    coh_gain[f] = std::clamp(0.20 + 0.90 * gamma2, 0.20, 1.0);
                    const double p_ref_f = p_auto_[ref][f];
                    coh_num += p_ref_f * gamma2;
                    coh_den += p_ref_f;
                }
                if (coh_den > 1e-12) {
                    mean_coh_ema_ = 0.85 * mean_coh_ema_ + 0.15 * (coh_num / coh_den);
                }
                telemetry_.estimated_tau_samples = tau_smooth_[u];
                telemetry_.estimated_tau_ms = (tau_smooth_[u] * 1000.0) / static_cast<double>(input_rate_);
                telemetry_.mean_coherence = mean_coh_ema_;
            }
            ++valid_companions;
        }

        const double inv_m = 1.0 / static_cast<double>(1 + valid_companions);
        // 1. Reconstruct View_Beam via IFFT + PR-OLA
        std::array<double, kStftSize> b_re{}, b_im{}, c_re{}, c_im{};
        for (int f = 0; f < kRfftBins; ++f) {
            const double br = beam_re[f] * inv_m;
            const double bi = beam_im[f] * inv_m;
            b_re[f] = br;
            b_im[f] = bi;
            const double g = coh_gain[f];
            c_re[f] = br * g;
            c_im[f] = bi * g;
            if (f > 0 && f < kStftSize / 2) {
                b_re[kStftSize - f] = br;
                b_im[kStftSize - f] = -bi;
                c_re[kStftSize - f] = br * g;
                c_im[kStftSize - f] = -bi * g;
            }
        }
        fft_complex(b_re, b_im, fft_cos_, fft_sin_, true);
        fft_complex(c_re, c_im, fft_cos_, fft_sin_, true);

        // Reuse upper half of tau_smooth_ OLA? Keep independent beam_ola & coh_ola cleanly in win_beam scratch
        // Using local vector shift on coh_ola_ (store beam in ch_in_fifo_[ref]? No! Use dedicated OLA buffer!)
        // Wait: store interleaved/half OLA cleanly in beam_ola_: let's use static-sized member or append directly:
        // Wait - coh_ola_ is size kStftSize; let's split coh_ola_[0..511]=beam_tail, coh_ola_[512..1023]=coh_tail!
        for (int i = 0; i < kStftHop; ++i) {
            const float out_b = coh_ola_[i] + static_cast<float>(b_re[i] * sqrt_hann_[i]);
            const float out_c = coh_ola_[kStftHop + i] + static_cast<float>(c_re[i] * sqrt_hann_[i]);
            beam_block_.push_back(out_b);
            coh_block_.push_back(out_c);
            coh_ola_[i] = static_cast<float>(b_re[kStftHop + i] * sqrt_hann_[kStftHop + i]);
            coh_ola_[kStftHop + i] = static_cast<float>(c_re[kStftHop + i] * sqrt_hann_[kStftHop + i]);
        }
        consumed += kStftHop;
    }

    if (consumed > 0) {
        for (int c : unique_active_chs_) {
            auto& fifo = ch_in_fifo_[c];
            fifo.erase(fifo.begin(), fifo.begin() + static_cast<ptrdiff_t>(consumed));
        }
    }

    if (!beam_block_.empty()) {
        if (resamp_tmp_.size() < beam_block_.size()) resamp_tmp_.resize(beam_block_.size());
        const size_t nb = beam_resampler_.process(beam_block_.data(), beam_block_.size(),
                                                  resamp_tmp_.data(), resamp_tmp_.size());
        append_to_ring11k(win_beam_11k_, beam_len_, resamp_tmp_.data(), nb);

        const size_t nc = coh_resampler_.process(coh_block_.data(), coh_block_.size(),
                                                 resamp_tmp_.data(), resamp_tmp_.size());
        append_to_ring11k(win_coh_11k_, coh_len_, resamp_tmp_.data(), nc);
    }
}

void MicArrayDsp::process_input_block(size_t frames) {
    if (frames == 0) return;

    // 1. 80 Hz HPF + rolling channel power/SNR & cross-correlation updates
    constexpr double kAlpha = 0.002; // ~10ms smoothing @ 48kHz
    for (size_t f = 0; f < frames; ++f) {
        double filtered[kMaxChannels]{};
        for (int c = 0; c < channels_; ++c) {
            const double x = hpf80_b_[c].step(
                hpf80_a_[c].step(static_cast<double>(pop_interleaved_[f * channels_ + c])));
            filtered[c] = x;
            ch_block_[c][f] = static_cast<float>(x);

            const double p = x * x;
            ch_pwr_ema_[c] = (1.0 - kAlpha) * ch_pwr_ema_[c] + kAlpha * p;

            const double vb = vbp_lp_[c].step(vbp_hp_[c].step(x));
            const double vp = vb * vb;
            ch_voice_pwr_ema_[c] = (1.0 - kAlpha) * ch_voice_pwr_ema_[c] + kAlpha * vp;
            if (vp < ch_noise_floor_ema_[c]) {
                ch_noise_floor_ema_[c] = 0.98 * ch_noise_floor_ema_[c] + 0.02 * vp;
            } else {
                ch_noise_floor_ema_[c] = 0.9997 * ch_noise_floor_ema_[c] + 0.0003 * vp;
            }
        }
        for (int i = 0; i < channels_; ++i) {
            for (int j = i + 1; j < channels_; ++j) {
                pair_cross_ema_[i][j] = (1.0 - kAlpha) * pair_cross_ema_[i][j] + kAlpha * (filtered[i] * filtered[j]);
                const double alpha_gain = pair_cross_ema_[i][j] / (ch_pwr_ema_[j] + 1e-12);
                const double diff = filtered[i] - alpha_gain * filtered[j];
                pair_diff_ema_[i][j] = (1.0 - kAlpha) * pair_diff_ema_[i][j] + kAlpha * (diff * diff);
            }
        }
    }

    update_channel_topology();

    // 2. Resample every physical channel cleanly to 11025 Hz & run GCC-PHAT beam if active multi-mic
    if (resamp_tmp_.size() < frames + 64) resamp_tmp_.resize(frames + 64);

    for (int c = 0; c < channels_; ++c) {
        const size_t n_out = ch_resamplers_[c].process(ch_block_[c].data(), frames,
                                                       resamp_tmp_.data(), resamp_tmp_.size());
        append_to_ring11k(win_ch_11k_[c], ch_len_[c], resamp_tmp_.data(), n_out);
    }
    main_len_ = ch_len_[sticky_ref_ch_];

    const MicPolicy pol = static_cast<MicPolicy>(policy_.load(std::memory_order_relaxed));
    if (pol == MicPolicy::AUTO_ADAPTIVE && unique_active_chs_.size() >= 2) {
        run_gcc_phat_and_beam(frames);
    } else {
        telemetry_.estimated_tau_samples = 0.0;
        telemetry_.estimated_tau_ms = 0.0;
        telemetry_.mean_coherence = 0.0;
    }
    telemetry_.ring_fill_ratio = static_cast<double>(raw_ring_.available_read()) /
                                 static_cast<double>(std::max<size_t>(1, raw_ring_.capacity()));
}

void MicArrayDsp::process_pending() {
    const size_t max_pop_samples = pop_interleaved_.size();
    while (true) {
        // Align popped sample count to multiple of channels_
        const size_t want = max_pop_samples - (max_pop_samples % static_cast<size_t>(channels_));
        const size_t popped = raw_ring_.pop(pop_interleaved_.data(), want);
        if (popped == 0) break;
        const size_t frames = popped / static_cast<size_t>(channels_);
        for (int c = 0; c < channels_; ++c) {
            if (ch_block_[c].size() < frames) ch_block_[c].resize(frames);
        }
        process_input_block(frames);
    }
}

void MicArrayDsp::snapshot_views(size_t window_samples, std::vector<AudioView>& out_views) const {
    out_views.clear();
    if (main_len_ == 0 || window_samples == 0) return;

    const MicPolicy pol = static_cast<MicPolicy>(policy_.load(std::memory_order_relaxed));
    const bool has_multi = (pol == MicPolicy::AUTO_ADAPTIVE && unique_active_chs_.size() >= 2);

    if (has_multi && beam_len_ > 512) {
        const size_t take_b = std::min(window_samples, beam_len_);
        AudioView v_beam;
        v_beam.name = "Beam_GCC";
        v_beam.pcm_11k.assign(win_beam_11k_.begin() + (beam_len_ - take_b), win_beam_11k_.begin() + beam_len_);
        out_views.push_back(std::move(v_beam));

        if (coh_len_ > 512) {
            const size_t take_c = std::min(window_samples, coh_len_);
            AudioView v_coh;
            v_coh.name = "Beam_Coh";
            v_coh.pcm_11k.assign(win_coh_11k_.begin() + (coh_len_ - take_c), win_coh_11k_.begin() + coh_len_);
            out_views.push_back(std::move(v_coh));
        }
    }

    static constexpr std::array<const char*, 4> kChNames = {"Ch0", "Ch1", "Ch2", "Ch3"};
    for (size_t i = 0; i < unique_active_chs_.size() && i < 2; ++i) {
        const int c = unique_active_chs_[i];
        const size_t len_c = ch_len_[c];
        if (len_c == 0) continue;
        const size_t take = std::min(window_samples, len_c);
        AudioView v;
        v.name = kChNames[std::clamp(c, 0, 3)];
        v.pcm_11k.assign(win_ch_11k_[c].begin() + (len_c - take), win_ch_11k_[c].begin() + len_c);
        out_views.push_back(std::move(v));
    }
    if (out_views.empty() && ch_len_[0] > 0) {
        const size_t take = std::min(window_samples, ch_len_[0]);
        AudioView v;
        v.name = "Ch0";
        v.pcm_11k.assign(win_ch_11k_[0].begin() + (ch_len_[0] - take), win_ch_11k_[0].begin() + ch_len_[0]);
        out_views.push_back(std::move(v));
    }
    const_cast<MicArrayTelemetry&>(telemetry_).view_count = static_cast<int>(out_views.size());
}

} // namespace gamesub
