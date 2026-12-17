#include "hud.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>

namespace gamesub::hud {
namespace {

constexpr uint32_t kIdDialogue = 1, kIdNpc = 2, kIdSongMeta = 3, kIdSongLines = 4, kIdPoliceRadio = 5,
                   kIdCompact = 10;

/** Veyra's police channel inks (PoliceChannelOverlay.qml): dispatcher, officer, air dispatch, military, air unit,
 *  anything else. */
uint32_t police_ink(int role) {
    switch (role) {
    case 1: return 0xFFE9E0C6u;
    case 2: return 0xFF91B6DFu;
    case 3: return 0xFF7FC7D0u;
    case 4: return 0xFFAFC49Bu;
    case 5: return 0xFF96CEDBu;
    default: return 0xFFBEC4CAu;
    }
}

constexpr float kCapW = 840;                         // caption footprint width (1080p units)
constexpr float kLyrW = 396, kLyrH = 420;            // lyric footprint
constexpr float kLyrPanelX = 18, kLyrPanelW = 360;   // side column
constexpr float kLyrViewY = 96, kLyrViewH = 420 - 114;
constexpr float kPastScale = .60f, kNextScale = .66f;

double mono_ms() {
    return static_cast<double>(std::chrono::duration_cast<std::chrono::microseconds>(
                                   std::chrono::steady_clock::now().time_since_epoch())
                                   .count()) /
           1000.0;
}

float clampf(float v, float lo, float hi) { return std::max(lo, std::min(hi, v)); }
float out_cubic(float t) {
    const float u = 1.0f - clampf(t, 0.0f, 1.0f);
    return 1.0f - u * u * u;
}

uint32_t source_color(int source) { return source == 2 ? 0xFFF7E6A5u : 0xFFF38DBDu; }
const char* source_prefix(int source) { return source == 2 ? "路人：" : source == 1 ? "播客：" : "电台："; }

/** Image of blocks stacked top to bottom, each aligned in a column `width` wide (0 left, 1 centre, 2 right).
 *  gap: pixels between blocks. Returns the column; y of each block's text top in tops (optional). */
struct Stack {
    struct Item {
        const TextBlock* tb;
        float gap_before;
        float opacity;
    };
    std::vector<Item> items;
};

Image stack_blocks(const Stack& s, int width, int align) {
    int h = 0, pad = 0;
    for (const auto& it : s.items) pad = std::max(pad, it.tb->pad);
    float y = 0;
    for (size_t i = 0; i < s.items.size(); ++i) {
        if (i) y += s.items[i].gap_before;
        y += s.items[i].tb->text_h;
    }
    h = static_cast<int>(std::ceil(y)) + 2 * pad;
    Image img;
    img.resize(width + 2 * pad, h);
    y = 0;
    for (size_t i = 0; i < s.items.size(); ++i) {
        const TextBlock& tb = *s.items[i].tb;
        if (i) y += s.items[i].gap_before;
        float x = static_cast<float>(pad - tb.pad);
        const float tw = tb.text_w;
        if (align == 1) x += (static_cast<float>(width) - tw) * 0.5f;
        if (align == 2) x += static_cast<float>(width) - tw;
        draw_image(img, tb.img, std::round(x), std::round(static_cast<float>(pad - tb.pad) + y), 1.0f, 1.0f,
                   s.items[i].opacity);
        y += tb.text_h;
    }
    return img;
}

/** Crop an image to its ink; moves (x, y) with it. */
void crop_to_ink(Image& img, int& x, int& y) {
    const Rect r = ink_bounds(img);
    if (r.empty()) {
        img.resize(0, 0);
        return;
    }
    if (r.x == 0 && r.y == 0 && r.w == img.w && r.h == img.h) return;
    Image out;
    out.resize(r.w, r.h);
    for (int yy = 0; yy < r.h; ++yy) std::copy_n(img.row(r.y + yy) + r.x, r.w, out.row(yy));
    img = std::move(out);
    x += r.x;
    y += r.y;
}

void rounded_rect(Image& dst, float x, float y, float w, float h, float rad, uint32_t fill, uint32_t stroke,
                  float stroke_w) {
    const int x0 = std::max(0, static_cast<int>(std::floor(x))), y0 = std::max(0, static_cast<int>(std::floor(y)));
    const int x1 = std::min(dst.w, static_cast<int>(std::ceil(x + w))), y1 = std::min(dst.h, static_cast<int>(std::ceil(y + h)));
    for (int py = y0; py < y1; ++py) {
        uint32_t* row = dst.row(py);
        for (int px = x0; px < x1; ++px) {
            // signed distance to the rounded box, from the pixel centre
            const float cx = static_cast<float>(px) + .5f - (x + w * .5f), cy = static_cast<float>(py) + .5f - (y + h * .5f);
            const float qx = std::fabs(cx) - (w * .5f - rad), qy = std::fabs(cy) - (h * .5f - rad);
            const float ox = std::max(qx, 0.0f), oy = std::max(qy, 0.0f);
            const float d = std::sqrt(ox * ox + oy * oy) + std::min(std::max(qx, qy), 0.0f) - rad;
            const float inside = clampf(.5f - d, 0, 1);
            if (inside <= 0) continue;
            uint32_t c = fade(fill, inside);
            if (stroke_w > 0 && (stroke >> 24)) {
                const float ring = clampf(.5f - std::fabs(d + stroke_w * .5f) + stroke_w * .5f, 0, 1) * inside;
                if (ring > 0) c = over(c, fade(stroke, ring));
            }
            row[px] = over(row[px], c);
        }
    }
}

} // namespace

Hud::Hud(FontSet& fonts, const HudConfig& cfg)
    : fonts_(fonts), cfg_(cfg), cfg_motion_(cfg.motion), cfg_veil_(cfg.veil) {
    dialogue_.id = kIdDialogue;
    npc_.id = kIdNpc;
    song_meta_.id = kIdSongMeta;
    song_lines_.id = kIdSongLines;
    police_radio_.id = kIdPoliceRadio;
    compact_.id = kIdCompact;
}

bool Hud::feed(const Feed& f) {
    std::lock_guard<std::mutex> lk(mu_);
    if (f == pending_) return false;
    pending_ = f;
    pending_dirty_ = true;
    return true;
}

void Hud::set_lean(bool lean) {
    if (lean == lean_) return;
    lean_ = lean;
    const bool motion = cfg_motion_ && !lean, veil = cfg_veil_ && !lean;
    if (motion == cfg_.motion && veil == cfg_.veil) return;
    cfg_.motion = motion;
    cfg_.veil = veil;
    set_compact(cfg_.compact); // everything drawn again the new way
}

void Hud::set_compact(bool compact) {
    cfg_.compact = compact;
    for (Region* r : {&dialogue_, &npc_, &song_meta_, &song_lines_, &police_radio_, &compact_}) {
        r->on = false;
        r->img.resize(0, 0);
    }
    rows_.clear();
    wheel_track_ = 0;
    wheel_moving_ = false;
    last_out_.clear();
    std::lock_guard<std::mutex> lk(mu_);
    cur_ = Feed{};
    pending_dirty_ = true;
}

std::string Hud::primary_text(const std::string& zh, const std::string& src) const {
    if (cfg_.display_mode == 1) return !src.empty() ? src : zh;
    return !zh.empty() ? zh : src;
}

double Hud::next_wake(double now) const {
    double w = 1.0;
    const double frame = 1.0 / std::max(1, cfg_.fps);
    if (wheel_moving_) w = std::min(w, frame);
    if (cur_.song.on && cfg_.motion && !cfg_.compact) w = std::min(w, std::max(0.0, eq_next_ - now));
    return w;
}

// ---------------------------------------------------------------------------------------------
// Dialogue / NPC captions (GameSubCaption.qml with a placement: 27 px, two lines, original below)

void Hud::render_caption(Region& r, const FeedCaption& c, float y_frac) {
    r.img.resize(0, 0);
    r.on = c.on;
    if (!c.on) return;
    const std::string body = primary_text(c.zh, c.src);
    if (body.empty()) {
        r.on = false;
        return;
    }
    const float s = cfg_.scale;
    const float px = fpx(std::array<float, 3>{24, 27, 32}[static_cast<size_t>(std::clamp(cfg_.size, 0, 2))]);
    TextStyle st;
    st.px = px;
    st.medium = true;
    st.width = kCapW * s;
    st.align = 1;
    st.max_lines = 2;
    st.outline = 2;
    st.outline_r = std::max(1.0f, 1.0f * s);
    st.strong_d = std::min(1.25f, px / s / 40.0f) * s;
    std::vector<Span> spans{{utf8_decode(source_prefix(c.source)), source_color(c.source)},
                            {utf8_decode(body.c_str()), 0xFFFAFAFAu}};
    TextBlock primary = render_text(fonts_, spans, st);
    TextBlock second;
    const bool bilingual = cfg_.display_mode == 2 && !c.zh.empty() && !c.src.empty() && c.zh != c.src;
    if (bilingual) {
        TextStyle s2 = st;
        s2.px = px * .8f;
        s2.max_lines = 1;
        s2.strong_d = std::min(1.25f, s2.px / s / 40.0f) * s;
        second = render_text(fonts_, {{utf8_decode(c.src.c_str()), 0xFFE5E5E5u}}, s2);
    }
    Stack stk;
    stk.items.push_back({&primary, 0, 1});
    if (!second.empty()) stk.items.push_back({&second, 3 * s, 1});
    r.img = stack_blocks(stk, static_cast<int>(kCapW * s), 1);
    const float box_x = (1920.f * .5f - kCapW * .5f) * s, box_y = y_frac * 1080.f * s;
    const int pad = std::max(primary.pad, second.pad);
    r.x = static_cast<int>(iround(box_x)) - pad;
    r.y = static_cast<int>(iround(box_y + 4 * s)) - pad;
    crop_to_ink(r.img, r.x, r.y);
    r.on = !r.img.empty();
}

// ---------------------------------------------------------------------------------------------
// Police channel captions (PoliceChannelOverlay.qml PoliceCaptionPlate: plate, channel rail, badge, two lines)

void Hud::render_police(Region& r) {
    r.img.resize(0, 0);
    const auto& lines = cur_.police.lines;
    r.on = !lines.empty();
    if (!r.on) return;
    const float s = cfg_.scale;
    const float min_w = 300 * s, max_w = 500 * s, pad_h = 12 * s, gap = 8 * s, spacing = 9 * s;
    struct Plate {
        TextBlock badge, zh, src;
        uint32_t ink;
        float w, h;
    };
    std::vector<Plate> plates;
    const size_t first = lines.size() > 3 ? lines.size() - 3 : 0;
    TextStyle meta;
    meta.px = 11 * s;
    meta.medium = true;
    meta.outline = 0;
    meta.max_lines = 1;
    meta.align = 0;
    meta.width = 200 * s;
    const float badge_reserve = (4 * 11 + 24) * s; // advance of 调度中心 + 24
    for (size_t i = first; i < lines.size(); ++i) {
        const FeedPoliceLine& L = lines[i];
        Plate p;
        p.ink = police_ink(L.speaker);
        p.badge = render_text(fonts_, {{utf8_decode(L.label.c_str()), p.ink}}, meta);
        TextStyle zh;
        zh.px = 16 * s;
        zh.medium = true;
        zh.outline = 0;
        zh.align = 0;
        zh.max_lines = 2;
        zh.width = max_w - 2 * pad_h - badge_reserve - spacing;
        const std::string body = primary_text(L.zh, L.src);
        p.zh = render_text(fonts_, {{utf8_decode(body.c_str()), 0xFFFFFFFFu}}, zh);
        if (cfg_.display_mode == 2 && !L.src.empty() && L.src != body) {
            TextStyle en = zh;
            en.px = 14 * s;
            en.latin_face = true;
            en.max_lines = 1;
            p.src = render_text(fonts_, {{utf8_decode(L.src.c_str()), 0xFFC4C4C4u}}, en);
        }
        const float text_w = std::max(p.zh.text_w, p.src.text_w);
        const float text_h = p.zh.text_h + (p.src.empty() ? 0 : 3 * s + p.src.text_h);
        p.w = clampf(2 * pad_h + badge_reserve + spacing + text_w, min_w, max_w);
        p.h = std::max(32 * s, text_h + 14 * s);
        plates.push_back(std::move(p));
    }
    float W = min_w, H = 0;
    for (const Plate& p : plates) {
        W = std::max(W, p.w);
        H += p.h;
    }
    H += gap * static_cast<float>(plates.size() - 1);
    r.img.resize(static_cast<int>(std::ceil(W)) + 2, static_cast<int>(std::ceil(H)) + 2);
    float y = 0;
    for (size_t i = 0; i < plates.size(); ++i) {
        // newest at the top (the panel hangs from the top of the screen)
        const Plate& p = plates[plates.size() - 1 - i];
        rounded_rect(r.img, 0, y, p.w, p.h, 2 * s, premul(0x99000000u | 0x0E0E0Eu), premul(0x38FFFFFFu), 1 * s);
        fill_rect(r.img, {0, static_cast<int>(y + 2 * s), static_cast<int>(3 * s), static_cast<int>(p.h - 4 * s)},
                  premul(p.ink, .72f));
        // badge: tinted box, ink border, label
        const float bw = p.badge.text_w + 8 * s + 16 * s, bh = p.badge.text_h + 6 * s;
        const float bx = pad_h + (badge_reserve - bw) * .5f, by = y + (p.h - bh) * .5f;
        rounded_rect(r.img, bx, by, bw, bh, 1 * s, premul(p.ink, .09f), premul(p.ink, .38f), 1 * s);
        // the speaker icon: three bars (the generic radio glyph)
        const uint32_t ic = premul(p.ink, .85f);
        const float ix = bx + 4 * s, iy = by + (bh - 12 * s) * .5f;
        fill_rect(r.img, {static_cast<int>(ix + 2 * s), static_cast<int>(iy + 6 * s), static_cast<int>(1.5f * s + .5f), static_cast<int>(5 * s)}, ic);
        fill_rect(r.img, {static_cast<int>(ix + 5 * s), static_cast<int>(iy + 1 * s), static_cast<int>(1.5f * s + .5f), static_cast<int>(10 * s)}, ic);
        fill_rect(r.img, {static_cast<int>(ix + 8 * s), static_cast<int>(iy + 4 * s), static_cast<int>(1.5f * s + .5f), static_cast<int>(7 * s)}, ic);
        draw_image(r.img, p.badge.img, std::round(bx + 4 * s + 16 * s - static_cast<float>(p.badge.pad)),
                   std::round(by + 3 * s - static_cast<float>(p.badge.pad)));
        const float tx = pad_h + badge_reserve + spacing;
        const float th = p.zh.text_h + (p.src.empty() ? 0 : 3 * s + p.src.text_h);
        float ty = y + (p.h - th) * .5f;
        draw_image(r.img, p.zh.img, std::round(tx - static_cast<float>(p.zh.pad)), std::round(ty - static_cast<float>(p.zh.pad)));
        if (!p.src.empty())
            draw_image(r.img, p.src.img, std::round(tx - static_cast<float>(p.src.pad)),
                       std::round(ty + p.zh.text_h + 3 * s - static_cast<float>(p.src.pad)));
        y += p.h + gap;
    }
    r.x = static_cast<int>(iround(cfg_.police_radio_x * 1920.f * s));
    r.y = static_cast<int>(iround(cfg_.police_radio_y * 1080.f * s));
}

// ---------------------------------------------------------------------------------------------
// Song: metadata (equalizer, title, station, divider) and the lyric wheel (RadioLyricsOverlay.qml, side column)

void Hud::render_song_meta(Region& r, double now) {
    (void)now;
    r.img.resize(0, 0);
    r.on = cur_.song.on && !lean_; // lean: the lyric line only (a title box without its line is no use)
    if (!r.on) return;
    const float s = cfg_.scale;
    const float main_px = std::array<float, 3>{26, 30, 34}[static_cast<size_t>(std::clamp(cfg_.size, 0, 2))];
    const float W = kLyrPanelW * s;
    const float eq_w = 21 * s, eq_h = main_px * .5f * s;
    const std::u32string title = utf8_decode(cur_.song.title.c_str());
    TextStyle ts;
    ts.px = main_px * .75f * s;
    ts.medium = true;
    ts.latin_face = !has_han(title);
    ts.width = W - eq_w - 12 * s;
    ts.align = 2;
    ts.max_lines = 2;
    ts.outline = 1;
    ts.outline_color = 0xFF141418;
    ts.outline_r = std::max(1.0f, 1.0f * s);
    TextBlock tb = render_text(fonts_, {{title, 0xFFE5E5E5u}}, ts);
    TextBlock sb;
    if (!cur_.song.station.empty()) {
        const std::u32string st = utf8_decode(cur_.song.station.c_str());
        TextStyle ss = ts;
        ss.px = main_px * .5625f * s;
        ss.medium = false;
        ss.latin_face = !has_han(st);
        ss.width = W;
        sb = render_text(fonts_, {{st, 0xFFC4C4C8u}}, ss);
    }
    const int pad = std::max(tb.pad, sb.pad) + 2;
    const float title_h = std::max(eq_h, tb.text_h);
    const float H = title_h + 3 * s + (sb.empty() ? 0 : sb.text_h + 3 * s) + 12 * s;
    r.img.resize(static_cast<int>(W) + 2 * pad, static_cast<int>(std::ceil(H)) + 2 * pad);
    const float ox = static_cast<float>(pad), oy = static_cast<float>(pad);
    // title, right aligned
    if (!tb.empty())
        draw_image(r.img, tb.img, std::round(ox + W - tb.text_w - static_cast<float>(tb.pad)),
                   std::round(oy - static_cast<float>(tb.pad)), 1, 1, .82f);
    // equalizer: four bars left of the title's first line
    {
        float asc = 0, desc = 0, gap = 0;
        fonts_.cjk.vmetrics(ts.px, asc, desc, gap);
        const float title_w = std::min(tb.text_w, ts.width);
        const float ex = ox + W - title_w - 12 * s - eq_w;
        const float ey = oy + std::max(0.0f, asc - eq_h * .9f);
        static const float levels[12] = {.25f, .6f, 1, .7f, .35f, .8f, .45f, .95f, .55f, .3f, .75f, .5f};
        const int phase = cfg_.motion ? eq_phase_ : 0;
        for (int i = 0; i < 4; ++i) {
            const float h = eq_h * levels[(phase + i * 3) % 12];
            const float bx = ex + static_cast<float>(i) * 6 * s;
            const float by = ey + eq_h - h;
            // border .75 px #99141418 around a #C4C4C8 bar, all at opacity .7
            rounded_rect(r.img, bx - .75f * s, by - .75f * s, 3 * s + 1.5f * s, h + 1.5f * s, 0, premul(0x99141418u, .7f), 0, 0);
            rounded_rect(r.img, bx, by, 3 * s, h, 0, premul(0xFFC4C4C8u, .7f), 0, 0);
        }
    }
    float y = oy + title_h + 3 * s;
    if (!sb.empty()) {
        draw_image(r.img, sb.img, std::round(ox + W - sb.text_w - static_cast<float>(sb.pad)),
                   std::round(y - static_cast<float>(sb.pad)), 1, 1, .65f);
        y += sb.text_h + 3 * s;
    }
    // divider: 96 x 1, right aligned, 6 px down
    fill_rect(r.img, {static_cast<int>(ox + W - 96 * s), static_cast<int>(y + 6 * s), static_cast<int>(96 * s),
                      std::max(1, static_cast<int>(s))},
              premul(0x2EFFFFFFu));
    r.x = static_cast<int>(iround((cfg_.lyrics_x * 1920.f + kLyrPanelX) * s)) - pad;
    r.y = static_cast<int>(iround((cfg_.lyrics_y * 1080.f + 12) * s)) - pad;
}

Hud::Row& Hud::row_for(const FeedCue& cue, bool current) {
    char num[24];
    std::snprintf(num, sizeof num, "%d", cue.index);
    const std::string key = std::string(num) + (current ? "|c|" : "|n|") + cue.zh + "|" + cue.src;
    auto it = rows_.find(key);
    if (it != rows_.end()) return it->second;
    if (rows_.size() > 24) rows_.clear(); // a song's worth of neighbours at most
    Row row;
    row.index = cue.index;
    row.current = current;
    row.zh = cue.zh;
    row.src = cue.src;
    const float s = cfg_.scale;
    const size_t sz = static_cast<size_t>(std::clamp(cfg_.size, 0, 2));
    const float main_px = std::array<float, 3>{26, 30, 34}[sz];
    const float en_px = std::array<float, 3>{22, 25, 28}[sz];
    const float en2_px = std::array<float, 3>{17, 20, 23}[sz];
    const std::string prim = primary_text(cue.zh, cue.src);
    const std::u32string p32 = utf8_decode(prim.c_str());
    const bool han = has_han(p32);
    TextStyle st;
    st.px = (han ? main_px : en_px) * s;
    st.latin_face = !han;
    st.width = (kLyrPanelW - 6) * s;
    st.align = 2;
    st.max_lines = current ? 3 : 1;
    st.outline = current ? 2 : 1;
    st.outline_r = std::max(1.0f, 1.0f * s);
    st.strong_d = std::min(1.25f, st.px / s / 40.0f) * s;
    row.primary = render_text(fonts_, {{p32, current ? 0xFFFAFAFAu : 0xFFE5E5E5u}}, st);
    const bool show_orig =
        cfg_.display_mode == 2 && !cue.src.empty() && !cue.zh.empty() && cue.src != cue.zh;
    if (show_orig) {
        const std::u32string o32 = utf8_decode(cue.src.c_str());
        const bool oh = has_han(o32);
        TextStyle so = st;
        so.px = (oh ? main_px : en2_px) * s;
        so.latin_face = !oh;
        so.italic = !oh;
        so.max_lines = current ? 2 : 1;
        so.strong_d = std::min(1.25f, so.px / s / 40.0f) * s;
        row.original = render_text(fonts_, {{o32, 0xFFE5E5E5u}}, so);
    }
    row.text_h = row.primary.text_h + (row.original.empty() ? 0 : row.original.text_h + 4 * s);
    return rows_.emplace(key, std::move(row)).first->second;
}

void Hud::render_song_lines(Region& r, double now) {
    r.img.resize(0, 0);
    const FeedSong& sg = cur_.song;
    r.on = sg.on && (sg.current >= 0 || sg.prev.index >= 0 || sg.next.index >= 0);
    if (!r.on) return;
    const float s = cfg_.scale;
    const float vw = kLyrPanelW * s, vh = kLyrViewH * s;
    const bool gap = sg.current < 0;
    const float target = !gap ? static_cast<float>(sg.current)
                         : sg.prev.index >= 0 ? static_cast<float>(sg.prev.index) + .5f
                                              : static_cast<float>(sg.next.index) - .5f;
    // the scroll clock (Behavior on scrollIndex: OutCubic, min(300, span*420) ms in the side column)
    if (sg.track != wheel_track_ || target < scroll_to_ || target - scroll_to_ > 1.0f || !cfg_.motion) {
        scroll_ = scroll_from_ = scroll_to_ = target;
        wheel_moving_ = false;
        wheel_track_ = sg.track;
    } else if (target != scroll_to_) {
        scroll_from_ = scroll_;
        scroll_to_ = target;
        scroll_t0_ = now;
        scroll_dur_ = sg.span > 0 ? std::min(0.300, sg.span * 0.420) : 0.300;
        wheel_moving_ = true;
    }
    if (wheel_moving_) {
        const float t = scroll_dur_ > 0 ? static_cast<float>((now - scroll_t0_) / scroll_dur_) : 1.0f;
        scroll_ = scroll_from_ + (scroll_to_ - scroll_from_) * out_cubic(t);
        if (t >= 1.0f) {
            scroll_ = scroll_to_;
            wheel_moving_ = false;
        }
    }
    const float shown = scroll_;

    struct Draw {
        Row* row;
        float center, scale, opacity;
    };
    std::vector<Draw> draws;
    auto fit_scale = [&](const Row& row, float wheel_scale) {
        return std::min(wheel_scale, (vh - 2) / (row.text_h + 8 * s));
    };
    auto wheel_scale = [&](float phase) {
        const float front = std::max(0.0f, 1 - std::fabs(phase));
        return 1 - (1 - kNextScale) * (1 - front) - (kNextScale - kPastScale) * std::min(1.0f, std::max(0.0f, -phase));
    };
    auto edge_mask = [&](float center, float radius, bool before) {
        const float edge = before ? center - radius : vh - center - radius;
        return clampf(edge / (14 * s), 0, 1);
    };
    if (!gap) {
        Row& cur = row_for(sg.cur, true);
        const float ph = static_cast<float>(sg.current) - shown;
        const float sc = fit_scale(cur, wheel_scale(ph));
        const float rad = (cur.text_h / 2 + 4 * s) * sc;
        const float center = std::min(vh - rad, vh / 2 + 56 * s * clampf(ph, 0, 1));
        const float front = std::max(0.0f, 1 - std::fabs(ph));
        draws.push_back({&cur, center, sc, .45f + .55f * front});
        const bool fits = cur.text_h <= vh - 10 * s;
        if (fits && sg.prev.index >= 0) {
            Row& pr = row_for(sg.prev, false);
            const float pp = static_cast<float>(sg.prev.index) - shown;
            const float psc = fit_scale(pr, wheel_scale(pp));
            const float prad = (pr.text_h / 2 + 4 * s) * psc;
            const float pc = center - (rad + 8 * s + prad);
            const float pf = std::max(0.0f, 1 - std::fabs(pp));
            const float outgoing = pf * (.25f + .75f * std::max(0.0f, 1 + 2 * pp));
            draws.push_back({&pr, pc, psc, edge_mask(pc, prad, true) * std::max(.26f, outgoing)});
        }
        if (fits && sg.next.index >= 0) {
            Row& nx = row_for(sg.next, false);
            const float np = static_cast<float>(sg.next.index) - shown;
            const float nsc = fit_scale(nx, wheel_scale(np));
            const float nrad = (nx.text_h / 2 + 4 * s) * nsc;
            const float nc = center + (rad + 8 * s + nrad);
            draws.push_back({&nx, nc, nsc, edge_mask(nc, nrad, false) * .45f * clampf(2 - np, 0, 1)});
        }
    } else {
        // between lines: the context rows only (the next at .45; the previous at .25 when it is alone)
        const bool both = sg.prev.index >= 0 && sg.next.index >= 0;
        if (sg.prev.index >= 0 && !both) {
            Row& pr = row_for(sg.prev, false);
            const float pp = target - shown - .65f;
            const float psc = fit_scale(pr, wheel_scale(pp));
            const float prad = (pr.text_h / 2 + 4 * s) * psc;
            const float pc = vh / 2 - 56 * s * std::min(1.0f, std::fabs(pp));
            draws.push_back({&pr, pc, psc, edge_mask(pc, prad, true) * .25f});
        }
        if (sg.next.index >= 0) {
            Row& nx = row_for(sg.next, false);
            const float np = target - shown + .65f;
            const float nsc = fit_scale(nx, wheel_scale(np));
            const float nrad = (nx.text_h / 2 + 4 * s) * nsc;
            const float nc = vh / 2 + 28 * s;
            draws.push_back({&nx, nc, nsc, edge_mask(nc, nrad, false) * .45f * .75f});
        }
    }

    // lean (ps5-mvfg short of memory): the one line that matters - the current one, or between lines the one shown -
    // in a band of its own height where it would be in the column, not the whole wheel (49 tiles at 4K: more than the
    // fewest ps5-mvfg gives)
    float view_h = vh, view_top = 0;
    if (lean_ && !draws.empty()) {
        Draw d = draws.front();
        const float h = std::ceil(d.row->text_h * d.scale + 8 * s);
        view_top = std::max(0.0f, std::round(d.center - h / 2));
        view_h = h;
        d.center = h / 2;
        draws.assign(1, d);
    }
    // a fixed frame (not cropped to the ink): the rect stays put while the wheel turns, so only the tiles the text
    // moves through are copied again
    int pad = static_cast<int>(4 * s);
    for (const Draw& d : draws) pad = std::max({pad, d.row->primary.pad, d.row->original.pad});
    pad = (pad + 7) & ~7;
    r.img.resize(static_cast<int>(vw) + 2 * pad, static_cast<int>(view_h) + 2 * pad);
    for (const Draw& d : draws) {
        if (d.opacity <= 0.003f) continue;
        Row& row = *d.row;
        // right-aligned rows scaled about their right edge and vertical centre
        const float right = static_cast<float>(pad) + vw - 3 * s;
        const float top = static_cast<float>(pad) + d.center - row.text_h * d.scale / 2;
        const auto place = [&](const TextBlock& tb, float y_in_row) {
            if (tb.empty()) return;
            const float x = right - (tb.text_w + static_cast<float>(tb.pad)) * d.scale;
            const float y = top + (y_in_row - static_cast<float>(tb.pad)) * d.scale;
            if (d.scale == 1.0f)
                draw_image(r.img, tb.img, std::round(x), std::round(y), 1, 1, d.opacity);
            else
                draw_image(r.img, tb.img, x, y, d.scale, d.scale, d.opacity);
        };
        place(row.primary, 0);
        place(row.original, row.primary.text_h + 4 * s);
    }
    r.x = static_cast<int>(iround((cfg_.lyrics_x * 1920.f + kLyrPanelX) * s)) - pad;
    r.y = static_cast<int>(iround((cfg_.lyrics_y * 1080.f + kLyrViewY) * s + view_top)) - pad;
    if (cfg_.veil) {
        // the contrast veil behind the column: dark toward the screen edge, feathered top and bottom
        Image v;
        const float lw = kLyrW * s, lh = kLyrH * s;
        v.resize(static_cast<int>(lw), static_cast<int>(lh));
        const float edge = std::min(.2f, 24 * s / lh);
        for (int y = 0; y < v.h; ++y) {
            const float fy = (static_cast<float>(y) + .5f) / lh;
            const float feather = fy < edge ? fy / edge : fy > 1 - edge ? (1 - fy) / edge : 1;
            for (int x = 0; x < v.w; ++x) {
                const float fx = (static_cast<float>(x) + .5f) / lw;
                const float a = fx < .35f ? .05f * fx / .35f : fx < .65f ? .05f + .08f * (fx - .35f) / .3f
                                                                         : .13f + .11f * (fx - .65f) / .35f;
                v.row(y)[x] = premul(0xFF000000u, a * feather);
            }
        }
        Image both;
        const int vx = static_cast<int>(iround(cfg_.lyrics_x * 1920.f * s)),
                  vy = static_cast<int>(iround(cfg_.lyrics_y * 1080.f * s));
        both.resize(v.w, v.h);
        draw_image(both, v, 0, 0);
        draw_image(both, r.img, static_cast<float>(r.x - vx), static_cast<float>(r.y - vy));
        r.img = std::move(both);
        r.x = vx;
        r.y = vy;
    }
}

// ---------------------------------------------------------------------------------------------
// Compact: everything in one column that fits ps5-mvfg's stock FM slot (512 x 1024 at 4K)

void Hud::render_compact(Region& r, double now) {
    (void)now;
    const float s = cfg_.scale;
    const int W = 4 * kTile, Hmax = 8 * kTile;
    const float inner = static_cast<float>(W) - 16 * s;
    struct Group {
        int prio; // higher stays longer
        std::vector<TextBlock> blocks;
        std::vector<float> gaps, opac;
        float height() const {
            float h = 0;
            for (size_t i = 0; i < blocks.size(); ++i) h += blocks[i].text_h + (i ? gaps[i] : 0);
            return h;
        }
    };
    std::vector<Group> groups;
    auto add = [](Group& g, TextBlock&& tb, float gap_before, float o) {
        if (tb.empty()) return;
        g.gaps.push_back(g.blocks.empty() ? 0 : gap_before);
        g.blocks.push_back(std::move(tb));
        g.opac.push_back(o);
    };
    TextStyle base;
    base.px = 24 * s;
    base.medium = true;
    base.width = inner;
    base.align = 2;
    base.max_lines = 3;
    base.outline = 2;
    base.outline_r = std::max(1.0f, 1.0f * s);
    base.strong_d = std::min(1.25f, 24.0f / 40.0f) * s;
    const FeedSong& sg = cur_.song;
    if (sg.on) {
        Group g;
        g.prio = 0;
        TextStyle t = base;
        t.px = 16 * s;
        t.max_lines = 1;
        t.outline = 1;
        t.outline_color = 0xFF141418;
        const std::u32string title = utf8_decode(("\u266A " + sg.title).c_str());
        t.latin_face = !has_han(title);
        add(g, render_text(fonts_, {{title, 0xFFE5E5E5u}}, t), 0, .82f);
        if (sg.current >= 0) {
            const std::string body = primary_text(sg.cur.zh, sg.cur.src);
            const std::u32string b32 = utf8_decode(body.c_str());
            TextStyle l = base;
            l.medium = false;
            l.latin_face = !has_han(b32);
            add(g, render_text(fonts_, {{b32, 0xFFFAFAFAu}}, l), 4 * s, 1);
            if (cfg_.display_mode == 2 && !sg.cur.src.empty() && sg.cur.src != body) {
                TextStyle o = base;
                o.medium = false;
                o.px = 18 * s;
                o.latin_face = true;
                o.italic = true;
                o.max_lines = 2;
                add(g, render_text(fonts_, {{utf8_decode(sg.cur.src.c_str()), 0xFFE5E5E5u}}, o), 2 * s, 1);
            }
        } else if (sg.next.index >= 0) {
            TextStyle l = base;
            l.medium = false;
            l.max_lines = 1;
            l.outline = 1;
            const std::u32string n32 = utf8_decode(primary_text(sg.next.zh, sg.next.src).c_str());
            l.latin_face = !has_han(n32);
            add(g, render_text(fonts_, {{n32, 0xFFE5E5E5u}}, l), 4 * s, .45f);
        }
        groups.push_back(std::move(g));
    }
    const FeedCaption* caps[] = {&cur_.dialogue, &cur_.npc};
    for (int ci = 0; ci < 2; ++ci) {
        const FeedCaption* c = caps[ci];
        if (!c->on) continue;
        const std::string body = primary_text(c->zh, c->src);
        if (body.empty()) continue;
        Group g;
        g.prio = ci == 1 ? 3 : 2;
        add(g, render_text(fonts_, {{utf8_decode(source_prefix(c->source)), source_color(c->source)},
                                    {utf8_decode(body.c_str()), 0xFFFAFAFAu}},
                           base),
            0, 1);
        if (cfg_.display_mode == 2 && !c->src.empty() && c->src != body) {
            TextStyle o = base;
            o.medium = false;
            o.px = 18 * s;
            o.max_lines = 2;
            add(g, render_text(fonts_, {{utf8_decode(c->src.c_str()), 0xFFE5E5E5u}}, o), 2 * s, 1);
        }
        groups.push_back(std::move(g));
    }
    for (const FeedPoliceLine& L : cur_.police.lines) {
        const std::string body = primary_text(L.zh, L.src);
        const uint32_t ink = police_ink(L.speaker);
        Group g;
        g.prio = 1;
        add(g, render_text(fonts_, {{utf8_decode((L.label + "：").c_str()), ink}, {utf8_decode(body.c_str()), 0xFFFAFAFAu}},
                           base),
            0, 1);
        groups.push_back(std::move(g));
    }
    // too tall for the slot: drop whole groups, least important first (the oldest police line before newer ones)
    const float gap = 14 * s;
    auto total = [&]() {
        float h = 0;
        for (size_t i = 0; i < groups.size(); ++i) h += groups[i].height() + (i ? gap : 0);
        return h + 8 * s;
    };
    while (!groups.empty() && total() > static_cast<float>(Hmax)) {
        size_t worst = 0;
        for (size_t i = 1; i < groups.size(); ++i)
            if (groups[i].prio < groups[worst].prio) worst = i;
        groups.erase(groups.begin() + static_cast<long>(worst));
    }
    r.img.resize(0, 0);
    r.on = !groups.empty();
    if (!r.on) return;
    Stack stk;
    for (const Group& g : groups)
        for (size_t i = 0; i < g.blocks.size(); ++i)
            stk.items.push_back({&g.blocks[i], i ? g.gaps[i] : (stk.items.empty() ? 0 : gap), g.opac[i]});
    Image col = stack_blocks(stk, static_cast<int>(inner), 2);
    const int pad = (col.w - static_cast<int>(inner)) / 2;
    const int h = std::min(Hmax, col.h);
    r.img.resize(W, h);
    // right aligned with an 8 px margin, from the slot's top
    draw_image(r.img, col, std::round(static_cast<float>(W) - 8 * s - inner - static_cast<float>(pad)), 0);
    r.x = cfg_.compact_tx * kTile;
    r.y = cfg_.compact_ty * kTile;
}

// ---------------------------------------------------------------------------------------------

bool Hud::frame(double now, std::vector<Panel>& out) {
    Feed f;
    bool fresh = false;
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (pending_dirty_) {
            f = pending_;
            pending_dirty_ = false;
            fresh = true;
        }
    }
    const double t0 = mono_ms();
    bool rendered = false;
    auto bump = [&](Region& r) {
        r.gen = ++gen_counter_;
        rendered = true;
    };
    bool song_lines = wheel_moving_;
    bool song_meta = false;
    if (fresh) {
        const Feed old = cur_;
        cur_ = f;
        if (cfg_.compact) {
            if (!(old == cur_)) {
                render_compact(compact_, now);
                bump(compact_);
            }
        } else {
            if (!(old.dialogue == cur_.dialogue)) {
                render_caption(dialogue_, cur_.dialogue, cfg_.dialogue_y);
                bump(dialogue_);
            }
            if (!(old.npc == cur_.npc)) {
                render_caption(npc_, cur_.npc, cfg_.npc_y);
                bump(npc_);
            }
            if (!(old.police == cur_.police)) {
                render_police(police_radio_);
                bump(police_radio_);
            }
            if (old.song.on != cur_.song.on || old.song.track != cur_.song.track || old.song.title != cur_.song.title ||
                old.song.station != cur_.song.station)
                song_meta = true;
            if (!(old.song == cur_.song)) song_lines = true;
        }
    }
    if (!cfg_.compact) {
        if (cur_.song.on && cfg_.motion && now >= eq_next_) {
            eq_phase_ = (eq_phase_ + 1) % 12;
            eq_next_ = now + 0.180;
            song_meta = true;
        }
        if (song_meta) {
            render_song_meta(song_meta_, now);
            bump(song_meta_);
        }
        if (song_lines) {
            render_song_lines(song_lines_, now);
            bump(song_lines_);
        }
    }
    if (rendered) {
        const double ms = mono_ms() - t0;
        stats_.renders++;
        stats_.render_ms += ms;
        stats_.render_ms_max = std::max(stats_.render_ms_max, ms);
    }
    stats_.frames++;

    out.clear();
    auto push = [&](const Region& r) {
        if (r.on && !r.img.empty()) out.push_back({r.x, r.y, &r.img, r.id, r.gen});
    };
    if (cfg_.compact) {
        push(compact_);
    } else {
        // order: what matters most first (ps5-mvfg's layer budget drops from the end)
        push(npc_);
        push(dialogue_);
        push(police_radio_);
        push(song_lines_);
        push(song_meta_);
    }
    std::vector<std::pair<uint32_t, uint64_t>> sig;
    for (const Panel& p : out) sig.emplace_back(p.id, p.gen);
    const bool changed = sig != last_out_;
    last_out_ = std::move(sig);
    return changed;
}

} // namespace gamesub::hud
