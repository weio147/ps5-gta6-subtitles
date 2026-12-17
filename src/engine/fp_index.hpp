#pragma once

#include "audfprint_extractor.hpp"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace gamesub {

struct IndexHeader {
    char magic[8];
    uint32_t version;
    uint32_t sample_rate;
    uint32_t n_fft;
    uint32_t n_hop;
    uint32_t density;
    uint32_t hash_bits;
    uint32_t frame_bits;
    uint32_t max_postings;
    uint32_t track_count;
    uint32_t flags;
    uint64_t total_postings;
    uint64_t postings_offset;
};
static_assert(sizeof(IndexHeader) == 64);

struct MatchResult {
    bool valid = false;
    uint32_t lib_index = 0;
    uint32_t track_n = 0;
    double offset_seconds = 0.0; // position at capture_timestamp (end of window)
    double capture_timestamp = 0.0;
    double confidence = 0.0;
    uint32_t matched_hashes = 0;
    uint32_t runner_up = 0;
    double evidence_age = 0.0;
    double rarity_score = 0.0;
    bool via_context = false;
    uint8_t match_stage = 0;
};

struct EvidenceResult {
    MatchResult discovery;
    MatchResult continuation;
    bool ambiguous = false;
};

struct Nomination {
    uint32_t track_n = 0;
    uint32_t count = 0;
    double score = 0.0;
    double pos = 0.0;
    double age = 0.0;
};

struct MatchConfig {
    int rate = 11025;
    int hop = 256;
    int min_votes = 9;
    double margin = 1.55;
    uint32_t max_postings = 240;
    uint32_t soft_max_postings = 0;
    double fresh = 0.6;
    int track_votes = 2;
    double track_error = 0.24;
    double jump = 0.65;
    int num_phases = 2;
    bool tfidf_scoring = true;
    bool same_track_chorus_relief = true;
    bool allow_low_vote_rescue = false;
    double low_vote_rarity_min = 7.8;
};

/**
 * Zero-copy mmap reader for GSFPIDX1 binary fingerprint index.
 */
class FpIndex {
public:
    FpIndex() = default;
    ~FpIndex();

    FpIndex(const FpIndex&) = delete;
    FpIndex& operator=(const FpIndex&) = delete;

    bool open(const std::string& path, std::string& out_error);
    void close();
    bool is_open() const noexcept { return mapped_data_ != nullptr; }

    /** Provide track durations (1-based index: durations[n] = duration in seconds). */
    void set_track_durations(std::vector<double> durations);
    double track_duration(uint32_t n) const noexcept {
        return n < durations_.size() ? durations_[n] : 1e9;
    }

    uint32_t track_count() const noexcept { return header_.track_count; }
    uint32_t frame_bits() const noexcept { return header_.frame_bits; }
    uint32_t max_postings() const noexcept { return header_.max_postings; }

    struct Bucket {
        const uint32_t* ptr = nullptr;
        uint32_t count = 0;
    };

    Bucket bucket(uint32_t hash) const noexcept {
        if (!mapped_data_ || hash >= num_hashes_) return {};
        const uint32_t a = offsets_[hash];
        const uint32_t b = offsets_[hash + 1];
        const uint32_t cnt = b - a;
        if (cnt == 0 || cnt > header_.max_postings) return {};
        return {postings_ + a, cnt};
    }

    /** Full bucket access ignoring max_postings cap (needed for sorted O(log K) hot-bucket lookup). */
    Bucket raw_bucket(uint32_t hash) const noexcept {
        if (!mapped_data_ || hash >= num_hashes_) return {};
        const uint32_t a = offsets_[hash];
        const uint32_t b = offsets_[hash + 1];
        const uint32_t cnt = b - a;
        if (cnt == 0) return {};
        return {postings_ + a, cnt};
    }

    uint32_t raw_bucket_count(uint32_t hash) const noexcept {
        if (!mapped_data_ || hash >= num_hashes_) return 0;
        return offsets_[hash + 1] - offsets_[hash];
    }

    /** O(log K) binary search for `target_track` within a (possibly hot) sorted bucket. */
    void lookup_track_in_bucket(uint32_t hash, uint32_t target_track, std::vector<int32_t>& out_rt) const;

private:
    void* mapped_data_ = nullptr;
    size_t mapped_size_ = 0;
#ifdef _WIN32
    void* file_handle_ = nullptr;
    void* map_handle_ = nullptr;
#else
    int fd_ = -1;
    bool heap_ = false; // read into memory (mmap refused)
#endif

    IndexHeader header_{};
    uint32_t num_hashes_ = 0;
    const uint32_t* offsets_ = nullptr;
    const uint32_t* postings_ = nullptr;
    std::vector<double> durations_;
};

/**
 * Reusable workspace for zero-allocation window matching against FpIndex.
 */
class MatcherWorkspace {
public:
    EvidenceResult match_window(
        const std::vector<std::shared_ptr<FpIndex>>& indices,
        AudfprintExtractor& extractor,
        const float* pcm,
        size_t count,
        double end_time,
        uint32_t expected_lib,
        uint32_t expected_track, // 0 if none
        double expected_pos,
        const MatchConfig& cfg,
        bool use_combined = false);

    bool extract_query_phases(
        AudfprintExtractor& extractor,
        const float* pcm,
        size_t count,
        const ExtractOptions& opts,
        int num_phases);

    EvidenceResult match_extracted(
        const std::vector<std::shared_ptr<FpIndex>>& indices,
        size_t sample_count,
        double end_time,
        uint32_t expected_lib,
        uint32_t expected_track,
        double expected_pos,
        const MatchConfig& cfg);

    /** Fast scoped continuation-only match using dense hashes + hot-bucket binary search. */
    MatchResult verify_expected_continuation(
        uint32_t lib_index,
        const FpIndex& index,
        size_t sample_count,
        double end_time,
        uint32_t expected_track,
        double expected_pos,
        const MatchConfig& cfg);

    /** Exposed extracted unique query hashes (sorted by hash, time). */
    const std::vector<HashTime>& extracted_query() const noexcept { return q_unique_; }

    /**
     * Scoped vote collection across hot + normal buckets for sorted `target_tracks` (1-based).
     * Used by NPC ConversationEngine (`>= 4` votes across 1..256 candidate clips).
     */
    struct ScopedHit {
        uint64_t key; // (track_n << 32) | uint32_t(offset_d + bias)
        uint32_t hash;
        int32_t qt;
    };
    void collect_scoped_votes(
        const FpIndex& index,
        const std::vector<uint32_t>& target_tracks_sorted,
        std::vector<ScopedHit>& out_votes) const;

    /**
     * Stage-1 candidate nomination for PoliceMatcher using TargetExtractor('combined')
     * + raw dual-lane hashing and rarity-weighted vote scoring.
     */
    void nominate_candidates(
        const FpIndex& index,
        AudfprintExtractor& extractor,
        const float* pcm,
        size_t count,
        uint32_t min_votes,
        double fresh_sec,
        size_t max_candidates,
        std::vector<Nomination>& out_candidates,
        int num_phases = 2);

private:
    EvidenceResult match_single_index(
        uint32_t lib_index,
        const FpIndex& index,
        double dur,
        double frame_sec,
        double end_time,
        bool check_continuation,
        uint32_t expected_track,
        double expected_pos,
        const MatchConfig& cfg);
    struct VoteEntry {
        uint64_t key;   // (uint64_t(track_n) << 32) | uint32_t(offset_d + 0x80000000LL)
        uint32_t hash;
        int32_t qt;
    };
    struct Candidate {
        uint32_t distinct_hashes;
        uint32_t track_n;
        int32_t offset_d;
        double age;
        double pos;
        double rarity_score;
    };

    std::vector<HashTime> q_hashes_;
    std::vector<HashTime> q_unique_; // sorted by (hash, time), deduplicated
    std::vector<VoteEntry> votes_;
    std::vector<int32_t> tmp_rt_;
    std::vector<std::pair<uint64_t, uint32_t>> bins_; // (key, upper_bound_count)
    std::vector<Candidate> ranked_;
    std::vector<uint32_t> scratch_hashes_;
    std::vector<int32_t> scratch_ends_;
};

} // namespace gamesub
