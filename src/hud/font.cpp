#include "font.hpp"
#include "image.hpp"

#include <cmath>
#include <cstdlib>
#include <cstring>

// stb_truetype (public domain, Sean Barrett). Only the rasterizer is used; the SDF helpers that
// need acos/fmod are compiled but dropped by the linker.
#define STB_TRUETYPE_IMPLEMENTATION
#define STBTT_STATIC
#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wunused-function"
#pragma clang diagnostic ignored "-Wsign-compare"
#pragma clang diagnostic ignored "-Wunused-parameter"
#pragma clang diagnostic ignored "-Wmissing-field-initializers"
#pragma clang diagnostic ignored "-Wimplicit-fallthrough"
#endif
#include "../../third_party/stb/stb_truetype.h"
#if defined(__clang__)
#pragma clang diagnostic pop
#endif

namespace gamesub::hud {

Font::Font() : info_(std::make_unique<stbtt_fontinfo>()) {}
Font::~Font() = default;

bool Font::load(const std::string& path, std::string& err) {
    ok_ = false;
    cache_.clear();
    index_.clear();
    if (!file_.open(path, err)) return false;
    const unsigned char* d = file_.data();
    const int off = stbtt_GetFontOffsetForIndex(d, 0);
    if (off < 0 || !stbtt_InitFont(info_.get(), d, off)) {
        err = "not a usable font: " + path;
        return false;
    }
    ok_ = true;
    return true;
}

int Font::index_of(uint32_t cp) const {
    auto it = index_.find(cp);
    if (it != index_.end()) return it->second;
    const int g = stbtt_FindGlyphIndex(info_.get(), static_cast<int>(cp));
    index_.emplace(cp, g);
    return g;
}

bool Font::has(uint32_t cp) const { return ok_ && (cp == ' ' || index_of(cp) > 0); }

void Font::vmetrics(float px, float& ascent, float& descent, float& gap) const {
    int a = 0, d = 0, g = 0;
    stbtt_GetFontVMetrics(info_.get(), &a, &d, &g);
    const float s = stbtt_ScaleForMappingEmToPixels(info_.get(), px);
    ascent = static_cast<float>(a) * s;
    descent = static_cast<float>(-d) * s;
    gap = static_cast<float>(g) * s;
}

float Font::advance(uint32_t cp, float px) const {
    int adv = 0, lsb = 0;
    stbtt_GetGlyphHMetrics(info_.get(), index_of(cp), &adv, &lsb);
    return static_cast<float>(adv) * stbtt_ScaleForMappingEmToPixels(info_.get(), px);
}

float Font::kern(uint32_t a, uint32_t b, float px) const {
    if (a < 0x20 || b < 0x20 || a > 0x2FF || b > 0x2FF) return 0.0f; // Latin pairs only
    const int k = stbtt_GetGlyphKernAdvance(info_.get(), index_of(a), index_of(b));
    return static_cast<float>(k) * stbtt_ScaleForMappingEmToPixels(info_.get(), px);
}

const Glyph& Font::glyph(uint32_t cp, float px) {
    const uint64_t key = (static_cast<uint64_t>(cp) << 20) | static_cast<uint64_t>(iround(px * 8.0f) & 0xFFFFF);
    auto it = cache_.find(key);
    if (it != cache_.end()) return it->second;
    if (cache_.size() > 6000) cache_.clear(); // bounded: a few MB at most
    Glyph g;
    const int gi = index_of(cp);
    const float s = stbtt_ScaleForMappingEmToPixels(info_.get(), px);
    int adv = 0, lsb = 0;
    stbtt_GetGlyphHMetrics(info_.get(), gi, &adv, &lsb);
    g.advance = static_cast<float>(adv) * s;
    int x0 = 0, y0 = 0, x1 = 0, y1 = 0;
    stbtt_GetGlyphBitmapBox(info_.get(), gi, s, s, &x0, &y0, &x1, &y1);
    g.w = x1 - x0;
    g.h = y1 - y0;
    g.xoff = x0;
    g.yoff = y0;
    if (g.w > 0 && g.h > 0) {
        g.cov.resize(static_cast<size_t>(g.w) * static_cast<size_t>(g.h));
        stbtt_MakeGlyphBitmap(info_.get(), g.cov.data(), g.w, g.h, g.w, s, s, gi);
    } else {
        g.w = g.h = 0;
    }
    return cache_.emplace(key, std::move(g)).first->second;
}

bool FontSet::load(const std::string& dir, std::string& err) {
    struct F {
        Font* f;
        const char* name;
        bool required;
    } files[] = {{&cjk, "SourceHanSansSC-Regular.otf", true},
                 {&cjk_medium, "SourceHanSansSC-Medium.otf", false},
                 {&latin, "RobotoCondensed-Regular.ttf", false},
                 {&latin_italic, "RobotoCondensed-Italic.ttf", false},
                 {&latin_medium, "RobotoCondensed-Medium.ttf", false}};
    for (const F& x : files) {
        std::string e;
        if (!x.f->load(dir + "/" + x.name, e) && x.required) {
            err = e;
            return false;
        }
    }
    return true;
}

Font& FontSet::pick(uint32_t cp, bool latin_face, bool italic, bool medium) {
    if (latin_face) {
        Font& l = italic ? latin_italic : medium ? latin_medium : latin;
        if (l.ok() && l.has(cp)) return l;
        if (latin.ok() && latin.has(cp)) return latin;
    }
    if (medium && cjk_medium.ok() && cjk_medium.has(cp)) return cjk_medium;
    return cjk;
}

std::u32string utf8_decode(const char* s) {
    std::u32string out;
    if (!s) return out;
    const auto* p = reinterpret_cast<const unsigned char*>(s);
    while (*p) {
        uint32_t c = *p;
        int n = 0;
        if (c < 0x80) {
            n = 0;
        } else if ((c & 0xE0) == 0xC0) {
            c &= 0x1F;
            n = 1;
        } else if ((c & 0xF0) == 0xE0) {
            c &= 0x0F;
            n = 2;
        } else if ((c & 0xF8) == 0xF0) {
            c &= 0x07;
            n = 3;
        } else {
            out.push_back(0xFFFD);
            ++p;
            continue;
        }
        ++p;
        bool bad = false;
        for (int i = 0; i < n; ++i) {
            if ((*p & 0xC0) != 0x80) {
                bad = true;
                break;
            }
            c = (c << 6) | (*p & 0x3F);
            ++p;
        }
        out.push_back(bad ? 0xFFFDu : c);
    }
    return out;
}

bool has_han(const std::u32string& s) {
    for (char32_t c : s)
        if ((c >= 0x3400 && c <= 0x9FFF) || (c >= 0xF900 && c <= 0xFAFF) || (c >= 0x20000 && c <= 0x323AF))
            return true;
    return false;
}

} // namespace gamesub::hud
