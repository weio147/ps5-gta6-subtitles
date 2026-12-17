#include "display_format.hpp"

#include "display_tables.h"

#include <cmath>

namespace gamesub::hud {
namespace {

inline float clip01(float v) { return v < 0.f ? 0.f : v > 1.f ? 1.f : v; }

} // namespace

// ps5-mvfg's md_convert_fm (src_wide = false), statement for statement: an unpremultiply -> sRGB code -> linear ->
// BT.2020 -> PQ code, premultiplied again; a run of equal texels is converted once.
void to_display(const uint32_t* src, const uint8_t* src_a, size_t texels, bool hdr, uint32_t* col, uint8_t* alpha) {
    uint32_t last_key = 0, last_col = 0;
    uint8_t last_ka = 0;
    bool have_last = false;
    for (size_t i = 0; i < texels; i++) {
        const uint32_t a8 = src_a[i];
        if (!a8) {
            col[i] = 0;
            if (hdr) alpha[i] = 0;
            continue;
        }
        const uint32_t w = src[i];
        const uint32_t r = w & 0xffu, g = (w >> 8) & 0xffu, b = (w >> 16) & 0xffu;
        if (!hdr) {
            col[i] = (r > a8 ? a8 : r) | ((g > a8 ? a8 : g) << 8) | ((b > a8 ? a8 : b) << 16) | (a8 << 24);
            continue;
        }
        const uint32_t key = r | (g << 8) | (b << 16);
        if (have_last && key == last_key && static_cast<uint8_t>(a8) == last_ka) {
            col[i] = last_col;
            alpha[i] = static_cast<uint8_t>(a8);
            continue;
        }
        const uint32_t c8[3] = {r, g, b};
        float lin[3];
        for (int k = 0; k < 3; k++) {
            const uint32_t code = (c8[k] * 255u + a8 / 2u) / a8;
            lin[k] = kSrgbLin[code > 255u ? 255u : code];
        }
        const float l2020[3] = {0.6274f * lin[0] + 0.3293f * lin[1] + 0.0433f * lin[2],
                                0.0691f * lin[0] + 0.9195f * lin[1] + 0.0114f * lin[2],
                                0.0164f * lin[0] + 0.0880f * lin[1] + 0.8956f * lin[2]};
        uint32_t pq[3];
        for (int k = 0; k < 3; k++) {
            const int j = static_cast<int>(std::sqrt(clip01(l2020[k])) * 4095.f + 0.5f);
            pq[k] = static_cast<uint32_t>(kPq[j > 4095 ? 4095 : j]) * a8 / 255u;
        }
        col[i] = last_col = pq[0] | (pq[1] << 10) | (pq[2] << 20);
        alpha[i] = static_cast<uint8_t>(a8);
        last_key = key, last_ka = static_cast<uint8_t>(a8), have_last = true;
    }
}

} // namespace gamesub::hud
