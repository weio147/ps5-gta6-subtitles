#pragma once

#include "fp_index.hpp"

#include <cstdint>
#include <limits>

namespace gamesub {

enum class TrackerState : int {
    SEARCHING = 0,
    SWITCHING = 1,
    LOCKED = 2,
    LOST = 3
};

struct TrackerConfig {
    double interval = 0.5;
    double coast = 12.0;       // 12.0s anti-dropout hold for heavy game SFX/gunfights
    double silence_db = -70.0;
    int confirm = 2;
    double jump = 0.65;
    double slew = 0.07;
    double track_error = 0.24;
    double track_memory = 12.0;
};

struct Timeline {
    TrackerState state = TrackerState::SEARCHING;
    uint32_t lib_index = 0;
    uint32_t track_n = 0;
    double pos = 0.0;
    double stamp = 0.0;
    double expires = 0.0;
    MatchResult match{};
    int revision = 0;
    double source_end = 1e18;
};

/**
 * BroadcastSpeechTracker state machine (ported from tracker.py).
 */
class BroadcastTracker {
public:
    explicit BroadcastTracker(TrackerConfig cfg = {}) : cfg_(cfg) {}

    void set_config(const TrackerConfig& cfg) { cfg_ = cfg; }
    const TrackerConfig& config() const noexcept { return cfg_; }

    void reset();
    bool has_expected(double now, uint32_t& out_lib, uint32_t& out_track, double& out_pos) const noexcept;
    const Timeline& update(const EvidenceResult& ev, double now, bool silent, double track_duration);
    const Timeline& current() const noexcept { return line_; }

private:
    TrackerConfig cfg_;
    Timeline line_{};
    bool has_anchor_ = false;
    Timeline anchor_{};
    bool has_candidate_ = false;
    MatchResult candidate_{};
    int hits_ = 0;
    int silent_streak_ = 0;
    int revision_ = 0;

    void maintain_lock(const MatchResult& m, double pos, double now, double track_duration);
    void lock(const MatchResult& m, double pos, double now, double track_duration);
};

} // namespace gamesub
