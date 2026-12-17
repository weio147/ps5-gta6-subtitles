#include "tracker.hpp"

#include <algorithm>
#include <cmath>

namespace gamesub {

void BroadcastTracker::reset() {
    line_ = {};
    has_anchor_ = false;
    anchor_ = {};
    has_candidate_ = false;
    candidate_ = {};
    hits_ = 0;
    silent_streak_ = 0;
}

bool BroadcastTracker::has_expected(double now, uint32_t& out_lib, uint32_t& out_track, double& out_pos) const noexcept {
    if (has_anchor_ && now <= anchor_.source_end &&
        now >= anchor_.stamp && (now - anchor_.stamp) <= cfg_.track_memory) {
        out_lib = anchor_.lib_index;
        out_track = anchor_.track_n;
        out_pos = anchor_.pos + (now - anchor_.stamp);
        return true;
    }
    return false;
}

void BroadcastTracker::maintain_lock(const MatchResult& m, double pos, double now, double track_duration) {
    line_.state = TrackerState::LOCKED;
    line_.lib_index = m.lib_index;
    line_.track_n = m.track_n;
    line_.pos = pos;
    line_.stamp = now;
    const double remaining = (track_duration > 0.0) ? std::max(0.0, track_duration - pos) : cfg_.coast;
    const double effective_coast = (track_duration > 0.0 && track_duration < 15.0)
        ? std::min(cfg_.coast, remaining + 1.5)
        : cfg_.coast;
    line_.expires = now + effective_coast - m.evidence_age;
    line_.match = m;
    line_.revision = revision_;
    line_.source_end = (track_duration > 0.0) ? (now + track_duration - pos) : 1e18;
    anchor_ = line_;
    has_anchor_ = true;
}

void BroadcastTracker::lock(const MatchResult& m, double pos, double now, double track_duration) {
    maintain_lock(m, pos, now, track_duration);
    has_candidate_ = false;
    hits_ = 0;
}

const Timeline& BroadcastTracker::update(const EvidenceResult& ev, double now, bool silent, double track_duration) {
    const Timeline old = line_;

    if (silent) {
        ++silent_streak_;
        // Brief pause (<2.0s) while LOCKED should coast instead of immediately dropping display
        if (old.state == TrackerState::LOCKED && silent_streak_ < 4 && now < old.expires) {
            return line_;
        }
        // BroadcastSpeechTracker: silence invalidates display, retains anchor for quick local re-verify
        uint32_t exp_l = 0, exp_t = 0;
        double exp_p = 0.0;
        const bool keep_anchor = has_expected(now, exp_l, exp_t, exp_p);
        const Timeline saved_anchor = anchor_;

        has_anchor_ = false;
        has_candidate_ = false;
        hits_ = 0;
        line_ = {};
        line_.state = (old.state != TrackerState::SEARCHING) ? TrackerState::LOST : TrackerState::SEARCHING;

        if (keep_anchor) {
            has_anchor_ = true;
            anchor_ = saved_anchor;
        }
        return line_;
    }
    silent_streak_ = 0;

    uint32_t exp_lib = 0, exp_track = 0;
    double projected = 0.0;
    const bool expected = has_expected(now, exp_lib, exp_track, projected);

    MatchResult m = ev.discovery;
    if (m.valid && has_anchor_ && now > anchor_.source_end - 0.1 &&
        m.lib_index == anchor_.lib_index && m.track_n == anchor_.track_n &&
        ((now - anchor_.source_end) < 2.5 ||
         std::abs(m.offset_seconds - anchor_.pos - (now - anchor_.stamp)) < cfg_.track_error)) {
        m.valid = false;
    }

    const bool consistent = has_candidate_ && m.valid &&
        m.lib_index == candidate_.lib_index && m.track_n == candidate_.track_n &&
        (now - candidate_.capture_timestamp) > 0.0 &&
        (now - candidate_.capture_timestamp) <= 2.8 * cfg_.interval &&
        std::abs(m.offset_seconds - candidate_.offset_seconds - (now - candidate_.capture_timestamp)) < cfg_.jump * 0.65;

    bool relocating = false;
    if (expected) {
        relocating = m.valid && (m.lib_index != exp_lib || m.track_n != exp_track || std::abs(projected - m.offset_seconds) >= cfg_.jump);
        const bool can_switch = consistent ||
            (m.valid && m.matched_hashes >= 14 && m.runner_up * 2 <= m.matched_hashes) ||
            (m.valid && m.via_context);
        if (!relocating || !can_switch) {
            const MatchResult& follow = (relocating || !m.valid) ? ev.continuation : m;
            if (relocating) {
                // Accumulate station-switch candidate WITHOUT letting continuation lock() wipe it!
                hits_ = consistent ? (hits_ + 1) : 1;
                candidate_ = m;
                has_candidate_ = true;
            } else if (m.valid && m.lib_index == exp_lib && m.track_n == exp_track) {
                has_candidate_ = false;
                hits_ = 0;
            }
            if (follow.valid) {
                const double error = follow.offset_seconds - projected;
                const double pos = projected + std::min(cfg_.slew, std::max(-cfg_.slew, error * 0.45));
                maintain_lock(follow, pos, now, track_duration);
                return line_;
            }
            if (relocating) {
                line_ = {};
                line_.state = TrackerState::SWITCHING;
                return line_;
            }
        }
    }

    if (!m.valid) {
        if (ev.ambiguous) {
            has_candidate_ = false;
            hits_ = 0;
        }
        if (old.state == TrackerState::SWITCHING || (old.state == TrackerState::LOCKED && now >= old.expires)) {
            line_ = {};
            line_.state = TrackerState::LOST;
        }
    } else {
        hits_ = consistent ? (hits_ + 1) : 1;
        candidate_ = m;
        has_candidate_ = true;
        const bool instant_strong =
            (m.matched_hashes >= 14 && m.runner_up * 2 <= m.matched_hashes) ||
            (m.rarity_score >= 16.0 && m.runner_up * 2 <= m.matched_hashes) ||
            m.via_context;
        if (hits_ >= cfg_.confirm || instant_strong) {
            ++revision_;
            lock(m, m.offset_seconds, now, track_duration);
        } else {
            line_ = {};
            line_.state = (relocating || old.state == TrackerState::LOCKED || old.state == TrackerState::SWITCHING)
                ? TrackerState::SWITCHING
                : old.state;
        }
    }
    return line_;
}

} // namespace gamesub
