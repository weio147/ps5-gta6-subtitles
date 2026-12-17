/* ---- GameSub's subtitle layer (ps5-gamesub, GPL-3.0; 2026-12-12, on v0.9) ----
 * Chinese subtitles for the GTA6 audio the game does not caption (NPC chatter, radio, lyrics, the police channel), drawn
 * by the GameSub payload in its own process and blended here as layers, like this menu's pictures.
 *  - the block: eboot +0xe7c5900, in the free .bss after mv_pub (+0xe7c5500, 216 bytes) and before reg_shared
 *    (+0xe7c6000); layout = the payload's src/hud/gs_bridge.h, version 2 (kept in step by hand: static_asserts below).
 *    Set up at bring-up only when /data/gamesub (the payload's folder) exists; without it nothing is written or taken.
 *  - memory: two picture buffers in ordinary game-process memory (aligned_alloc, as this menu's own fallback), NOT the
 *    driver's GPU pool. These buffers are OUR process's memory and we (the menu thread) fill them ourselves by reading
 *    the payload's picture files - the payload never writes them cross-process (version 2 did, via the debugger
 *    service and then the direct map; both took a base PS5 down 2026-12-13: the debugger service stops the game and
 *    deadlocks, the direct map panicked on a buffer page). The present thread reads them on the CPU to blend, the same
 *    as the menu's own pictures. This also keeps the whole driver pool free for ps5-mvfg's own features (RCAS + color,
 *    FSR3), which is better for a tight console. GS_TILES tiles a buffer (15 MiB in all); if that will not allocate,
 *    GS_TILES_MIN (the payload goes lean: no animations, no veil, the least important regions left out - the longest
 *    bilingual caption is 42 tiles, so one always fits); below that none, and the payload keeps its notifications.
 *    Kept for the session. The payload sees READY once it asks for the layer and frame generation is on ("FRAME GEN
 *    ON" said).
 *  - pictures: the payload writes each one to GS_DIR/pic-<buf>.bin (gs_pic_file, buf = seq & 1) already in the display
 *    format (md_convert's: RGBA8 premultiplied with the alpha on top in SDR; PQ BT.2020 premultiplied + an alpha byte
 *    in HDR), only this picture's tiles, col then alpha, in the block's rect order. seq goes into buffer seq & 1 - the
 *    one not on screen - and only once shown_seq == seq - 1. The menu thread checks it, reads pic-<buf>.bin into that
 *    buffer in our own process (gs_load_file: the file's seq must match; a missing, stale or malformed file is
 *    skipped, never blended), puts it on screen (pic_publish), waits until the present thread no longer blends from the
 *    other buffer and then says so (shown_seq = seq). The present thread blends each rect as a layer after the menu's
 *    own (theirs stay on top where they meet).
 *  - the payload adds 1 to heartbeat at least once a second; GS_HEARTBEAT_SEC without one hides the layer until it moves.
 * ---- */
#define GS_BRIDGE_ADDR (GAME_BASE + 0xe7c5900ull)
#define GS_BRIDGE_MAGIC 0x45474452424e5347ull /* "GSNBRDGE" */
#define GS_PIC_MAGIC 0x54434950424e5347ull    /* "GSNBPICT" */
#define GS_BRIDGE_VERSION 4u
#define GS_DIR "/data/gamesub"
#define GS_PICFILE_MAGIC 0x34464350424e5347ull /* "GSNBPCF4" */
#define GS_LOG "/data/ps5-framegen-logs/ps5-worker.txt"
#define GS_TILES 96u     /* a buffer at most: 96 tiles of 128 x 128 (a caption, the lyrics and the police: about 80;
                          * past that the payload leaves out its least important region) */
#define GS_TILES_MIN 48u /* the least worth having: one caption of the longest (42 tiles bilingual at size 2) */
#define GS_MAX_RECTS 8u
#define GS_SCREEN_TH 17u /* tile rows of the display buffer (2176 / 128) */
#define GS_COL_BYTES(t) ((size_t)(t) * MD_TILE_TEXELS * 4u)
#define GS_BUF_BYTES(t) ((size_t)(t) * MD_TILE_TEXELS * 5u) /* the col words, then an alpha byte a texel: 80 KiB a tile */
#define GS_HEARTBEAT_SEC 5u
enum
{
    GS_IDLE = 0,    /* no buffers */
    GS_ASKED = 1,   /* the payload asked; waiting for frame generation to be on */
    GS_READY = 2,   /* buf_va set */
    GS_REFUSED = 3, /* bring-up could not allocate the buffers (out of memory): for the session */
};
struct gs_rect
{
    uint8_t tx0, ty0, tw, th; /* in the 30 x 17 tile display buffer */
    uint16_t first;           /* its first tile in the buffer (tw * th tiles from there, row by row) */
    uint8_t pad[2];
};
struct gs_bridge
{
    /* ours */
    uint64_t magic; /* set up once, last */
    uint32_t version;
    uint32_t max_tiles; /* tiles a buffer holds (also before READY: what it would take) */
    uint32_t max_rects;
    uint32_t hdr;       /* 1 while the display is HDR: the format pictures must be written in */
    uint64_t buf_va[2]; /* the two buffers (0 until READY): col words, then alpha bytes at +col_bytes */
    uint64_t col_bytes;
    uint64_t shown_seq; /* the payload may write picture shown_seq + 1 */
    uint32_t status;    /* GS_IDLE .. GS_REFUSED */
    uint32_t free_kib;  /* unused now (was the pool's room); kept for the layout, 0 */
    /* the payload's */
    uint64_t pic_magic; /* 64: GS_PIC_MAGIC when valid */
    uint32_t active;    /* 1: show */
    uint32_t buf;       /* seq & 1 */
    uint32_t nrects;
    uint32_t pic_hdr;   /* the format it is written in */
    gs_rect rect[GS_MAX_RECTS];
    uint32_t want;      /* 152: 1 while the payload runs and wants the layer */
    uint32_t pad;
    uint64_t reserved;
    uint64_t seq;       /* 168: +1 each picture, written after the rest */
    uint64_t heartbeat; /* 176 */
};
static_assert(sizeof(gs_rect) == 8 && sizeof(gs_bridge) == 184 && __builtin_offsetof(gs_bridge, status) == 56 &&
                  __builtin_offsetof(gs_bridge, pic_magic) == 64 && __builtin_offsetof(gs_bridge, want) == 152 &&
                  __builtin_offsetof(gs_bridge, seq) == 168 && __builtin_offsetof(gs_bridge, heartbeat) == 176,
              "the payload's gs_bridge.h layout");
static_assert(GS_BRIDGE_ADDR >= GAME_BASE + 0xe7c5500ull + 216u && GS_BRIDGE_ADDR + sizeof(gs_bridge) <= GAME_BASE + 0xe7c6000ull,
              "the free .bss between mv_pub and reg_shared");

/* the picture file (version 4): GS_DIR/pic-<buf>.bin; the payload writes it, we read it into buf_va[buf] in our own
 * process. A per-tile delta: only the tiles whose content changed since this buffer's last picture (two back, which
 * we have shown - its bytes are still in the buffer). Each carried tile names its destination slot; tiles not carried
 * keep their bytes. Layout = the payload's src/hud/gs_bridge.h (kept in step by hand). */
struct gs_pic_file
{
    uint64_t magic;       /* GS_PICFILE_MAGIC */
    uint64_t seq;         /* == the block's seq for this picture (we check it; a stale/torn file is skipped) */
    uint32_t ntiles;      /* changed tiles carried here (0..g_gs_tiles); tiles not carried keep their bytes in the buffer */
    uint32_t pic_hdr;     /* 0 SDR / 1 HDR (== the block's pic_hdr) */
    uint64_t col_bytes;   /* ntiles * MD_TILE_TEXELS * 4 */
    uint64_t alpha_bytes; /* HDR: ntiles * MD_TILE_TEXELS; SDR: 0 (the alpha is in the col words) */
    /* then ntiles * uint16 destination slots (padded with zero to an 8-byte boundary), then col_bytes of col words
       (ntiles tiles in slot order), then alpha_bytes of alpha bytes (ntiles tiles in slot order) */
};
static_assert(sizeof(gs_pic_file) == 40, "gs_pic_file layout (the payload's gs_bridge.h)");

static volatile gs_bridge *g_gsb = nullptr;              /* set once the block is up */
static uint8_t *g_gs_mem = nullptr;                      /* buffer 0 (ordinary memory), null without room */
static uint32_t g_gs_tiles = 0;                          /* tiles a buffer holds (0: none taken) */
static uint32_t g_gs_cap_tiles = GS_TILES;              /* normally GS_TILES; a lower value caps the buffer (memory tight, or a test) */
static menu_pic g_gpic = {nullptr, {}, {}, {}, -1, -1}; /* col / alpha: the payload's buffers, front: on screen */
static gs_rect g_gs_geo[2][GS_MAX_RECTS] = {};           /* each buffer's rects */
static uint32_t g_gs_nrects[2] = {};
static volatile bool g_gs_fg_on = false; /* menu_thread: "FRAME GEN ON" said */
static uint64_t g_gs_pictures = 0;
static const char *g_gs_pic_dir = GS_DIR; /* where the payload's pic-<buf>.bin files are (a test points this elsewhere) */
struct gs_follow /* gs_update's: the payload's heartbeat and pictures (from gs_setup on) */
{
    uint64_t beat, beat_t, done_seq;
    bool alive, met, given;
    int bad;
};
static gs_follow g_gsf = {};

/* bring-up: the two buffers in ordinary game-process memory (aligned_alloc, as menu_alloc's fallback does), GS_TILES a
 * buffer or, if that will not allocate, GS_TILES_MIN; below that none (null). 4096-aligned for md_copy_frame's AVX
 * loads. Kept for the session (never freed), like the menu's own. */
static void gs_alloc_normal(void)
{
    uint32_t top = g_gs_cap_tiles > GS_TILES ? GS_TILES : g_gs_cap_tiles < GS_TILES_MIN ? GS_TILES_MIN : g_gs_cap_tiles;
    const uint32_t tiers[2] = {top, GS_TILES_MIN};
    for (uint32_t ti = 0; ti < 2; ti++)
    {
        const uint32_t tiles = tiers[ti];
        const size_t bytes = (GS_BUF_BYTES(tiles) + 4095u) & ~(size_t)4095u; /* aligned_alloc: size a multiple of 4096 */
        uint8_t *b0 = (uint8_t *)aligned_alloc(4096u, bytes);
        uint8_t *b1 = (uint8_t *)aligned_alloc(4096u, bytes);
        if (!b0 || !b1)
        {
            free(b0);
            free(b1);
            continue;
        }
        memset(b0, 0, GS_BUF_BYTES(tiles));
        memset(b1, 0, GS_BUF_BYTES(tiles));
        g_gpic.col[0] = (uint32_t *)b0;
        g_gpic.alpha[0] = b0 + GS_COL_BYTES(tiles);
        g_gpic.col[1] = (uint32_t *)b1;
        g_gpic.alpha[1] = b1 + GS_COL_BYTES(tiles);
        g_gs_tiles = tiles;
        g_gs_mem = b0;
        flog(GS_LOG, "gamesub: pictures %p / %p, %u tiles each%s, %llu KiB of ordinary memory (not the GPU pool)\n", b0,
             b1, tiles, tiles < GS_TILES ? " (fewer than the full 96: the payload leaves out animations)" : "",
             (unsigned long long)((2u * (size_t)GS_BUF_BYTES(tiles)) >> 10));
        return;
    }
    flog(GS_LOG, "gamesub: no memory for its pictures (%llu KiB needed) - subtitles stay as notifications\n",
         (unsigned long long)((2u * (size_t)GS_BUF_BYTES(GS_TILES_MIN)) >> 10));
}

/* bring-up (lsfg_test.cpp, right after menu_alloc_vma, on its thread). The allocator is no longer used: the buffers are
 * ordinary memory now, so it is ignored (the call site keeps passing it). */
static void gs_setup(VmaAllocator allocator)
{
    (void)allocator;
    struct stat st;
    if (stat(GS_DIR, &st) != 0 || !S_ISDIR(st.st_mode))
        return; /* no GameSub on this console: nothing written, nothing taken */
    volatile gs_bridge *b = (volatile gs_bridge *)(uintptr_t)GS_BRIDGE_ADDR;
    memset((void *)b, 0, sizeof(gs_bridge));
    g_gsf = gs_follow{};
    g_gs_pictures = 0;
    b->version = GS_BRIDGE_VERSION;
    b->max_rects = GS_MAX_RECTS;
    gs_alloc_normal();
    b->max_tiles = g_gs_mem ? g_gs_tiles : GS_TILES_MIN; /* none: what it would have taken at the least */
    b->free_kib = 0;
    __atomic_store_n(&b->magic, GS_BRIDGE_MAGIC, __ATOMIC_RELEASE);
    g_gsb = b;
    flog(GS_LOG, "gamesub: block at %#llx (version %u) - pictures %s\n", (unsigned long long)GS_BRIDGE_ADDR,
         GS_BRIDGE_VERSION, g_gs_mem ? "ready for when the payload asks and frame generation is on" : "none");
}

/* the present thread: is there a GameSub picture to blend? */
static bool gs_shown(void)
{
    return g_gs_mem && __atomic_load_n(&g_gpic.front, __ATOMIC_SEQ_CST) >= 0;
}

/* the menu thread: off the screen, and the present thread off both buffers */
static void gs_hide_wait(void)
{
    pic_hide(g_gpic);
    while (__atomic_load_n(&g_gpic.reading, __ATOMIC_SEQ_CST) >= 0)
        usleep(200);
}

/* the menu thread: read picture seq for buffer buf from g_gs_pic_dir/pic-<buf>.bin into g_gpic.col/alpha[buf] (our own
 * process, an ordinary read; the buffer is not on screen and not being read - the handshake). A per-tile delta: the
 * file carries only changed tiles, each named by its destination slot; we write those and leave every other tile as it
 * was (the picture two back, which we have shown, so its bytes are still here). The file's magic/seq/format/sizes must
 * match and each slot be in range, or the picture is skipped (false), never blended. The buffer is never cleared. */
static bool gs_load_file(uint32_t buf, uint64_t seq, uint32_t hdr_now)
{
    char path[80];
    snprintf(path, sizeof path, "%s/pic-%u.bin", g_gs_pic_dir, buf);
    FILE *f = fopen(path, "rb");
    if (!f)
        return false;
    gs_pic_file h;
    bool ok = fread(&h, 1, sizeof h, f) == sizeof h && h.magic == GS_PICFILE_MAGIC && h.seq == seq &&
              h.pic_hdr == hdr_now && h.ntiles <= g_gs_tiles;
    const uint32_t nt = ok ? h.ntiles : 0u;
    const uint64_t col_bytes = (uint64_t)nt * MD_TILE_TEXELS * 4u;
    const uint64_t alpha_bytes = hdr_now ? (uint64_t)nt * MD_TILE_TEXELS : 0u;
    ok = ok && h.col_bytes == col_bytes && h.alpha_bytes == alpha_bytes;
    uint16_t slots[GS_TILES];                          /* nt <= g_gs_tiles <= GS_TILES: the destination slot per tile */
    if (ok && nt)
        ok = fread(slots, 1, (size_t)nt * 2u, f) == (size_t)nt * 2u;
    for (uint32_t i = 0; ok && i < nt; i++)
        ok = slots[i] < g_gs_tiles;
    const size_t slot_bytes = ((size_t)nt * 2u + 7u) & ~(size_t)7u; /* the slot section is padded to 8 bytes */
    uint8_t *colbase = (uint8_t *)g_gpic.col[buf];
    uint8_t *alphabase = g_gpic.alpha[buf];
    if (ok && nt)                                      /* the col section: one tile per carried slot, in slot order */
    {
        ok = fseek(f, (long)(sizeof(gs_pic_file) + slot_bytes), SEEK_SET) == 0;
        for (uint32_t i = 0; ok && i < nt; i++)
            ok = fread(colbase + (size_t)slots[i] * MD_TILE_TEXELS * 4u, 1, MD_TILE_TEXELS * 4u, f) ==
                 (size_t)MD_TILE_TEXELS * 4u;
    }
    if (ok && hdr_now && nt)                           /* the alpha section follows the col words */
    {
        ok = fseek(f, (long)(sizeof(gs_pic_file) + slot_bytes + col_bytes), SEEK_SET) == 0;
        for (uint32_t i = 0; ok && i < nt; i++)
            ok = fread(alphabase + (size_t)slots[i] * MD_TILE_TEXELS, 1, MD_TILE_TEXELS, f) == (size_t)MD_TILE_TEXELS;
    }
    fclose(f);
    return ok;
}

/* the menu thread, every pass */
static void gs_update(bool hdr)
{
    volatile gs_bridge *g = g_gsb;
    if (!g)
        return;
    uint64_t &beat = g_gsf.beat, &beat_t = g_gsf.beat_t, &done_seq = g_gsf.done_seq;
    bool &alive = g_gsf.alive, &met = g_gsf.met, &given = g_gsf.given;
    int &bad = g_gsf.bad;
    const uint64_t now = tsc();
    const uint32_t hdr_now = hdr ? 1u : 0u;
    if (g->hdr != hdr_now)
        g->hdr = hdr_now;
    /* the payload's heartbeat (0 until it first writes): a layer nobody keeps alive goes away */
    const uint64_t hb = g->heartbeat;
    if (hb != beat)
    {
        beat = hb, beat_t = now;
        if (!alive)
        {
            alive = true;
            flog(GS_LOG, met ? "gamesub: heartbeat back\n" : "gamesub: the payload is here\n");
            met = true;
        }
    }
    const uint64_t quiet = met ? TSC_NS(beat_t, now) : 0;
    if (alive && quiet > (uint64_t)GS_HEARTBEAT_SEC * 1000000000ull)
    {
        alive = false;
        gs_hide_wait();
        flog(GS_LOG, "gamesub: no heartbeat for %u s (the payload stopped) - hidden\n", GS_HEARTBEAT_SEC);
    }
    if (!alive)
        return;
    /* the buffers (taken at bring-up): given once asked for, and only with frame generation running; kept given */
    if (!given)
    {
        if (g->want != 1u)
            return;
        if (!g_gs_mem)
        {
            if (g->status != GS_REFUSED)
            {
                __atomic_store_n(&g->status, (uint32_t)GS_REFUSED, __ATOMIC_RELEASE);
                flog(GS_LOG, "gamesub: the payload asked, but there was no memory for its pictures at bring-up - "
                             "subtitles stay as notifications\n");
            }
            return;
        }
        if (!g_gs_fg_on)
        {
            if (g->status != GS_ASKED)
                g->status = GS_ASKED;
            return;
        }
        __atomic_store_n(&g_gpic.front, -1, __ATOMIC_SEQ_CST);
        g->buf_va[0] = (uint64_t)(uintptr_t)g_gpic.col[0];
        g->buf_va[1] = (uint64_t)(uintptr_t)g_gpic.col[1];
        g->col_bytes = GS_COL_BYTES(g_gs_tiles);
        done_seq = __atomic_load_n(&g->seq, __ATOMIC_ACQUIRE);
        g->shown_seq = done_seq;
        __atomic_store_n(&g->status, (uint32_t)GS_READY, __ATOMIC_RELEASE); /* last: the payload starts from it */
        given = true;
        flog(GS_LOG, "gamesub: the subtitle layer is on (pictures %p / %p)\n", (void *)g_gpic.col[0],
             (void *)g_gpic.col[1]);
        return;
    }
    const uint64_t seq = __atomic_load_n(&g->seq, __ATOMIC_ACQUIRE);
    if (g->pic_magic != GS_PIC_MAGIC || g->active != 1u)
    {
        if (__atomic_load_n(&g_gpic.front, __ATOMIC_SEQ_CST) >= 0)
            gs_hide_wait();
        done_seq = seq;
        if (g->shown_seq != seq) /* nothing on screen: the payload may write either buffer */
            __atomic_store_n(&g->shown_seq, seq, __ATOMIC_RELEASE);
        return;
    }
    if (seq == done_seq)
        return;
    gs_bridge d;
    memcpy(&d, (const void *)g, sizeof d);
    if (__atomic_load_n(&g->seq, __ATOMIC_ACQUIRE) != seq || d.seq != seq)
        return; /* the payload is writing the next one: the next pass */
    done_seq = seq;
    const int front = __atomic_load_n(&g_gpic.front, __ATOMIC_SEQ_CST);
    bool ok = d.buf == (uint32_t)(seq & 1u) && (int)d.buf != front && d.nrects >= 1u && d.nrects <= GS_MAX_RECTS &&
              d.pic_hdr == hdr_now;
    for (uint32_t i = 0; ok && i < d.nrects; i++)
    {
        const gs_rect &r = d.rect[i];
        ok = r.tw >= 1u && r.th >= 1u && (uint32_t)r.tx0 + r.tw <= MD_BUF_TPR && (uint32_t)r.ty0 + r.th <= GS_SCREEN_TH &&
             (uint32_t)r.first + (uint32_t)r.tw * r.th <= g_gs_tiles;
    }
    if (ok && !gs_load_file(d.buf, seq, hdr_now)) /* v4: apply the payload's changed tiles into our buffer */
        ok = false;
    if (!ok)
    {
        gs_hide_wait();
        __atomic_store_n(&g->shown_seq, seq, __ATOMIC_RELEASE); /* seen: the payload need not wait for it */
        if (bad++ < 3)
            flog(GS_LOG, "gamesub: picture %llu not shown - buffer %u (on screen %d), %u rects, format %u (display %u)\n",
                 (unsigned long long)seq, d.buf, front, d.nrects, d.pic_hdr, hdr_now);
        return;
    }
    memcpy(g_gs_geo[d.buf], d.rect, sizeof d.rect); /* not on screen, not being read: the handshake */
    g_gs_nrects[d.buf] = d.nrects;
    pic_publish(g_gpic, (int)d.buf, hdr);
    (void)pic_back(g_gpic);                                 /* until the present thread is off the other buffer */
    __atomic_store_n(&g->shown_seq, seq, __ATOMIC_RELEASE); /* the payload may write that one now */
    if (g_gs_pictures++ < 3 || g_gs_pictures % 1000u == 0)
        flog(GS_LOG, "gamesub: picture %llu shown (%u rects, %s)\n", (unsigned long long)seq, d.nrects,
             hdr ? "HDR" : "SDR");
}
