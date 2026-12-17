#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace gamesub {

class SpectralDenoiser;

/**
 * Exact C++20 port of GameSub's audfprint 20-bit landmark extractor
 * (vendor/landmark.py + vendor/stft.py).
 *
 * Parameters fixed to match Radio_library_CHS.sqlite signature [1, 11025, 70, 512, 256]:
 *   sample_rate     = 11025
 *   n_fft           = 512
 *   n_hop           = 256
 *   density         = 70.0
 *   f_sd            = 30.0
 *   hpf_pole        = 0.98
 *   maxpksperframe  = 5
 *   maxpairsperpeak = 3
 *   targetdf        = 31
 *   mindt           = 2
 *   targetdt        = 63
 */
struct HashTime {
    uint32_t hash; // 20-bit audfprint hash
    int32_t time;  // STFT frame index
};

struct ExtractOptions {
    double density = 70.0;
    int max_pks_per_frame = 5;
    bool denoise_mcra = false;
    bool stratified_eq = false;
    bool temporal_whitening = false;
    SpectralDenoiser* denoiser = nullptr;
    bool update_denoiser_state = true;
};

class AudfprintExtractor {
public:
    static constexpr int kSampleRate = 11025;
    static constexpr int kNfft = 512;
    static constexpr int kHop = 256;
    static constexpr int kBins = kNfft / 2; // 256 (Nyquist bin discarded)
    static constexpr double kDensity = 70.0;
    static constexpr double kFsd = 30.0;
    static constexpr double kHpfPole = 0.98;
    static constexpr int kMaxPksPerFrame = 5;
    static constexpr int kMaxPairsPerPeak = 3;
    static constexpr int kTargetDf = 31;
    static constexpr int kMinDt = 2;
    static constexpr int kTargetDt = 63;

    explicit AudfprintExtractor(size_t max_samples = 11025 * 4, double density = kDensity);

    void set_density(double density) noexcept;

    /**
     * Extract 20-bit (hash, frame_time) pairs from `pcm[0..count)`.
     * `out_hashes` is cleared and populated; pre-allocated internal buffers
     * are reused so no per-call heap allocations occur once warmed up.
     */
    void extract(const float* pcm, size_t count, std::vector<HashTime>& out_hashes);

    /**
     * Port of Veyra-LocalizationPlus TargetExtractor('combined'):
     * temporal median whitening + spectral Gaussian whitening + voice-band prior
     * + 4-band stratified peak pruning for noisy / low-volume police radio.
     */
    void extract_combined(const float* pcm, size_t count, std::vector<HashTime>& out_hashes);

    /** 4-band equalized pruning (150-650, 650-1400, 1400-2500, 2500-4500 Hz) against severe speaker EQ tilt. */
    void extract_stratified_eq(const float* pcm, size_t count, std::vector<HashTime>& out_hashes,
                               bool denoise_mcra = false, SpectralDenoiser* denoiser = nullptr);

    /** High-density (max_pks=10, density=180) extraction for masked continuation recovery. */
    void extract_dense_continuation(const float* pcm, size_t count, std::vector<HashTime>& out_hashes);

    /** Unified parameterized entry point used by all extraction modes. */
    void extract_with_options(const float* pcm, size_t count, const ExtractOptions& opts,
                              std::vector<HashTime>& out_hashes);

private:
    struct Peak {
        int32_t col;
        int32_t bin;
    };

    std::array<double, kNfft> hann_{};
    std::array<double, kNfft> cos_table_{};
    std::array<double, kNfft> sin_table_{};
    std::array<double, 2 * kBins + 1> gaussian_{};
    double a_dec_ = 0.0;

    // Reusable scratch buffers
    std::vector<float> padded_;
    std::vector<double> sgram_;     // [kBins * max_cols], row-major: bin * cols + col
    std::vector<double> row_scratch_;
    std::vector<double> col_scratch_;
    std::vector<uint8_t> peaks_;    // [kBins * max_cols]
    std::vector<double> sthresh_;   // [kBins]
    std::vector<std::pair<double, int>> col_cands_;
    std::vector<Peak> peak_list_;
    std::vector<std::vector<int>> peaks_at_col_;

    void fft512(std::array<double, kNfft>& re, std::array<double, kNfft>& im) const noexcept;
    void spread_peaks_vec(const double* vec, int bin_start, int bin_end, double* out_thresh) const noexcept;
    void prune_band(int bin_start, int bin_end, size_t cols, int max_pks_per_frame = kMaxPksPerFrame);
    bool compute_log_sgram(const float* pcm, size_t count, size_t& out_cols,
                           bool denoise_mcra = false, SpectralDenoiser* denoiser = nullptr,
                           bool update_denoiser = true);
    void collect_hashes(size_t cols, std::vector<HashTime>& out_hashes);
};

} // namespace gamesub
