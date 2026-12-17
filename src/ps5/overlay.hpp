#pragma once
// The HUD thread: renders the Hud when its content changes (or animates) and hands the panels to ps5-mvfg's
// overlay block in the game's memory. It finds the game itself (every 5 s until it does), follows the game when it
// restarts, and does no drawing work at all while there is no game or no block to draw into.
#include "bridge.hpp"
#include "hud.hpp"

#include <atomic>
#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

namespace gamesub {

/** Opens the game process's memory (nullptr when there is no game); info says what was found. */
using OpenGameFn = std::function<std::unique_ptr<hud::GameMem>(std::string& info)>;

/** The platform's: PS5 looks for eboot.bin processes with an overlay block, the PC build its simulated one. */
std::unique_ptr<hud::GameMem> open_game_memory(std::string& info);

/** The PS5's guard against the console going down while pictures go into ps5-mvfg's buffers: a file in root, made
 *  and synced before the first picture of a game session, removed after a few minutes of pictures or when the layer
 *  is let go. Found at the start with this version in it: this build's last session died there - false (no layer
 *  this run, info says why); another version's: removed. */
bool layer_guard_check(const std::string& root, const char* version, std::string& info);

class OverlayRunner {
public:
    OverlayRunner(hud::Hud& hud, hud::OverlayBridge::Kind prefer, OpenGameFn open);
    ~OverlayRunner();
    void start();
    void stop();   // switches the layer off and joins
    void poke();   // the feed changed
    bool attached() const { return attached_.load(); }
    /** Not attached: 1 = the fork's layer asked for (frame generation not on yet), 2 = refused (free_kib()),
     *  3 = a layer found, but its pictures can not be written safely (see the log), 0 else. */
    int asking() const { return asking_state_.load(); }
    uint32_t free_kib() const { return free_kib_.load(); }
    /** Attached to the fork's layer with fewer tiles than its full 96 (ps5-mvfg short of memory): no animations. */
    bool lean() const { return lean_.load(); }
    /** The layer in use, for the user: the GameSub fork's layer or the stock build's FM-radio slot. */
    const char* layer_name() const {
        return gs_layer_.load() ? "改版 ps5-mvfg 字幕图层" : "原版 ps5-mvfg 的 FM 电台位置（紧凑字幕列）";
    }
    /** One line for the stats log (and resets the interval counters). */
    std::string stats_line();

private:
    void run();

    hud::Hud& hud_;
    hud::OverlayBridge::Kind prefer_;
    OpenGameFn open_;
    std::unique_ptr<hud::GameMem> mem_;
    std::unique_ptr<hud::OverlayBridge> bridge_;
    std::thread th_;
    std::mutex mu_;
    std::condition_variable cv_;
    bool stop_ = false, poked_ = false;
    std::atomic<bool> attached_{false};
    std::atomic<bool> gs_layer_{false};
    std::atomic<bool> lean_{false};
    std::atomic<int> asking_state_{0};
    std::atomic<uint32_t> free_kib_{0};
    std::string last_info_;
    std::unique_ptr<hud::OverlayBridge> asking_; // the fork's layer asked for, not given yet (kept with mem_)
    std::string asking_info_;

    // stats (under mu_)
    hud::BridgeStats bst_, bst_prev_;
    hud::HudStats hst_, hst_prev_;
    std::string kind_name_ = "none";
    uint32_t tiles_ = 0; // the attached layer's tiles a picture
    uint64_t attaches_ = 0, losses_ = 0;
    std::atomic<int64_t> cpu_us_{0};
};

} // namespace gamesub
