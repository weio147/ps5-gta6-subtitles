#pragma once
// Puts HUD panels on the TV through ps5-mvfg's overlay blocks in the game's memory (gs_bridge.h):
//  - GS layer (the GameSub fork of ps5-mvfg v0.9, version 2): up to 8 rects, as many tiles as the fork offers (64),
//    anywhere; the pictures already in the display format (display_format.hpp), so the game only blends them;
//  - FM slot (stock ps5-mvfg V0.10, shared with GTA6-FM): one picture of up to 4 x 8 tiles - the HUD's compact column.
// Only tiles that differ from what the target buffer already holds are copied, and the layer is switched off
// while nothing is shown.
#include "gs_bridge.h"
#include "tiles.hpp"

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace gamesub::hud {

/** The game process's memory: the overlay block (read / write). On the PS5 the block goes through the kernel's direct
 *  map, checked first against the debugger service (prepare_pixels). GS-layer pictures are NOT written into the game:
 *  the payload writes each one to a file (publish_picture) and ps5-mvfg reads it into its own buffers - writing the
 *  large buffers cross-process took the console down. The FM slot still writes pixels cross-process (write_pixels:
 *  GTA6-FM's established, small mechanism). */
class GameMem {
public:
    virtual ~GameMem() = default;
    virtual bool read(uint64_t addr, void* dst, size_t n) = 0;
    virtual bool write(uint64_t addr, const void* src, size_t n) = 0;
    /** Before the first picture: whether the block can be written safely (the PS5 checks its direct-map walk of the
     *  block against the debugger service); why says why not. buf0/buf1 are no longer written, kept for the signature. */
    virtual bool prepare_pixels(uint64_t block_va, uint64_t buf0, uint64_t buf1, std::string& why) {
        (void)block_va;
        (void)buf0;
        (void)buf1;
        (void)why;
        return true;
    }
    /** GS layer (version 3): write this picture's bytes to the file ps5-mvfg reads into buffer `buf`
     *  (GS_DIR/pic-<buf>.bin, gs_pic_file). The payload never writes the large buffers cross-process. Default: none. */
    virtual bool publish_picture(int buf, const void* data, size_t n) {
        (void)buf;
        (void)data;
        (void)n;
        return false;
    }
    /** FM slot only: write pixels into the slot's buffers (GTA6-FM's mechanism). */
    virtual bool write_pixels(uint64_t addr, const void* src, size_t n) { return write(addr, src, n); }
};

struct BridgeStats {
    uint64_t pictures = 0, hides = 0, tiles_written = 0, bytes_written = 0, writes = 0;
    uint64_t write_us = 0, build_us = 0, write_us_max = 0;
    uint64_t dropped = 0, conflicts = 0;
    uint64_t waits = 0;       // presents put off: ps5-mvfg not yet showing the picture before (GS layer)
    uint64_t format_switches = 0; // SDR <-> HDR: everything written again in the other format (GS layer)
    uint64_t tiles_need_max = 0;  // the most tiles a picture asked for (GS layer: the fork offers max_tiles)
};

class OverlayBridge {
public:
    enum Kind { kNone = 0, kFm = 1, kGs = 2 };

    /** prefer: kNone = whichever is there (GS first), or only that kind. */
    OverlayBridge(GameMem& mem, Kind prefer);

    /** Reads the blocks. kNone (and why) when neither is usable. GS layer not ready yet: asks ps5-mvfg for it
     *  (want, and a heartbeat so the ask stays alive) and returns kNone with waiting() true - call again in ~2 s. */
    Kind attach(std::string& info);
    /** The last attach found the fork's block but no buffers yet (asked for, or refused: refused()). */
    bool waiting() const { return waiting_; }
    bool refused() const { return refused_; }
    /** The last attach found a layer, but its pictures could not be written safely (GameMem::prepare_pixels). */
    bool unsafe() const { return unsafe_; }
    uint32_t free_kib() const { return free_kib_; } // refused: the room ps5-mvfg's memory pool had
    /** Attached: the tiles a picture may take (GS layer: ps5-mvfg's offer, 48..96; FM slot: 32). */
    uint32_t max_tiles() const { return max_tiles_; }
    /** The panels (indices into the last present's) in the picture on screen: the rest did not fit max_tiles. */
    const std::vector<int>& shown_panels() const { return shown_panels_; }
    Kind kind() const { return kind_; }

    /** Shows the panels (hides the layer when there are none). false: the game's memory is gone. */
    bool present(const std::vector<Panel>& panels);
    /** Switches the layer off. */
    bool hide();
    /** GS layer: tells ps5-mvfg the payload is alive (call about once a second while attached; see gs_bridge.h).
     *  Also notices a switch between SDR and HDR: pending() then asks for a present. */
    bool heartbeat();
    bool showing() const { return shown_; }
    /** GS layer: write only the tiles that changed since the buffer's last picture (far less flash I/O). Default on. */
    void set_delta(bool on) { delta_ = on; }
    /** FM slot: someone else (GTA6-FM) drew in the last call; we keep off it for a while. */
    bool yielded() const { return yield_until_us_ != 0; }
    /** The last present was put off (ps5-mvfg still busy with the picture before): present again shortly. */
    bool pending() const { return pending_; }

    BridgeStats stats() const { return st_; }
    std::string describe() const;

private:
    struct Cached {
        uint64_t sig = 0;
        TileRect r;
        std::vector<uint32_t> col;
        std::vector<uint8_t> alpha;
        std::vector<uint64_t> tile_hash; // per tile: col and alpha
        uint64_t hash = 0;              // whole rect
    };
    enum Format { kSrgb = 0, kSdr = 1, kHdr = 2 }; // FM slot: premultiplied sRGB; GS layer: the display format
    bool write(uint64_t addr, const void* src, size_t n, bool pixels = false);
    /** A picture's bytes at `off` in buffer `buf` - never outside the buffer ps5-mvfg gave. */
    bool write_px(int buf, uint64_t off, const void* src, size_t n);
    /** Copies the staged tiles of [first, first + n) ranges that differ from what buffer `buf` holds (the alpha bytes
     *  too unless with_alpha is false: SDR keeps the alpha in the col words). */
    bool upload(int buf, const std::vector<std::pair<int, int>>& ranges, bool with_alpha = true);
    bool present_fm(const std::vector<Panel>& panels);
    bool present_gs(const std::vector<Panel>& panels);
    Cached& build(const TileRect& r, const std::vector<Panel>& panels, const std::vector<int>& members, Format fmt);

    GameMem& mem_;
    Kind prefer_, kind_ = kNone;
    uint64_t block_ = 0;
    uint64_t buf_va_[2] = {0, 0};
    uint64_t col_bytes_ = 0;
    uint32_t max_tiles_ = 0;
    int last_buf_ = 1;
    uint64_t seq_ = 0;
    uint64_t beat_ = 0;
    bool shown_ = false;
    bool waiting_ = false, refused_ = false, unsafe_ = false;
    uint32_t free_kib_ = 0;
    bool hdr_ = false; // GS layer: the format the cache and the buffers hold
    uint64_t yield_until_us_ = 0;

    bool delta_ = true;                         // GS layer: write only changed tiles (set_delta)
    uint64_t gs_publishes_ = 0;                  // GS layer: pictures published (for the periodic full keyframe)
    std::vector<uint8_t> pic_file_;             // GS layer: the picture file being written (reused)
    std::vector<uint16_t> file_slots_;          // GS layer: the changed tiles' destination slots (reused)
    std::vector<uint8_t> file_col_;             // GS layer: the changed tiles' col words (reused)
    std::vector<uint8_t> file_alpha_;           // GS layer: the changed tiles' alpha bytes (reused)
    std::vector<uint32_t> stage_col_;           // FM slot
    std::vector<uint8_t> stage_alpha_;          // FM slot
    std::vector<uint64_t> stage_hash_;          // per staged tile (FM slot)
    std::vector<uint64_t> slot_hash_[2];        // what each buffer holds, per tile slot (0: unknown)
    struct Placed {
        uint32_t key = 0; // the rect's first panel's id
        TileRect r;
        int first = 0, cap = 0;
        uint64_t hash = 0;
    };
    std::vector<Placed> hist_[2]; // the last picture's rects and tile ranges, and the one's before
    std::vector<int> shown_panels_;
    bool pending_ = false;        // the last present waited for ps5-mvfg (see gs_bridge.h): call again soon
    std::vector<Cached> cache_;
    Image scratch_;
    BridgeStats st_;
};

} // namespace gamesub::hud
