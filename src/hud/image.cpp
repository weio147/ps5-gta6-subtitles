#include "image.hpp"

#include <cmath>

namespace gamesub::hud {

Rect rect_union(const Rect& a, const Rect& b) noexcept {
    if (a.empty()) return b;
    if (b.empty()) return a;
    const int x0 = std::min(a.x, b.x), y0 = std::min(a.y, b.y);
    const int x1 = std::max(a.right(), b.right()), y1 = std::max(a.bottom(), b.bottom());
    return {x0, y0, x1 - x0, y1 - y0};
}

Rect rect_intersect(const Rect& a, const Rect& b) noexcept {
    const int x0 = std::max(a.x, b.x), y0 = std::max(a.y, b.y);
    const int x1 = std::min(a.right(), b.right()), y1 = std::min(a.bottom(), b.bottom());
    if (x1 <= x0 || y1 <= y0) return {};
    return {x0, y0, x1 - x0, y1 - y0};
}

uint32_t premul(uint32_t argb, float opacity) noexcept {
    float a = static_cast<float>((argb >> 24) & 0xFFu) / 255.0f * std::clamp(opacity, 0.0f, 1.0f);
    const uint32_t A = static_cast<uint32_t>(a * 255.0f + 0.5f);
    const uint32_t r = static_cast<uint32_t>(static_cast<float>((argb >> 16) & 0xFFu) * a + 0.5f);
    const uint32_t g = static_cast<uint32_t>(static_cast<float>((argb >> 8) & 0xFFu) * a + 0.5f);
    const uint32_t b = static_cast<uint32_t>(static_cast<float>(argb & 0xFFu) * a + 0.5f);
    return r | (g << 8) | (b << 16) | (A << 24);
}

void fill_rect(Image& dst, Rect r, uint32_t c) {
    r = rect_intersect(r, {0, 0, dst.w, dst.h});
    if (r.empty() || !(c >> 24)) return;
    for (int y = r.y; y < r.bottom(); ++y) {
        uint32_t* d = dst.row(y) + r.x;
        for (int x = 0; x < r.w; ++x) d[x] = over(d[x], c);
    }
}

namespace {
inline uint32_t lerp_px(uint32_t a, uint32_t b, uint32_t t /*0..256*/) noexcept {
    uint32_t out = 0;
    for (int sh = 0; sh < 32; sh += 8) {
        const uint32_t ca = (a >> sh) & 0xFFu, cb = (b >> sh) & 0xFFu;
        out |= ((ca * (256u - t) + cb * t) >> 8) << sh;
    }
    return out;
}
} // namespace

void draw_image(Image& dst, const Image& src, float x, float y, float sx, float sy, float opacity) {
    if (src.empty() || dst.empty() || opacity <= 0.0f || sx <= 0.0f || sy <= 0.0f) return;
    const bool exact = sx == 1.0f && sy == 1.0f && x == std::floor(x) && y == std::floor(y);
    if (exact) {
        const int ix = static_cast<int>(x), iy = static_cast<int>(y);
        const Rect r = rect_intersect({ix, iy, src.w, src.h}, {0, 0, dst.w, dst.h});
        for (int yy = r.y; yy < r.bottom(); ++yy) {
            uint32_t* d = dst.row(yy);
            const uint32_t* s = src.row(yy - iy);
            for (int xx = r.x; xx < r.right(); ++xx) {
                const uint32_t p = s[xx - ix];
                if (p >> 24 || (p & 0xFFFFFFu)) d[xx] = over(d[xx], fade(p, opacity));
            }
        }
        return;
    }
    const float W = static_cast<float>(src.w) * sx, H = static_cast<float>(src.h) * sy;
    const Rect r = rect_intersect({static_cast<int>(std::floor(x)), static_cast<int>(std::floor(y)),
                                   static_cast<int>(std::ceil(W)) + 2, static_cast<int>(std::ceil(H)) + 2},
                                  {0, 0, dst.w, dst.h});
    const float ix = 1.0f / sx, iy = 1.0f / sy;
    for (int yy = r.y; yy < r.bottom(); ++yy) {
        const float v = (static_cast<float>(yy) + 0.5f - y) * iy - 0.5f;
        if (v < -1.0f || v > static_cast<float>(src.h)) continue;
        const int v0 = static_cast<int>(std::floor(v));
        const uint32_t tv = static_cast<uint32_t>((v - static_cast<float>(v0)) * 256.0f);
        uint32_t* d = dst.row(yy);
        for (int xx = r.x; xx < r.right(); ++xx) {
            const float u = (static_cast<float>(xx) + 0.5f - x) * ix - 0.5f;
            if (u < -1.0f || u > static_cast<float>(src.w)) continue;
            const int u0 = static_cast<int>(std::floor(u));
            const uint32_t tu = static_cast<uint32_t>((u - static_cast<float>(u0)) * 256.0f);
            auto at = [&](int px, int py) -> uint32_t {
                if (px < 0 || py < 0 || px >= src.w || py >= src.h) return 0u;
                return src.row(py)[px];
            };
            const uint32_t top = lerp_px(at(u0, v0), at(u0 + 1, v0), tu);
            const uint32_t bot = lerp_px(at(u0, v0 + 1), at(u0 + 1, v0 + 1), tu);
            const uint32_t p = lerp_px(top, bot, tv);
            if (p) d[xx] = over(d[xx], fade(p, opacity));
        }
    }
}

Rect ink_bounds(const Image& img) {
    int x0 = img.w, y0 = img.h, x1 = -1, y1 = -1;
    for (int y = 0; y < img.h; ++y) {
        const uint32_t* r = img.row(y);
        int first = -1, last = -1;
        for (int x = 0; x < img.w; ++x) {
            if (r[x] >> 24) {
                if (first < 0) first = x;
                last = x;
            }
        }
        if (first >= 0) {
            x0 = std::min(x0, first);
            x1 = std::max(x1, last);
            y0 = std::min(y0, y);
            y1 = y;
        }
    }
    if (x1 < 0) return {};
    return {x0, y0, x1 - x0 + 1, y1 - y0 + 1};
}

void unpremultiply_to(const Image& src, std::vector<uint8_t>& out) {
    out.resize(src.px.size() * 4u);
    for (size_t i = 0; i < src.px.size(); ++i) {
        const uint32_t p = src.px[i], a = p >> 24;
        uint8_t* o = &out[i * 4u];
        if (!a) {
            o[0] = o[1] = o[2] = o[3] = 0;
            continue;
        }
        for (int c = 0; c < 3; ++c) {
            const uint32_t v = (((p >> (8 * c)) & 0xFFu) * 255u + a / 2u) / a;
            o[c] = static_cast<uint8_t>(v > 255u ? 255u : v);
        }
        o[3] = static_cast<uint8_t>(a);
    }
}

} // namespace gamesub::hud
