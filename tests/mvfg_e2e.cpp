// Build (from the ps5-gamesub folder; the GameSub fork of ps5-mvfg v0.9 checked out next to it, ../ps5-mvfg-v09):
//   M=../ps5-mvfg-v09/native/m3b3; O=<a scratch folder>; S=src
//   V=<the folder with the vk_mem_alloc.h and vulkan/ ps5-mvfg builds with: PS5SX2's 3rdparty/vulkan/include>
//   sed -n '/^struct menu_pic$/,/^#include "gssub.inc"/p' $M/menu.inc > $O/menu_pic.inc
//   toolchain/llvm-mingw/bin/x86_64-w64-mingw32-clang++ -std=c++20 -O2 -mavx2 -w -DGAMESUB_HOST -I$O -I$M -I$V \
//     -I$S/hud -I$S/common -I$S/engine -Ithird_party/stb tests/mvfg_e2e.cpp $S/hud/{image,font,text,tiles,hud}.cpp \
//     $S/hud/{bridge,display_format}.cpp $S/common/{mapped_file,log}.cpp -static -o $O/mvfg_e2e.exe
//   $O/mvfg_e2e.exe dist/upload/gamesub/fonts
// (Windows, llvm-mingw: the block is put at its real address 0xEBC5900 with VirtualAlloc.)
//
// End to end on a PC, with the fork's own code: v0.9's menu_draw.h (md_copy_frame, the blend), menu.inc's menu_pic and
// pic_* handoff (cut out of menu.inc verbatim, as above) and gssub.inc (gs_setup, gs_update). The fork allocates its
// two picture buffers as ordinary memory (aligned_alloc), so there is no Vulkan pool to simulate here. The payload's
// Hud and OverlayBridge write into the block at its real address, the pictures into those buffers. The display buffer
// is compared with the panels drawn directly, SDR and HDR, and the protocol's states: bring-up, asked before frame
// generation is on, given, kept when the payload has gone, malformed pictures refused, a payload started again. Capped
// to 48 tiles (g_gs_cap_tiles, as a tight console would) the payload goes lean and the captions still show, whole.
#include <cstdarg>
extern "C" __declspec(dllimport) void* __stdcall VirtualAlloc(void*, unsigned long long, unsigned long, unsigned long);
extern "C" __declspec(dllimport) int __stdcall VirtualFree(void*, unsigned long long, unsigned long);
#define MEM_RESERVE 0x2000
#define MEM_COMMIT 0x1000
#define MEM_RELEASE 0x8000
#define PAGE_READWRITE 0x04
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <malloc.h>
#include <sys/stat.h>
#include <unistd.h>
#include <map>
#include <memory>
#include "bridge.hpp"
#include "display_format.hpp"
#include "hud.hpp"
#define GAME_BASE 0x400000ull
static bool g_quiet = false;
static void flog(const char*, const char* fmt, ...) {
    if (g_quiet) return;
    va_list ap;
    va_start(ap, fmt);
    printf("    [ps5-mvfg] ");
    vprintf(fmt, ap);
    va_end(ap);
}
static uint64_t g_clock_ns = 1; // the fork's clock (tsc in ns here)
static uint64_t tsc() { return g_clock_ns; }
#define TSC_NS(a, b) ((b) - (a))
static int fake_stat(const char*, struct stat* st) { st->st_mode = S_IFDIR; return 0; }
#ifndef S_ISDIR
#define S_ISDIR(m) (((m) & S_IFMT) == S_IFDIR)
#endif
#include "menu_draw.h"

// The fork no longer uses the driver's GPU pool: its two picture buffers are ordinary memory (aligned_alloc) now, so
// there is no Vulkan device to simulate. gs_setup still takes a VmaAllocator in its signature and ignores it, so an
// opaque pointer type is all this test needs (no Vulkan headers).
typedef struct VmaAllocator_T* VmaAllocator;
static const size_t MiB = 1u << 20;

// aligned_alloc is C11 (the PS5 SDK has it; menu.inc / gssub.inc use it). The Windows toolchain of this test does not,
// so map it to _aligned_malloc for the test build. gssub.inc only free()s on an allocation failure, which the test does
// not provoke, so the _aligned_malloc / free mismatch there is never reached.
static inline void* aligned_alloc(size_t align, size_t size) { return _aligned_malloc(size, align); }

namespace mv {
#define stat(p, s) fake_stat(p, s)
#include "menu_pic.inc" // v0.9 menu.inc: menu_pic, pic_claim/release/back/publish/hide, then #include "gssub.inc"
#undef stat
} // namespace mv
using namespace gamesub::hud;

// The game's memory as the PS5 payload sees it (version 3): write() is only for the block; GS-layer pictures go to
// files (publish_picture -> ./pic-<buf>.bin) that the fork reads into its own buffers (g_gs_pic_dir = "." below). A
// block write outside the block counts as stray. write_pixels() is the FM slot's path (not exercised here).
struct DirectMem : GameMem {
    uint64_t px_writes = 0, px_bytes = 0, stray = 0;
    bool refuse = false; // prepare_pixels says no (the PS5's check against the block failed)
    bool read(uint64_t a, void* d, size_t n) override { memcpy(d, (const void*)(uintptr_t)a, n); return true; }
    bool write(uint64_t a, const void* s, size_t n) override {
        const uint64_t blk = 0xEBC5900ull;
        if (a < blk || a + n > blk + sizeof(gs_bridge)) stray++;
        memcpy((void*)(uintptr_t)a, s, n);
        return true;
    }
    bool prepare_pixels(uint64_t block_va, uint64_t buf0, uint64_t buf1, std::string& why) override {
        if (block_va != 0xEBC5900ull || !buf0 || !buf1) stray++;
        why = "refused by the test";
        return !refuse;
    }
    bool write_pixels(uint64_t a, const void* s, size_t n) override;
    bool publish_picture(int buf, const void* data, size_t n) override;
};

static int g_fail = 0;
#define CHECK(c)                                                                                                       \
    do {                                                                                                               \
        if (!(c)) {                                                                                                    \
            printf("  FAILED line %d: %s\n", __LINE__, #c);                                                            \
            g_fail++;                                                                                                  \
        }                                                                                                              \
    } while (0)

static uint8_t *g_src, *g_dst;
static const size_t kFrameBytes = 3840u * 2176u * 4u;
// each picture's panels, by seq (images copied: the Hud reuses its own)
struct Snap { std::vector<Panel> panels; std::vector<std::unique_ptr<Image>> imgs; };
static std::map<uint64_t, Snap> g_snaps;
static void snap(uint64_t seq, const std::vector<Panel>& panels) {
    Snap& s = g_snaps[seq];
    s.panels.clear();
    s.imgs.clear();
    for (const Panel& p : panels) {
        s.imgs.push_back(std::make_unique<Image>(*p.img));
        Panel q = p;
        q.img = s.imgs.back().get();
        s.panels.push_back(q);
    }
}

// the present thread: menu.inc's menu_frame_copy for the GameSub layer (nothing else of the menu on), its count
static int present(bool hdr) {
    md_layer ly[3 + GS_MAX_RECTS];
    int n = 0;
    if (mv::gs_shown()) {
        const int f = mv::pic_claim(mv::g_gpic);
        if (f >= 0 && mv::g_gpic.hdr[f] == hdr)
            for (uint32_t i = 0; i < mv::g_gs_nrects[f] && i < GS_MAX_RECTS; i++) {
                const mv::gs_rect& r = mv::g_gs_geo[f][i];
                const size_t off = (size_t)r.first * MD_TILE_TEXELS;
                ly[n++] = md_layer{r.tx0, r.ty0, r.tw, r.th, mv::g_gpic.col[f] + off, mv::g_gpic.alpha[f] + off, hdr};
            }
        mv::pic_release(mv::g_gpic);
    }
    md_copy_frame(g_dst, g_src, kFrameBytes, ly, n);
    return n;
}

// the display buffer against the panels of the picture on screen (or nothing), drawn directly
static long compare(bool hdr, const std::vector<Panel>& panels) {
    Image direct;
    direct.resize(kScreenTilesX * kTile, kScreenTilesY * kTile);
    for (const Panel& p : panels) draw_image(direct, *p.img, (float)p.x, (float)p.y);
    long bad = 0;
    const uint32_t* d = (const uint32_t*)g_dst;
    for (int y = 0; y < kScreenH; ++y) {
        const uint32_t* row = direct.row(y);
        for (int x = 0; x < kScreenW; ++x) {
            uint32_t want = row[x];
            if (hdr) { // over black: the blend leaves the picture's own PQ texel
                const uint8_t a = (uint8_t)(want >> 24);
                uint8_t aa;
                to_display(&want, &a, 1, true, &want, &aa);
            }
            if (d[tile_index(x, y, kScreenTilesX)] != want) ++bad;
        }
    }
    return bad;
}

static Feed script(double t) {
    Feed fd;
    fd.song.on = true; fd.song.track = 9; fd.song.title = "Along the Coast"; fd.song.station = "示例电台";
    const int i = (int)(t / 1.6);
    fd.song.current = i % 5; fd.song.span = 1.6;
    fd.song.cur = {i % 5, "第" + std::to_string(i % 5) + "句歌词，海岸线的灯", "line " + std::to_string(i % 5)};
    fd.song.prev = {i % 5 - 1, "上一句", "prev"};
    fd.song.next = {i % 5 + 1, "下一句", "next"};
    if (fd.song.prev.index < 0) fd.song.prev = FeedCue{};
    if (t > 1 && t < 7) { fd.npc.on = true; fd.npc.source = 2; fd.npc.key = (uint64_t)(t / 2); fd.npc.zh = t < 4 ? "嘿，你看见那辆车了吗？" : "别管了，我们走吧。"; fd.npc.src = "Hey"; }
    if (t > 3 && t < 9) { fd.police.lines.push_back({1, 1, "调度中心", "各单位注意，最后一次报告在滨海大道北段。", "All units."}); }
    if (t > 8.5) fd.song.on = false, fd.npc.on = false;
    return fd;
}

static volatile mv::gs_bridge* B() { return mv::g_gsb; }
bool DirectMem::write_pixels(uint64_t a, const void* s, size_t n) {
    bool inside = false;
    for (int i = 0; i < 2 && B(); i++) {
        const uint64_t lo = B()->buf_va[i], hi = lo + B()->col_bytes / 4u * 5u; // col, then alpha
        if (lo && a >= lo && a + n <= hi) inside = true;
    }
    if (!inside) stray++;
    px_writes++;
    px_bytes += n;
    memcpy((void*)(uintptr_t)a, s, n);
    return true;
}
// GS layer (version 3): the picture file the fork reads (./pic-<buf>.bin; mv::g_gs_pic_dir points here)
bool DirectMem::publish_picture(int buf, const void* data, size_t n) {
    if (buf < 0 || buf > 1) { stray++; return false; }
    char path[32];
    snprintf(path, sizeof path, "./pic-%d.bin", buf);
    FILE* f = fopen(path, "wb");
    if (!f) { stray++; return false; }
    const bool ok = fwrite(data, 1, n, f) == n;
    fclose(f);
    px_writes++;
    px_bytes += n;
    return ok;
}
static void tick(double s) { g_clock_ns += (uint64_t)(s * 1e9); }

int main(int argc, char** argv) {
    if (argc < 2) { printf("usage: mvfg_e2e <fonts dir>\n"); return 2; }
    setvbuf(stdout, nullptr, _IONBF, 0); // a crash loses nothing said before it
    mv::g_gs_pic_dir = "."; // the fork reads ./pic-<buf>.bin, which DirectMem::publish_picture writes
    void* blk = VirtualAlloc((void*)0x0EBC0000, 0x10000, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (blk != (void*)0x0EBC0000) { printf("no memory at the block address\n"); return 1; }
    memset(blk, 0xEE, 0x10000); // the game's .bss is not ours to assume clear
    g_src = (uint8_t*)_aligned_malloc(kFrameBytes, 64);
    g_dst = (uint8_t*)_aligned_malloc(kFrameBytes, 64);
    memset(g_src, 0, kFrameBytes);
    FontSet fonts;
    std::string err;
    if (!fonts.load(argv[1], err)) { printf("fonts: %s\n", err.c_str()); return 1; }
    DirectMem mem;
    std::string info;

    const size_t kBuf = (size_t)GS_TILES * 16384u * 5u; // a picture buffer: 7.5 MiB

    printf("bring-up: the two buffers in ordinary memory, the block set up, nothing of the game touched:\n");
    {
        memset(blk, 0xEE, 0x10000); // a new game: its .bss as it comes
        mv::gs_setup((VmaAllocator) nullptr); // the allocator is ignored now
        printf("  %u tiles a buffer, buffers %p / %p\n", mv::g_gs_tiles, (void*)mv::g_gpic.col[0],
               (void*)mv::g_gpic.col[1]);
        CHECK(B() == (volatile mv::gs_bridge*)(uintptr_t)0xEBC5900ull);
        CHECK(mv::g_gs_mem && mv::g_gs_tiles == GS_TILES);
        CHECK(((uintptr_t)mv::g_gpic.col[0] & 4095u) == 0 && ((uintptr_t)mv::g_gpic.col[1] & 4095u) == 0);
        CHECK(mv::g_gpic.alpha[0] == (uint8_t*)mv::g_gpic.col[0] + GS_TILES * 65536u);
        CHECK(mv::g_gpic.alpha[1] == (uint8_t*)mv::g_gpic.col[1] + GS_TILES * 65536u);
        CHECK(B()->magic == GS_BRIDGE_MAGIC && B()->version == GS_BRIDGE_VERSION && B()->status == mv::GS_IDLE &&
              B()->buf_va[0] == 0 && B()->max_tiles == GS_TILES && B()->free_kib == 0);
        CHECK(((const uint8_t*)blk)[0x5900 + sizeof(mv::gs_bridge)] == 0xEE); // nothing past the block written
        CHECK(((const uint8_t*)blk)[0x5900 - 1] == 0xEE);                     // nor before it
        memset(mv::g_gpic.col[0], 0xCD, kBuf), memset(mv::g_gpic.col[1], 0xCD, kBuf); // the memory is not cleared for us
        mv::gs_update(false);
        CHECK(B()->status == mv::GS_IDLE); // nobody asked
        tick(30);
        mv::gs_update(false);
        CHECK(B()->status == mv::GS_IDLE);
    }

    printf("the payload asks before frame generation is on:\n");
    {
        OverlayBridge br(mem, OverlayBridge::kGs);
        CHECK(br.attach(info) == OverlayBridge::kNone && br.waiting() && !br.refused());
        printf("  %s\n", info.c_str());
        mv::gs_update(false);
        CHECK(B()->status == mv::GS_ASKED && B()->buf_va[0] == 0);
        CHECK(br.attach(info) == OverlayBridge::kNone && br.waiting());
        mv::g_gs_fg_on = true; // menu_thread, "FRAME GEN ON"
        tick(1);
        mv::gs_update(false);
        CHECK(B()->status == mv::GS_READY && B()->buf_va[0] == (uintptr_t)mv::g_gpic.col[0] &&
              B()->buf_va[1] == (uintptr_t)mv::g_gpic.col[1] && B()->col_bytes == GS_TILES * 16384u * 4u);
        CHECK(br.attach(info) == OverlayBridge::kGs);
    }

    for (int pass = 0; pass < 3; ++pass) {
        const bool hdr = pass == 1, slow = pass == 2;
        mv::gs_update(hdr); // the display's format, before the payload starts this pass
        g_snaps.clear();
        HudConfig hc;
        hc.display_mode = 2;
        Hud hud(fonts, hc);
        OverlayBridge br(mem, OverlayBridge::kGs);
        CHECK(br.attach(info) == OverlayBridge::kGs);
        std::vector<Panel> panels;
        long total_bad = 0;
        int pictures = 0, menu_pass = 0, layers_max = 0, need_max = 0, need_sum = 0, need_n = 0;
        bool force = false;
        for (int f = 0; f <= 200; ++f) {
            const double t = f * 0.05;
            tick(0.05);
            hud.feed(script(t));
            if (hud.frame(t, panels) || force) {
                std::vector<std::vector<int>> own;
                int need = 0;
                for (const TileRect& r : plan_rects(panels, own)) need += r.tiles();
                need_max = std::max(need_max, need);
                if (need) need_sum += need, need_n++;
                CHECK(br.present(panels));
                force = br.pending();
                if (!force && br.showing()) {
                    ++pictures;
                    snap(B()->seq, panels);
                }
            }
            if (f % 20 == 0) br.heartbeat();
            if (!slow || ++menu_pass % 3 == 0) mv::gs_update(hdr); // slow: the menu thread every third pass
            const int n = present(hdr);
            layers_max = std::max(layers_max, n);
            static const std::vector<Panel> none;
            const uint64_t shown = B()->shown_seq;
            const bool on = mv::gs_shown(); // what ps5-mvfg shows (a hide takes effect at its next pass)
            if (on && !g_snaps.count(shown)) continue;
            const long bad = compare(hdr, on ? g_snaps[shown].panels : none);
            if (bad) printf("  %s t=%.2f: %ld texels differ\n", hdr ? "HDR" : "SDR", t, bad);
            total_bad += bad;
        }
        // the end of the script: nothing left, the layer off
        CHECK(!br.showing() && B()->active == 0);
        mv::gs_update(hdr);
        CHECK(!mv::gs_shown());
        const BridgeStats s = br.stats();
        printf("%s%s: %d pictures, %ld texels wrong, up to %d layers, tiles needed avg %d max %d, rects dropped %llu, "
               "tiles written %llu (%.1f MB), waits %llu\n",
               hdr ? "HDR" : "SDR", slow ? " (menu thread every third pass)" : "", pictures, total_bad, layers_max,
               need_n ? need_sum / need_n : 0, need_max, (unsigned long long)s.dropped,
               (unsigned long long)s.tiles_written, s.bytes_written / 1048576.0, (unsigned long long)s.waits);
        CHECK(total_bad == 0 && pictures > 10);
        if (slow) CHECK(s.waits > 0);
    }

    printf("the display switches SDR -> HDR with a caption up:\n");
    {
        Hud hud(fonts, HudConfig{});
        OverlayBridge br(mem, OverlayBridge::kGs);
        mv::gs_update(false);
        CHECK(br.attach(info) == OverlayBridge::kGs);
        Feed fd;
        fd.npc.on = true; fd.npc.source = 2; fd.npc.key = 5; fd.npc.zh = "格式切换测试"; fd.npc.src = "format";
        hud.feed(fd);
        std::vector<Panel> panels;
        hud.frame(200.0, panels);
        br.present(panels);
        snap(B()->seq, panels);
        mv::gs_update(false);
        CHECK(present(false) > 0 && compare(false, panels) == 0);
        mv::gs_update(true); // HDR now: the SDR picture is not blended any more
        CHECK(present(true) == 0);
        CHECK(br.heartbeat() && br.pending()); // the payload notices with its heartbeat
        CHECK(br.present(panels));
        mv::gs_update(true);
        CHECK(present(true) > 0 && compare(true, panels) == 0);
        CHECK(br.stats().format_switches == 1);
        br.hide();
        mv::gs_update(true);
        CHECK(!mv::gs_shown() && B()->shown_seq == B()->seq);
    }

    printf("malformed pictures:\n");
    {
        OverlayBridge br(mem, OverlayBridge::kGs);
        mv::gs_update(false);
        CHECK(br.attach(info) == OverlayBridge::kGs);
        g_quiet = true;
        // v4: a well-formed picture also needs its file (gs_load_file). This writes one matching d - every tile of
        // every rect, each at its slot (first + t): a full picture, which the per-tile delta format accepts. The
        // malformed cases are rejected on the block, before the file is read, so a file for them is harmless.
        auto write_pic_file = [&](const mv::gs_bridge& d, uint64_t seq) {
            const uint32_t nr = d.nrects <= GS_MAX_RECTS ? d.nrects : 0u;
            std::vector<uint16_t> slots;
            for (uint32_t i = 0; i < nr; i++)
                for (uint32_t t = 0; t < (uint32_t)d.rect[i].tw * d.rect[i].th; t++)
                    slots.push_back((uint16_t)(d.rect[i].first + t));
            const uint32_t nt = (uint32_t)slots.size();
            const uint64_t col_bytes = (uint64_t)nt * MD_TILE_TEXELS * 4u;
            const uint64_t alpha_bytes = d.pic_hdr ? (uint64_t)nt * MD_TILE_TEXELS : 0u;
            const size_t slot_bytes = ((size_t)nt * 2u + 7u) & ~(size_t)7u;
            std::vector<uint8_t> blob(sizeof(gs_pic_file) + slot_bytes + col_bytes + alpha_bytes, 0);
            gs_pic_file h{};
            h.magic = GS_PICFILE_MAGIC;
            h.seq = seq;
            h.ntiles = nt;
            h.pic_hdr = d.pic_hdr;
            h.col_bytes = col_bytes;
            h.alpha_bytes = alpha_bytes;
            memcpy(blob.data(), &h, sizeof h);
            if (nt) memcpy(blob.data() + sizeof(gs_pic_file), slots.data(), (size_t)nt * 2u);
            char path[32];
            snprintf(path, sizeof path, "./pic-%u.bin", (unsigned)(d.buf & 1u));
            FILE* f = fopen(path, "wb");
            if (f) { fwrite(blob.data(), 1, blob.size(), f); fclose(f); }
        };
        auto try_pic = [&](const char* what, auto change) {
            mv::gs_bridge d;
            memcpy(&d, (const void*)B(), sizeof d);
            const uint64_t seq = d.seq + 1;
            d.pic_magic = GS_PIC_MAGIC;
            d.active = 1;
            d.buf = (uint32_t)(seq & 1u);
            d.nrects = 1;
            d.pic_hdr = 0;
            d.rect[0] = mv::gs_rect{2, 3, 4, 2, 0, {0, 0}};
            change(d);
            write_pic_file(d, seq);
            memcpy((uint8_t*)B() + 64, (const uint8_t*)&d + 64, 152 - 64);
            B()->seq = seq;
            mv::gs_update(false);
            const bool shown = mv::gs_shown();
            printf("  %-40s %s, acknowledged %d\n", what, shown ? "shown" : "not shown", B()->shown_seq == seq);
            return shown && B()->shown_seq == seq ? 1 : B()->shown_seq == seq ? 0 : -1;
        };
        CHECK(try_pic("a good one", [](mv::gs_bridge&) {}) == 1);
        CHECK(try_pic("no rects", [](mv::gs_bridge& d) { d.nrects = 0; }) == 0);
        CHECK(try_pic("9 rects", [](mv::gs_bridge& d) { d.nrects = 9; }) == 0);
        CHECK(try_pic("past the right edge", [](mv::gs_bridge& d) { d.rect[0].tx0 = 28; }) == 0);
        CHECK(try_pic("past the bottom", [](mv::gs_bridge& d) { d.rect[0].ty0 = 16; }) == 0);
        CHECK(try_pic("past the buffer's last tile", [](mv::gs_bridge& d) { d.rect[0].first = GS_TILES - 7; }) == 0);
        CHECK(try_pic("an empty rect", [](mv::gs_bridge& d) { d.rect[0].tw = 0; }) == 0);
        CHECK(try_pic("the wrong buffer", [](mv::gs_bridge& d) { d.buf ^= 1u; }) == 0);
        CHECK(try_pic("in HDR on an SDR display", [](mv::gs_bridge& d) { d.pic_hdr = 1; }) == 0);
        CHECK(try_pic("a good one again", [](mv::gs_bridge&) {}) == 1);
        g_quiet = false;
        br.hide();
        mv::gs_update(false);
        CHECK(!mv::gs_shown());
    }

    printf("heartbeat, and the payload going away:\n");
    {
        Hud hud(fonts, HudConfig{});
        OverlayBridge br(mem, OverlayBridge::kGs);
        CHECK(br.attach(info) == OverlayBridge::kGs);
        Feed fd;
        fd.npc.on = true; fd.npc.source = 2; fd.npc.key = 77; fd.npc.zh = "心跳测试"; fd.npc.src = "heartbeat";
        hud.feed(fd);
        std::vector<Panel> panels;
        hud.frame(300.0, panels);
        br.present(panels);
        br.heartbeat();
        tick(0.01);
        mv::gs_update(false);
        const bool up = mv::gs_shown();
        tick(3);
        mv::gs_update(false);
        const bool still = mv::gs_shown();
        tick(3); // 6 s since the last beat
        mv::gs_update(false);
        const bool hidden = !mv::gs_shown();
        CHECK(up && still && hidden);
        CHECK(mv::g_gs_mem); // hidden, still held
        br.heartbeat(); // it was only slow: the next picture shows
        mv::gs_update(false);
        fd.npc.key = 78; fd.npc.zh = "又回来了";
        hud.feed(fd);
        hud.frame(301.0, panels);
        CHECK(br.present(panels));
        mv::gs_update(false);
        CHECK(mv::gs_shown());
        // gone for good (no hide: as a payload that was killed): hidden after 5 s, the buffers kept for the session
        for (int s = 0; s < 120; s++) { tick(1); mv::gs_update(false); }
        CHECK(!mv::gs_shown() && mv::g_gs_mem && B()->status == mv::GS_READY && B()->buf_va[0]);
    }

    printf("a new payload after that (the old one's picture still marked active):\n");
    {
        Hud hud(fonts, HudConfig{});
        OverlayBridge br(mem, OverlayBridge::kGs);
        CHECK(B()->active == 1); // left by the one that was killed
        CHECK(br.attach(info) == OverlayBridge::kGs); // READY all along: no asking
        CHECK(B()->active == 0); // switched off by the new one
        br.heartbeat();
        mv::gs_update(false);
        CHECK(!mv::gs_shown());
        Feed fd;
        fd.npc.on = true; fd.npc.source = 2; fd.npc.key = 90; fd.npc.zh = "新的插件"; fd.npc.src = "new";
        hud.feed(fd);
        std::vector<Panel> panels;
        hud.frame(400.0, panels);
        CHECK(br.present(panels));
        mv::gs_update(false);
        CHECK(present(false) > 0 && compare(false, panels) == 0);
    }

    printf("the next game, memory tight (capped to 48 tiles): the payload lean, the captions first:\n");
    {
        tick(10); // the payload above stops
        mv::gs_update(false);
        memset(blk, 0xEE, 0x10000);
        mv::g_gs_cap_tiles = 48; // as a tight console would (gs_alloc_normal takes the smaller tier)
        mv::gs_setup((VmaAllocator) nullptr);
        mv::g_gs_cap_tiles = GS_TILES; // back to normal for anything after
        CHECK(mv::g_gs_tiles == 48 && B()->max_tiles == 48);
        HudConfig hc;
        hc.display_mode = 2; // bilingual: the longest captions
        hc.motion = true;
        hc.veil = true;
        Hud hud(fonts, hc);
        OverlayBridge br(mem, OverlayBridge::kGs);
        CHECK(br.attach(info) == OverlayBridge::kNone && br.waiting());
        mv::gs_update(false);
        CHECK(B()->status == mv::GS_READY); // frame generation was on (this test's menu thread)
        CHECK(br.attach(info) == OverlayBridge::kGs && br.max_tiles() == 48);
        hud.set_lean(br.max_tiles() < GS_FULL_TILES); // as OverlayRunner
        CHECK(hud.lean() && !hud.config().motion && !hud.config().veil);
        const std::string zl = "这里是“铁砖”多米尼克·布里佐拉托的《铁砖秀》，尽在WKTT谈话电台，你敢不赞同我就照你逼上来一拳。";
        const std::string el = "It's Hit the Bricks with Dominic \"The Brick\" Brizzolato on WKTT Talk Radio, and I'll punch you.";
        Feed fd;
        fd.npc = {true, 2, 500, zl, el};
        fd.dialogue = {true, 0, 501, "长点卵子吧。", "Grow a pair."};
        fd.song.on = true; fd.song.track = 9; fd.song.title = "Along the Coast"; fd.song.station = "Worldwide FM";
        fd.song.current = 1; fd.song.span = 3; fd.song.cur = {1, zl, el}; fd.song.prev = {0, zl, el}; fd.song.next = {2, zl, el};
        for (int i = 0; i < 3; i++) fd.police.lines.push_back({(uint64_t)i + 1, 1, "调度中心", zl, el});
        // one picture after another: what ps5-mvfg shows is what the payload says it kept, texel for texel
        std::vector<Panel> panels, kept;
        double t = 600.0;
        auto show = [&](const Feed& f, const char* what) {
            hud.feed(f);
            hud.frame(t += 1.0, panels);
            CHECK(br.present(panels));
            br.heartbeat();
            mv::gs_update(false);
            kept.clear();
            for (int i : br.shown_panels()) kept.push_back(panels[(size_t)i]);
            const long bad = present(false) > 0 ? compare(false, kept) : -1;
            printf("  %-52s %zu of %zu regions shown, %ld texels wrong\n", what, kept.size(), panels.size(), bad);
            CHECK(bad == 0);
        };
        auto has = [&](uint32_t id) {
            for (const Panel& p : kept) if (p.id == id) return true;
            return false;
        };
        show(fd, "the longest NPC caption, a radio line, lyrics, police:");
        CHECK(panels.size() == 4); // lean: no song title box
        const uint32_t npc_id = panels[0].id, dialogue_id = panels[1].id, police_id = panels[2].id;
        CHECK(kept.size() == 1 && has(npc_id)); // 42 tiles: whole, the rest does not fit
        fd.npc = {true, 2, 502, "长点卵子吧。", "Grow a pair."};
        show(fd, "two short captions, lyrics, police:");
        CHECK(has(npc_id) && has(dialogue_id) && !has(police_id)); // the lyric line too if it fits after them
        fd.npc = FeedCaption{};
        fd.dialogue = FeedCaption{};
        fd.police.lines.clear();
        show(fd, "the lyrics alone (lean: the current line only):");
        CHECK(kept.size() == panels.size() && !kept.empty());
        CHECK(br.stats().dropped >= 4);
    }

    printf("the payload's writes: the block only through write(), the pictures only through publish_picture() (files):\n");
    printf("  %llu picture files, %.1f MB, %llu block writes outside the block\n", (unsigned long long)mem.px_writes,
           mem.px_bytes / 1048576.0, (unsigned long long)mem.stray);
    CHECK(mem.px_writes > 0 && mem.stray == 0);
    {
        printf("the pictures refused by game memory (a GameMem that says no): no layer, no picture written:\n");
        mem.refuse = true;
        OverlayBridge br(mem, OverlayBridge::kGs);
        std::string info;
        const uint64_t before = mem.px_writes;
        CHECK(br.attach(info) == OverlayBridge::kNone && br.unsafe() && !br.waiting());
        printf("  %s\n", info.c_str());
        std::vector<Panel> none;
        CHECK(!br.present(none) || mem.px_writes == before);
        CHECK(mem.px_writes == before);
        mem.refuse = false;
    }

    printf(g_fail ? "e2e: %d FAILED\n" : "e2e: all ok\n", g_fail);
    return g_fail ? 1 : 0;
}
