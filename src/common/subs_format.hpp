#pragma once
// GSSUB1: flat, mmap-friendly subtitle table produced on the PC by tools/gamesub_pack.cpp
// from the Android pack's subtitles.sqlite. The PS5 payload reads it without SQLite.
//
// Layout (little endian, every section 8-byte aligned):
//   SubsHeader
//   SubsTrack[track_slots]   index == track n (1-based; slot 0 unused)
//   SubsCue[cue_count]       cues of one track are contiguous and sorted by start time
//   char strings[]           UTF-8, NUL-terminated; offset 0 is always the empty string
//
// Police packs (canon schema) share one cue run between many track variants: several
// SubsTrack entries simply point to the same cue_begin/cue_count range.

#include <cstdint>

namespace gamesub {

inline constexpr char kSubsMagic[8] = {'G', 'S', 'S', 'U', 'B', '1', 0, 0};
inline constexpr uint32_t kSubsVersion = 1;

enum class SubsKind : uint32_t {
    RADIO = 0,
    MUSIC = 1,
    NPC = 2,
    POLICE = 3,
    OTHER = 4,
};

struct SubsHeader {
    char magic[8];
    uint32_t version;
    uint32_t kind;          // SubsKind
    uint32_t track_slots;   // max track n + 1
    uint32_t cue_count;
    uint64_t off_tracks;
    uint64_t off_cues;
    uint64_t off_strings;
    uint64_t strings_bytes;
    uint64_t total_bytes;
    uint32_t pack_name_off; // display name of the pack (string offset)
    uint32_t reserved[3];
};
static_assert(sizeof(SubsHeader) == 80, "SubsHeader layout");

struct SubsTrack {
    double duration;        // seconds; 0 for unused slots
    uint32_t cue_begin;
    uint32_t cue_count;
    uint32_t title_off;
    uint32_t station_zh_off;
    uint32_t station_en_off;
    uint32_t category_off;
};
static_assert(sizeof(SubsTrack) == 32, "SubsTrack layout");

struct SubsCue {
    float start_sec;
    float end_sec;
    uint32_t src_off;       // original-language line
    uint32_t zh_off;        // translated line
    uint32_t speaker_off;
    uint32_t reserved;
};
static_assert(sizeof(SubsCue) == 24, "SubsCue layout");

} // namespace gamesub
