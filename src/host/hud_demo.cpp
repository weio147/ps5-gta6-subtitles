// PC tool: renders the on-TV HUD from a scripted timeline (no audio, no engine) to check the look against Veyra's
// previews and the animations frame by frame. Also pushes every frame through the real bridge code into the
// simulated ps5-mvfg, so the tile path is exercised the same way.
//
//   hud-demo.exe <fonts dir> <out dir>
#ifdef GAMESUB_HOST
#include "bridge.hpp"
#include "display_format.hpp"
#include "hud.hpp"
#include "gs_bridge.h"
#include "overlay.hpp"

#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

namespace gamesub {
bool write_png_rgb(const std::string& path, int w, int h, const std::vector<uint8_t>& rgb);
}

using namespace gamesub;
using namespace gamesub::hud;

namespace {

/** The panels over a test background; the area (x, y, w, h) of the 4K screen, divided by `down`. */
void dump(const std::vector<Panel>& panels, const std::string& path, int x0, int y0, int w, int h, int down) {
    const int W = w / down, H = h / down;
    std::vector<uint8_t> rgb(static_cast<size_t>(W) * H * 3);
    Image screen;
    screen.resize(w, h);
    for (const Panel& p : panels) draw_image(screen, *p.img, static_cast<float>(p.x - x0), static_cast<float>(p.y - y0));
    for (int y = 0; y < H; ++y)
        for (int x = 0; x < W; ++x) {
            float acc[3] = {0, 0, 0};
            for (int dy = 0; dy < down; ++dy)
                for (int dx = 0; dx < down; ++dx) {
                    const int sx = x * down + dx, sy = y * down + dy;
                    const float t = static_cast<float>(y0 + sy) / kScreenH, u = static_cast<float>(x0 + sx) / kScreenW;
                    const float bg[3] = {210 - 170 * t + 20 * u, 200 - 160 * t, 190 - 120 * t - 30 * u};
                    const uint32_t px = screen.row(sy)[sx];
                    const float a = static_cast<float>(px >> 24) / 255.f;
                    for (int c = 0; c < 3; ++c) acc[c] += bg[c] * (1 - a) + static_cast<float>((px >> (8 * c)) & 0xFF);
                }
            for (int c = 0; c < 3; ++c) {
                const float v = acc[c] / static_cast<float>(down * down);
                rgb[(static_cast<size_t>(y) * W + x) * 3 + c] = static_cast<uint8_t>(v < 0 ? 0 : v > 255 ? 255 : v);
            }
        }
    write_png_rgb(path, W, H, rgb);
}

/** What the game's buffers now show (read back through GameMem, as ps5-mvfg would) against the panels drawn
 *  directly. Returns the number of texels that differ. */
long verify(GameMem& mem, OverlayBridge::Kind kind, const std::vector<Panel>& panels) {
    std::vector<std::pair<TileRect, int>> rects;
    uint64_t buf_va = 0, col_bytes = 0;
    bool sdr = false, hdr = false; // the GS layer: SDR keeps the alpha in the col words' top byte; HDR is PQ
    if (kind == OverlayBridge::kGs) {
        gs_bridge g{};
        mem.read(GS_GAME_BASE + GS_BRIDGE_RVA, &g, sizeof g);
        if (g.active != 1) return panels.empty() ? 0 : -1;
        buf_va = g.buf_va[g.buf];
        col_bytes = g.col_bytes;
        sdr = g.hdr == 0;
        hdr = !sdr;
        for (uint32_t i = 0; i < g.nrects; ++i)
            rects.push_back({{g.rect[i].tx0, g.rect[i].ty0, g.rect[i].tw, g.rect[i].th}, g.rect[i].first});
    } else {
        gs_fm_bridge f{};
        mem.read(GS_GAME_BASE + GS_FM_BRIDGE_RVA, &f, sizeof f);
        if (f.fm_active != 1) return panels.empty() ? 0 : -1;
        buf_va = f.fm_col_va;
        col_bytes = GS_FM_COL_BYTES;
        rects.push_back({{static_cast<int>(f.fm_tx0), static_cast<int>(f.fm_ty0), static_cast<int>(f.fm_tw), static_cast<int>(f.fm_th)}, 0});
    }
    Image direct;
    direct.resize(kScreenTilesX * kTile, kScreenTilesY * kTile);
    for (const Panel& p : panels) draw_image(direct, *p.img, static_cast<float>(p.x), static_cast<float>(p.y));
    long bad = 0;
    Image lin;
    for (const auto& rf : rects) {
        const TileRect& r = rf.first;
        const size_t n = static_cast<size_t>(r.tiles()) * kTileTexels;
        std::vector<uint32_t> col(n);
        std::vector<uint8_t> alpha(n);
        mem.read(buf_va + static_cast<uint64_t>(rf.second) * kTileTexels * 4u, col.data(), n * 4u);
        if (sdr)
            for (size_t t = 0; t < n; ++t) alpha[t] = static_cast<uint8_t>(col[t] >> 24);
        else
            mem.read(buf_va + col_bytes + static_cast<uint64_t>(rf.second) * kTileTexels, alpha.data(), n);
        unswizzle_rect(r, col.data(), alpha.data(), lin);
        for (int y = 0; y < lin.h; ++y)
            for (int x = 0; x < lin.w; ++x) {
                uint32_t want = direct.row(r.ty0 * kTile + y)[r.tx0 * kTile + x];
                if (hdr) { // as written: the display format (the alpha byte stays where it is)
                    const uint8_t a = static_cast<uint8_t>(want >> 24);
                    uint8_t aa;
                    to_display(&want, &a, 1, true, &want, &aa);
                    want = (want & 0xFFFFFF) | (static_cast<uint32_t>(a) << 24);
                }
                const uint32_t got = lin.row(y)[x];
                if ((want >> 24) != (got >> 24) || ((want >> 24) && (want & 0xFFFFFF) != (got & 0xFFFFFF))) ++bad;
            }
    }
    return bad;
}

struct Script {
    static FeedCue cue(int i) {
        static const char* zh[] = {"路灯逐盏亮起", "我们沿着海岸一直向前，直到远处的灯光映过海面", "下一个路口还有人在等",
                                   "风把收音机的声音吹散", "我们不回头"};
        static const char* en[] = {"Streetlights coming on", "We keep moving along the coast",
                                   "Somebody waits at the next turn", "The wind scatters the radio",
                                   "We don't look back"};
        FeedCue c;
        if (i < 0 || i > 4) return c;
        c.index = i;
        c.zh = zh[i];
        c.src = en[i];
        return c;
    }
    static Feed at(double t) {
        Feed f;
        // the song: a line every 2.5 s from t = 0.5, a 0.6 s gap before each
        f.song.on = true;
        f.song.track = 7;
        f.song.title = "Along the Coast";
        f.song.station = "示例电台 · 示例歌曲";
        const double rel = t - 0.5;
        const int i = rel < 0 ? -1 : static_cast<int>(rel / 2.5);
        const bool in_line = rel >= 0 && (rel - i * 2.5) < 1.9;
        if (i >= 0 && i <= 4 && in_line) {
            f.song.current = i;
            f.song.cur = cue(i);
            f.song.prev = cue(i - 1);
            f.song.next = cue(i + 1);
            f.song.span = 2.5;
        } else {
            f.song.prev = cue(i);
            f.song.next = cue(i + 1);
        }
        if (t >= 1.0 && t < 6.0) {
            f.dialogue.on = true;
            f.dialogue.source = 0;
            f.dialogue.key = t < 3.5 ? 1 : 2;
            f.dialogue.zh = t < 3.5 ? "这周末沿海公路的车流可能比平时更多，想去海边的听众可以早点出发，路上记得给其他车辆留出空间。"
                                    : "好了各位，我这脚环响了。";
            f.dialogue.src = t < 3.5 ? "Traffic on the coast road will be heavier this weekend. Leave early and give other drivers room."
                                     : "All right, y'all, this bracelet beeping.";
        }
        if (t >= 2.0 && t < 7.0) {
            f.npc.on = true;
            f.npc.source = 2;
            f.npc.key = 3;
            f.npc.zh = "嘿，你看见刚才那辆车了吗？开得跟疯了一样。";
            f.npc.src = "Hey, did you see that car just now? Driving like a maniac.";
        }
        const FeedPoliceLine lines[] = {
            {11, 1, "调度中心", "各单位注意，最后一次报告在滨海大道北段。", "All units, last report was on Coast Drive."},
            {12, 2, "警员", "地面单位向东移动，前方路口需要支援。", "Ground unit heading east. Send support to the junction."},
            {13, 5, "空中单位", "空中单位从北侧接近，请继续报告车辆去向。", "Air unit coming from the north. Report vehicle heading."}};
        for (int k = 0; k < 3; ++k)
            if (t >= 3.0 + k * 1.5 && t < 9.0) f.police.lines.push_back(lines[k]);
        return f;
    }
};

} // namespace

int main(int argc, char** argv) {
    if (argc < 3) {
        std::fprintf(stderr, "usage: hud-demo <fonts dir> <out dir>\n");
        return 2;
    }
    const std::string out = argv[2];
    FontSet fonts;
    std::string err;
    if (!fonts.load(argv[1], err)) {
        std::fprintf(stderr, "fonts: %s\n", err.c_str());
        return 1;
    }
    for (int mode = 0; mode < 3; ++mode) {
        HudConfig hc;
        hc.display_mode = 2;
        hc.compact = mode == 1;
        hc.veil = mode == 2;
        Hud hud(fonts, hc);
        std::string info;
        auto mem = open_game_memory(info);
        OverlayBridge bridge(*mem, mode == 1 ? OverlayBridge::kFm : OverlayBridge::kGs);
        if (bridge.attach(info) == OverlayBridge::kNone && bridge.waiting()) {
            std::printf("mode %d: %s\n", mode, info.c_str());
            bridge.attach(info); // the GS layer: asked for on the first attach, given (simulated) on the second
        }
        std::printf("mode %d: %s\n", mode, info.c_str());
        std::vector<Panel> panels;
        int pictures = 0;
        std::vector<Image> strip;
        for (int f = 0; f <= 200; ++f) { // 10 s at 20 fps
            const double t = f * 0.05;
            hud.feed(Script::at(t));
            if (hud.frame(t, panels)) {
                bridge.present(panels);
                pictures++;
                // the compact slot cuts at 4 x 8 tiles; the GS layer drops nothing here
                const long bad = verify(*mem, mode == 1 ? OverlayBridge::kFm : OverlayBridge::kGs, panels);
                if (bad) std::printf("  t=%.2f: %ld texels differ from the panels\n", t, bad);
            }
            const char* tag = mode == 0 ? "full" : mode == 1 ? "compact" : "veil";
            if (f == 30 || f == 70 || f == 110 || f == 150) {
                char name[256];
                std::snprintf(name, sizeof name, "%s/%s_t%03d.png", out.c_str(), tag, f * 5);
                dump(panels, name, 0, 0, kScreenW, kScreenH, 2);
            }
            // the lyric wheel moving from line 1 to line 2 (t = 5.5 .. 5.9): full resolution crops
            if (mode == 0 && f >= 109 && f <= 117) {
                char name[256];
                std::snprintf(name, sizeof name, "%s/wheel_%03d.png", out.c_str(), f * 5);
                dump(panels, name, 2880, 480, 960, 900, 1);
            }
            if (mode == 0 && f == 70) {
                char name[256];
                std::snprintf(name, sizeof name, "%s/caption_crop.png", out.c_str());
                dump(panels, name, 1000, 1250, 1840, 700, 1);
                std::snprintf(name, sizeof name, "%s/police_crop.png", out.c_str());
                dump(panels, name, 1400, 150, 1100, 700, 1);
            }
        }
        const BridgeStats b = bridge.stats();
        const HudStats h = hud.stats();
        std::printf("  pictures %d, renders %llu (%.1f ms avg, %.1f max), tiles written %llu, %.1f MB, dropped %llu, "
                    "tiles needed max %llu\n",
                    pictures, static_cast<unsigned long long>(h.renders), h.renders ? h.render_ms / h.renders : 0.0,
                    h.render_ms_max, static_cast<unsigned long long>(b.tiles_written),
                    static_cast<double>(b.bytes_written) / 1048576.0, static_cast<unsigned long long>(b.dropped),
                    static_cast<unsigned long long>(b.tiles_need_max));
    }
    return 0;
}
#endif
