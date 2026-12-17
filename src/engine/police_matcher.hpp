#pragma once

#include "audfprint_extractor.hpp"
#include "fp_index.hpp"

#include <array>
#include <cstdint>
#include <cstdio>
#include <list>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

namespace gamesub {

/**
 * Random-access reader + zlib/IDCT-II decoder for WVT1 DCT waveform templates.
 * Matches GameSub's waveform_templates.py byte-for-byte.
 */
class DctTemplateReader {
public:
    DctTemplateReader();
    ~DctTemplateReader();

    DctTemplateReader(const DctTemplateReader&) = delete;
    DctTemplateReader& operator=(const DctTemplateReader&) = delete;

    bool open(const std::string& entries_path, const std::string& packets_path, std::string& out_error);
    void close();
    bool is_open() const noexcept { return packets_file_ != nullptr && !entries_.empty(); }

    /** Return cached or decoded FilteredReference PCM at 11025 Hz; nullptr if unavailable. */
    const std::vector<float>* get(uint32_t track_n);

private:
#pragma pack(push, 1)
    struct Entry {
        uint64_t offset;
        uint32_t bytes;
    };
#pragma pack(pop)
    static_assert(sizeof(Entry) == 12);

    std::vector<Entry> entries_;
    std::FILE* packets_file_ = nullptr;
    uint64_t packets_size_ = 0;

    // Precomputed 176x176 orthonormal IDCT-II matrix for width=176, keep=176 (< 2s clips)
    std::vector<float> idct176_;

    // 32-entry LRU cache
    struct CacheItem {
        uint32_t track_n;
        std::vector<float> pcm;
    };
    std::list<CacheItem> cache_list_;
    std::unordered_map<uint32_t, std::list<CacheItem>::iterator> cache_map_;
    std::vector<uint8_t> compressed_buf_;
    std::vector<uint8_t> payload_buf_;

    bool decode_packet(const uint8_t* packet, size_t size, std::vector<float>& out_pcm);
};

/**
 * Random-access reader + zlib decoder for SPF1 binary spectral templates (< 2s cues).
 * Matches GameSub's spectral_templates.py.
 */
class SpectralTemplateReader {
public:
    struct Spectrum {
        uint32_t samples = 0;
        uint32_t frames = 0;
        std::vector<uint8_t> active; // [frames]
        std::vector<float> shape;    // [frames * 16], values +-1.0f
        std::vector<float> motion;   // [frames * 16], values +-1.0f
    };

    SpectralTemplateReader() = default;
    ~SpectralTemplateReader();

    SpectralTemplateReader(const SpectralTemplateReader&) = delete;
    SpectralTemplateReader& operator=(const SpectralTemplateReader&) = delete;

    bool open(const std::string& entries_path, const std::string& packets_path, std::string& out_error);
    void close();
    bool is_open() const noexcept { return packets_file_ != nullptr && !entries_.empty(); }

    const Spectrum* get(uint32_t track_n);

private:
#pragma pack(push, 1)
    struct Entry {
        uint32_t track;
        uint32_t offset;
        uint32_t bytes;
    };
#pragma pack(pop)
    static_assert(sizeof(Entry) == 12);

    std::vector<Entry> entries_;
    std::FILE* packets_file_ = nullptr;
    uint64_t packets_size_ = 0;

    std::list<std::pair<uint32_t, Spectrum>> cache_list_;
    std::unordered_map<uint32_t, std::list<std::pair<uint32_t, Spectrum>>::iterator> cache_map_;
    std::vector<uint8_t> compressed_buf_;
    std::vector<uint8_t> payload_buf_;

    bool decode_packet(const uint8_t* packet, size_t size, Spectrum& out_spec);
};

struct PoliceConfig {
    uint32_t nomin_min_votes = 4;
    double nomin_fresh_sec = 1.0;
    size_t nomin_max_candidates = 8;
    int num_phases = 4;
    bool extreme_mode = true;
};

/**
 * Two-stage police dispatch recognizer:
 *   Stage 1: TargetExtractor('combined') + raw multi-phase nomination against 1.12M-track FpIndex.
 *   Stage 2: Gain-invariant NCC (WVT1) + 650Hz HPF + SPF1 spectral + Phase-invariant BandEnvelopeNCC.
 */
class PoliceMatcher {
public:
    static constexpr int kRate = 11025;

    PoliceMatcher();

    bool open(
        const std::string& fp_index_path,
        const std::string& pack_dir,
        const std::vector<double>& durations,
        std::string& out_error);
    void close();
    bool is_open() const noexcept { return index_ && index_->is_open() && dct_.is_open(); }
    double track_duration(uint32_t n) const noexcept { return index_ ? index_->track_duration(n) : 0.0; }

    void set_config(const PoliceConfig& cfg) noexcept { cfg_ = cfg; }

    MatchResult match_window(
        MatcherWorkspace& workspace,
        AudfprintExtractor& extractor,
        const float* pcm,
        size_t count,
        double end_time,
        uint32_t police_lib_index);

    /** Direct phase-invariant 3-band envelope verifier (public for unit benchmark verification). */
    struct EnvCheck {
        bool ok = false;
        double correlation = 0.0;
        double position = 0.0;
        double decoy_floor = 0.0;
    };
    static EnvCheck verify_band_envelope_ncc(
        const std::vector<float>& q_filt,
        const std::vector<float>& ref_filt,
        double pos_sec,
        bool extreme_mode);

private:
    struct WvtCheck {
        bool ok = false;
        double correlation = 0.0;
        double position = 0.0;
        double decoy_floor = 0.0;
    };

    struct SpfCheck {
        bool ok = false;
        double quality = 0.0;
        double position = 0.0;
    };

    PoliceConfig cfg_{};
    std::shared_ptr<FpIndex> index_;
    DctTemplateReader dct_;
    SpectralTemplateReader spectral_;

    std::vector<Nomination> candidates_;
    std::vector<float> filtered_q_;

    // Precomputed SPF1 filterbank weights
    static constexpr int kSpfWidth = 176;
    static constexpr int kSpfHop = 220;
    static constexpr int kSpfGrid = 22;
    static constexpr int kSpfStride = kSpfHop / kSpfGrid; // 10
    static constexpr int kSpfBands = 17;
    static constexpr int kSpfFft = 512;
    static constexpr int kSpfRfft = kSpfFft / 2 + 1; // 257

    std::array<float, kSpfWidth> spf_hann_{};
    std::array<double, kSpfFft> spf_cos_{};
    std::array<double, kSpfFft> spf_sin_{};
    std::vector<float> spf_weights_; // [kSpfRfft * kSpfBands]

    std::vector<float> q_spf_shape_;  // [n_frames * 16]
    std::vector<float> q_spf_motion_; // [n_frames * 16]
    std::vector<float> q_spf_energy_; // [n_frames]

    void filter_query_pcm(const float* pcm, size_t count, std::vector<float>& out);
    WvtCheck verify_wvt1(const std::vector<float>& q_filt, const std::vector<float>& ref_filt, double pos_sec) const;
    void extract_query_spectral(const float* pcm, size_t count, size_t& out_frames);
    SpfCheck verify_spf1(size_t q_len, size_t q_frames, const SpectralTemplateReader::Spectrum& ref, double pos_sec, double age) const;
};

} // namespace gamesub
