#include "tiles.hpp"

#include <algorithm>
#include <cstring>

namespace gamesub::hud {
namespace {

struct Swz {
    uint32_t dx[128], dy[128];
    Swz() {
        for (uint32_t i = 0; i < 128; i++) {
            dx[i] = ((i << 2) & 0x0Cu) ^ ((i << 5) & 0x380u) ^ ((i << 4) & 0x400u) ^ ((i << 6) & 0x800u) ^
                    ((i << 9) & 0xA000u);
            dy[i] = ((i << 4) & 0x70u) ^ ((i << 5) & 0xF00u) ^ ((i << 9) & 0x1000u) ^ ((i << 8) & 0x4000u);
        }
    }
};
const Swz& swz() {
    static const Swz s;
    return s;
}

bool overlap(const TileRect& a, const TileRect& b) {
    return a.tx0 < b.tx0 + b.tw && b.tx0 < a.tx0 + a.tw && a.ty0 < b.ty0 + b.th && b.ty0 < a.ty0 + a.th;
}

TileRect unite(const TileRect& a, const TileRect& b) {
    const int x0 = std::min(a.tx0, b.tx0), y0 = std::min(a.ty0, b.ty0);
    const int x1 = std::max(a.tx0 + a.tw, b.tx0 + b.tw), y1 = std::max(a.ty0 + a.th, b.ty0 + b.th);
    return {x0, y0, x1 - x0, y1 - y0};
}

} // namespace

uint32_t tile_index(uint32_t x, uint32_t y, uint32_t tw) noexcept {
    const Swz& s = swz();
    return ((y >> 7) * tw + (x >> 7)) * kTileTexels + ((s.dx[x & 127] ^ s.dy[y & 127]) >> 2);
}

std::vector<TileRect> plan_rects(const std::vector<Panel>& panels, std::vector<std::vector<int>>& owner) {
    std::vector<TileRect> rects;
    owner.clear();
    for (size_t i = 0; i < panels.size(); ++i) {
        const Panel& p = panels[i];
        if (!p.img || p.img->empty()) continue;
        Rect r = rect_intersect({p.x, p.y, p.img->w, p.img->h}, {0, 0, kScreenTilesX * kTile, kScreenTilesY * kTile});
        if (r.empty()) continue;
        const int tx0 = r.x / kTile, ty0 = r.y / kTile;
        const int tx1 = (r.right() + kTile - 1) / kTile, ty1 = (r.bottom() + kTile - 1) / kTile;
        rects.push_back({tx0, ty0, tx1 - tx0, ty1 - ty0});
        owner.push_back({static_cast<int>(i)});
    }
    for (bool merged = true; merged;) {
        merged = false;
        for (size_t a = 0; a < rects.size() && !merged; ++a)
            for (size_t b = a + 1; b < rects.size() && !merged; ++b)
                if (overlap(rects[a], rects[b])) {
                    rects[a] = unite(rects[a], rects[b]);
                    owner[a].insert(owner[a].end(), owner[b].begin(), owner[b].end());
                    rects.erase(rects.begin() + static_cast<long>(b));
                    owner.erase(owner.begin() + static_cast<long>(b));
                    merged = true;
                }
    }
    for (auto& o : owner) std::sort(o.begin(), o.end()); // draw in panel order
    return rects;
}

void build_rect(const TileRect& r, const std::vector<Panel>& panels, const std::vector<int>& members, uint32_t* col,
                uint8_t* alpha, Image& scratch) {
    const int W = r.tw * kTile, H = r.th * kTile;
    if (scratch.w != W || scratch.h != H)
        scratch.resize(W, H);
    else
        scratch.clear();
    const int ox = r.tx0 * kTile, oy = r.ty0 * kTile;
    for (int i : members) {
        const Panel& p = panels[static_cast<size_t>(i)];
        draw_image(scratch, *p.img, static_cast<float>(p.x - ox), static_cast<float>(p.y - oy));
    }
    const Swz& s = swz();
    for (int ty = 0; ty < r.th; ++ty)
        for (int tx = 0; tx < r.tw; ++tx) {
            const size_t base = static_cast<size_t>(ty * r.tw + tx) * kTileTexels;
            uint32_t* c = col + base;
            uint8_t* a = alpha + base;
            bool any = false;
            for (int y = 0; y < kTile && !any; ++y) {
                const uint32_t* row = scratch.row(ty * kTile + y) + tx * kTile;
                for (int x = 0; x < kTile; ++x)
                    if (row[x]) {
                        any = true;
                        break;
                    }
            }
            if (!any) {
                std::memset(c, 0, kTileTexels * 4u);
                std::memset(a, 0, kTileTexels);
                continue;
            }
            for (int y = 0; y < kTile; ++y) {
                const uint32_t* row = scratch.row(ty * kTile + y) + tx * kTile;
                const uint32_t dy = s.dy[y];
                for (int x = 0; x < kTile; ++x) {
                    const uint32_t k = (s.dx[x] ^ dy) >> 2;
                    const uint32_t px = row[x];
                    c[k] = px;
                    a[k] = static_cast<uint8_t>(px >> 24);
                }
            }
        }
}

uint64_t hash_bytes(const void* p, size_t n, uint64_t h) noexcept {
    // FNV-1a over 8-byte words (tiles are whole words), then the tail
    const auto* b = static_cast<const uint8_t*>(p);
    size_t i = 0;
    for (; i + 8 <= n; i += 8) {
        uint64_t w;
        std::memcpy(&w, b + i, 8);
        h = (h ^ w) * 1099511628211ull;
        h ^= h >> 29;
    }
    for (; i < n; ++i) h = (h ^ b[i]) * 1099511628211ull;
    return h;
}

void unswizzle_rect(const TileRect& r, const uint32_t* col, const uint8_t* alpha, Image& out) {
    out.resize(r.tw * kTile, r.th * kTile);
    for (int y = 0; y < out.h; ++y)
        for (int x = 0; x < out.w; ++x) {
            const uint32_t k = tile_index(static_cast<uint32_t>(x), static_cast<uint32_t>(y), static_cast<uint32_t>(r.tw));
            const uint32_t a = alpha[k];
            out.row(y)[x] = a ? ((col[k] & 0x00FFFFFFu) | (a << 24)) : 0u;
        }
}

} // namespace gamesub::hud
