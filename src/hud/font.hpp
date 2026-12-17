#pragma once
// Fonts for the HUD: stb_truetype over the files Veyra ships (Source Han Sans SC, Roboto Condensed;
// both SIL OFL), mapped read-only. Glyph coverage bitmaps are cached per size.
#include "mapped_file.hpp"

#include <cstdint>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

struct stbtt_fontinfo;

namespace gamesub::hud {

struct Glyph {
    int w = 0, h = 0, xoff = 0, yoff = 0; // bitmap size and offset from the pen (baseline)
    float advance = 0.0f;                 // pixels
    std::vector<uint8_t> cov;             // w*h coverage
};

class Font {
public:
    Font();
    ~Font();
    Font(const Font&) = delete;
    Font& operator=(const Font&) = delete;

    bool load(const std::string& path, std::string& err);
    bool ok() const noexcept { return ok_; }
    bool has(uint32_t cp) const;
    /** Ascent, descent (positive) and line gap at an em size of px. */
    void vmetrics(float px, float& ascent, float& descent, float& gap) const;
    float advance(uint32_t cp, float px) const;
    float kern(uint32_t a, uint32_t b, float px) const;
    const Glyph& glyph(uint32_t cp, float px);
    size_t cached() const noexcept { return cache_.size(); }

private:
    int index_of(uint32_t cp) const;
    MappedFile file_;
    std::unique_ptr<stbtt_fontinfo> info_;
    bool ok_ = false;
    mutable std::unordered_map<uint32_t, int> index_;
    std::unordered_map<uint64_t, Glyph> cache_;
};

/** The faces Veyra's HUD uses, with a fallback for codepoints a face lacks. */
struct FontSet {
    Font cjk;          // SourceHanSansSC-Regular: Chinese text and the dialogue band
    Font cjk_medium;   // SourceHanSansSC-Medium: song titles, police text
    Font latin;        // RobotoCondensed-Regular: English lyrics
    Font latin_italic; // RobotoCondensed-Italic: English lyric originals
    Font latin_medium; // RobotoCondensed-Medium: English song titles

    bool load(const std::string& dir, std::string& err);
    /** Face for cp: the preferred one when it has the glyph, else Source Han Sans. */
    Font& pick(uint32_t cp, bool latin_face, bool italic, bool medium);
};

/** UTF-8 -> codepoints (invalid bytes become U+FFFD). */
std::u32string utf8_decode(const char* s);
bool has_han(const std::u32string& s);

} // namespace gamesub::hud
