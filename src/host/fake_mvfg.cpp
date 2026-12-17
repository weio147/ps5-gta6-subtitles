// PC test build: a simulated GTA6 + ps5-mvfg for the overlay. It sets up the FM slot and / or the GameSub layer the
// way ps5-mvfg does (blocks at their addresses; the layer's two picture buffers once the payload asks for them), and
// on every new picture composes what the TV would show: the tiles un-swizzled onto a test background, as PNG previews.
//
//   GAMESUB_FAKE_MVFG = gs | fm | both | none | gs-refuse   (default both: the payload should pick the GS layer;
//                       gs-refuse: the layer says it has no room, as the fork whose memory pool was too full)
//   GAMESUB_FAKE_TILES = 48..96: the tiles the layer offers (default 96; fewer: as the fork short of memory)
//   GAMESUB_FAKE_HDR = 1: the display is HDR (pictures in the PQ format; the previews then show them unconverted)
//   GAMESUB_PREVIEW_DIR = folder for frame PNGs (default: none written)
//   GAMESUB_PREVIEW_EVERY = write every n-th picture (default 1)
#ifdef GAMESUB_HOST
#include "overlay.hpp"

#include "gs_bridge.h"
#include "log.hpp"
#include "tiles.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <string>
#include <vector>

namespace gamesub {
namespace {

// ---- minimal PNG (stored deflate blocks; previews only)
uint32_t crc_table[256];
void crc_init() {
    for (uint32_t n = 0; n < 256; n++) {
        uint32_t c = n;
        for (int k = 0; k < 8; k++) c = (c & 1) ? 0xEDB88320u ^ (c >> 1) : c >> 1;
        crc_table[n] = c;
    }
}
uint32_t crc(const uint8_t* b, size_t n, uint32_t c = 0xFFFFFFFFu) {
    for (size_t i = 0; i < n; i++) c = crc_table[(c ^ b[i]) & 0xFF] ^ (c >> 8);
    return c;
}
void put32(std::vector<uint8_t>& v, uint32_t x) {
    v.push_back(static_cast<uint8_t>(x >> 24));
    v.push_back(static_cast<uint8_t>(x >> 16));
    v.push_back(static_cast<uint8_t>(x >> 8));
    v.push_back(static_cast<uint8_t>(x));
}
void chunk(std::vector<uint8_t>& out, const char* type, const std::vector<uint8_t>& data) {
    put32(out, static_cast<uint32_t>(data.size()));
    std::vector<uint8_t> td(type, type + 4);
    td.insert(td.end(), data.begin(), data.end());
    out.insert(out.end(), td.begin(), td.end());
    put32(out, crc(td.data(), td.size()) ^ 0xFFFFFFFFu);
}

} // namespace

bool write_png_rgb(const std::string& path, int w, int h, const std::vector<uint8_t>& rgb) {
    static bool inited = false;
    if (!inited) crc_init(), inited = true;
    std::vector<uint8_t> raw;
    raw.reserve(static_cast<size_t>(h) * (static_cast<size_t>(w) * 3 + 1));
    for (int y = 0; y < h; y++) {
        raw.push_back(0);
        raw.insert(raw.end(), rgb.begin() + static_cast<long>(static_cast<size_t>(y) * w * 3),
                   rgb.begin() + static_cast<long>(static_cast<size_t>(y + 1) * w * 3));
    }
    std::vector<uint8_t> z{0x78, 0x01};
    uint32_t a = 1, b = 0;
    for (uint8_t c : raw) a = (a + c) % 65521, b = (b + a) % 65521;
    for (size_t i = 0; i < raw.size(); i += 65535) {
        const size_t n = std::min<size_t>(65535, raw.size() - i);
        z.push_back(i + n >= raw.size() ? 1 : 0);
        z.push_back(static_cast<uint8_t>(n));
        z.push_back(static_cast<uint8_t>(n >> 8));
        z.push_back(static_cast<uint8_t>(~n));
        z.push_back(static_cast<uint8_t>(~n >> 8));
        z.insert(z.end(), raw.begin() + static_cast<long>(i), raw.begin() + static_cast<long>(i + n));
    }
    put32(z, (b << 16) | a);
    std::vector<uint8_t> out{0x89, 'P', 'N', 'G', '\r', '\n', 0x1A, '\n'};
    std::vector<uint8_t> ihdr;
    put32(ihdr, static_cast<uint32_t>(w));
    put32(ihdr, static_cast<uint32_t>(h));
    ihdr.insert(ihdr.end(), {8, 2, 0, 0, 0});
    chunk(out, "IHDR", ihdr);
    chunk(out, "IDAT", z);
    chunk(out, "IEND", {});
    FILE* f = std::fopen(path.c_str(), "wb");
    if (!f) return false;
    std::fwrite(out.data(), 1, out.size(), f);
    std::fclose(f);
    return true;
}

namespace {

class FakeGame : public hud::GameMem {
public:
    FakeGame() {
        const char* m = std::getenv("GAMESUB_FAKE_MVFG");
        mode_ = m ? m : "both";
        const char* d = std::getenv("GAMESUB_PREVIEW_DIR");
        dir_ = d ? d : "";
        const char* e = std::getenv("GAMESUB_PREVIEW_EVERY");
        every_ = e ? std::max(1, std::atoi(e)) : 1;
        if (mode_ == "fm" || mode_ == "both") {
            gs_fm_bridge f{};
            f.magic = GS_FM_BRIDGE_MAGIC;
            f.buf_va[0] = 0x2000000000ull;
            f.buf_va[1] = 0x2001000000ull;
            f.buf_bytes = GS_FM_BUF_BYTES;
            put(GS_GAME_BASE + GS_FM_BRIDGE_RVA, &f, sizeof f);
            for (uint64_t va : f.buf_va) regions_[va].assign(GS_FM_BUF_BYTES, 0xCD); // garbage, as on a console
        }
        if (mode_ == "gs" || mode_ == "both" || mode_ == "gs-refuse") {
            gs_bridge g{}; // the fork at bring-up: the block, no memory until the payload asks (gs_bridge.h)
            g.magic = GS_BRIDGE_MAGIC;
            g.version = GS_BRIDGE_VERSION;
            g.max_rects = GS_MAX_RECTS;
            const char* h = std::getenv("GAMESUB_FAKE_HDR");
            g.hdr = h && std::strcmp(h, "1") == 0 ? 1u : 0u;
            put(GS_GAME_BASE + GS_BRIDGE_RVA, &g, sizeof g);
        }
    }

    bool read(uint64_t addr, void* dst, size_t n) override {
        std::lock_guard<std::mutex> lk(mu_);
        uint8_t* p = at(addr, n);
        if (!p) return false;
        std::memcpy(dst, p, n);
        return true;
    }

    bool write(uint64_t addr, const void* src, size_t n) override {
        std::lock_guard<std::mutex> lk(mu_);
        uint8_t* p = at(addr, n);
        if (!p) return false;
        std::memcpy(p, src, n);
        if (addr == GS_GAME_BASE + GS_BRIDGE_RVA + offsetof(gs_bridge, want)) grant();
        // a new seq: what ps5-mvfg's menu thread would put on screen and the present thread blend
        if (addr == GS_GAME_BASE + GS_BRIDGE_RVA + offsetof(gs_bridge, seq) ||
            addr == GS_GAME_BASE + GS_FM_BRIDGE_RVA + offsetof(gs_fm_bridge, fm_seq))
            compose();
        if (addr == GS_GAME_BASE + GS_BRIDGE_RVA + offsetof(gs_bridge, active) ||
            addr == GS_GAME_BASE + GS_FM_BRIDGE_RVA + offsetof(gs_fm_bridge, fm_active)) {
            hides_++;
            compose();
        }
        return true;
    }

    // GS layer (version 3): the payload's picture file; the fork reads it into its own buffers. Here it is kept until
    // the seq write triggers compose(), which fills the buffer from it (load_pic_file), as the fork's gs_load_file does.
    bool publish_picture(int buf, const void* data, size_t n) override {
        if (buf < 0 || buf > 1) return false;
        std::lock_guard<std::mutex> lk(mu_);
        file_[buf].assign(static_cast<const uint8_t*>(data), static_cast<const uint8_t*>(data) + n);
        return true;
    }

private:
    // apply the picture file's changed tiles into buf_va[g.buf] (what the fork's gs_load_file does, v4 per-tile delta):
    // each carried tile goes to its named slot; tiles not carried keep their bytes (buf is never cleared).
    bool load_pic_file(const gs_bridge& g, uint8_t* buf) {
        const std::vector<uint8_t>& f = file_[g.buf & 1u];
        if (f.size() < sizeof(gs_pic_file)) return false;
        gs_pic_file h;
        std::memcpy(&h, f.data(), sizeof h);
        const uint32_t nt = h.ntiles;
        const uint64_t col_bytes = static_cast<uint64_t>(nt) * hud::kTileTexels * 4u;
        const uint64_t alpha_bytes = g.hdr ? static_cast<uint64_t>(nt) * hud::kTileTexels : 0u;
        const size_t slot_bytes = (static_cast<size_t>(nt) * 2u + 7u) & ~static_cast<size_t>(7u);
        if (h.magic != GS_PICFILE_MAGIC || h.seq != g.seq || h.pic_hdr != g.hdr || nt > tiles_ ||
            h.col_bytes != col_bytes || h.alpha_bytes != alpha_bytes ||
            f.size() != sizeof(gs_pic_file) + slot_bytes + col_bytes + alpha_bytes)
            return false;
        const uint8_t* slotp = f.data() + sizeof(gs_pic_file);
        const uint8_t* colp = slotp + slot_bytes;
        const uint8_t* alphap = colp + col_bytes;
        for (uint32_t i = 0; i < nt; i++) {
            uint16_t slot = 0;
            std::memcpy(&slot, slotp + static_cast<size_t>(i) * 2u, 2u);
            if (slot >= tiles_) return false;
            std::memcpy(buf + static_cast<size_t>(slot) * hud::kTileTexels * 4u,
                        colp + static_cast<size_t>(i) * hud::kTileTexels * 4u, hud::kTileTexels * 4u);
            if (g.hdr)
                std::memcpy(buf + g.col_bytes + static_cast<size_t>(slot) * hud::kTileTexels,
                            alphap + static_cast<size_t>(i) * hud::kTileTexels, hud::kTileTexels);
        }
        return true;
    }

    void put(uint64_t addr, const void* src, size_t n) {
        regions_[addr].assign(static_cast<const uint8_t*>(src), static_cast<const uint8_t*>(src) + n);
    }
    uint8_t* at(uint64_t addr, size_t n) {
        auto it = regions_.upper_bound(addr);
        if (it == regions_.begin()) return nullptr;
        --it;
        if (addr < it->first || addr + n > it->first + it->second.size()) return nullptr;
        return it->second.data() + (addr - it->first);
    }

    // the fork's answer to want: its two buffers (taken at bring-up; frame generation is on here), or no room
    void grant() {
        gs_bridge* g = reinterpret_cast<gs_bridge*>(at(GS_GAME_BASE + GS_BRIDGE_RVA, sizeof(gs_bridge)));
        if (!g || g->want != 1 || g->status == GS_READY) return;
        if (mode_ == "gs-refuse") {
            g->status = GS_REFUSED;
            g->free_kib = 18u * 1024u;
            g->max_tiles = 48; // what the fork would have taken at the least
            return;
        }
        if (const char* t = std::getenv("GAMESUB_FAKE_TILES")) {
            const int n = std::atoi(t);
            if (n >= 48 && n <= 96) tiles_ = static_cast<uint32_t>(n);
        }
        g->max_tiles = tiles_;
        g->col_bytes = static_cast<uint64_t>(tiles_) * hud::kTileTexels * 4u;
        g->buf_va[0] = 0x3000000000ull;
        g->buf_va[1] = 0x3002000000ull;
        for (uint64_t va : g->buf_va) regions_[va].assign(tiles_ * hud::kTileTexels * 5u, 0xCD);
        g->shown_seq = g->seq;
        g->status = GS_READY;
    }

    void compose() {
        pictures_++;
        std::vector<std::pair<hud::TileRect, std::pair<const uint32_t*, const uint8_t*>>> layers;
        // GS layer
        if (uint8_t* p = at(GS_GAME_BASE + GS_BRIDGE_RVA, sizeof(gs_bridge))) {
            gs_bridge g;
            std::memcpy(&g, p, sizeof g);
            if (g.status == GS_READY) reinterpret_cast<gs_bridge*>(p)->shown_seq = g.seq; // on screen (the fork's ack)
            if (g.status == GS_READY && g.pic_magic == GS_PIC_MAGIC && g.active == 1 && g.buf == (g.seq & 1u) &&
                g.nrects <= GS_MAX_RECTS) {
                if (g.pic_hdr != g.hdr) std::fprintf(stderr, "fake mvfg: picture in format %u, display %u\n", g.pic_hdr, g.hdr);
                uint8_t* buf = at(g.buf_va[g.buf], tiles_ * hud::kTileTexels * 5u);
                if (buf && !load_pic_file(g, buf)) buf = nullptr; // v3: fill from the payload's picture file first
                for (uint32_t i = 0; i < g.nrects && buf; i++) {
                    const gs_rect& r = g.rect[i];
                    if (r.first + r.tw * r.th > tiles_) {
                        std::fprintf(stderr, "fake mvfg: rect %u past the buffer\n", i);
                        continue;
                    }
                    const uint32_t* col = reinterpret_cast<const uint32_t*>(buf) + static_cast<size_t>(r.first) * hud::kTileTexels;
                    const uint8_t* alpha = buf + g.col_bytes + static_cast<size_t>(r.first) * hud::kTileTexels;
                    if (!g.hdr) { // SDR: the alpha is the col words' top byte; the preview wants it apart
                        const size_t n = static_cast<size_t>(r.tw) * r.th * hud::kTileTexels;
                        sdr_alpha_.emplace_back(n);
                        for (size_t t = 0; t < n; t++) sdr_alpha_.back()[t] = static_cast<uint8_t>(col[t] >> 24);
                        alpha = sdr_alpha_.back().data();
                    }
                    layers.push_back({{r.tx0, r.ty0, r.tw, r.th}, {col, alpha}});
                    rects_++;
                }
            }
        }
        if (uint8_t* p = at(GS_GAME_BASE + GS_FM_BRIDGE_RVA, sizeof(gs_fm_bridge))) {
            gs_fm_bridge f;
            std::memcpy(&f, p, sizeof f);
            if (f.fm_magic == GS_FM_LAYER_MAGIC && f.fm_active == 1 && f.fm_tw >= 1 && f.fm_tw <= 4 && f.fm_th >= 1 &&
                f.fm_th <= 8 && f.fm_alpha_va == f.fm_col_va + GS_FM_COL_BYTES) {
                uint8_t* buf = at(f.fm_col_va, GS_FM_BUF_BYTES);
                if (buf)
                    layers.push_back({{static_cast<int>(f.fm_tx0), static_cast<int>(f.fm_ty0), static_cast<int>(f.fm_tw),
                                       static_cast<int>(f.fm_th)},
                                      {reinterpret_cast<const uint32_t*>(buf), buf + GS_FM_COL_BYTES}});
            }
        }
        struct Clear { std::vector<std::vector<uint8_t>>& v; ~Clear() { v.clear(); } } clear{sdr_alpha_};
        if (dir_.empty() || (pictures_ % static_cast<uint64_t>(every_)) != 0) return;
        // the TV: a test background (bright sky to dark street), the layers blended over it, at 1/2 size
        const int W = hud::kScreenW / 2, H = hud::kScreenH / 2;
        hud::Image lin;
        std::vector<uint8_t> rgb(static_cast<size_t>(W) * H * 3);
        std::vector<float> keep(static_cast<size_t>(W) * H, 0.f), add(static_cast<size_t>(W) * H * 3, 0.f);
        for (auto& L : layers) {
            hud::unswizzle_rect(L.first, L.second.first, L.second.second, lin);
            const int ox = L.first.tx0 * hud::kTile, oy = L.first.ty0 * hud::kTile;
            for (int y = 0; y < lin.h; y++)
                for (int x = 0; x < lin.w; x++) {
                    const int sx = ox + x, sy = oy + y;
                    if (sx >= hud::kScreenW || sy >= hud::kScreenH) continue;
                    const uint32_t p = lin.row(y)[x];
                    const size_t i = static_cast<size_t>(sy / 2) * W + sx / 2;
                    keep[i] += .25f * static_cast<float>(p >> 24) / 255.f;
                    for (int c = 0; c < 3; c++) add[i * 3 + c] += .25f * static_cast<float>((p >> (8 * c)) & 0xFF);
                }
        }
        for (size_t i = 0; i < keep.size(); i++)
            for (int c = 0; c < 3; c++) {
                const float t = static_cast<float>(i / W) / H, u = static_cast<float>(i % W) / W;
                const float bg = c == 0 ? 210 - 170 * t + 20 * u : c == 1 ? 200 - 160 * t : 190 - 120 * t - 30 * u;
                const float v = bg * (1 - keep[i]) + add[i * 3 + c];
                rgb[i * 3 + c] = static_cast<uint8_t>(std::max(0.f, std::min(255.f, v)));
            }
        char name[64];
        std::snprintf(name, sizeof name, "/frame_%05llu.png", static_cast<unsigned long long>(pictures_));
        write_png_rgb(dir_ + name, W, H, rgb);
    }

    std::mutex mu_;
    std::map<uint64_t, std::vector<uint8_t>> regions_;
    std::string mode_, dir_;
    int every_ = 1;
    uint64_t pictures_ = 0, hides_ = 0, rects_ = 0;
    std::vector<std::vector<uint8_t>> sdr_alpha_;
    std::vector<uint8_t> file_[2]; // GS layer (version 4): the last picture file for each buffer
    static constexpr uint32_t kFakeTiles = 96; // as the fork with the room (gssub.inc GS_TILES)
    uint32_t tiles_ = kFakeTiles;
};

} // namespace

std::unique_ptr<hud::GameMem> open_game_memory(std::string& info) {
    const char* m = std::getenv("GAMESUB_FAKE_MVFG");
    if (m && std::strcmp(m, "none") == 0) {
        info = "no game running (simulated)";
        return nullptr;
    }
    info = "simulated game";
    return std::make_unique<FakeGame>();
}

} // namespace gamesub
#endif
