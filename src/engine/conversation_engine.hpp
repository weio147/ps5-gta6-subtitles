#pragma once

#include "fp_index.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace gamesub {

#pragma pack(push, 1)
struct CnvHeader {
    char magic[8];
    uint32_t version;
    uint32_t num_topics;
    uint32_t num_slots;
    uint32_t num_slot_ctxs;
    uint32_t num_contexts;
    uint32_t num_ctx_clips;
    uint32_t max_track_n;
    uint32_t num_ac_group_clips;
    uint32_t num_placements;
    uint32_t num_roles;
    uint32_t num_voices;
    uint32_t string_bytes;
    uint32_t off_topics;
    uint32_t off_slots;
    uint32_t off_slot_ctxs;
    uint32_t off_contexts;
    uint32_t off_ctx_clips;
    uint32_t off_clips;
    uint32_t off_ac_group_clips;
    uint32_t off_placements;
    uint32_t off_strings;
    uint32_t total_bytes;
    uint32_t reserved[8];
};

struct CnvTopic {
    uint32_t slot_begin;
    uint16_t slot_count;
    uint16_t name_off;
};

struct CnvSlot {
    uint32_t ctx_begin;
    uint16_t ctx_count;
    uint16_t role_id;
};

struct CnvCtxSpan {
    uint32_t clip_begin;
    uint32_t clip_count;
};

struct CnvClip {
    uint32_t acoustic_track_n;
    uint32_t consensus_id;
    float duration_sec;
    uint32_t place_begin;
    uint32_t ac_group_begin;
    uint16_t context_id;
    uint16_t voice_id;
    uint16_t place_count;
    uint16_t ac_group_count;
};

struct CnvPlacement {
    uint16_t topic_idx;
    uint16_t voice_id;
    uint8_t slot_idx;
    uint8_t role_id;
    uint16_t reserved;
};
#pragma pack(pop)

static_assert(sizeof(CnvHeader) == 128);
static_assert(sizeof(CnvTopic) == 8);
static_assert(sizeof(CnvSlot) == 8);
static_assert(sizeof(CnvCtxSpan) == 8);
static_assert(sizeof(CnvClip) == 28);
static_assert(sizeof(CnvPlacement) == 8);

/**
 * Zero-copy mmap reader for GSCNV1 (compiled NPC conversations.bin).
 */
class ConversationCatalog {
public:
    ConversationCatalog() = default;
    ~ConversationCatalog();

    ConversationCatalog(const ConversationCatalog&) = delete;
    ConversationCatalog& operator=(const ConversationCatalog&) = delete;

    bool open(const std::string& path, std::string& out_error);
    void close();
    bool is_open() const noexcept { return mapped_data_ != nullptr; }

    uint32_t num_topics() const noexcept { return header_.num_topics; }
    uint32_t max_track_n() const noexcept { return header_.max_track_n; }

    const char* topic_name(uint16_t topic_idx) const noexcept;
    const CnvTopic* topic(uint16_t topic_idx) const noexcept;
    const CnvSlot* slot(uint32_t slot_abs_idx) const noexcept;
    const CnvClip* clip(uint32_t track_n) const noexcept;

    /** Collect clip track_ns belonging to (topic_idx, slot_idx) filtered by optional voice allowlist. */
    void append_slot_choices(
        uint16_t topic_idx,
        uint8_t slot_idx,
        const std::vector<uint16_t>& allowed_voices,
        std::vector<uint32_t>& out_tracks) const;

    /** Append all placements for `clip_n` or its acoustic equivalence group. */
    void gather_placements(uint32_t track_n, bool by_acoustic_group,
                           std::vector<CnvPlacement>& out_pls) const;

    /**
     * Check if every track in `tracks` shares a single valid consensus_id != 0.
     * Selects median-duration track as representative.
     */
    bool check_consensus(const std::vector<uint32_t>& tracks,
                         uint32_t& out_representative_n,
                         double& out_max_duration) const;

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
    CnvHeader header_{};
    const CnvTopic* topics_ = nullptr;
    const CnvSlot* slots_ = nullptr;
    const uint32_t* slot_ctxs_ = nullptr;
    const CnvCtxSpan* contexts_ = nullptr;
    const uint32_t* ctx_clips_ = nullptr;
    const CnvClip* clips_ = nullptr;
    const uint32_t* ac_group_clips_ = nullptr;
    const CnvPlacement* placements_ = nullptr;
    const char* strings_ = nullptr;
};

struct ConversationTelemetry {
    bool open = false;
    bool active = false;
    std::string active_topic;
    int active_slot = 0;
    int active_total_slots = 0;
    int candidate_count = 0;
    uint32_t context_matches = 0;
    uint32_t predictions = 0;
    std::string last_mode; // "none", "matched", "context", "predicted"
};

/**
 * C++ port of GameSub's ConversationState + ScopedMatcher + Text-Consensus Bridge.
 */
class ConversationEngine {
public:
    static constexpr double kMemorySec = 12.0;
    static constexpr double kShortLimitSec = 4.0;
    static constexpr double kCoastSec = 2.0;
    static constexpr size_t kMaxCandidates = 256;

    ConversationEngine() = default;

    bool open(const std::string& conv_bin_path, std::string& out_error);
    void close();
    bool is_open() const noexcept { return catalog_.is_open(); }
    void reset();

    void observe_match(const MatchResult& match, double jump_sec,
                       const std::vector<uint32_t>* possible_tracks = nullptr);

    void notify_silence(double now);

    bool has_live_scene(double now) const noexcept;
    void gather_candidates(double now, std::vector<uint32_t>& out_candidates) const;

    /** Check whether a new full-library match conflicts with current active conversation scene. */
    bool is_conflicting_match(const MatchResult& m, double now) const;

    /**
     * Try script-constrained scoped matching against `npc_index` using already-extracted
     * `workspace.extracted_query()`. Returns true & populates `out_match` if admitted.
     */
    bool match_scoped(
        const FpIndex& npc_index,
        const MatcherWorkspace& workspace,
        size_t sample_count,
        double now,
        uint32_t npc_lib_index,
        double fresh_sec,
        int min_votes,
        bool extreme_mode,
        std::vector<MatcherWorkspace::ScopedHit>& scratch_votes,
        MatchResult& out_match,
        std::vector<uint32_t>& out_possible) const;

    /**
     * Try text-consensus bridge prediction when next speaker slot has identical localized text
     * and voice energy rises cleanly past predicted utterance boundary.
     */
    bool try_predict(
        const float* pcm_11k,
        size_t count,
        double now,
        double silence_db,
        double voice_snr_db,
        double interval_sec,
        uint32_t npc_lib_index,
        bool extreme_mode,
        MatchResult& out_match);

    ConversationTelemetry telemetry(double now) const;

private:
    struct Scene {
        uint16_t topic_idx = 0;
        uint8_t position = 0;
        // Max 4 roles; role -> sorted allowed voice_ids (empty = unconstrained)
        std::array<std::vector<uint16_t>, 4> role_voices{};
    };

    ConversationCatalog catalog_;
    std::vector<Scene> scenes_;
    MatchResult anchor_{};
    bool has_anchor_ = false;
    bool used_bridge_ = false;
    bool suspended_ = false;
    bool has_prediction_ = false;
    double pred_start_ = 0.0;
    double pred_dur_ = 0.0;
    uint32_t pred_rep_track_ = 0;
    uint32_t serial_ = 0;
    uint32_t ctx_matches_ = 0;
    uint32_t predictions_ = 0;
    std::string last_mode_ = "none";
};

} // namespace gamesub
