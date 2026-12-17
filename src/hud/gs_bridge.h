/* GameSub's overlay layer in ps5-mvfg (the GameSub fork's gssub.inc), and the stock FM-radio slot it also uses.
 * Shared by the payload (writer) and ps5-mvfg (reader). GPL-3.0-or-later.
 *
 * Both live in GTA6's free .bss next to ps5-mvfg's own blocks (eboot base 0x400000):
 *   +0xe7c5800  fm_bridge  (112 bytes; GTA6-FM's src/player/fm_bridge.h, stock ps5-mvfg V0.10 fmradio.inc)
 *   +0xe7c5900  gs_bridge  (184 bytes; this file, version 3: the GameSub fork of ps5-mvfg v0.9)
 *
 * gs_bridge, version 3 (2026-12-13; v1 converted in the game and took 40 MiB; v2 had the payload write the pixels
 * cross-process - that took a base PS5 down, both via the debugger service, which stops the game and deadlocks, and
 * via the kernel direct map, which panicked on a buffer page. v3: the payload writes the pixels to a file and
 * ps5-mvfg reads them into its own buffers in its own process; only the small block is still written cross-process -
 * it is in the game's static .bss, which is safe):
 *  - ps5-mvfg sets the block up at bring-up when /data/gamesub exists, and takes two buffers from ordinary
 *    game-process memory (aligned_alloc): max_tiles tiles each, 96 (7.5 MiB a buffer) normally, fewer down to 48
 *    (3.75 MiB) when memory is tight. Below GS_FULL_TILES the payload goes lean: no animations, no veil, and the
 *    least important regions left out first - the captions come before the police and the lyrics. The payload asks
 *    (want = 1); once frame generation is on, ps5-mvfg says READY with buf_va (the reader's own buffers; the payload
 *    never writes them). Without even 48 tiles of room it says REFUSED for the whole game session. The buffers stay
 *    for the session; a payload started again finds READY.
 *  - pictures: the payload writes each picture's changed tiles to GS_DIR/pic-<buf>.bin (gs_pic_file; buf = seq & 1), in
 *    the display format so ps5-mvfg blends them as they are: whole 128 x 128 tiles, per buffer the col words
 *    (col_bytes = max_tiles * 64 KiB) then an alpha byte per texel. SDR (hdr 0): RGBA8 premultiplied, the alpha in the
 *    top byte (no alpha plane); HDR: PQ BT.2020 10:10:10 premultiplied + the alpha bytes (display_format.hpp).
 *    Version 4 is a per-tile delta: the file holds only the tiles whose content differs from what buffer buf already
 *    holds (the picture the payload wrote into it two pictures back - the handshake guarantees ps5-mvfg has shown that
 *    one, so its bytes are still there). Each carried tile names its destination slot; tiles not carried keep their
 *    bytes in buf_va[buf]. Steady lyrics only animate the equalizer, so a picture usually carries a handful of tiles
 *    rather than the whole caption - far less written to flash. pic_hdr must match hdr, or the picture is not shown.
 *  - the handshake: picture seq goes into buffer seq & 1, and only once shown_seq == seq - 1. ps5-mvfg (its menu
 *    thread, in its own process) sees the new seq, reads pic-<buf>.bin into that buffer - the file's seq must match -
 *    puts it on screen, waits until the present thread is off the other buffer, and writes shown_seq = seq. A file
 *    that is missing, stale (wrong seq) or malformed is skipped, never blended. While hidden (active 0) it
 *    acknowledges at once, nothing on screen.
 *  - the heartbeat: +1 at least once a second while attached; 5 s without one hides the layer until it moves.
 */
#ifndef GAMESUB_GS_BRIDGE_H
#define GAMESUB_GS_BRIDGE_H
#include <stdint.h>

#define GS_GAME_BASE 0x400000ull
#define GS_FM_BRIDGE_RVA 0xe7c5800ull
#define GS_BRIDGE_RVA 0xe7c5900ull

/* ---- the stock FM slot (do not change: GTA6-FM and stock ps5-mvfg) ---- */
#define GS_FM_BRIDGE_MAGIC 0x4742444d46365347ull /* "GS6FMDBG" */
#define GS_FM_LAYER_MAGIC 0x5259414c4d465347ull  /* "GSFMLAYR" */
#define GS_FM_MAX_TW 4u
#define GS_FM_MAX_TH 8u
#define GS_FM_COL_BYTES ((uint64_t)GS_FM_MAX_TW * GS_FM_MAX_TH * 16384u * 4u)
#define GS_FM_ALPHA_BYTES ((uint64_t)GS_FM_MAX_TW * GS_FM_MAX_TH * 16384u)
#define GS_FM_BUF_BYTES (GS_FM_COL_BYTES + GS_FM_ALPHA_BYTES)
struct gs_fm_bridge {
    uint64_t magic;
    uint32_t mvfg_menu_open;
    uint32_t pad_buttons;
    uint64_t pad_seq;
    uint64_t buf_va[2];
    uint64_t buf_bytes;
    uint64_t fm_magic; /* 48: the writer's descriptor from here */
    uint32_t fm_tx0, fm_ty0;
    uint32_t fm_tw, fm_th;
    uint64_t fm_col_va;
    uint64_t fm_alpha_va;
    float fm_alpha;
    uint32_t fm_hdr; /* 0: RGBA8 */
    uint32_t fm_active;
    uint32_t fm_menu_open;
    uint64_t fm_seq; /* 104 */
};

/* ---- GameSub's layer (the fork), version 3 ---- */
#define GS_BRIDGE_MAGIC 0x45474452424e5347ull /* "GSNBRDGE" */
#define GS_PIC_MAGIC 0x54434950424e5347ull    /* "GSNBPICT" */
#define GS_BRIDGE_VERSION 4u
#define GS_DIR "/data/gamesub"
#define GS_MAX_TILES 128u /* the most a fork may offer */
#define GS_FULL_TILES 96u /* what the fork offers with the room (7.5 MiB a buffer); fewer: the payload goes lean */
#define GS_MAX_RECTS 8u
#define GS_HEARTBEAT_SEC 5u
enum { GS_IDLE = 0, GS_ASKED = 1, GS_READY = 2, GS_REFUSED = 3 };

struct gs_rect {
    uint8_t tx0, ty0, tw, th; /* in the 30 x 17 tile display buffer */
    uint16_t first;           /* its first tile in the buffer (tw * th tiles from there, row by row) */
    uint8_t pad[2];
};

struct gs_bridge {
    /* ps5-mvfg's */
    uint64_t magic;      /* set up once, last */
    uint32_t version;
    uint32_t max_tiles;  /* tiles a buffer holds (also before READY: what it would take) */
    uint32_t max_rects;
    uint32_t hdr;        /* 1 while the display is HDR: the format pictures must be written in */
    uint64_t buf_va[2];  /* the two buffers (0 until READY) */
    uint64_t col_bytes;  /* per buffer: the col words, the alpha bytes after them */
    uint64_t shown_seq;  /* 48: the payload may write picture shown_seq + 1 */
    uint32_t status;     /* 56: GS_IDLE .. GS_REFUSED */
    uint32_t free_kib;   /* the pool's room at bring-up, before the buffers */
    /* the payload's */
    uint64_t pic_magic;  /* 64: GS_PIC_MAGIC when valid */
    uint32_t active;     /* 1: show */
    uint32_t buf;        /* seq & 1 */
    uint32_t nrects;
    uint32_t pic_hdr;    /* the format it is written in */
    struct gs_rect rect[GS_MAX_RECTS];
    uint32_t want;       /* 152: 1 while the payload runs and wants the layer */
    uint32_t pad;
    uint64_t reserved;
    uint64_t seq;        /* 168: +1 each picture, written after the rest */
    uint64_t heartbeat;  /* 176 */
};

/* ---- the picture file (version 4): GS_DIR/pic-<buf>.bin, buf = the block's buf (seq & 1). The payload writes it,
 *   ps5-mvfg reads it into buf_va[buf] in its own process (never a cross-process write of the large buffers). A
 *   per-tile delta: only the tiles whose content differs from what buffer buf already holds (the picture written into
 *   it two pictures back, which the handshake guarantees was shown and so still sits in the buffer). Each carried tile
 *   names its destination slot; tiles not carried keep their bytes. ps5-mvfg writes only the carried tiles into
 *   buf_va[buf] and blends the block's rects as usual. ---- */
#define GS_PICFILE_MAGIC 0x34464350424e5347ull /* "GSNBPCF4" */
#define GS_TILE_TEXELS 16384u                  /* 128 x 128 texels a tile */
struct gs_pic_file {
    uint64_t magic;       /* GS_PICFILE_MAGIC */
    uint64_t seq;         /* == the block's seq for this picture (the reader checks it; a stale/torn file is skipped) */
    uint32_t ntiles;      /* changed tiles carried here (0..max_tiles); tiles not carried keep their bytes in buf_va[buf] */
    uint32_t pic_hdr;     /* 0 SDR / 1 HDR (== the block's pic_hdr) */
    uint64_t col_bytes;   /* ntiles * GS_TILE_TEXELS * 4 */
    uint64_t alpha_bytes; /* HDR: ntiles * GS_TILE_TEXELS; SDR: 0 (the alpha is in the col words) */
    /* then ntiles * uint16 destination tile slots (padded with zero to an 8-byte boundary), then col_bytes of col
       words (ntiles tiles in slot order), then alpha_bytes of alpha bytes (ntiles tiles in slot order) */
};

#ifdef __cplusplus
static_assert(sizeof(gs_pic_file) == 40, "gs_pic_file layout");
static_assert(sizeof(gs_fm_bridge) == 112 && __builtin_offsetof(gs_fm_bridge, fm_magic) == 48 &&
                  __builtin_offsetof(gs_fm_bridge, fm_seq) == 104,
              "fm_bridge layout");
static_assert(sizeof(gs_rect) == 8 && sizeof(gs_bridge) == 184 && __builtin_offsetof(gs_bridge, shown_seq) == 48 &&
                  __builtin_offsetof(gs_bridge, status) == 56 && __builtin_offsetof(gs_bridge, pic_magic) == 64 &&
                  __builtin_offsetof(gs_bridge, want) == 152 && __builtin_offsetof(gs_bridge, seq) == 168 &&
                  __builtin_offsetof(gs_bridge, heartbeat) == 176,
              "gs_bridge layout (the fork's gssub.inc)");
#endif

#endif
