#include "conversation_engine.hpp"
#include "posix_map.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <map>

#ifdef _WIN32
#define NOMINMAX
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace gamesub {

namespace {
constexpr int64_t kOffsetBias = int64_t{1} << 31;

inline uint64_t pack_key(uint32_t track_n, int32_t d) noexcept {
    return (static_cast<uint64_t>(track_n) << 32) | static_cast<uint32_t>(static_cast<int64_t>(d) + kOffsetBias);
}

inline uint32_t key_track(uint64_t k) noexcept {
    return static_cast<uint32_t>(k >> 32);
}

inline int32_t key_offset(uint64_t k) noexcept {
    return static_cast<int32_t>(static_cast<int64_t>(k & 0xFFFFFFFFu) - kOffsetBias);
}
} // namespace

ConversationCatalog::~ConversationCatalog() {
    close();
}

bool ConversationCatalog::open(const std::string& path, std::string& out_error) {
    close();
#ifdef _WIN32
    HANDLE fh = CreateFileA(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (fh == INVALID_HANDLE_VALUE) {
        out_error = "Cannot open conversations.bin: " + path;
        return false;
    }
    LARGE_INTEGER sz{};
    if (!GetFileSizeEx(fh, &sz) || sz.QuadPart < static_cast<LONGLONG>(sizeof(CnvHeader))) {
        CloseHandle(fh);
        out_error = "conversations.bin too small";
        return false;
    }
    HANDLE mh = CreateFileMappingA(fh, nullptr, PAGE_READONLY, 0, 0, nullptr);
    if (!mh) {
        CloseHandle(fh);
        out_error = "CreateFileMapping failed for conversations.bin";
        return false;
    }
    void* ptr = MapViewOfFile(mh, FILE_MAP_READ, 0, 0, 0);
    if (!ptr) {
        CloseHandle(mh);
        CloseHandle(fh);
        out_error = "MapViewOfFile failed for conversations.bin";
        return false;
    }
    file_handle_ = fh;
    map_handle_ = mh;
    mapped_data_ = ptr;
    mapped_size_ = static_cast<size_t>(sz.QuadPart);
#else
    int fd = ::open(path.c_str(), O_RDONLY);
    if (fd < 0) {
        out_error = "Cannot open conversations.bin: " + path;
        return false;
    }
    struct stat st{};
    if (::fstat(fd, &st) != 0 || st.st_size < static_cast<off_t>(sizeof(CnvHeader))) {
        ::close(fd);
        out_error = "conversations.bin too small";
        return false;
    }
    bool heap = false;
    void* ptr = map_whole_file(fd, static_cast<size_t>(st.st_size), heap);
    if (!ptr) {
        ::close(fd);
        out_error = "mmap failed for conversations.bin (errno " + int_str(g_map_last_errno.load()) + ")";
        return false;
    }
    heap_ = heap;
    fd_ = fd;
    mapped_data_ = ptr;
    mapped_size_ = static_cast<size_t>(st.st_size);
#endif

    std::memcpy(&header_, mapped_data_, sizeof(CnvHeader));
    if (std::memcmp(header_.magic, "GSCNV1\0\0", 8) != 0 || header_.version != 1) {
        close();
        out_error = "Invalid GSCNV1 header";
        return false;
    }
    if (header_.total_bytes != mapped_size_) {
        close();
        out_error = "Corrupt GSCNV1 size";
        return false;
    }
    const auto* base = static_cast<const uint8_t*>(mapped_data_);
    topics_ = reinterpret_cast<const CnvTopic*>(base + header_.off_topics);
    slots_ = reinterpret_cast<const CnvSlot*>(base + header_.off_slots);
    slot_ctxs_ = reinterpret_cast<const uint32_t*>(base + header_.off_slot_ctxs);
    contexts_ = reinterpret_cast<const CnvCtxSpan*>(base + header_.off_contexts);
    ctx_clips_ = reinterpret_cast<const uint32_t*>(base + header_.off_ctx_clips);
    clips_ = reinterpret_cast<const CnvClip*>(base + header_.off_clips);
    ac_group_clips_ = reinterpret_cast<const uint32_t*>(base + header_.off_ac_group_clips);
    placements_ = reinterpret_cast<const CnvPlacement*>(base + header_.off_placements);
    strings_ = reinterpret_cast<const char*>(base + header_.off_strings);
    return true;
}

void ConversationCatalog::close() {
#ifdef _WIN32
    if (mapped_data_) UnmapViewOfFile(mapped_data_);
    if (map_handle_) CloseHandle(static_cast<HANDLE>(map_handle_));
    if (file_handle_) CloseHandle(static_cast<HANDLE>(file_handle_));
    file_handle_ = nullptr;
    map_handle_ = nullptr;
#else
    unmap_whole_file(mapped_data_, mapped_size_, heap_);
    heap_ = false;
    if (fd_ >= 0) ::close(fd_);
    fd_ = -1;
#endif
    mapped_data_ = nullptr;
    mapped_size_ = 0;
    topics_ = nullptr;
    slots_ = nullptr;
    slot_ctxs_ = nullptr;
    contexts_ = nullptr;
    ctx_clips_ = nullptr;
    clips_ = nullptr;
    ac_group_clips_ = nullptr;
    placements_ = nullptr;
    strings_ = nullptr;
}

const char* ConversationCatalog::topic_name(uint16_t topic_idx) const noexcept {
    if (!is_open() || topic_idx >= header_.num_topics) return "";
    const uint32_t off = topics_[topic_idx].name_off;
    if (off >= header_.string_bytes) return "";
    return strings_ + off;
}

const CnvTopic* ConversationCatalog::topic(uint16_t topic_idx) const noexcept {
    if (!is_open() || topic_idx >= header_.num_topics) return nullptr;
    return &topics_[topic_idx];
}

const CnvSlot* ConversationCatalog::slot(uint32_t slot_abs_idx) const noexcept {
    if (!is_open() || slot_abs_idx >= header_.num_slots) return nullptr;
    return &slots_[slot_abs_idx];
}

const CnvClip* ConversationCatalog::clip(uint32_t track_n) const noexcept {
    if (!is_open() || track_n > header_.max_track_n) return nullptr;
    const CnvClip& c = clips_[track_n];
    return c.acoustic_track_n > 0 ? &c : nullptr;
}

void ConversationCatalog::append_slot_choices(
    uint16_t topic_idx,
    uint8_t slot_idx,
    const std::vector<uint16_t>& allowed_voices,
    std::vector<uint32_t>& out_tracks) const {
    const CnvTopic* t = topic(topic_idx);
    if (!t || slot_idx >= t->slot_count) return;
    const CnvSlot* s = slot(t->slot_begin + slot_idx);
    if (!s) return;
    for (uint16_t ci = 0; ci < s->ctx_count; ++ci) {
        const uint32_t ctx_id = slot_ctxs_[s->ctx_begin + ci];
        if (ctx_id >= header_.num_contexts) continue;
        const CnvCtxSpan sp = contexts_[ctx_id];
        for (uint32_t k = 0; k < sp.clip_count; ++k) {
            const uint32_t n = ctx_clips_[sp.clip_begin + k];
            if (!allowed_voices.empty()) {
                const uint16_t v = clips_[n].voice_id;
                if (!std::binary_search(allowed_voices.begin(), allowed_voices.end(), v)) {
                    continue;
                }
            }
            out_tracks.push_back(n);
        }
    }
}

void ConversationCatalog::gather_placements(
    uint32_t track_n,
    bool by_acoustic_group,
    std::vector<CnvPlacement>& out_pls) const {
    const CnvClip* cl = clip(track_n);
    if (!cl) return;
    if (!by_acoustic_group || cl->ac_group_count <= 1) {
        for (uint16_t i = 0; i < cl->place_count; ++i) {
            out_pls.push_back(placements_[cl->place_begin + i]);
        }
        return;
    }
    for (uint16_t gi = 0; gi < cl->ac_group_count; ++gi) {
        const uint32_t member_n = ac_group_clips_[cl->ac_group_begin + gi];
        const CnvClip* mcl = clip(member_n);
        if (!mcl) continue;
        for (uint16_t i = 0; i < mcl->place_count; ++i) {
            out_pls.push_back(placements_[mcl->place_begin + i]);
        }
    }
}

bool ConversationCatalog::check_consensus(
    const std::vector<uint32_t>& tracks,
    uint32_t& out_representative_n,
    double& out_max_duration) const {
    out_representative_n = 0;
    out_max_duration = 0.0;
    if (tracks.empty() || !is_open()) return false;

    uint32_t first_cid = 0;
    std::vector<std::pair<double, uint32_t>> ordered;
    ordered.reserve(tracks.size());
    for (uint32_t n : tracks) {
        const CnvClip* cl = clip(n);
        if (!cl || cl->consensus_id == 0) return false;
        if (first_cid == 0) {
            first_cid = cl->consensus_id;
        } else if (cl->consensus_id != first_cid) {
            return false;
        }
        const double dur = static_cast<double>(cl->duration_sec);
        if (dur > out_max_duration) out_max_duration = dur;
        ordered.emplace_back(dur, n);
    }
    std::sort(ordered.begin(), ordered.end());
    out_representative_n = ordered[ordered.size() / 2].second;
    return out_representative_n > 0;
}

bool ConversationEngine::open(const std::string& conv_bin_path, std::string& out_error) {
    reset();
    return catalog_.open(conv_bin_path, out_error);
}

void ConversationEngine::close() {
    reset();
    catalog_.close();
}

void ConversationEngine::reset() {
    scenes_.clear();
    anchor_ = {};
    has_anchor_ = false;
    used_bridge_ = false;
    suspended_ = false;
    has_prediction_ = false;
    pred_start_ = 0.0;
    pred_dur_ = 0.0;
    pred_rep_track_ = 0;
    last_mode_ = "none";
}

bool ConversationEngine::has_live_scene(double now) const noexcept {
    return catalog_.is_open() && has_anchor_ && !scenes_.empty() &&
           now >= anchor_.capture_timestamp &&
           (now - anchor_.capture_timestamp) <= kMemorySec;
}

void ConversationEngine::notify_silence(double now) {
    has_prediction_ = false;
    if (has_anchor_) {
        const CnvClip* cl = catalog_.clip(anchor_.track_n);
        const double dur = cl ? static_cast<double>(cl->duration_sec) : 0.0;
        const double expected_end = anchor_.capture_timestamp - anchor_.offset_seconds + dur;
        if (now < expected_end - 0.15) {
            suspended_ = true;
        }
    }
}

void ConversationEngine::observe_match(
    const MatchResult& match,
    double jump_sec,
    const std::vector<uint32_t>* possible_tracks) {
    if (!catalog_.is_open() || !match.valid) return;

    std::vector<CnvPlacement> pls;
    if (possible_tracks && !possible_tracks->empty()) {
        for (uint32_t n : *possible_tracks) {
            catalog_.gather_placements(n, false, pls);
        }
    } else {
        catalog_.gather_placements(match.track_n, true, pls);
    }

    std::vector<Scene> continuing;
    for (const auto& sc : scenes_) {
        for (const auto& pl : pls) {
            if (pl.topic_idx != sc.topic_idx || pl.slot_idx < sc.position) continue;
            const size_t role = std::min<size_t>(pl.role_id, 3);
            const auto& allowed = sc.role_voices[role];
            if (!allowed.empty() && !std::binary_search(allowed.begin(), allowed.end(), pl.voice_id)) {
                continue;
            }
            Scene next_sc = sc;
            next_sc.position = pl.slot_idx;
            next_sc.role_voices[role] = {pl.voice_id};
            continuing.push_back(std::move(next_sc));
        }
    }
    if (continuing.empty()) {
        for (const auto& pl : pls) {
            Scene sc;
            sc.topic_idx = pl.topic_idx;
            sc.position = pl.slot_idx;
            sc.role_voices[std::min<size_t>(pl.role_id, 3)] = {pl.voice_id};
            continuing.push_back(std::move(sc));
        }
    }

    std::map<uint32_t, Scene> merged;
    for (auto& sc : continuing) {
        const uint32_t key = (static_cast<uint32_t>(sc.topic_idx) << 8) | sc.position;
        auto it = merged.find(key);
        if (it == merged.end()) {
            merged.emplace(key, std::move(sc));
        } else {
            for (size_t r = 0; r < 4; ++r) {
                auto& dst = it->second.role_voices[r];
                const auto& src = sc.role_voices[r];
                if (src.empty()) continue;
                dst.insert(dst.end(), src.begin(), src.end());
                std::sort(dst.begin(), dst.end());
                dst.erase(std::unique(dst.begin(), dst.end()), dst.end());
            }
        }
    }

    scenes_.clear();
    if (merged.size() <= 64) {
        scenes_.reserve(merged.size());
        for (auto& kv : merged) {
            scenes_.push_back(std::move(kv.second));
        }
    }

    const bool new_play = !has_anchor_ || match.track_n != anchor_.track_n ||
        std::abs((match.capture_timestamp - match.offset_seconds) -
                 (anchor_.capture_timestamp - anchor_.offset_seconds)) > jump_sec;
    if (new_play) {
        used_bridge_ = false;
        has_prediction_ = false;
        ++serial_;
    }
    anchor_ = match;
    has_anchor_ = true;
    suspended_ = false;
    if (match.via_context) {
        ++ctx_matches_;
    }
    last_mode_ = match.via_context ? "context" : "matched";
}

void ConversationEngine::gather_candidates(double now, std::vector<uint32_t>& out_candidates) const {
    out_candidates.clear();
    if (!has_live_scene(now)) return;

    for (const auto& sc : scenes_) {
        const CnvTopic* tp = catalog_.topic(sc.topic_idx);
        if (!tp) continue;
        for (uint8_t idx = sc.position; idx < sc.position + 3 && idx < tp->slot_count; ++idx) {
            const CnvSlot* sl = catalog_.slot(tp->slot_begin + idx);
            if (!sl) continue;
            const size_t r = std::min<size_t>(sl->role_id, 3);
            catalog_.append_slot_choices(sc.topic_idx, idx, sc.role_voices[r], out_candidates);
        }
    }
    std::sort(out_candidates.begin(), out_candidates.end());
    out_candidates.erase(std::unique(out_candidates.begin(), out_candidates.end()), out_candidates.end());
    if (out_candidates.size() > kMaxCandidates) {
        out_candidates.clear();
    }
}

bool ConversationEngine::is_conflicting_match(const MatchResult& m, double now) const {
    if (!has_anchor_ || !m.valid || !catalog_.is_open()) return false;
    const CnvClip* m_cl = catalog_.clip(m.track_n);
    const CnvClip* a_cl = catalog_.clip(anchor_.track_n);
    if (!m_cl || !a_cl) return false;
    if (m_cl->acoustic_track_n == a_cl->acoustic_track_n) return false;

    std::vector<uint32_t> cands;
    gather_candidates(now, cands);
    for (uint32_t cn : cands) {
        const CnvClip* ccl = catalog_.clip(cn);
        if (ccl && ccl->acoustic_track_n == m_cl->acoustic_track_n) return false;
    }
    return true;
}

bool ConversationEngine::match_scoped(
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
    std::vector<uint32_t>& out_possible) const {

    out_match = {};
    out_possible.clear();
    if (!catalog_.is_open() || !npc_index.is_open() || sample_count < 512) return false;

    std::vector<uint32_t> cands;
    gather_candidates(now, cands);
    if (cands.empty()) return false;

    std::map<uint32_t, std::vector<uint32_t>> logical;
    for (uint32_t n : cands) {
        const CnvClip* cl = catalog_.clip(n);
        if (!cl) continue;
        logical[cl->acoustic_track_n].push_back(n);
    }
    std::vector<uint32_t> ns;
    ns.reserve(logical.size());
    for (const auto& kv : logical) ns.push_back(kv.first);

    workspace.collect_scoped_votes(npc_index, ns, scratch_votes);
    if (scratch_votes.empty()) return false;

    const double rate = static_cast<double>(AudfprintExtractor::kSampleRate);
    const double hop = static_cast<double>(AudfprintExtractor::kHop);
    const double frame_sec = hop / rate;
    const double dur = static_cast<double>(sample_count) / rate;
    const double eff_fresh = extreme_mode ? std::max(0.45, fresh_sec) : std::min(0.30, fresh_sec);
    const double fresh_frame = (dur - eff_fresh) / frame_sec;
    const uint32_t eff_min_votes = static_cast<uint32_t>(std::max(4, min_votes));

    // Aggregate runs
    std::vector<std::pair<uint64_t, uint32_t>> bins;
    {
        size_t i = 0;
        while (i < scratch_votes.size()) {
            const uint64_t k = scratch_votes[i].key;
            size_t j = i + 1;
            while (j < scratch_votes.size() && scratch_votes[j].key == k) ++j;
            bins.emplace_back(k, static_cast<uint32_t>(j - i));
            i = j;
        }
    }

    struct ScopedCand {
        uint32_t count;
        uint32_t ac_n;
        int32_t d;
        double age;
        double pos;
    };
    std::vector<ScopedCand> ranked;
    std::vector<uint32_t> scratch_h;
    std::vector<int32_t> scratch_e;

    for (size_t i = 0; i < bins.size(); ++i) {
        const uint64_t ck = bins[i].first;
        const uint32_t n = key_track(ck);
        const int32_t d = key_offset(ck);
        uint32_t upper = bins[i].second;
        if (i > 0 && key_track(bins[i - 1].first) == n && key_offset(bins[i - 1].first) == d - 1) upper += bins[i - 1].second;
        if (i + 1 < bins.size() && key_track(bins[i + 1].first) == n && key_offset(bins[i + 1].first) == d + 1) upper += bins[i + 1].second;
        if (upper < eff_min_votes) continue;

        const double pos = static_cast<double>(d) * frame_sec + dur;
        const double tdur = npc_index.track_duration(n);
        if (pos < 0.0 || pos > tdur + 0.08) continue;

        scratch_h.clear();
        scratch_e.clear();
        int32_t min_qt = INT32_MAX, max_qt = INT32_MIN;
        for (int32_t dx = -1; dx <= 1; ++dx) {
            const uint64_t tk = pack_key(n, d + dx);
            auto it = std::lower_bound(scratch_votes.begin(), scratch_votes.end(), tk,
                [](const MatcherWorkspace::ScopedHit& v, uint64_t key) { return v.key < key; });
            while (it != scratch_votes.end() && it->key == tk) {
                min_qt = std::min(min_qt, it->qt);
                max_qt = std::max(max_qt, it->qt);
                const int32_t ef = it->qt + static_cast<int32_t>(it->hash & 63u);
                if (static_cast<double>(ef) >= fresh_frame) scratch_e.push_back(ef);
                scratch_h.push_back(it->hash);
                ++it;
            }
        }
        if (scratch_h.empty() || static_cast<double>(max_qt - min_qt) * frame_sec < 0.10) continue;
        std::sort(scratch_e.begin(), scratch_e.end());
        scratch_e.erase(std::unique(scratch_e.begin(), scratch_e.end()), scratch_e.end());
        if (scratch_e.size() < 2) continue;

        std::sort(scratch_h.begin(), scratch_h.end());
        scratch_h.erase(std::unique(scratch_h.begin(), scratch_h.end()), scratch_h.end());
        const uint32_t count = static_cast<uint32_t>(scratch_h.size());
        if (count < eff_min_votes) continue;

        const double age = std::max(0.0, dur - static_cast<double>(scratch_e.back()) * frame_sec);
        ranked.push_back({count, n, d, age, std::min(pos, tdur)});
    }
    if (ranked.empty()) return false;

    std::sort(ranked.begin(), ranked.end(), [](const ScopedCand& a, const ScopedCand& b) {
        return a.count > b.count;
    });

    std::vector<ScopedCand> independent;
    for (const auto& row : ranked) {
        bool near_old = false;
        for (const auto& old : independent) {
            if (old.ac_n == row.ac_n && std::abs(old.d - row.d) <= 4) {
                near_old = true;
                break;
            }
        }
        if (!near_old) independent.push_back(row);
    }
    if (independent.empty()) return false;

    const auto& best = independent[0];
    std::vector<uint32_t> possible = logical[best.ac_n];
    std::vector<ScopedCand> rivals;
    for (size_t i = 1; i < independent.size(); ++i) {
        if (static_cast<double>(best.count) < 1.6 * static_cast<double>(independent[i].count)) {
            if (independent[i].ac_n == best.ac_n) return false; // ambiguous clock in same clip
            rivals.push_back(independent[i]);
            const auto& rids = logical[independent[i].ac_n];
            possible.insert(possible.end(), rids.begin(), rids.end());
        }
    }
    std::sort(possible.begin(), possible.end());
    possible.erase(std::unique(possible.begin(), possible.end()), possible.end());

    uint32_t rep = logical[best.ac_n][0];
    if (possible.size() > 1) {
        double unused_max_dur = 0.0;
        if (!catalog_.check_consensus(possible, rep, unused_max_dur)) {
            return false;
        }
    }

    const uint32_t sec_votes = independent.size() > 1 ? independent[1].count : 0u;
    const double conf = std::min(0.85, static_cast<double>(best.count) / 14.0);
    out_match = {true, npc_lib_index, rep, best.pos, now, conf,
                 best.count, sec_votes, best.age, static_cast<double>(best.count), true, 5};
    out_possible = std::move(possible);
    return true;
}

bool ConversationEngine::try_predict(
    const float* pcm_11k,
    size_t count,
    double now,
    double silence_db,
    double voice_snr_db,
    double interval_sec,
    uint32_t npc_lib_index,
    bool extreme_mode,
    MatchResult& out_match) {

    out_match = {};
    if (!has_live_scene(now) || suspended_ || scenes_.empty() || !pcm_11k || count < 440) {
        has_prediction_ = false;
        return false;
    }

    if (has_prediction_) {
        if (now >= pred_start_ && now < pred_start_ + pred_dur_) {
            out_match = {true, npc_lib_index, pred_rep_track_, now - pred_start_, now,
                         0.72, 6, 0, 0.0, 6.0, true, 6};
            last_mode_ = "predicted";
            return true;
        }
        has_prediction_ = false;
        return false;
    }
    if (used_bridge_) return false;

    std::vector<uint32_t> ids;
    for (const auto& sc : scenes_) {
        const CnvTopic* tp = catalog_.topic(sc.topic_idx);
        if (!tp) continue;
        const uint8_t next_idx = sc.position + 1;
        if (next_idx >= tp->slot_count) return false;
        const CnvSlot* cur_sl = catalog_.slot(tp->slot_begin + sc.position);
        const CnvSlot* nxt_sl = catalog_.slot(tp->slot_begin + next_idx);
        if (!cur_sl || !nxt_sl || nxt_sl->role_id == cur_sl->role_id) return false;

        const size_t before = ids.size();
        const size_t r = std::min<size_t>(nxt_sl->role_id, 3);
        catalog_.append_slot_choices(sc.topic_idx, next_idx, sc.role_voices[r], ids);
        if (ids.size() == before) return false;
    }
    std::sort(ids.begin(), ids.end());
    ids.erase(std::unique(ids.begin(), ids.end()), ids.end());
    if (ids.empty() || ids.size() > kMaxCandidates) return false;

    uint32_t rep_n = 0;
    double max_dur = 0.0;
    if (!catalog_.check_consensus(ids, rep_n, max_dur) || max_dur > kShortLimitSec) {
        return false;
    }

    const CnvClip* anchor_cl = catalog_.clip(anchor_.track_n);
    const double anchor_dur = anchor_cl ? static_cast<double>(anchor_cl->duration_sec) : 0.0;
    const double boundary = anchor_.capture_timestamp - anchor_.offset_seconds + anchor_dur;
    if (now < boundary || (now - boundary) > 4.0 || (now - anchor_.capture_timestamp) > kCoastSec + 0.6) {
        return false;
    }

    const double rate = static_cast<double>(AudfprintExtractor::kSampleRate);
    const double win_dur = static_cast<double>(count) / rate;
    const double win_start = now - win_dur;
    const double recent_start = std::max(boundary, now - std::min(interval_sec, win_dur));
    const size_t begin = static_cast<size_t>(std::max<ptrdiff_t>(0, static_cast<ptrdiff_t>(std::llround((recent_start - win_start) * rate))));
    const size_t step = 220; // ~20ms @ 11025 Hz
    if (begin + step * 2 > count) return false;

    const double eff_thresh = (extreme_mode && voice_snr_db >= 5.5) ? std::max(-66.0, silence_db) : silence_db;
    bool prev_active = false;
    size_t prev_off = 0;
    size_t onset_off = count;
    for (size_t off = begin; off + step <= count; off += step) {
        double ss = 0.0;
        for (size_t i = 0; i < step; ++i) {
            const double v = static_cast<double>(pcm_11k[off + i]);
            ss += v * v;
        }
        const double db = 20.0 * std::log10(std::max(1e-5, std::sqrt(ss / static_cast<double>(step))));
        const bool yes = (db >= eff_thresh);
        if (yes && prev_active) {
            onset_off = prev_off;
            break;
        }
        prev_active = yes;
        prev_off = off;
    }
    if (onset_off >= count) return false;

    const CnvClip* rep_cl = catalog_.clip(rep_n);
    const double rep_dur = std::max(0.8, rep_cl ? static_cast<double>(rep_cl->duration_sec) : 0.8);
    pred_start_ = win_start + static_cast<double>(onset_off) / rate;
    pred_dur_ = rep_dur;
    pred_rep_track_ = rep_n;
    has_prediction_ = true;
    used_bridge_ = true;
    ++predictions_;
    last_mode_ = "predicted";

    out_match = {true, npc_lib_index, pred_rep_track_, std::max(0.0, now - pred_start_), now,
                 0.72, 6, 0, 0.0, 6.0, true, 6};
    return true;
}

ConversationTelemetry ConversationEngine::telemetry(double now) const {
    ConversationTelemetry t;
    t.open = catalog_.is_open();
    t.active = has_live_scene(now);
    t.context_matches = ctx_matches_;
    t.predictions = predictions_;
    t.last_mode = last_mode_;
    if (t.active && !scenes_.empty()) {
        const auto& sc = scenes_[0];
        t.active_topic = catalog_.topic_name(sc.topic_idx);
        t.active_slot = static_cast<int>(sc.position) + 1;
        const CnvTopic* tp = catalog_.topic(sc.topic_idx);
        t.active_total_slots = tp ? static_cast<int>(tp->slot_count) : 0;
        std::vector<uint32_t> cands;
        gather_candidates(now, cands);
        t.candidate_count = static_cast<int>(cands.size());
    }
    return t;
}

} // namespace gamesub
