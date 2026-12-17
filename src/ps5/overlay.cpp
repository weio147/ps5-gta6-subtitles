#include "overlay.hpp"

#include "log.hpp"

extern "C" {
#include "sysmon.h"
}

#include <algorithm>
#include <chrono>
#include <cstdio>

namespace gamesub {
namespace {
double mono_s() {
    return static_cast<double>(std::chrono::duration_cast<std::chrono::microseconds>(
                                   std::chrono::steady_clock::now().time_since_epoch())
                                   .count()) /
           1e6;
}
} // namespace

OverlayRunner::OverlayRunner(hud::Hud& hud, hud::OverlayBridge::Kind prefer, OpenGameFn open)
    : hud_(hud), prefer_(prefer), open_(std::move(open)) {}

OverlayRunner::~OverlayRunner() { stop(); }

void OverlayRunner::start() {
    if (th_.joinable()) return;
    stop_ = false;
    th_ = std::thread([this] { run(); });
}

void OverlayRunner::stop() {
    {
        std::lock_guard<std::mutex> lk(mu_);
        stop_ = true;
    }
    cv_.notify_all();
    if (th_.joinable()) th_.join();
}

void OverlayRunner::poke() {
    {
        std::lock_guard<std::mutex> lk(mu_);
        poked_ = true;
    }
    cv_.notify_all();
}

void OverlayRunner::run() {
    std::vector<hud::Panel> panels;
    double next_probe = 0, next_beat = 0;
    bool force = false;
    for (;;) {
        {
            std::lock_guard<std::mutex> lk(mu_);
            if (stop_) break;
        }
        const double now = mono_s();
        if (!bridge_ && now >= next_probe) {
            next_probe = now + 5.0;
            std::string info;
            if (asking_) { // the same game: ask again (it keeps the ask alive) without looking for the game again
                info = asking_info_;
            } else {
                mem_ = open_(info);
            }
            if (mem_) {
                auto b = asking_ ? std::move(asking_) : std::make_unique<hud::OverlayBridge>(*mem_, prefer_);
                std::string why;
                const auto kind = b->attach(why);
                if (kind != hud::OverlayBridge::kNone) {
                    bridge_ = std::move(b);
                    hud_.set_compact(kind == hud::OverlayBridge::kFm);
                    // ps5-mvfg short of memory gave fewer tiles: the subtitles first, no animations or veil
                    const bool lean = kind == hud::OverlayBridge::kGs && bridge_->max_tiles() < GS_FULL_TILES;
                    hud_.set_lean(lean);
                    bridge_->set_delta(hud_.config().delta);
                    lean_ = lean;
                    force = true;
                    gs_layer_ = kind == hud::OverlayBridge::kGs;
                    asking_state_ = 0;
                    attached_ = true;
                    {
                        std::lock_guard<std::mutex> lk(mu_);
                        kind_name_ = kind == hud::OverlayBridge::kGs ? "gs" : "fm";
                        tiles_ = bridge_->max_tiles();
                        attaches_++;
                    }
                    GS_LOGI("overlay: %s - %s", info.c_str(), why.c_str());
                    if (lean)
                        GS_LOGI("overlay: ps5-mvfg gave %u tiles a picture, fewer than its full %u (short of memory) - "
                                "lean: no animations, no veil, the captions before the police and the lyrics",
                                bridge_->max_tiles(), GS_FULL_TILES);
                    last_info_.clear();
                } else if (b->waiting()) {
                    // ps5-mvfg gives the layer once frame generation is on: ask every 2 s until then (its own ask
                    // lapses after 5 s without one); refused: no room at game start, notifications this session
                    asking_info_ = info;
                    asking_state_ = b->refused() ? 2 : 1;
                    free_kib_ = b->free_kib();
                    asking_ = std::move(b);
                    next_probe = now + 2.0;
                    info += " - " + why;
                } else {
                    asking_state_ = b->unsafe() ? 3 : 0;
                    mem_.reset();
                    info += " - " + why;
                }
            }
            if (!bridge_ && info != last_info_) {
                GS_LOGI("overlay: %s", info.c_str());
                last_info_ = info;
            }
        }
        if (bridge_) {
            const int64_t c0 = sysmon_thread_cpu_us();
            const bool changed = hud_.frame(now, panels);
            bool lost = false;
            if (changed || force) {
                lost = !bridge_->present(panels);
                force = bridge_->pending(); // ps5-mvfg not showing the picture before yet: again shortly
            }
            if (!lost && bridge_->kind() == hud::OverlayBridge::kGs && now >= next_beat) {
                lost = !bridge_->heartbeat(); // ps5-mvfg hides the layer without these, and frees it later
                next_beat = now + 1.0;
                if (bridge_->pending()) force = true; // the display switched SDR <-> HDR
            }
            const int64_t c1 = sysmon_thread_cpu_us();
            if (c0 >= 0 && c1 >= 0) cpu_us_ += c1 - c0;
            {
                std::lock_guard<std::mutex> lk(mu_);
                bst_ = bridge_->stats();
                hst_ = hud_.stats();
            }
            if (lost) {
                GS_LOGW("overlay: writing to the game failed (it closed?) - looking for it again");
                bridge_.reset();
                mem_.reset();
                attached_ = false;
                lean_ = false;
                {
                    std::lock_guard<std::mutex> lk(mu_);
                    losses_++;
                    kind_name_ = "none";
                    tiles_ = 0;
                    bst_prev_ = bst_ = hud::BridgeStats{};
                }
                next_probe = now + 2.0;
            }
        }
        double wait = bridge_ ? hud_.next_wake(now) : std::max(0.05, next_probe - now);
        if (force) wait = std::min(wait, 0.008);
        if (bridge_ && bridge_->kind() == hud::OverlayBridge::kGs) wait = std::min(wait, std::max(0.0, next_beat - now));
        wait = std::clamp(wait, 0.005, 5.0);
        std::unique_lock<std::mutex> lk(mu_);
        cv_.wait_for(lk, std::chrono::microseconds(static_cast<int64_t>(wait * 1e6)), [&] { return stop_ || poked_; });
        poked_ = false;
    }
    if (bridge_) bridge_->hide();
    asking_.reset();
    attached_ = false;
}

std::string OverlayRunner::stats_line() {
    std::lock_guard<std::mutex> lk(mu_);
    const hud::BridgeStats& b = bst_;
    const hud::BridgeStats& p = bst_prev_;
    const uint64_t renders = hst_.renders - hst_prev_.renders;
    const double rms = renders ? (hst_.render_ms - hst_prev_.render_ms) / static_cast<double>(renders) : 0.0;
    const uint64_t writes = b.writes - p.writes;
    char out[560];
    std::snprintf(out, sizeof out,
                  "overlay %s: pictures %llu hides %llu, renders %llu (avg %.1f ms, max %.1f), tiles %llu, %.1f MB "
                  "copied in %llu writes (%.1f ms, max %.1f ms), build %.1f ms, cpu %.1f ms, dropped %llu, yielded %llu, "
                  "waited %llu, format switches %llu, tiles needed max %llu (offered %u%s)",
                  kind_name_.c_str(), static_cast<unsigned long long>(b.pictures - p.pictures),
                  static_cast<unsigned long long>(b.hides - p.hides), static_cast<unsigned long long>(renders), rms,
                  hst_.render_ms_max, static_cast<unsigned long long>(b.tiles_written - p.tiles_written),
                  static_cast<double>(b.bytes_written - p.bytes_written) / 1048576.0,
                  static_cast<unsigned long long>(writes), static_cast<double>(b.write_us - p.write_us) / 1000.0,
                  static_cast<double>(b.write_us_max) / 1000.0, static_cast<double>(b.build_us - p.build_us) / 1000.0,
                  static_cast<double>(cpu_us_.exchange(0)) / 1000.0, static_cast<unsigned long long>(b.dropped - p.dropped),
                  static_cast<unsigned long long>(b.conflicts - p.conflicts),
                  static_cast<unsigned long long>(b.waits - p.waits),
                  static_cast<unsigned long long>(b.format_switches - p.format_switches),
                  static_cast<unsigned long long>(b.tiles_need_max), tiles_, lean_.load() ? ", lean" : "");
    bst_prev_ = bst_;
    hst_prev_ = hst_;
    return out;
}

} // namespace gamesub
