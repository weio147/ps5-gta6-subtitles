#include "subs_db.hpp"

#include <cstring>

namespace gamesub {

bool SubsDb::open(const std::string& path, std::string& err) {
    close();
    if (!file_.open(path, err)) return false;
    const uint8_t* base = file_.data();
    const size_t size = file_.size();
    if (size < sizeof(SubsHeader)) {
        err = "subs.bin too small";
        file_.close();
        return false;
    }
    const auto* h = reinterpret_cast<const SubsHeader*>(base);
    if (std::memcmp(h->magic, kSubsMagic, 8) != 0 || h->version != kSubsVersion) {
        err = "subs.bin: bad magic/version (rebuild with gamesub_pack)";
        file_.close();
        return false;
    }
    const uint64_t tracks_end = h->off_tracks + uint64_t(h->track_slots) * sizeof(SubsTrack);
    const uint64_t cues_end = h->off_cues + uint64_t(h->cue_count) * sizeof(SubsCue);
    const uint64_t strings_end = h->off_strings + h->strings_bytes;
    if (h->total_bytes != size || tracks_end > size || cues_end > size || strings_end > size ||
        h->strings_bytes == 0 || (h->off_tracks % 8) || (h->off_cues % 8)) {
        err = "subs.bin: corrupt section table";
        file_.close();
        return false;
    }
    strings_ = reinterpret_cast<const char*>(base + h->off_strings);
    if (strings_[h->strings_bytes - 1] != '\0') {
        err = "subs.bin: string pool not terminated";
        file_.close();
        return false;
    }
    tracks_ = reinterpret_cast<const SubsTrack*>(base + h->off_tracks);
    cues_ = reinterpret_cast<const SubsCue*>(base + h->off_cues);
    hdr_ = h;
    // Validate every cue run once so lookups can skip bounds checks.
    for (uint32_t n = 0; n < h->track_slots; ++n) {
        const SubsTrack& t = tracks_[n];
        if (uint64_t(t.cue_begin) + t.cue_count > h->cue_count) {
            err = "subs.bin: cue range out of bounds";
            close();
            return false;
        }
    }
    return true;
}

std::vector<double> SubsDb::durations() const {
    std::vector<double> out(hdr_ ? hdr_->track_slots : 0, 0.0);
    for (size_t n = 0; n < out.size(); ++n) out[n] = tracks_[n].duration;
    return out;
}

const SubsTrack* SubsDb::track(uint32_t n) const noexcept {
    if (!hdr_ || n == 0 || n >= hdr_->track_slots) return nullptr;
    return &tracks_[n];
}

const char* SubsDb::str(uint32_t off) const noexcept {
    if (!hdr_ || off >= hdr_->strings_bytes) return "";
    return strings_ + off;
}

int SubsDb::find_cue_index(uint32_t n, double pos_sec) const noexcept {
    const SubsTrack* t = track(n);
    if (!t || t->cue_count == 0) return -1;
    const SubsCue* run = cues_ + t->cue_begin;
    int lo = 0;
    int hi = static_cast<int>(t->cue_count) - 1;
    int candidate = -1;
    while (lo <= hi) {
        const int mid = (lo + hi) >> 1;
        if (run[mid].start_sec <= pos_sec) {
            candidate = mid;
            lo = mid + 1;
        } else {
            hi = mid - 1;
        }
    }
    return candidate;
}

CueView SubsDb::cue_by_index(uint32_t n, int index) const noexcept {
    CueView v;
    const SubsTrack* t = track(n);
    if (!t || index < 0 || static_cast<uint32_t>(index) >= t->cue_count) return v;
    const SubsCue& c = cues_[t->cue_begin + static_cast<uint32_t>(index)];
    v.index = index;
    v.start_sec = c.start_sec;
    v.end_sec = c.end_sec;
    v.src = str(c.src_off);
    v.zh = str(c.zh_off);
    v.speaker = str(c.speaker_off);
    v.role = c.reserved;
    return v;
}

CueView SubsDb::cue_at(uint32_t n, double pos_sec) const noexcept {
    const int idx = find_cue_index(n, pos_sec);
    CueView v = cue_by_index(n, idx);
    if (v.index >= 0 && !(pos_sec < v.end_sec)) return CueView{};
    return v;
}

} // namespace gamesub
