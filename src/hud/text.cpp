#include "text.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace gamesub::hud {
namespace {

struct Ch {
    char32_t cp;
    uint32_t color;
    Font* font;
    float adv;
};

bool is_cjk(char32_t c) {
    return (c >= 0x2E80 && c <= 0x9FFF) || (c >= 0xAC00 && c <= 0xD7AF) || (c >= 0xF900 && c <= 0xFAFF) ||
           (c >= 0xFE30 && c <= 0xFE4F) || (c >= 0xFF00 && c <= 0xFFEF) || (c >= 0x20000 && c <= 0x323AF) ||
           (c >= 0x3000 && c <= 0x303F);
}

bool no_line_start(char32_t c) {
    static const char32_t set[] = U"，。、；：！？）」』】》〉”’…·,.;:!?)]}%～—";
    for (const char32_t* p = set; *p; ++p)
        if (*p == c) return true;
    return false;
}

bool no_line_end(char32_t c) {
    static const char32_t set[] = U"（「『【《〈“‘([{";
    for (const char32_t* p = set; *p; ++p)
        if (*p == c) return true;
    return false;
}

bool can_break_before(const std::vector<Ch>& v, size_t i) {
    if (i == 0) return false;
    const char32_t a = v[i - 1].cp, b = v[i].cp;
    if (no_line_start(b) || no_line_end(a)) return false;
    if (a == U' ') return b != U' ';
    return is_cjk(a) || is_cjk(b);
}

struct Line {
    size_t a, b; // [a, b)
    float w;
    bool elided = false;
};

float span_width(const std::vector<Ch>& v, size_t a, size_t b) {
    while (b > a && v[b - 1].cp == U' ') --b; // trailing spaces do not count
    float w = 0;
    for (size_t i = a; i < b; ++i) w += v[i].adv;
    return w;
}

std::vector<Ch> shape(FontSet& fonts, const std::vector<Span>& spans, const TextStyle& st) {
    std::vector<Ch> v;
    for (const Span& s : spans)
        for (char32_t c : s.text) {
            if (c == U'\r' || c == U'\t') c = U' ';
            Font& f = fonts.pick(c, st.latin_face, st.italic, st.medium);
            v.push_back({c, s.color, &f, c == U'\n' ? 0.0f : f.advance(c, st.px)});
        }
    return v;
}

std::vector<Line> break_lines(const std::vector<Ch>& v, const TextStyle& st) {
    std::vector<Line> lines;
    size_t start = 0;
    float w = 0;
    size_t last_break = 0;
    auto push = [&](size_t a, size_t b) { lines.push_back({a, b, span_width(v, a, b)}); };
    for (size_t i = 0; i < v.size(); ++i) {
        if (v[i].cp == U'\n') {
            push(start, i);
            start = i + 1;
            w = 0;
            last_break = start;
            continue;
        }
        if (i > start && can_break_before(v, i)) last_break = i;
        if (i > start && w + v[i].adv > st.width && v[i].cp != U' ') {
            const size_t brk = last_break > start ? last_break : i;
            push(start, brk);
            start = brk;
            while (start < v.size() && v[start].cp == U' ') ++start;
            w = 0;
            for (size_t k = start; k < i; ++k) w += v[k].adv;
            last_break = start;
        }
        w += v[i].adv;
    }
    if (start < v.size() || lines.empty()) push(start, v.size());
    return lines;
}

/** Keep max_lines; the last kept line ends in "…" when text was cut. */
void elide(std::vector<Line>& lines, std::vector<Ch>& v, FontSet& fonts, const TextStyle& st) {
    if (st.max_lines <= 0 || static_cast<int>(lines.size()) <= st.max_lines) return;
    lines.resize(static_cast<size_t>(st.max_lines));
    Line& L = lines.back();
    Font& f = fonts.pick(U'…', st.latin_face, st.italic, st.medium);
    const float ew = f.advance(U'…', st.px);
    size_t b = L.b;
    while (b > L.a && span_width(v, L.a, b) + ew > st.width) --b;
    while (b > L.a && v[b - 1].cp == U' ') --b;
    // the ellipsis takes the colour of the text it replaces
    const uint32_t col = b < v.size() ? v[b].color : (L.b > 0 ? v[L.b - 1].color : 0xFFFAFAFA);
    v.insert(v.begin() + static_cast<long>(b), Ch{U'…', col, &f, ew});
    L.b = b + 1;
    L.w = span_width(v, L.a, L.b);
    L.elided = true;
}

/** Grey-level dilation by a disc of radius r (soft edge). */
void dilate(const std::vector<uint8_t>& in, std::vector<uint8_t>& out, int W, int H, float r) {
    out = in;
    if (r <= 0.0f) return;
    const int R = static_cast<int>(std::ceil(r));
    struct K {
        int dx, dy;
        uint32_t w; // 0..256
    };
    std::vector<K> ks;
    for (int dy = -R; dy <= R; ++dy)
        for (int dx = -R; dx <= R; ++dx) {
            if (!dx && !dy) continue;
            const float d = std::sqrt(static_cast<float>(dx * dx + dy * dy));
            const float w = std::clamp(r + 0.5f - d, 0.0f, 1.0f);
            if (w > 0.0f) ks.push_back({dx, dy, static_cast<uint32_t>(w * 256.0f + 0.5f)});
        }
    for (const K& k : ks) {
        for (int y = 0; y < H; ++y) {
            const int sy = y + k.dy;
            if (sy < 0 || sy >= H) continue;
            const uint8_t* s = &in[static_cast<size_t>(sy) * W];
            uint8_t* d = &out[static_cast<size_t>(y) * W];
            const int x0 = std::max(0, -k.dx), x1 = std::min(W, W - k.dx);
            for (int x = x0; x < x1; ++x) {
                const uint32_t v = (static_cast<uint32_t>(s[x + k.dx]) * k.w) >> 8;
                if (v > d[x]) d[x] = static_cast<uint8_t>(v);
            }
        }
    }
}

inline float sample(const std::vector<uint8_t>& m, int W, int H, float x, float y) {
    const int x0 = static_cast<int>(std::floor(x)), y0 = static_cast<int>(std::floor(y));
    const float fx = x - static_cast<float>(x0), fy = y - static_cast<float>(y0);
    auto at = [&](int px, int py) -> float {
        if (px < 0 || py < 0 || px >= W || py >= H) return 0.0f;
        return static_cast<float>(m[static_cast<size_t>(py) * W + px]);
    };
    const float a = at(x0, y0) * (1 - fx) + at(x0 + 1, y0) * fx;
    const float b = at(x0, y0 + 1) * (1 - fx) + at(x0 + 1, y0 + 1) * fx;
    return (a * (1 - fy) + b * fy) / 255.0f;
}

} // namespace

int count_lines(FontSet& fonts, const std::u32string& text, const TextStyle& st) {
    if (text.empty()) return 0;
    std::vector<Span> spans{{text, 0xFFFFFFFF}};
    const std::vector<Ch> v = shape(fonts, spans, st);
    return static_cast<int>(break_lines(v, st).size());
}

TextBlock render_text(FontSet& fonts, const std::vector<Span>& spans, const TextStyle& st) {
    TextBlock tb;
    std::vector<Ch> v = shape(fonts, spans, st);
    bool any = false;
    for (const Ch& c : v)
        if (c.cp != U' ' && c.cp != U'\n') any = true;
    if (!any) return tb;
    std::vector<Line> lines = break_lines(v, st);
    elide(lines, v, fonts, st);

    float asc = 0, desc = 0, gap = 0;
    Font& base = st.latin_face && !has_han(std::u32string(1, v.front().cp)) ? fonts.pick(U'a', true, st.italic, st.medium)
                                                                             : fonts.cjk;
    base.vmetrics(st.px, asc, desc, gap);
    tb.line_h = asc + desc;
    tb.lines = static_cast<int>(lines.size());
    for (const Line& L : lines) tb.text_w = std::max(tb.text_w, L.w);
    tb.text_h = tb.line_h * static_cast<float>(tb.lines);

    const float ring = st.outline >= 1 ? st.outline_r : 0.0f;
    const float shift = st.outline >= 2 ? st.strong_d : 0.0f;
    tb.pad = static_cast<int>(std::ceil(ring + shift)) + 2;
    const int W = static_cast<int>(std::ceil(tb.text_w)) + 2 * tb.pad;
    const int H = static_cast<int>(std::ceil(tb.text_h)) + 2 * tb.pad;
    std::vector<uint8_t> cov(static_cast<size_t>(W) * H, 0);
    Image col;
    col.resize(W, H);

    for (size_t li = 0; li < lines.size(); ++li) {
        const Line& L = lines[li];
        float x = static_cast<float>(tb.pad);
        if (st.align == 1) x += (tb.text_w - L.w) * 0.5f;
        if (st.align == 2) x += tb.text_w - L.w;
        const float base_y = static_cast<float>(tb.pad) + tb.line_h * static_cast<float>(li) + asc;
        char32_t prev = 0;
        for (size_t i = L.a; i < L.b; ++i) {
            const Ch& c = v[i];
            if (prev) x += c.font->kern(prev, c.cp, st.px);
            const Glyph& g = c.font->glyph(c.cp, st.px);
            const int gx = static_cast<int>(iround(x)) + g.xoff;
            const int gy = static_cast<int>(iround(base_y)) + g.yoff;
            const uint32_t pc = premul(c.color);
            for (int yy = 0; yy < g.h; ++yy) {
                const int dy = gy + yy;
                if (dy < 0 || dy >= H) continue;
                const uint8_t* src = &g.cov[static_cast<size_t>(yy) * g.w];
                uint8_t* dm = &cov[static_cast<size_t>(dy) * W];
                uint32_t* dc = col.row(dy);
                for (int xx = 0; xx < g.w; ++xx) {
                    const int dx = gx + xx;
                    const uint8_t a = src[xx];
                    if (!a || dx < 0 || dx >= W) continue;
                    if (a > dm[dx]) dm[dx] = a;
                    dc[dx] = over(dc[dx], fade(pc, static_cast<float>(a) / 255.0f));
                }
            }
            x += c.adv;
            prev = c.cp;
        }
    }

    tb.img.resize(W, H);
    if (st.outline <= 0) {
        tb.img = std::move(col);
        return tb;
    }
    std::vector<uint8_t> ring_m;
    dilate(cov, ring_m, W, H, st.outline_r);
    const uint32_t oc = st.outline_color & 0x00FFFFFFu;
    for (int y = 0; y < H; ++y) {
        uint32_t* d = tb.img.row(y);
        const uint32_t* c = col.row(y);
        for (int x = 0; x < W; ++x) {
            float sh = 0.0f;
            if (st.outline >= 2) {
                float keep = 1.0f;
                const float fx = static_cast<float>(x), fy = static_cast<float>(y);
                keep *= 1.0f - 0.6f * sample(ring_m, W, H, fx + shift, fy);
                keep *= 1.0f - 0.6f * sample(ring_m, W, H, fx - shift, fy);
                keep *= 1.0f - 0.6f * sample(ring_m, W, H, fx, fy + shift);
                keep *= 1.0f - 0.6f * sample(ring_m, W, H, fx, fy - shift);
                sh = 1.0f - keep;
            }
            const float o = static_cast<float>(ring_m[static_cast<size_t>(y) * W + x]) / 255.0f;
            uint32_t p = 0;
            if (sh > 0.0f) p = premul(0xFF000000u | oc, sh);
            if (o > 0.0f) p = over(p, premul(0xFF000000u | oc, o));
            d[x] = over(p, c[x]);
        }
    }
    return tb;
}

} // namespace gamesub::hud
