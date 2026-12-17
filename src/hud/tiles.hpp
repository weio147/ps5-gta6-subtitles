#pragma once
// The display buffers ps5-mvfg blends overlays into: 3840 x 2176, 30 x 17 tiles of 128 x 128 texels in the
// 64KB_R_X swizzle (the order GTA6-FM's gpu_overlay.c writes). Pictures go over as whole tiles: premultiplied
// RGBA8 words in tile order, then one alpha byte per texel in the same order.
#include "image.hpp"

#include <cstddef>
#include <cstdint>
#include <vector>

namespace gamesub::hud {

constexpr int kTile = 128;
constexpr uint32_t kTileTexels = 128u * 128u;
constexpr int kScreenTilesX = 30, kScreenTilesY = 17;
constexpr int kScreenW = 3840, kScreenH = 2160; // visible part of the 3840 x 2176 buffer

/** Something on screen: an image at device pixel (x, y). gen changes whenever the image does. */
struct Panel {
    int x = 0, y = 0;
    const Image* img = nullptr;
    uint32_t id = 0;
    uint64_t gen = 0;
};

struct TileRect {
    int tx0 = 0, ty0 = 0, tw = 0, th = 0;
    int tiles() const noexcept { return tw * th; }
    bool operator==(const TileRect& o) const noexcept {
        return tx0 == o.tx0 && ty0 == o.ty0 && tw == o.tw && th == o.th;
    }
};

/** Texel index of (x, y) in a picture tw tiles wide (tile order). */
uint32_t tile_index(uint32_t x, uint32_t y, uint32_t tw) noexcept;

/** Each panel's ink, rounded out to tiles; rects that touch the same tile merged until none do. Clipped to the
 *  screen. owner[i] lists, for rect i, the panels in it. */
std::vector<TileRect> plan_rects(const std::vector<Panel>& panels, std::vector<std::vector<int>>& owner);

/** The rect's picture: panels composed, then swizzled. col: r.tiles() * 16384 words, alpha the same in bytes. */
void build_rect(const TileRect& r, const std::vector<Panel>& panels, const std::vector<int>& members, uint32_t* col,
                uint8_t* alpha, Image& scratch);

uint64_t hash_bytes(const void* p, size_t n, uint64_t h = 1469598103934665603ull) noexcept;

/** Reverse of build_rect, for tests and the PC preview: tiles back into a linear image. */
void unswizzle_rect(const TileRect& r, const uint32_t* col, const uint8_t* alpha, Image& out);

} // namespace gamesub::hud
