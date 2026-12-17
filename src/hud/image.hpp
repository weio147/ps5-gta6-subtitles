#pragma once
// Premultiplied RGBA8 images for the on-screen HUD. A pixel is a uint32 with R in the low byte
// (R | G<<8 | B<<16 | A<<24), the order ps5-mvfg's overlay bridge takes (RGBA8, fm_hdr 0).
// Colours are sRGB codes; blending happens on the codes, as Qt Quick does.
#include <algorithm>
#include <cstdint>
#include <vector>

namespace gamesub::hud {

struct Rect {
    int x = 0, y = 0, w = 0, h = 0;
    bool empty() const noexcept { return w <= 0 || h <= 0; }
    int right() const noexcept { return x + w; }
    int bottom() const noexcept { return y + h; }
};

Rect rect_union(const Rect& a, const Rect& b) noexcept;
Rect rect_intersect(const Rect& a, const Rect& b) noexcept;

struct Image {
    int w = 0, h = 0;
    std::vector<uint32_t> px;
    void resize(int W, int H) {
        w = std::max(0, W);
        h = std::max(0, H);
        px.assign(static_cast<size_t>(w) * static_cast<size_t>(h), 0u);
    }
    void clear() { std::fill(px.begin(), px.end(), 0u); }
    bool empty() const noexcept { return w <= 0 || h <= 0; }
    uint32_t* row(int y) noexcept { return px.data() + static_cast<size_t>(y) * static_cast<size_t>(w); }
    const uint32_t* row(int y) const noexcept { return px.data() + static_cast<size_t>(y) * static_cast<size_t>(w); }
};

/** Nearest integer (std::lround would import lroundf). */
inline int iround(float v) noexcept { return v >= 0.0f ? static_cast<int>(v + 0.5f) : -static_cast<int>(-v + 0.5f); }

/** 0xAARRGGBB (straight alpha, as written in QML) times opacity -> premultiplied pixel. */
uint32_t premul(uint32_t argb, float opacity = 1.0f) noexcept;

/** d = s over d (both premultiplied). */
inline uint32_t over(uint32_t d, uint32_t s) noexcept {
    const uint32_t sa = s >> 24;
    if (sa == 255u) return s;
    if (sa == 0u) return d;
    const uint32_t k = 255u - sa;
    uint32_t out = 0;
    for (int sh = 0; sh < 32; sh += 8) {
        const uint32_t dc = (d >> sh) & 0xFFu, sc = (s >> sh) & 0xFFu;
        uint32_t v = sc + (dc * k + 127u) / 255u;
        if (v > 255u) v = 255u;
        out |= v << sh;
    }
    return out;
}

/** Scale a premultiplied pixel by o (0..1). */
inline uint32_t fade(uint32_t p, float o) noexcept {
    if (o >= 1.0f) return p;
    if (o <= 0.0f) return 0u;
    const uint32_t k = static_cast<uint32_t>(o * 256.0f + 0.5f);
    uint32_t out = 0;
    for (int sh = 0; sh < 32; sh += 8) out |= ((((p >> sh) & 0xFFu) * k) >> 8) << sh;
    return out;
}

void fill_rect(Image& dst, Rect r, uint32_t premul_color);

/** Draw src with its top-left at (x, y), scaled by (sx, sy) about that corner, faded by opacity.
 *  Whole-pixel placement at scale 1 copies; anything else samples bilinearly. */
void draw_image(Image& dst, const Image& src, float x, float y, float sx = 1.0f, float sy = 1.0f,
                float opacity = 1.0f);

/** Smallest rectangle holding every pixel with alpha > 0 (empty when fully transparent). */
Rect ink_bounds(const Image& img);

/** Straight-alpha RGBA copy (for previews written by ffmpeg). */
void unpremultiply_to(const Image& src, std::vector<uint8_t>& rgba);

} // namespace gamesub::hud
