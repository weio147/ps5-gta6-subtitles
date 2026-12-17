#pragma once
// Text blocks for the HUD, laid out and outlined the way Veyra's QML does it:
//  - wrap at CJK characters and Latin spaces, no line starting with closing punctuation,
//    ElideRight ("…") past the line limit;
//  - Text.Outline: an outline of the glyphs in the style colour (outline 1);
//  - CaptionText.strongOutline: that, plus four copies shifted left/right/up/down by
//    min(1.25, px/40) at 60% opacity (outline 2).
#include "font.hpp"
#include "image.hpp"

#include <string>
#include <vector>

namespace gamesub::hud {

struct Span {
    std::u32string text;
    uint32_t color = 0xFFFAFAFA; // 0xAARRGGBB, straight alpha
};

struct TextStyle {
    float px = 54.0f;           // em size in device pixels
    float width = 1000.0f;      // wrap width
    int align = 1;              // 0 left, 1 centre, 2 right
    int max_lines = 2;
    bool latin_face = false;    // Roboto Condensed for Latin text
    bool italic = false;
    bool medium = false;
    int outline = 2;            // 0 none, 1 Text.Outline, 2 strong outline
    uint32_t outline_color = 0xFF000000;
    float outline_r = 1.0f;     // Text.Outline width, device px
    float strong_d = 1.25f;     // shadow copy offset, device px
};

struct TextBlock {
    Image img;          // the text with its outline, `pad` pixels of margin on every side
    int pad = 0;
    float line_h = 0;   // line advance
    int lines = 0;
    float text_w = 0;   // widest line (no margin)
    float text_h = 0;   // lines * line_h (no margin): Qt's implicitHeight
    bool empty() const noexcept { return lines == 0; }
};

TextBlock render_text(FontSet& fonts, const std::vector<Span>& spans, const TextStyle& st);

/** Lines the text would take at this style (no rendering). */
int count_lines(FontSet& fonts, const std::u32string& text, const TextStyle& st);

} // namespace gamesub::hud
