#pragma once
// Runtime settings, loaded from a simple key=value ini file (gamesub.ini).
// Display settings mirror Veyra-LocalizationPlus' GameSub HUD options.

#include <string>

namespace gamesub {

struct Config {
    // Paths
    std::string root_dir = "/data/gamesub";   // packs/, web/, gamesub.log live here

    // Audio
    std::string audio_source = "avcap2";       // avcap2 (system Remote Play mix) | replay
    std::string replay_wav;                    // audio_source=replay: 16-bit PCM WAV fed at real time
    int poll_ms = 40;                          // sleep between Avcap2 drains (it keeps 200-400 ms)
    int mic_device_index = 0;
    double input_gain = 1.0;                   // linear gain before the engine
    double silence_db = -70.0;
    int sensitivity = 1;                       // 0 standard, 1 balanced, 2 extreme
    int worker_threads = 1;                    // engine worker threads (game owns the CPU)
    int step_interval_ms = 500;

    // Channels (Veyra: gameSubRadioEnabled / NpcEnabled / LyricsEnabled / PoliceEnabled)
    bool radio_enabled = true;
    bool npc_enabled = true;
    bool music_enabled = true;
    bool police_enabled = false;               // police pack is ~2 GB, opt-in
    int police_step_ms = 250;                  // step interval while police is on (Veyra's police engine: 0.25 s;
                                               // police lines are 2-4 s and a lock needs two agreeing steps)
    int police_phases = 2;                     // nomination phases per police step (Veyra 4; 2 is half the CPU)
    bool npc_over_radio = true;                // NPC and radio/lyrics have separate HUD regions: show both (Veyra code hides NPC)

    // Display (Veyra: displayMode / size / position / musicPosition / offset)
    int display_mode = 0;                      // 0 translation first, 1 original, 2 bilingual
    int size = 1;                              // 0 small(24px) 1 medium(27px) 2 large(32px) @1080p
    std::string position = "belowOfficial";    // belowOfficial | top | aboveOfficial
    std::string music_position = "right";      // right | left
    int offset_ms = 0;                         // clamp +-5000
    int caption_hold_ms = 3000;                // clear a caption this long after the audio stops confirming its
                                               // position (the engine still coasts its lock longer, to re-sync fast);
                                               // 0 = never (hold until the engine LOSTs). clamp 0..20000

    // Sinks
    bool http_enabled = false;                 // not in the first PS5 build
    int http_port = 8765;
    bool overlay_enabled = true;               // on-TV HUD through ps5-mvfg's overlay
    std::string overlay_target = "auto";       // auto | gs (the GameSub fork's layer) | fm (the stock FM-radio slot)
    bool overlay_motion = true;                // Veyra's animations (0 = reducedMotion)
    bool overlay_veil = false;                 // the lyric column's dark veil (more conversion work in ps5-mvfg)
    int overlay_fps = 20;                      // animation frame cap
    bool overlay_delta = true;                 // write only tiles that changed since the buffer's last picture (far less flash I/O); 0 = whole picture every time
    int overlay_fm_tx = 25, overlay_fm_ty = 5; // FM slot: the column's first tile (30 x 17 tiles of 128 px)
    double overlay_dialogue_y = .60, overlay_npc_y = .755;     // Veyra HUD editor defaults (fraction of the screen)
    double overlay_lyrics_x = .77, overlay_lyrics_y = .23;
    double overlay_police_x = .38, overlay_police_y = .10;
    bool notify_with_overlay = false;          // toasts for captions also while the TV overlay shows them
    bool notify_enabled = true;                // system notifications (first PS5 build)
    int notify_min_interval_ms = 3000;         // PS5 toasts stay up a few seconds and queue: newest line only

    // Test runs
    int run_seconds = 0;                       // stop by itself after this long (0 = until stopped)
    int stats_interval_s = 10;                 // resource line in the log
    bool log_steps = false;                    // one log line per recognition step

    bool load(const std::string& path, std::string& err);
    void clamp();
};

} // namespace gamesub
