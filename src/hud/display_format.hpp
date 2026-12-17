#pragma once
// Pictures in ps5-mvfg's display format, made here so ps5-mvfg blends them as they are (gs_bridge.h, version 2) and the
// game does no conversion: the same arithmetic as ps5-mvfg's md_convert / md_convert_fm (menu_draw.h).
#include <cstddef>
#include <cstdint>

namespace gamesub::hud {

/** Premultiplied 8-bit sRGB RGBA words (R in the low byte; the alpha byte separate in src_a) -> the display format:
 *  SDR: RGBA8 premultiplied, the alpha in the top byte (alpha is not written);
 *  HDR: PQ BT.2020 10:10:10 premultiplied in col, the alpha in its own byte. Same texel order in and out. */
void to_display(const uint32_t* src, const uint8_t* src_a, size_t texels, bool hdr, uint32_t* col, uint8_t* alpha);

} // namespace gamesub::hud
