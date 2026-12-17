#include "bridge.hpp"

#include "display_format.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>

namespace gamesub::hud {
namespace {

uint64_t mono_us() {
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(
                                     std::chrono::steady_clock::now().time_since_epoch())
                                     .count());
}

constexpr uint64_t kTileColBytes = kTileTexels * 4u;
constexpr uint64_t kYieldUs = 30000000; // FM slot taken by another writer: try again after 30 s

/** Tile rects grown and merged until at most max_rects; their order follows their first panel. */
void limit_rects(std::vector<TileRect>& rects, std::vector<std::vector<int>>& owner, size_t max_rects) {
    while (rects.size() > max_rects) {
        size_t ba = 0, bb = 1;
        int best = 1 << 30;
        for (size_t a = 0; a < rects.size(); ++a)
            for (size_t b = a + 1; b < rects.size(); ++b) {
                const int x0 = std::min(rects[a].tx0, rects[b].tx0), y0 = std::min(rects[a].ty0, rects[b].ty0);
                const int x1 = std::max(rects[a].tx0 + rects[a].tw, rects[b].tx0 + rects[b].tw);
                const int y1 = std::max(rects[a].ty0 + rects[a].th, rects[b].ty0 + rects[b].th);
                const int extra = (x1 - x0) * (y1 - y0) - rects[a].tiles() - rects[b].tiles();
                if (extra < best) best = extra, ba = a, bb = b;
            }
        const TileRect& A = rects[ba];
        const TileRect& B = rects[bb];
        const int x0 = std::min(A.tx0, B.tx0), y0 = std::min(A.ty0, B.ty0);
        const int x1 = std::max(A.tx0 + A.tw, B.tx0 + B.tw), y1 = std::max(A.ty0 + A.th, B.ty0 + B.th);
        rects[ba] = {x0, y0, x1 - x0, y1 - y0};
        owner[ba].insert(owner[ba].end(), owner[bb].begin(), owner[bb].end());
        std::sort(owner[ba].begin(), owner[ba].end());
        rects.erase(rects.begin() + static_cast<long>(bb));
        owner.erase(owner.begin() + static_cast<long>(bb));
        // a merged rect may now overlap a third one: merge those too
        std::vector<Panel> none;
        for (bool again = true; again;) {
            again = false;
            for (size_t a = 0; a < rects.size() && !again; ++a)
                for (size_t b = a + 1; b < rects.size() && !again; ++b) {
                    const TileRect& P = rects[a];
                    const TileRect& Q = rects[b];
                    if (P.tx0 < Q.tx0 + Q.tw && Q.tx0 < P.tx0 + P.tw && P.ty0 < Q.ty0 + Q.th && Q.ty0 < P.ty0 + P.th) {
                        const int u0 = std::min(P.tx0, Q.tx0), v0 = std::min(P.ty0, Q.ty0);
                        const int u1 = std::max(P.tx0 + P.tw, Q.tx0 + Q.tw), v1 = std::max(P.ty0 + P.th, Q.ty0 + Q.th);
                        rects[a] = {u0, v0, u1 - u0, v1 - v0};
                        owner[a].insert(owner[a].end(), owner[b].begin(), owner[b].end());
                        std::sort(owner[a].begin(), owner[a].end());
                        rects.erase(rects.begin() + static_cast<long>(b));
                        owner.erase(owner.begin() + static_cast<long>(b));
                        again = true;
                    }
                }
        }
    }
    // most important first: the rect holding the earliest panel
    std::vector<size_t> order(rects.size());
    for (size_t i = 0; i < order.size(); ++i) order[i] = i;
    std::sort(order.begin(), order.end(), [&](size_t a, size_t b) { return owner[a].front() < owner[b].front(); });
    std::vector<TileRect> r2;
    std::vector<std::vector<int>> o2;
    for (size_t i : order) {
        r2.push_back(rects[i]);
        o2.push_back(owner[i]);
    }
    rects.swap(r2);
    owner.swap(o2);
}

} // namespace

OverlayBridge::OverlayBridge(GameMem& mem, Kind prefer) : mem_(mem), prefer_(prefer) {}

std::string OverlayBridge::describe() const {
    char b[200];
    if (kind_ == kGs)
        std::snprintf(b, sizeof b, "GameSub layer at %#llx (%u tiles, buffers %#llx / %#llx)",
                      static_cast<unsigned long long>(block_), max_tiles_, static_cast<unsigned long long>(buf_va_[0]),
                      static_cast<unsigned long long>(buf_va_[1]));
    else if (kind_ == kFm)
        std::snprintf(b, sizeof b, "FM-radio slot at %#llx (4 x 8 tiles, buffers %#llx / %#llx)",
                      static_cast<unsigned long long>(block_), static_cast<unsigned long long>(buf_va_[0]),
                      static_cast<unsigned long long>(buf_va_[1]));
    else
        std::snprintf(b, sizeof b, "none");
    return b;
}

OverlayBridge::Kind OverlayBridge::attach(std::string& info) {
    kind_ = kNone;
    info.clear();
    waiting_ = refused_ = unsafe_ = false;
    if (prefer_ != kFm) {
        gs_bridge g{};
        const uint64_t at = GS_GAME_BASE + GS_BRIDGE_RVA;
        char b[200];
        if (!mem_.read(at, &g, sizeof g)) {
            info = "GameSub layer: game memory not readable";
        } else if (g.magic != GS_BRIDGE_MAGIC) {
            info = "GameSub layer: not set up (stock ps5-mvfg, or /data/gamesub was missing when the game started)";
        } else if (g.version != GS_BRIDGE_VERSION) {
            std::snprintf(b, sizeof b, "GameSub layer: version %u in ps5-mvfg, this payload speaks %u - update one of them",
                          g.version, GS_BRIDGE_VERSION);
            info = b;
        } else if (g.status != GS_READY) {
            // ask for the buffers, and keep the ask alive: ps5-mvfg drops a payload whose heartbeat stopped
            const uint32_t one = 1;
            const uint64_t beat = g.heartbeat + 1;
            mem_.write(at + offsetof(gs_bridge, want), &one, sizeof one);
            mem_.write(at + offsetof(gs_bridge, heartbeat), &beat, sizeof beat);
            waiting_ = true;
            refused_ = g.status == GS_REFUSED;
            free_kib_ = g.free_kib;
            if (refused_)
                std::snprintf(b, sizeof b, "GameSub layer: ps5-mvfg could not allocate memory for it when the game "
                              "started (%u KiB needed) - notifications this session",
                              static_cast<unsigned>(g.max_tiles * 2ull * (kTileColBytes + kTileTexels) / 1024u));
            else
                std::snprintf(b, sizeof b, "GameSub layer: asked ps5-mvfg for its pictures (given once frame "
                              "generation is on)");
            info = b;
        } else if (!g.buf_va[0] || !g.buf_va[1] || g.max_tiles < 1 || g.max_tiles > GS_MAX_TILES ||
                   g.col_bytes != static_cast<uint64_t>(g.max_tiles) * kTileColBytes) {
            std::snprintf(b, sizeof b, "GameSub layer: unexpected block (%u tiles, %llu col bytes)", g.max_tiles,
                          static_cast<unsigned long long>(g.col_bytes));
            info = b;
        } else {
            kind_ = kGs;
            block_ = at;
            buf_va_[0] = g.buf_va[0];
            buf_va_[1] = g.buf_va[1];
            max_tiles_ = g.max_tiles;
            col_bytes_ = g.col_bytes;
            seq_ = g.seq;
            beat_ = g.heartbeat;
            hdr_ = g.hdr != 0;
            if (g.active == 1) { // a picture of an earlier run of the payload: off until there is one of ours
                const uint32_t zero = 0;
                mem_.write(at + offsetof(gs_bridge, active), &zero, sizeof zero);
            }
        }
    }
    if (kind_ == kNone && prefer_ != kGs) {
        gs_fm_bridge f{};
        const uint64_t at = GS_GAME_BASE + GS_FM_BRIDGE_RVA;
        std::string why;
        if (!mem_.read(at, &f, sizeof f)) {
            why = "FM slot: game memory not readable";
        } else if (f.magic != GS_FM_BRIDGE_MAGIC) {
            why = "FM slot: not set up (/data/gta6-fm was missing when the game started)";
        } else if (!f.buf_va[0] || !f.buf_va[1] || f.buf_bytes < GS_FM_BUF_BYTES) {
            why = "FM slot: buffers missing";
        } else {
            kind_ = kFm;
            block_ = at;
            buf_va_[0] = f.buf_va[0];
            buf_va_[1] = f.buf_va[1];
            max_tiles_ = GS_FM_MAX_TW * GS_FM_MAX_TH;
            col_bytes_ = GS_FM_COL_BYTES;
            seq_ = f.fm_seq;
        }
        if (kind_ == kNone) info += (info.empty() ? "" : "; ") + why;
    }
    if (kind_ != kNone) {
        std::string why;
        if (!mem_.prepare_pixels(block_, buf_va_[0], buf_va_[1], why)) { // stability first: no layer, not a risky write
            info = std::string(kind_ == kGs ? "GameSub layer" : "FM slot") + ": its pictures can not be written "
                   "safely (" + why + ") - notifications";
            kind_ = kNone;
            unsafe_ = true;
        }
    }
    if (kind_ != kNone) {
        stage_col_.assign(static_cast<size_t>(max_tiles_) * kTileTexels, 0u);
        stage_alpha_.assign(static_cast<size_t>(max_tiles_) * kTileTexels, 0u);
        stage_hash_.assign(max_tiles_, 0);
        for (int b = 0; b < 2; ++b) {
            slot_hash_[b].assign(max_tiles_, 0); // unknown: written in full the first time
            hist_[b].clear();
        }
        cache_.clear();
        last_buf_ = 1;
        pending_ = false;
        shown_ = true; // switch it off on the first empty frame, whatever was there before
        yield_until_us_ = 0;
        info = describe();
    }
    return kind_;
}

bool OverlayBridge::write_px(int buf, uint64_t off, const void* src, size_t n) {
    const uint64_t extent = col_bytes_ + static_cast<uint64_t>(max_tiles_) * kTileTexels; // col, then alpha
    if (buf < 0 || buf > 1 || off > extent || n > extent - off) return false;
    return write(buf_va_[buf] + off, src, n, true);
}

bool OverlayBridge::write(uint64_t addr, const void* src, size_t n, bool pixels) {
    const uint64_t t0 = mono_us();
    const bool ok = pixels ? mem_.write_pixels(addr, src, n) : mem_.write(addr, src, n);
    const uint64_t dt = mono_us() - t0;
    st_.write_us += dt;
    st_.write_us_max = std::max(st_.write_us_max, dt);
    st_.writes++;
    st_.bytes_written += n;
    return ok;
}

OverlayBridge::Cached& OverlayBridge::build(const TileRect& r, const std::vector<Panel>& panels,
                                            const std::vector<int>& members, Format fmt) {
    uint64_t sig = hash_bytes(&r, sizeof r);
    const uint32_t f = fmt;
    sig = hash_bytes(&f, sizeof f, sig);
    for (int i : members) {
        const Panel& p = panels[static_cast<size_t>(i)];
        const uint64_t v[4] = {p.id, p.gen, static_cast<uint64_t>(p.x) & 0xFFFFFFFFu, static_cast<uint64_t>(p.y) & 0xFFFFFFFFu};
        sig = hash_bytes(v, sizeof v, sig);
    }
    for (Cached& c : cache_)
        if (c.sig == sig) return c;
    Cached c;
    c.sig = sig;
    c.r = r;
    const size_t texels = static_cast<size_t>(r.tiles()) * kTileTexels;
    c.col.resize(texels);
    c.alpha.resize(texels);
    build_rect(r, panels, members, c.col.data(), c.alpha.data(), scratch_);
    if (fmt != kSrgb) // in place: each texel is read before it is written
        to_display(c.col.data(), c.alpha.data(), texels, fmt == kHdr, c.col.data(), c.alpha.data());
    c.tile_hash.resize(static_cast<size_t>(r.tiles()));
    c.hash = sig;
    for (int t = 0; t < r.tiles(); ++t) {
        uint64_t h = hash_bytes(c.col.data() + static_cast<size_t>(t) * kTileTexels, kTileColBytes);
        h = hash_bytes(c.alpha.data() + static_cast<size_t>(t) * kTileTexels, kTileTexels, h);
        c.tile_hash[static_cast<size_t>(t)] = h | 1u; // never 0 (0 = unknown)
        c.hash = hash_bytes(&h, sizeof h, c.hash);
    }
    cache_.push_back(std::move(c));
    return cache_.back();
}

bool OverlayBridge::upload(int buf, const std::vector<std::pair<int, int>>& ranges, bool with_alpha) {
    std::vector<uint64_t>& held = slot_hash_[buf];
    for (const auto& rg : ranges) {
        int k = rg.first;
        const int end = rg.first + rg.second;
        while (k < end) {
            if (held[static_cast<size_t>(k)] == stage_hash_[static_cast<size_t>(k)]) {
                ++k;
                continue;
            }
            int e = k + 1;
            while (e < end && held[static_cast<size_t>(e)] != stage_hash_[static_cast<size_t>(e)]) ++e;
            const size_t n = static_cast<size_t>(e - k);
            if (!write_px(buf, static_cast<uint64_t>(k) * kTileColBytes,
                          stage_col_.data() + static_cast<size_t>(k) * kTileTexels, n * kTileColBytes) ||
                (with_alpha && !write_px(buf, col_bytes_ + static_cast<uint64_t>(k) * kTileTexels,
                                         stage_alpha_.data() + static_cast<size_t>(k) * kTileTexels, n * kTileTexels))) {
                std::fill(held.begin(), held.end(), 0); // unknown now
                return false;
            }
            for (int i = k; i < e; ++i) held[static_cast<size_t>(i)] = stage_hash_[static_cast<size_t>(i)];
            st_.tiles_written += n;
            k = e;
        }
    }
    return true;
}

bool OverlayBridge::heartbeat() {
    if (kind_ != kGs) return true;
    ++beat_;
    if (!write(block_ + offsetof(gs_bridge, heartbeat), &beat_, sizeof beat_)) return false;
    uint32_t hdr = 0; // the display switched SDR <-> HDR: what is on screen is in the old format (not drawn) - redo it
    if (!mem_.read(block_ + offsetof(gs_bridge, hdr), &hdr, sizeof hdr)) return false;
    if (shown_ && (hdr != 0) != hdr_) pending_ = true;
    return true;
}

bool OverlayBridge::hide() {
    if (kind_ == kNone) return true;
    if (!shown_) return true;
    const uint32_t zero = 0;
    const uint64_t off = kind_ == kGs ? offsetof(gs_bridge, active) : offsetof(gs_fm_bridge, fm_active);
    if (kind_ == kFm && yield_until_us_) {
        shown_ = false; // the slot is someone else's now: leave it alone
        return true;
    }
    if (!write(block_ + off, &zero, sizeof zero)) return false;
    shown_ = false;
    shown_panels_.clear();
    st_.hides++;
    return true;
}

bool OverlayBridge::present(const std::vector<Panel>& panels) {
    if (kind_ == kNone) return false;
    pending_ = false;
    bool any = false;
    for (const Panel& p : panels)
        if (p.img && !p.img->empty()) any = true;
    if (!any) return hide();
    const uint64_t t0 = mono_us();
    const bool ok = kind_ == kGs ? present_gs(panels) : present_fm(panels);
    (void)t0;
    return ok;
}

bool OverlayBridge::present_fm(const std::vector<Panel>& panels) {
    // someone else (GTA6-FM) drawing in the slot since our last picture: keep off it for a while
    uint64_t seq_now = 0;
    if (!mem_.read(block_ + offsetof(gs_fm_bridge, fm_seq), &seq_now, sizeof seq_now)) return false;
    const uint64_t now = mono_us();
    if (yield_until_us_) {
        if (now < yield_until_us_) return true;
        yield_until_us_ = 0;
        seq_ = seq_now;
        for (auto& h : slot_hash_) std::fill(h.begin(), h.end(), 0);
    } else if (st_.pictures && seq_now != seq_) {
        yield_until_us_ = now + kYieldUs;
        st_.conflicts++;
        return true;
    }
    // the compact column: one panel, cut to 4 x 8 tiles
    const Panel* p = nullptr;
    for (const Panel& q : panels)
        if (q.img && !q.img->empty()) {
            p = &q;
            break;
        }
    if (!p) return hide();
    std::vector<Panel> one{*p};
    std::vector<std::vector<int>> owner;
    std::vector<TileRect> rects = plan_rects(one, owner);
    if (rects.empty()) return hide();
    TileRect r = rects[0];
    r.tw = std::min(r.tw, static_cast<int>(GS_FM_MAX_TW));
    r.th = std::min(r.th, static_cast<int>(GS_FM_MAX_TH));
    const uint64_t tb = mono_us();
    Cached& c = build(r, one, owner[0], kSrgb);
    const int nt = r.tiles();
    std::memcpy(stage_col_.data(), c.col.data(), static_cast<size_t>(nt) * kTileTexels * 4u);
    std::memcpy(stage_alpha_.data(), c.alpha.data(), static_cast<size_t>(nt) * kTileTexels);
    std::copy(c.tile_hash.begin(), c.tile_hash.end(), stage_hash_.begin());
    st_.build_us += mono_us() - tb;
    // drop cached pictures that are not on screen
    const uint64_t keep = c.sig;
    cache_.erase(std::remove_if(cache_.begin(), cache_.end(), [&](const Cached& x) { return x.sig != keep; }),
                 cache_.end());

    const int buf = 1 - last_buf_;
    if (!upload(buf, {{0, nt}})) return false;
    gs_fm_bridge d{};
    d.fm_magic = GS_FM_LAYER_MAGIC;
    d.fm_tx0 = static_cast<uint32_t>(r.tx0);
    d.fm_ty0 = static_cast<uint32_t>(r.ty0);
    d.fm_tw = static_cast<uint32_t>(r.tw);
    d.fm_th = static_cast<uint32_t>(r.th);
    d.fm_col_va = buf_va_[buf];
    d.fm_alpha_va = buf_va_[buf] + GS_FM_COL_BYTES;
    d.fm_alpha = 1.0f;
    d.fm_hdr = 0;
    d.fm_active = 1;
    d.fm_menu_open = 0;
    const size_t body = offsetof(gs_fm_bridge, fm_seq) - offsetof(gs_fm_bridge, fm_magic);
    if (!write(block_ + offsetof(gs_fm_bridge, fm_magic), &d.fm_magic, body)) return false;
    const uint64_t next = seq_ + 1;
    if (!write(block_ + offsetof(gs_fm_bridge, fm_seq), &next, sizeof next)) return false;
    seq_ = next;
    last_buf_ = buf;
    shown_ = true;
    st_.pictures++;
    return true;
}

bool OverlayBridge::present_gs(const std::vector<Panel>& panels) {
    std::vector<std::vector<int>> owner;
    std::vector<TileRect> rects = plan_rects(panels, owner);
    limit_rects(rects, owner, GS_MAX_RECTS);
    // the tile budget, most important first: a rect that does not fit is left out, a smaller one after it may still
    // (ps5-mvfg short of memory offers as few as 48 tiles: a caption still fits)
    int need = 0;
    for (const TileRect& r : rects) need += r.tiles();
    st_.tiles_need_max = std::max<uint64_t>(st_.tiles_need_max, static_cast<uint64_t>(need));
    if (need > static_cast<int>(max_tiles_)) {
        int total = 0;
        size_t n = 0;
        for (size_t i = 0; i < rects.size(); ++i) {
            if (total + rects[i].tiles() > static_cast<int>(max_tiles_)) continue;
            total += rects[i].tiles();
            if (n != i) { // (a vector moved onto itself is left empty)
                rects[n] = rects[i];
                owner[n] = std::move(owner[i]);
            }
            ++n;
        }
        st_.dropped += rects.size() - n;
        rects.resize(n);
        owner.resize(n);
    }
    if (rects.empty()) return hide();
    std::vector<int> shown;
    for (const std::vector<int>& o : owner) shown.insert(shown.end(), o.begin(), o.end());
    std::sort(shown.begin(), shown.end());

    // ps5-mvfg's side of the block (gs_bridge.h): still ours, the display's format, and the handshake
    gs_bridge g{};
    if (!mem_.read(block_, &g, offsetof(gs_bridge, pic_magic))) return false;
    if (g.magic != GS_BRIDGE_MAGIC || g.status != GS_READY || g.buf_va[0] != buf_va_[0] || g.buf_va[1] != buf_va_[1])
        return false; // given back (or a new game): attach again
    const bool hdr = g.hdr != 0;
    if (hdr != hdr_) { // everything in the other format from now on: nothing cached or held is of use
        hdr_ = hdr;
        cache_.clear();
        for (auto& h : slot_hash_) std::fill(h.begin(), h.end(), 0);
        st_.format_switches++;
    }
    if (g.shown_seq != seq_) { // ps5-mvfg is not showing our last picture yet: its buffer may still be read
        pending_ = true;
        st_.waits++;
        return true;
    }
    const uint64_t next = seq_ + 1;
    const int buf = static_cast<int>(next & 1u);
    // Where each rect goes in the buffer: where the same rect (by its first panel) was in the last picture, when it
    // still fits, so a change in one region does not move - and re-copy - the others.
    const std::vector<Placed>& before = hist_[0];
    std::vector<Placed> now(rects.size());
    std::vector<bool> taken_prev(before.size(), false);
    for (size_t i = 0; i < rects.size(); ++i) {
        now[i].key = panels[static_cast<size_t>(owner[i].front())].id;
        now[i].r = rects[i];
        now[i].first = -1;
        for (size_t j = 0; j < before.size(); ++j)
            if (!taken_prev[j] && before[j].key == now[i].key && before[j].cap >= rects[i].tiles()) {
                now[i].first = before[j].first;
                now[i].cap = before[j].cap;
                taken_prev[j] = true;
                break;
            }
    }
    auto free_at = [&](int start, int len) {
        if (start + len > static_cast<int>(max_tiles_)) return false;
        for (const Placed& p : now)
            if (p.first >= 0 && start < p.first + p.cap && p.first < start + len) return false;
        return true;
    };
    bool packed = true;
    for (Placed& p : now) {
        if (p.first >= 0) continue;
        const int need = p.r.tiles();
        for (int cap : {need + need / 2, need}) {
            for (int st = 0; st + cap <= static_cast<int>(max_tiles_) && p.first < 0; ++st)
                if (free_at(st, cap)) p.first = st, p.cap = cap;
            if (p.first >= 0) break;
        }
        if (p.first < 0) packed = false;
    }
    if (!packed) { // fragmented: start over, one after the other
        int at = 0;
        for (Placed& p : now) p.first = at, p.cap = p.r.tiles(), at += p.cap;
    }

    const Format fmt = hdr ? kHdr : kSdr;
    const uint64_t tb = mono_us();
    std::vector<uint64_t> live;
    // The picture file (gs_bridge.h v4): a per-tile delta. slot_hash_[buf] is what buffer buf already holds, per tile
    // slot - the picture written into it two pictures back, which the handshake (shown_seq == seq - 1, monotonic)
    // guarantees ps5-mvfg has shown, so its bytes are still there. We carry only the tiles whose content differs;
    // ps5-mvfg keeps the rest in place. A periodic keyframe (odd interval: it falls on each buffer in turn) and
    // overlay_delta off both write every tile, re-establishing the baseline and bounding any drift. The payload never
    // writes the large buffers cross-process (that took the console down); only the block, below.
    constexpr uint64_t kGsKeyframe = 127;
    std::vector<uint64_t>& held = slot_hash_[static_cast<size_t>(buf)];
    if (held.size() != max_tiles_) held.assign(max_tiles_, 0);
    if (!delta_ || (gs_publishes_ % kGsKeyframe) == 0) std::fill(held.begin(), held.end(), 0);
    file_slots_.clear();
    file_col_.clear();
    file_alpha_.clear();
    for (size_t i = 0; i < rects.size(); ++i) {
        Cached& c = build(rects[i], panels, owner[i], fmt);
        live.push_back(c.sig);
        const int nt = rects[i].tiles();
        for (int t = 0; t < nt; ++t) {
            const int slot = now[i].first + t;
            const uint64_t h = c.tile_hash[static_cast<size_t>(t)];
            if (held[static_cast<size_t>(slot)] == h) continue; // unchanged in the buffer: ps5-mvfg keeps it in place
            held[static_cast<size_t>(slot)] = h;
            file_slots_.push_back(static_cast<uint16_t>(slot));
            const uint8_t* col = reinterpret_cast<const uint8_t*>(c.col.data() + static_cast<size_t>(t) * kTileTexels);
            file_col_.insert(file_col_.end(), col, col + kTileColBytes);
            if (hdr) {
                const uint8_t* a = c.alpha.data() + static_cast<size_t>(t) * kTileTexels;
                file_alpha_.insert(file_alpha_.end(), a, a + kTileTexels);
            }
        }
    }
    st_.build_us += mono_us() - tb;
    cache_.erase(std::remove_if(cache_.begin(), cache_.end(),
                                [&](const Cached& x) { return std::find(live.begin(), live.end(), x.sig) == live.end(); }),
                 cache_.end());

    const uint32_t ntiles = static_cast<uint32_t>(file_slots_.size());
    const uint64_t col_bytes = static_cast<uint64_t>(ntiles) * kTileColBytes;
    const uint64_t alpha_bytes = hdr ? static_cast<uint64_t>(ntiles) * kTileTexels : 0u;
    const size_t slot_bytes = (static_cast<size_t>(ntiles) * 2u + 7u) & ~static_cast<size_t>(7u); // 8-byte aligned
    pic_file_.resize(sizeof(gs_pic_file) + slot_bytes + col_bytes + alpha_bytes);
    auto* fh = reinterpret_cast<gs_pic_file*>(pic_file_.data());
    fh->magic = GS_PICFILE_MAGIC;
    fh->seq = next;
    fh->ntiles = ntiles;
    fh->pic_hdr = hdr ? 1u : 0u;
    fh->col_bytes = col_bytes;
    fh->alpha_bytes = alpha_bytes;
    uint8_t* p = pic_file_.data() + sizeof(gs_pic_file);
    if (ntiles) std::memcpy(p, file_slots_.data(), static_cast<size_t>(ntiles) * 2u);
    if (slot_bytes > static_cast<size_t>(ntiles) * 2u)
        std::memset(p + static_cast<size_t>(ntiles) * 2u, 0, slot_bytes - static_cast<size_t>(ntiles) * 2u);
    p += slot_bytes;
    if (col_bytes) std::memcpy(p, file_col_.data(), col_bytes);
    p += col_bytes;
    if (alpha_bytes) std::memcpy(p, file_alpha_.data(), alpha_bytes);

    const uint64_t tw = mono_us();
    // On any failure after held was updated, the fork did not get the file: invalidate so the next picture is full.
    if (!mem_.publish_picture(buf, pic_file_.data(), pic_file_.size())) { std::fill(held.begin(), held.end(), 0); return false; }
    const uint64_t dt = mono_us() - tw;
    st_.write_us += dt;
    st_.write_us_max = std::max(st_.write_us_max, dt);
    st_.writes++;
    st_.bytes_written += pic_file_.size();
    st_.tiles_written += static_cast<uint64_t>(ntiles);
    gs_bridge d{};
    d.pic_magic = GS_PIC_MAGIC;
    d.active = 1;
    d.buf = static_cast<uint32_t>(buf);
    d.nrects = static_cast<uint32_t>(rects.size());
    d.pic_hdr = hdr ? 1u : 0u;
    for (size_t i = 0; i < rects.size(); ++i) {
        gs_rect& r = d.rect[i];
        r.tx0 = static_cast<uint8_t>(rects[i].tx0);
        r.ty0 = static_cast<uint8_t>(rects[i].ty0);
        r.tw = static_cast<uint8_t>(rects[i].tw);
        r.th = static_cast<uint8_t>(rects[i].th);
        r.first = static_cast<uint16_t>(now[i].first);
    }
    const size_t body = offsetof(gs_bridge, want) - offsetof(gs_bridge, pic_magic);
    if (!write(block_ + offsetof(gs_bridge, pic_magic), &d.pic_magic, body)) { std::fill(held.begin(), held.end(), 0); return false; }
    if (!write(block_ + offsetof(gs_bridge, seq), &next, sizeof next)) { std::fill(held.begin(), held.end(), 0); return false; }
    seq_ = next;
    ++gs_publishes_;
    hist_[1] = std::move(hist_[0]);
    hist_[0] = std::move(now);
    last_buf_ = buf;
    shown_ = true;
    shown_panels_ = std::move(shown);
    st_.pictures++;
    return true;
}

} // namespace gamesub::hud
