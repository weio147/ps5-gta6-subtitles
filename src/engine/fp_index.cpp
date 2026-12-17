#include "fp_index.hpp"
#include "posix_map.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>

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

FpIndex::~FpIndex() {
    close();
}

bool FpIndex::open(const std::string& path, std::string& out_error) {
    close();
#ifdef _WIN32
    HANDLE fh = CreateFileA(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (fh == INVALID_HANDLE_VALUE) {
        out_error = "Cannot open fp_index.bin: " + path;
        return false;
    }
    LARGE_INTEGER sz{};
    if (!GetFileSizeEx(fh, &sz) || sz.QuadPart < static_cast<LONGLONG>(sizeof(IndexHeader))) {
        CloseHandle(fh);
        out_error = "fp_index.bin too small";
        return false;
    }
    HANDLE mh = CreateFileMappingA(fh, nullptr, PAGE_READONLY, 0, 0, nullptr);
    if (!mh) {
        CloseHandle(fh);
        out_error = "CreateFileMapping failed";
        return false;
    }
    void* ptr = MapViewOfFile(mh, FILE_MAP_READ, 0, 0, 0);
    if (!ptr) {
        CloseHandle(mh);
        CloseHandle(fh);
        out_error = "MapViewOfFile failed";
        return false;
    }
    file_handle_ = fh;
    map_handle_ = mh;
    mapped_data_ = ptr;
    mapped_size_ = static_cast<size_t>(sz.QuadPart);
#else
    int fd = ::open(path.c_str(), O_RDONLY);
    if (fd < 0) {
        out_error = "Cannot open fp_index.bin: " + path;
        return false;
    }
    struct stat st{};
    if (::fstat(fd, &st) != 0 || st.st_size < static_cast<off_t>(sizeof(IndexHeader))) {
        ::close(fd);
        out_error = "fp_index.bin too small";
        return false;
    }
    bool heap = false;
    void* ptr = map_whole_file(fd, static_cast<size_t>(st.st_size), heap);
    if (!ptr) {
        ::close(fd);
        out_error = "mmap failed (errno " + int_str(g_map_last_errno.load()) + ") and the file could not be read";
        return false;
    }
    if (!heap) ::madvise(ptr, static_cast<size_t>(st.st_size), MADV_RANDOM);
    heap_ = heap;
    fd_ = fd;
    mapped_data_ = ptr;
    mapped_size_ = static_cast<size_t>(st.st_size);
#endif

    std::memcpy(&header_, mapped_data_, sizeof(IndexHeader));
    if (std::memcmp(header_.magic, "GSFPIDX1", 8) != 0 || header_.version != 1) {
        close();
        out_error = "Invalid GSFPIDX1 header";
        return false;
    }
    if (header_.hash_bits == 0 || header_.hash_bits > 24 || header_.frame_bits == 0 || header_.frame_bits >= 32) {
        close();
        out_error = "Invalid hash_bits or frame_bits";
        return false;
    }
    num_hashes_ = 1u << header_.hash_bits;
    const uint64_t expected_size = header_.postings_offset + header_.total_postings * sizeof(uint32_t);
    if (header_.postings_offset < sizeof(IndexHeader) + (num_hashes_ + 1) * sizeof(uint32_t) ||
        expected_size != mapped_size_) {
        close();
        out_error = "Corrupt fp_index.bin size";
        return false;
    }

    const auto* base = static_cast<const uint8_t*>(mapped_data_);
    offsets_ = reinterpret_cast<const uint32_t*>(base + sizeof(IndexHeader));
    postings_ = reinterpret_cast<const uint32_t*>(base + header_.postings_offset);
    return true;
}

void FpIndex::close() {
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
    offsets_ = nullptr;
    postings_ = nullptr;
    num_hashes_ = 0;
}

void FpIndex::set_track_durations(std::vector<double> durations) {
    durations_ = std::move(durations);
}

void FpIndex::lookup_track_in_bucket(uint32_t hash, uint32_t target_track, std::vector<int32_t>& out_rt) const {
    out_rt.clear();
    const auto bkt = raw_bucket(hash);
    if (bkt.count == 0 || target_track == 0) return;
    const uint32_t f_bits = header_.frame_bits;
    const uint32_t f_mask = (1u << f_bits) - 1u;
    const uint32_t lo_packed = target_track << f_bits;
    const uint32_t* begin = bkt.ptr;
    const uint32_t* end = bkt.ptr + bkt.count;
    const uint32_t* it = std::lower_bound(begin, end, lo_packed);
    while (it != end && (*it >> f_bits) == target_track) {
        out_rt.push_back(static_cast<int32_t>(*it & f_mask));
        ++it;
    }
}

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

bool MatcherWorkspace::extract_query_phases(
    AudfprintExtractor& extractor,
    const float* pcm,
    size_t count,
    const ExtractOptions& opts,
    int num_phases) {
    q_unique_.clear();
    if (!pcm || count < 512) return false;

    const std::array<int, 4> shifts4 = {0, AudfprintExtractor::kHop / 4, AudfprintExtractor::kHop / 2, (AudfprintExtractor::kHop * 3) / 4};
    const int n_ph = (num_phases >= 4) ? 4 : 2;
    for (int i = 0; i < n_ph; ++i) {
        const int shift = (n_ph == 4) ? shifts4[i] : (i == 0 ? 0 : AudfprintExtractor::kHop / 2);
        if (count <= static_cast<size_t>(shift) + 512) continue;
        ExtractOptions ph_opts = opts;
        ph_opts.update_denoiser_state = (i == 0) && opts.update_denoiser_state;
        extractor.extract_with_options(pcm + shift, count - static_cast<size_t>(shift), ph_opts, q_hashes_);
        for (const auto& ht : q_hashes_) {
            q_unique_.push_back(ht);
        }
    }
    if (q_unique_.empty()) return false;

    std::sort(q_unique_.begin(), q_unique_.end(), [](const HashTime& a, const HashTime& b) {
        return a.hash != b.hash ? a.hash < b.hash : a.time < b.time;
    });
    q_unique_.erase(std::unique(q_unique_.begin(), q_unique_.end(), [](const HashTime& a, const HashTime& b) {
        return a.hash == b.hash && a.time == b.time;
    }), q_unique_.end());
    return !q_unique_.empty();
}

EvidenceResult MatcherWorkspace::match_extracted(
    const std::vector<std::shared_ptr<FpIndex>>& indices,
    size_t sample_count,
    double end_time,
    uint32_t expected_lib,
    uint32_t expected_track,
    double expected_pos,
    const MatchConfig& cfg) {
    EvidenceResult best_ev;
    if (indices.empty() || sample_count < 512 || q_unique_.empty()) return best_ev;

    const double dur = static_cast<double>(sample_count) / static_cast<double>(cfg.rate);
    const double frame_sec = static_cast<double>(cfg.hop) / static_cast<double>(cfg.rate);

    for (uint32_t lib = 0; lib < static_cast<uint32_t>(indices.size()); ++lib) {
        if (!indices[lib] || !indices[lib]->is_open()) continue;
        const bool check_cont = (expected_track > 0 && expected_lib == lib);
        EvidenceResult ev = match_single_index(
            lib, *indices[lib], dur, frame_sec, end_time,
            check_cont, expected_track, expected_pos, cfg);

        if (ev.discovery.valid) {
            if (!best_ev.discovery.valid ||
                ev.discovery.rarity_score > best_ev.discovery.rarity_score ||
                (ev.discovery.rarity_score == best_ev.discovery.rarity_score &&
                 ev.discovery.matched_hashes > best_ev.discovery.matched_hashes)) {
                best_ev.discovery = ev.discovery;
            }
        }
        if (ev.continuation.valid) {
            best_ev.continuation = ev.continuation;
        }
        if (ev.ambiguous) {
            best_ev.ambiguous = true;
        }
    }
    return best_ev;
}

EvidenceResult MatcherWorkspace::match_window(
    const std::vector<std::shared_ptr<FpIndex>>& indices,
    AudfprintExtractor& extractor,
    const float* pcm,
    size_t count,
    double end_time,
    uint32_t expected_lib,
    uint32_t expected_track,
    double expected_pos,
    const MatchConfig& cfg,
    bool use_combined) {

    EvidenceResult best_ev;
    if (indices.empty() || count < 512) return best_ev;

    ExtractOptions opts;
    opts.density = use_combined ? 120.0 : AudfprintExtractor::kDensity;
    opts.temporal_whitening = use_combined;
    if (!extract_query_phases(extractor, pcm, count, opts, cfg.num_phases)) return best_ev;
    return match_extracted(indices, count, end_time, expected_lib, expected_track, expected_pos, cfg);
}

EvidenceResult MatcherWorkspace::match_single_index(
    uint32_t lib_index,
    const FpIndex& index,
    double dur,
    double frame_sec,
    double end_time,
    bool check_continuation,
    uint32_t expected_track,
    double expected_pos,
    const MatchConfig& cfg) {

    EvidenceResult ev;
    if (!index.is_open() || q_unique_.empty()) return ev;

    // Collect votes from inverted index (normal + soft cap + O(log K) hot-bucket continuation recovery)
    votes_.clear();
    const uint32_t f_bits = index.frame_bits();
    const uint32_t f_mask = (1u << f_bits) - 1u;
    const uint32_t hard_cap = (cfg.soft_max_postings > 0) ? cfg.soft_max_postings : index.max_postings();
    const double nom_cap = static_cast<double>(std::max<uint32_t>(1, index.max_postings()));
    const double log1p_cap = std::log1p(nom_cap);

    size_t qi = 0;
    while (qi < q_unique_.size()) {
        const uint32_t h = q_unique_[qi].hash;
        size_t qj = qi + 1;
        while (qj < q_unique_.size() && q_unique_[qj].hash == h) ++qj;

        const auto bkt = index.raw_bucket(h);
        if (bkt.count > 0 && bkt.count <= hard_cap) {
            for (uint32_t pi = 0; pi < bkt.count; ++pi) {
                const uint32_t packed = bkt.ptr[pi];
                const uint32_t n = packed >> f_bits;
                const int32_t rt = static_cast<int32_t>(packed & f_mask);
                for (size_t k = qi; k < qj; ++k) {
                    const int32_t qt = q_unique_[k].time;
                    const int32_t d = rt - qt;
                    votes_.push_back({pack_key(n, d), h, qt});
                }
            }
        } else if (check_continuation && expected_track > 0 && bkt.count > hard_cap) {
            // Hot bucket bypassed for discovery, rescued in O(log K) specifically for locked expected track
            index.lookup_track_in_bucket(h, expected_track, tmp_rt_);
            for (int32_t rt : tmp_rt_) {
                for (size_t k = qi; k < qj; ++k) {
                    const int32_t qt = q_unique_[k].time;
                    votes_.push_back({pack_key(expected_track, rt - qt), h, qt});
                }
            }
        }
        qi = qj;
    }
    if (votes_.empty()) return ev;

    // Sort votes by key = (track_n, offset_d)
    std::sort(votes_.begin(), votes_.end(), [](const VoteEntry& a, const VoteEntry& b) {
        return a.key < b.key;
    });

    // Build per-(track, d) runs and combine +-1 frame upper bounds
    struct Run {
        uint64_t key;
        uint32_t begin;
        uint32_t end;
    };
    // We reuse bins_ for (key, upper_score)
    // First compute runs in a small local or static? Let's just scan votes_ directly!
    // Actually, let's build runs in a vector? Let's add runs or compute upper bounds in-place.
    // Since votes_ is sorted by key, we can collect (key, count) in one pass, then combine +-1!
    bins_.clear();
    {
        size_t i = 0;
        while (i < votes_.size()) {
            const uint64_t k = votes_[i].key;
            size_t j = i + 1;
            while (j < votes_.size() && votes_[j].key == k) ++j;
            bins_.emplace_back(k, static_cast<uint32_t>(j - i));
            i = j;
        }
    }

    // Helper to look up votes for exact key via binary search in votes_
    auto collect_pair_hits = [&](uint32_t n, int32_t d, double span_sec, double fresh_frame,
                                 uint32_t min_fresh_ends,
                                 uint32_t& out_distinct, double& out_rarity,
                                 double& out_age, double& out_pos) -> bool {
        const double pos = static_cast<double>(d) * frame_sec + dur;
        const double track_dur = index.track_duration(n);
        if (pos < 0.0 || pos > track_dur + 0.12) return false;

        int32_t min_qt = INT32_MAX;
        int32_t max_qt = INT32_MIN;
        scratch_hashes_.clear();
        scratch_ends_.clear();

        for (int32_t dx = -1; dx <= 1; ++dx) {
            const uint64_t target_k = pack_key(n, d + dx);
            auto it = std::lower_bound(votes_.begin(), votes_.end(), target_k,
                [](const VoteEntry& v, uint64_t key) { return v.key < key; });
            while (it != votes_.end() && it->key == target_k) {
                const int32_t qt = it->qt;
                if (qt < min_qt) min_qt = qt;
                if (qt > max_qt) max_qt = qt;
                const int32_t end_f = qt + static_cast<int32_t>(it->hash & 63u);
                if (static_cast<double>(end_f) >= fresh_frame) {
                    scratch_ends_.push_back(end_f);
                }
                scratch_hashes_.push_back(it->hash);
                ++it;
            }
        }
        if (scratch_hashes_.empty()) return false;
        if (static_cast<double>(max_qt - min_qt) * frame_sec < span_sec) return false;

        std::sort(scratch_ends_.begin(), scratch_ends_.end());
        scratch_ends_.erase(std::unique(scratch_ends_.begin(), scratch_ends_.end()), scratch_ends_.end());
        if (scratch_ends_.size() < min_fresh_ends) return false;

        std::sort(scratch_hashes_.begin(), scratch_hashes_.end());
        scratch_hashes_.erase(std::unique(scratch_hashes_.begin(), scratch_hashes_.end()), scratch_hashes_.end());

        out_distinct = static_cast<uint32_t>(scratch_hashes_.size());
        double rarity = 0.0;
        for (uint32_t h : scratch_hashes_) {
            const uint32_t raw_cnt = index.raw_bucket_count(h);
            if (raw_cnt <= nom_cap) {
                rarity += 1.0 + std::max(0.0, std::log((nom_cap + 1.0) / (1.0 + static_cast<double>(raw_cnt)))) / log1p_cap;
            } else {
                // Soft-capped hot posting contributes fractional vote weight
                rarity += std::max(0.30, nom_cap / static_cast<double>(raw_cnt));
            }
        }
        out_rarity = cfg.tfidf_scoring ? rarity : static_cast<double>(out_distinct);
        const int32_t max_end = scratch_ends_.back();
        out_age = std::max(0.0, dur - static_cast<double>(max_end) * frame_sec);
        out_pos = std::min(pos, track_dur);
        return true;
    };

    // Compute combined +-1 score for each center key in bins_
    struct CenterUpper {
        uint64_t key;
        uint32_t upper;
    };
    std::vector<CenterUpper> centers;
    centers.reserve(bins_.size());
    const uint32_t min_center_upper = std::max<uint32_t>(3, static_cast<uint32_t>(cfg.min_votes / 2));
    for (size_t i = 0; i < bins_.size(); ++i) {
        const uint64_t k = bins_[i].first;
        const uint32_t n = key_track(k);
        const int32_t d = key_offset(k);
        uint32_t sum = bins_[i].second;
        if (i > 0 && key_track(bins_[i - 1].first) == n && key_offset(bins_[i - 1].first) == d - 1) {
            sum += bins_[i - 1].second;
        }
        if (i + 1 < bins_.size() && key_track(bins_[i + 1].first) == n && key_offset(bins_[i + 1].first) == d + 1) {
            sum += bins_[i + 1].second;
        }
        if (sum >= min_center_upper) {
            centers.push_back({k, sum});
        }
    }
    std::sort(centers.begin(), centers.end(), [](const CenterUpper& a, const CenterUpper& b) {
        return a.upper > b.upper;
    });

    const double fresh_frame = (dur - cfg.fresh) / frame_sec;
    ranked_.clear();
    const size_t max_probe_centers = std::min<size_t>(centers.size(), 64);
    for (size_t ci = 0; ci < max_probe_centers; ++ci) {
        const auto& c = centers[ci];
        if (ranked_.size() >= 4 && static_cast<double>(c.upper) * 2.0 < ranked_[1].rarity_score &&
            c.upper + 2 < ranked_[1].distinct_hashes) {
            break;
        }
        const uint32_t n = key_track(c.key);
        const int32_t d = key_offset(c.key);

        bool near_existing = false;
        for (const auto& r : ranked_) {
            if (r.track_n == n && std::abs(r.offset_d - d) <= 4) {
                near_existing = true;
                break;
            }
        }
        if (near_existing) continue;

        uint32_t distinct = 0;
        double rarity = 0.0;
        double age = 0.0;
        double pos = 0.0;
        if (collect_pair_hits(n, d, 0.22, fresh_frame, 2, distinct, rarity, age, pos)) {
            ranked_.push_back({distinct, n, d, age, pos, rarity});
            std::sort(ranked_.begin(), ranked_.end(), [](const Candidate& a, const Candidate& b) {
                return a.rarity_score != b.rarity_score ? a.rarity_score > b.rarity_score
                                                        : a.distinct_hashes > b.distinct_hashes;
            });
        }
    }

    if (!ranked_.empty()) {
        const auto& top = ranked_[0];
        const uint32_t best = top.distinct_hashes;
        const double best_sc = top.rarity_score;

        uint32_t other_distinct = 0;
        double other_sc = 0.0;
        double same_sc = 0.0;
        uint32_t same_distinct = 0;
        for (size_t i = 1; i < ranked_.size(); ++i) {
            if (ranked_[i].track_n != top.track_n) {
                if (ranked_[i].rarity_score > other_sc) {
                    other_sc = ranked_[i].rarity_score;
                    other_distinct = ranked_[i].distinct_hashes;
                }
            } else {
                if (ranked_[i].rarity_score > same_sc) {
                    same_sc = ranked_[i].rarity_score;
                    same_distinct = ranked_[i].distinct_hashes;
                }
            }
        }

        const bool other_ok = (other_distinct == 0) ||
            (best_sc >= cfg.margin * other_sc &&
             static_cast<double>(best) >= (cfg.margin * 0.90) * static_cast<double>(other_distinct));

        bool same_ok = (same_distinct == 0);
        if (!same_ok) {
            if (check_continuation && top.track_n == expected_track && std::abs(top.pos - expected_pos) < 1.5) {
                same_ok = true; // Locked track anchor breaks chorus ambiguity
            } else if (cfg.same_track_chorus_relief) {
                same_ok = (best_sc >= 1.15 * same_sc);
            } else {
                same_ok = (best >= cfg.margin * static_cast<double>(same_distinct));
            }
        }

        const uint32_t display_runner = std::max(other_distinct, same_ok ? 0u : same_distinct);
        const bool normal_accept = (best >= static_cast<uint32_t>(cfg.min_votes)) && other_ok && same_ok;
        const bool noisy_accept = (best >= 7) && same_ok &&
            (best_sc >= 2.0 * std::max(1.0, other_sc)) &&
            (static_cast<double>(best) >= 2.0 * static_cast<double>(std::max<uint32_t>(1, other_distinct)));
        const bool low_vote_rescue = cfg.allow_low_vote_rescue && (best >= 6) &&
            (best_sc >= cfg.low_vote_rarity_min) && other_ok && same_ok &&
            (best_sc >= 2.1 * std::max(1.0, other_sc));

        if (normal_accept || noisy_accept || low_vote_rescue) {
            const double conf = std::min(1.0, static_cast<double>(best) / (2.0 * cfg.min_votes)) *
                                (1.0 - static_cast<double>(display_runner) / static_cast<double>(std::max<uint32_t>(1, best)));
            ev.discovery = {true, lib_index, top.track_n, top.pos, end_time, conf,
                            best, display_runner, top.age, best_sc, false, 0};
        } else if (ranked_.size() > 1 && std::max(other_distinct, same_distinct) >= static_cast<uint32_t>(cfg.min_votes / 2)) {
            ev.ambiguous = true;
        }
    }

    // Continuation check near expected playhead if locked
    if (check_continuation && expected_track > 0) {
        const int32_t center_d = static_cast<int32_t>(std::llround((expected_pos - dur) / frame_sec));
        const int32_t radius = static_cast<int32_t>(std::floor(cfg.jump / frame_sec));
        const double cont_fresh_frame = (dur - 1.2) / frame_sec;
        uint32_t best_cont_distinct = 0;
        Candidate best_cont{};
        for (const auto& b : bins_) {
            if (key_track(b.first) != expected_track) continue;
            const int32_t d = key_offset(b.first);
            if (std::abs(d - center_d) > radius) continue;
            uint32_t distinct = 0;
            double rarity = 0.0;
            double age = 0.0;
            double pos = 0.0;
            if (collect_pair_hits(expected_track, d, 0.05, cont_fresh_frame, 1, distinct, rarity, age, pos)) {
                if (distinct >= static_cast<uint32_t>(cfg.track_votes) && distinct > best_cont_distinct) {
                    best_cont_distinct = distinct;
                    best_cont = {distinct, expected_track, d, age, pos, rarity};
                }
            }
        }
        if (best_cont_distinct > 0) {
            const double conf = std::min(1.0, static_cast<double>(best_cont_distinct) / (2.0 * cfg.min_votes));
            ev.continuation = {true, lib_index, best_cont.track_n, best_cont.pos, end_time,
                               conf, best_cont_distinct, 0, best_cont.age, best_cont.rarity_score, false, 0};
        }
    }

    return ev;
}

MatchResult MatcherWorkspace::verify_expected_continuation(
    uint32_t lib_index,
    const FpIndex& index,
    size_t sample_count,
    double end_time,
    uint32_t expected_track,
    double expected_pos,
    const MatchConfig& cfg) {
    MatchResult res;
    if (!index.is_open() || expected_track == 0 || q_unique_.empty()) return res;
    const double dur = static_cast<double>(sample_count) / static_cast<double>(cfg.rate);
    const double frame_sec = static_cast<double>(cfg.hop) / static_cast<double>(cfg.rate);
    const uint32_t f_bits = index.frame_bits();
    const double track_dur = index.track_duration(expected_track);

    votes_.clear();
    size_t qi = 0;
    while (qi < q_unique_.size()) {
        const uint32_t h = q_unique_[qi].hash;
        size_t qj = qi + 1;
        while (qj < q_unique_.size() && q_unique_[qj].hash == h) ++qj;
        index.lookup_track_in_bucket(h, expected_track, tmp_rt_);
        for (int32_t rt : tmp_rt_) {
            for (size_t k = qi; k < qj; ++k) {
                votes_.push_back({pack_key(expected_track, rt - q_unique_[k].time), h, q_unique_[k].time});
            }
        }
        qi = qj;
    }
    if (votes_.empty()) return res;

    std::sort(votes_.begin(), votes_.end(), [](const VoteEntry& a, const VoteEntry& b) { return a.key < b.key; });
    const int32_t center_d = static_cast<int32_t>(std::llround((expected_pos - dur) / frame_sec));
    const int32_t radius = static_cast<int32_t>(std::floor(cfg.jump / frame_sec));
    const double cont_fresh_frame = (dur - 1.2) / frame_sec;

    uint32_t best_distinct = 0;
    int32_t best_d = center_d;
    double best_age = 0.0;
    double best_pos = expected_pos;

    for (int32_t d = center_d - radius; d <= center_d + radius; ++d) {
        const double pos = static_cast<double>(d) * frame_sec + dur;
        if (pos < 0.0 || pos > track_dur + 0.12) continue;
        scratch_hashes_.clear();
        scratch_ends_.clear();
        int32_t min_qt = INT32_MAX, max_qt = INT32_MIN;
        for (int32_t dx = -1; dx <= 1; ++dx) {
            const uint64_t target_k = pack_key(expected_track, d + dx);
            auto it = std::lower_bound(votes_.begin(), votes_.end(), target_k,
                [](const VoteEntry& v, uint64_t k) { return v.key < k; });
            while (it != votes_.end() && it->key == target_k) {
                min_qt = std::min(min_qt, it->qt);
                max_qt = std::max(max_qt, it->qt);
                const int32_t end_f = it->qt + static_cast<int32_t>(it->hash & 63u);
                if (static_cast<double>(end_f) >= cont_fresh_frame) scratch_ends_.push_back(end_f);
                scratch_hashes_.push_back(it->hash);
                ++it;
            }
        }
        if (scratch_hashes_.empty() || scratch_ends_.empty()) continue;
        if (static_cast<double>(max_qt - min_qt) * frame_sec < 0.05) continue;
        std::sort(scratch_hashes_.begin(), scratch_hashes_.end());
        scratch_hashes_.erase(std::unique(scratch_hashes_.begin(), scratch_hashes_.end()), scratch_hashes_.end());
        const uint32_t distinct = static_cast<uint32_t>(scratch_hashes_.size());
        if (distinct >= static_cast<uint32_t>(cfg.track_votes) && distinct > best_distinct) {
            best_distinct = distinct;
            best_d = d;
            const int32_t max_end = *std::max_element(scratch_ends_.begin(), scratch_ends_.end());
            best_age = std::max(0.0, dur - static_cast<double>(max_end) * frame_sec);
            best_pos = std::min(pos, track_dur);
        }
    }
    if (best_distinct > 0) {
        (void)f_bits;
        (void)best_d;
        const double conf = std::min(1.0, static_cast<double>(best_distinct) / (2.0 * cfg.min_votes));
        res = {true, lib_index, expected_track, best_pos, end_time, conf,
               best_distinct, 0, best_age, static_cast<double>(best_distinct), false, 4};
    }
    return res;
}

void MatcherWorkspace::collect_scoped_votes(
    const FpIndex& index,
    const std::vector<uint32_t>& target_tracks_sorted,
    std::vector<ScopedHit>& out_votes) const {
    out_votes.clear();
    if (!index.is_open() || target_tracks_sorted.empty() || q_unique_.empty()) return;

    const uint32_t f_bits = index.frame_bits();
    const uint32_t f_mask = (1u << f_bits) - 1u;
    size_t qi = 0;
    while (qi < q_unique_.size()) {
        const uint32_t h = q_unique_[qi].hash;
        size_t qj = qi + 1;
        while (qj < q_unique_.size() && q_unique_[qj].hash == h) ++qj;

        const auto bkt = index.raw_bucket(h);
        if (bkt.count > 0) {
            if (bkt.count <= target_tracks_sorted.size() * 6) {
                for (uint32_t pi = 0; pi < bkt.count; ++pi) {
                    const uint32_t packed = bkt.ptr[pi];
                    const uint32_t n = packed >> f_bits;
                    if (std::binary_search(target_tracks_sorted.begin(), target_tracks_sorted.end(), n)) {
                        const int32_t rt = static_cast<int32_t>(packed & f_mask);
                        for (size_t k = qi; k < qj; ++k) {
                            out_votes.push_back({pack_key(n, rt - q_unique_[k].time), h, q_unique_[k].time});
                        }
                    }
                }
            } else {
                const uint32_t* begin = bkt.ptr;
                const uint32_t* end = bkt.ptr + bkt.count;
                for (uint32_t target_n : target_tracks_sorted) {
                    if (target_n == 0) continue;
                    const uint32_t* it = std::lower_bound(begin, end, target_n << f_bits);
                    while (it != end && (*it >> f_bits) == target_n) {
                        const int32_t rt = static_cast<int32_t>(*it & f_mask);
                        for (size_t k = qi; k < qj; ++k) {
                            out_votes.push_back({pack_key(target_n, rt - q_unique_[k].time), h, q_unique_[k].time});
                        }
                        ++it;
                    }
                }
            }
        }
        qi = qj;
    }
    std::sort(out_votes.begin(), out_votes.end(), [](const ScopedHit& a, const ScopedHit& b) {
        return a.key < b.key;
    });
}

void MatcherWorkspace::nominate_candidates(
    const FpIndex& index,
    AudfprintExtractor& extractor,
    const float* pcm,
    size_t count,
    uint32_t min_votes,
    double fresh_sec,
    size_t max_candidates,
    std::vector<Nomination>& out_candidates,
    int num_phases) {

    out_candidates.clear();
    if (!index.is_open() || count < 512) return;

    const double rate = static_cast<double>(AudfprintExtractor::kSampleRate);
    const double hop = static_cast<double>(AudfprintExtractor::kHop);
    const double dur = static_cast<double>(count) / rate;
    const double frame_sec = hop / rate;
    const double fresh_frame = (dur - fresh_sec) / frame_sec;

    // Dual-lane (combined + raw) & multi-phase (2 or 4 phases) for noisy/short police clips
    q_unique_.clear();
    const std::array<int, 4> shifts4 = {0, AudfprintExtractor::kHop / 4, AudfprintExtractor::kHop / 2, (AudfprintExtractor::kHop * 3) / 4};
    const int n_ph = (num_phases >= 4) ? 4 : 2;
    for (int i = 0; i < n_ph; ++i) {
        const int shift = (n_ph == 4) ? shifts4[i] : (i == 0 ? 0 : AudfprintExtractor::kHop / 2);
        if (count <= static_cast<size_t>(shift) + 512) continue;
        extractor.extract_combined(pcm + shift, count - static_cast<size_t>(shift), q_hashes_);
        for (const auto& ht : q_hashes_) q_unique_.push_back(ht);
        extractor.extract(pcm + shift, count - static_cast<size_t>(shift), q_hashes_);
        for (const auto& ht : q_hashes_) q_unique_.push_back(ht);
    }
    if (q_unique_.empty()) return;

    std::sort(q_unique_.begin(), q_unique_.end(), [](const HashTime& a, const HashTime& b) {
        return a.hash != b.hash ? a.hash < b.hash : a.time < b.time;
    });
    q_unique_.erase(std::unique(q_unique_.begin(), q_unique_.end(), [](const HashTime& a, const HashTime& b) {
        return a.hash == b.hash && a.time == b.time;
    }), q_unique_.end());

    votes_.clear();
    const uint32_t f_bits = index.frame_bits();
    const uint32_t f_mask = (1u << f_bits) - 1u;
    size_t qi = 0;
    while (qi < q_unique_.size()) {
        const uint32_t h = q_unique_[qi].hash;
        size_t qj = qi + 1;
        while (qj < q_unique_.size() && q_unique_[qj].hash == h) ++qj;

        const auto bkt = index.bucket(h);
        if (bkt.count > 0) {
            for (uint32_t pi = 0; pi < bkt.count; ++pi) {
                const uint32_t packed = bkt.ptr[pi];
                const uint32_t n = packed >> f_bits;
                const int32_t rt = static_cast<int32_t>(packed & f_mask);
                for (size_t k = qi; k < qj; ++k) {
                    const int32_t qt = q_unique_[k].time;
                    votes_.push_back({pack_key(n, rt - qt), h, qt});
                }
            }
        }
        qi = qj;
    }
    if (votes_.empty()) return;

    std::sort(votes_.begin(), votes_.end(), [](const VoteEntry& a, const VoteEntry& b) {
        return a.key < b.key;
    });

    bins_.clear();
    {
        size_t i = 0;
        while (i < votes_.size()) {
            const uint64_t k = votes_[i].key;
            size_t j = i + 1;
            while (j < votes_.size() && votes_[j].key == k) ++j;
            bins_.emplace_back(k, static_cast<uint32_t>(j - i));
            i = j;
        }
    }

    struct CenterUpper {
        uint64_t key;
        uint32_t upper;
    };
    std::vector<CenterUpper> centers;
    centers.reserve(bins_.size());
    for (size_t i = 0; i < bins_.size(); ++i) {
        const uint64_t k = bins_[i].first;
        const uint32_t n = key_track(k);
        const int32_t d = key_offset(k);
        uint32_t sum = bins_[i].second;
        if (i > 0 && key_track(bins_[i - 1].first) == n && key_offset(bins_[i - 1].first) == d - 1) {
            sum += bins_[i - 1].second;
        }
        if (i + 1 < bins_.size() && key_track(bins_[i + 1].first) == n && key_offset(bins_[i + 1].first) == d + 1) {
            sum += bins_[i + 1].second;
        }
        if (sum >= min_votes) {
            centers.push_back({k, sum});
        }
    }
    std::sort(centers.begin(), centers.end(), [](const CenterUpper& a, const CenterUpper& b) {
        return a.upper > b.upper;
    });

    const double cap = static_cast<double>(std::max<uint32_t>(1, index.max_postings()));
    const double log1p_cap = std::log1p(cap);

    std::vector<Nomination> ranked;
    const size_t limit = std::min<size_t>(centers.size(), 96);
    for (size_t i = 0; i < limit; ++i) {
        const uint32_t n = key_track(centers[i].key);
        const int32_t d = key_offset(centers[i].key);
        const double pos = static_cast<double>(d) * frame_sec + dur;
        const double track_dur = index.track_duration(n);
        if (pos < 0.0 || pos > track_dur + 0.12) continue;

        scratch_hashes_.clear();
        scratch_ends_.clear();
        for (int32_t dx = -1; dx <= 1; ++dx) {
            const uint64_t target_k = pack_key(n, d + dx);
            auto it = std::lower_bound(votes_.begin(), votes_.end(), target_k,
                [](const VoteEntry& v, uint64_t key) { return v.key < key; });
            while (it != votes_.end() && it->key == target_k) {
                const int32_t end_f = it->qt + static_cast<int32_t>(it->hash & 63u);
                if (static_cast<double>(end_f) >= fresh_frame) {
                    scratch_ends_.push_back(end_f);
                }
                scratch_hashes_.push_back(it->hash);
                ++it;
            }
        }
        if (scratch_ends_.empty()) continue;

        std::sort(scratch_hashes_.begin(), scratch_hashes_.end());
        scratch_hashes_.erase(std::unique(scratch_hashes_.begin(), scratch_hashes_.end()), scratch_hashes_.end());
        const uint32_t distinct = static_cast<uint32_t>(scratch_hashes_.size());
        if (distinct < min_votes) continue;

        double rarity = 0.0;
        for (uint32_t h : scratch_hashes_) {
            const uint32_t cnt = index.bucket(h).count;
            rarity += 1.0 + std::max(0.0, std::log((cap + 1.0) / (1.0 + static_cast<double>(cnt)))) / log1p_cap;
        }
        const int32_t max_end = *std::max_element(scratch_ends_.begin(), scratch_ends_.end());
        const double age = std::max(0.0, dur - static_cast<double>(max_end) * frame_sec);
        const double clamped_pos = std::min(pos, track_dur);

        bool merged = false;
        for (auto& r : ranked) {
            if (r.track_n == n && std::abs(r.pos - clamped_pos) <= 0.24) {
                if (rarity > r.score) {
                    r = {n, distinct, rarity, clamped_pos, age};
                }
                merged = true;
                break;
            }
        }
        if (!merged) {
            ranked.push_back({n, distinct, rarity, clamped_pos, age});
        }
    }

    std::sort(ranked.begin(), ranked.end(), [](const Nomination& a, const Nomination& b) {
        return a.score != b.score ? a.score > b.score : a.count > b.count;
    });
    if (ranked.size() > max_candidates) {
        ranked.resize(max_candidates);
    }
    out_candidates = std::move(ranked);
}

} // namespace gamesub
