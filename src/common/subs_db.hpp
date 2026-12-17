#pragma once
// Read-only view over a GSSUB1 file (see subs_format.hpp). Port of the Android
// SubtitleRepository: track metadata, per-track cue lists and the active-cue lookup.

#include "mapped_file.hpp"
#include "subs_format.hpp"

#include <cstdint>
#include <string>
#include <vector>

namespace gamesub {

struct CueView {
    int index = -1;          // index within the track's cue run, -1 if none
    double start_sec = 0.0;
    double end_sec = 0.0;
    const char* src = "";
    const char* zh = "";
    const char* speaker = "";
    uint32_t role = 0;       // police packs: the speaker role (SubsCue.reserved)
};

class SubsDb {
public:
    bool open(const std::string& path, std::string& err);
    void close() { file_.close(); hdr_ = nullptr; }
    bool is_open() const noexcept { return hdr_ != nullptr; }

    SubsKind kind() const noexcept { return static_cast<SubsKind>(hdr_->kind); }
    uint32_t track_slots() const noexcept { return hdr_->track_slots; }
    uint32_t cue_count() const noexcept { return hdr_->cue_count; }
    const char* pack_name() const noexcept { return str(hdr_->pack_name_off); }

    /** durations[n] for FpIndex::set_track_durations (slot 0 = 0). */
    std::vector<double> durations() const;

    const SubsTrack* track(uint32_t n) const noexcept;
    const char* str(uint32_t off) const noexcept;

    /** Last cue whose start <= pos (binary search), like findActiveCueIndex on Android. */
    int find_cue_index(uint32_t n, double pos_sec) const noexcept;
    /** Cue active at pos (start <= pos < end), or index -1. */
    CueView cue_at(uint32_t n, double pos_sec) const noexcept;
    CueView cue_by_index(uint32_t n, int index) const noexcept;

private:
    MappedFile file_;
    const SubsHeader* hdr_ = nullptr;
    const SubsTrack* tracks_ = nullptr;
    const SubsCue* cues_ = nullptr;
    const char* strings_ = nullptr;
};

} // namespace gamesub
