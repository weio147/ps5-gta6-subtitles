#pragma once
// On-screen HUD after Veyra-LocalizationPlus' video overlay (GameSubCaption.qml, RadioLyricsOverlay.qml,
// PoliceChannelOverlay.qml, the HUD layout editor's default places): separate regions for radio / podcast
// dialogue, NPC chatter, the song lyric column and the police channel, all on screen together.
//
// The recognition loop hands over what should be on screen (feed(), every ~100 ms); a HUD thread calls frame()
// and gets the panels to show. Text is laid out and rasterised only when it changes; animations (the lyric wheel,
// the equalizer) only move finished pictures, at a capped frame rate, and stop when nothing moves.
#include "font.hpp"
#include "image.hpp"
#include "text.hpp"
#include "tiles.hpp"

#include <cstdint>
#include <map>
#include <mutex>
#include <string>
#include <vector>

namespace gamesub::hud {

struct HudConfig {
    float scale = 2.0f;     // device pixels per 1080p unit (2: the 4K display buffer)
    int size = 1;           // Veyra size preset 0..2
    int display_mode = 0;   // 0 Chinese, 1 original, 2 both
    bool motion = true;     // animations (off: Veyra's reducedMotion)
    bool veil = false;      // the lyric column's contrast veil (costs conversion time in ps5-mvfg)
    int fps = 20;           // animation frame cap
    bool delta = true;      // GS layer: write only tiles that changed since the buffer's last picture (0: whole picture)
    bool compact = false;   // one column for ps5-mvfg's stock FM slot (4 x 8 tiles)
    int compact_tx = 25, compact_ty = 5; // its first tile
    // Region places in fractions of the screen (Veyra's HUD layout editor defaults). Captions are centred on x.
    float dialogue_y = .60f, npc_y = .755f;
    float lyrics_x = .77f, lyrics_y = .23f;
    float police_radio_x = .38f, police_radio_y = .10f;
    float police_status_x = .025f, police_status_y = .415f;
};

struct FeedCaption {
    bool on = false;
    int source = 0;    // 0 radio, 1 podcast, 2 npc
    uint64_t key = 0;  // changes with the cue
    std::string zh, src;
    bool operator==(const FeedCaption& o) const {
        return on == o.on && (!on || (source == o.source && key == o.key && zh == o.zh && src == o.src));
    }
};

struct FeedCue {
    int index = -1;
    std::string zh, src;
    bool operator==(const FeedCue& o) const { return index == o.index && zh == o.zh && src == o.src; }
};

struct FeedSong {
    bool on = false;
    uint64_t track = 0;      // changes with the song
    std::string title, station;
    int current = -1;        // cue index on now, -1 between lines
    FeedCue prev, cur, next; // in a gap: the line before and the line after
    double span = 0;         // current cue length, s (the wheel's scroll time)
    bool operator==(const FeedSong& o) const {
        return on == o.on && (!on || (track == o.track && title == o.title && station == o.station &&
                                      current == o.current && prev == o.prev && cur == o.cur && next == o.next));
    }
};

struct FeedPoliceLine {
    uint64_t key = 0;
    int speaker = 0;         // police role (tools/build_police_pack.py ROLE): 0 other, 1 dispatcher, 2 officer,
                             // 3 air dispatch, 4 military, 5 air unit
    std::string label;       // 调度中心 / 警员 ...
    std::string zh, src;
    bool operator==(const FeedPoliceLine& o) const { return key == o.key && zh == o.zh && src == o.src; }
};

struct FeedPolice {
    std::vector<FeedPoliceLine> lines; // newest last, at most 3 shown
    bool operator==(const FeedPolice& o) const { return lines == o.lines; }
};

struct Feed {
    FeedCaption dialogue, npc;
    FeedSong song;
    FeedPolice police;
    bool operator==(const Feed& o) const {
        return dialogue == o.dialogue && npc == o.npc && song == o.song && police == o.police;
    }
};

struct HudStats {
    uint64_t frames = 0, renders = 0;
    double render_ms = 0, render_ms_max = 0;
};

class Hud {
public:
    Hud(FontSet& fonts, const HudConfig& cfg);

    /** From the recognition loop. Returns true when something on screen changes. */
    bool feed(const Feed& f);

    /** From the HUD thread: the panels to show at time now (s). Returns true when they differ from the last call.
     *  The images stay valid until the next call. */
    bool frame(double now, std::vector<Panel>& out);

    /** Seconds until frame() has something new to draw without a feed (animation), or a large number. */
    double next_wake(double now) const;

    /** HUD thread: switch between the full layout and the compact column (FM slot); redraws everything. */
    void set_compact(bool compact);
    /** HUD thread: lean (ps5-mvfg short of memory: fewer tiles) - no animations and no veil whatever the config says,
     *  the subtitles themselves first; off: the config's again. Redraws everything when it changes anything. */
    void set_lean(bool lean);
    bool lean() const { return lean_; }

    const HudConfig& config() const { return cfg_; }
    HudStats stats() const { return stats_; }

private:
    struct Region {
        uint32_t id = 0;
        bool on = false;
        int x = 0, y = 0;
        Image img;
        uint64_t gen = 0;
    };
    struct Row {
        int index = -1;
        bool current = false;
        std::string zh, src;
        TextBlock primary, original;
        float text_h = 0;     // 1080p-free: device px, before the wheel scale
        int lines_cap = 1;
    };

    void render_caption(Region& r, const FeedCaption& c, float y_frac);
    void render_song_meta(Region& r, double now);
    void render_song_lines(Region& r, double now);
    void render_police(Region& r);
    void render_compact(Region& r, double now);
    Row& row_for(const FeedCue& cue, bool current);
    std::string primary_text(const std::string& zh, const std::string& src) const;
    float fpx(float px1080) const { return px1080 * cfg_.scale; }

    FontSet& fonts_;
    HudConfig cfg_;
    bool cfg_motion_ = true, cfg_veil_ = false; // the config's, for when lean ends
    bool lean_ = false;
    std::mutex mu_;
    Feed pending_;
    bool pending_dirty_ = true;
    Feed cur_;

    Region dialogue_, npc_, song_meta_, song_lines_, police_radio_, compact_;
    uint64_t gen_counter_ = 0;
    std::vector<std::pair<uint32_t, uint64_t>> last_out_;

    // lyric wheel
    std::map<std::string, Row> rows_; // key: index|current|zh|src
    float scroll_ = -1, scroll_from_ = -1, scroll_to_ = -1;
    double scroll_t0_ = 0, scroll_dur_ = 0;
    uint64_t wheel_track_ = 0;
    bool wheel_moving_ = false;
    int eq_phase_ = 0;
    double eq_next_ = 0;

    HudStats stats_;
};

} // namespace gamesub::hud
