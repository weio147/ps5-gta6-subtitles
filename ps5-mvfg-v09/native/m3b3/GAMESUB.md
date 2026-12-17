# GameSub fork of ps5-mvfg v0.9 (branch `gamesub-v0.9`)

The official v0.9 release plus one thing: a layer the GameSub payload (ps5-gamesub) draws Chinese subtitles into,
blended like the in-game menu's own pictures. Without `/data/gamesub` on the console nothing differs from v0.9.

## What changed

| File | Change |
|---|---|
| `gssub.inc` (new) | the block, `gs_setup` (bring-up: the block and the buffers), `gs_update` (menu thread), `gs_shown` (present thread) |
| `menu.inc` | includes `gssub.inc`; `g_gs_fg_on` set where "FRAME GEN ON" is said; `gs_update()` every menu-thread pass; the layer's rects blended in `menu_frame_copy` after the menu's own (`ly[3 + GS_MAX_RECTS]`) |
| `lsfg_test.cpp` | `gs_setup(allocator)` right after `menu_alloc_vma(allocator)`, on the same thread |
| `setup.sh` | copies `gssub.inc` to `/tmp` with the other menu files |

## Memory: ordinary game-process memory, never the GPU pool

Two earlier tries wrote the buffers into GPU-pool memory and took a base PS5 down: from the module heap it was
refused (14 MiB free, 2026-12-13), and from the driver's VMA pool the console went down the first time the payload
wrote a picture into it - whether by a plain cross-process copy (0.3.1) or page by page through the kernel map (0.3.2).
The debugger service the payload uses does not reach that pool, and the ways around it do not either.

So the buffers are now plain memory: `aligned_alloc(4096, …)` at bring-up (`gs_alloc_normal`), exactly as
`menu_alloc`'s own fallback does. The payload writes them cross-process the one proven way - the debugger service,
the same call that writes the block, which works on a base PS5. The present thread reads them on the CPU to blend,
just as it does the menu's own pictures (`md_copy_frame`), so ordinary memory costs nothing in quality or speed.

- `GS_TILES` (96) tiles a buffer, 2 x 7.5 MiB = 15 MiB, from the game process's flexible memory (~8 GiB free). If
  that will not allocate, `GS_TILES_MIN` (48); below that none, and the payload keeps its system notifications.
- `g_gs_cap_tiles` caps it below 96 (a tight console, or the e2e's lean test): then the payload goes lean - no
  animations, no veil, no song title box, the lyrics as one line - leaving out the least important regions first.
  The longest bilingual caption is 42 tiles, so one always fits.
- Nothing is taken from the driver's pool, so RCAS + color and FSR3 keep all of it. Kept for the session.

## The protocol (version 2)

The block lives at eboot +0xe7c5900, in the .bss tail past the game's own data (the segment ends at +0xe7c54e8;
v0.9 already uses +0xe7c5500 for `mv_pub` and +0xe7c6000 for the launch hook's record). Its layout is the payload's
`src/hud/gs_bridge.h`; `gssub.inc` keeps a copy with `static_assert`s on the offsets.

1. Bring-up, only when `/data/gamesub` exists: the buffers (above), then the block (magic, version 2,
   `max_tiles` = the tiles taken, or 48 when none; `free_kib` is 0, unused now).
2. The payload asks: `want = 1` and a heartbeat. No buffers: `REFUSED`, for the session. Before frame generation is
   on: `ASKED`. After "FRAME GEN ON": `READY` with the buffers' addresses and `col_bytes = max_tiles * 64 KiB`.
3. Fewer than 96 tiles: the payload goes lean - no animations, no veil, no song title box, the lyrics as one line -
   and leaves out what does not fit, the captions before the police and the lyrics. The longest bilingual caption
   is 42 tiles, so one always fits.
4. The payload writes its pictures into the buffers the same proven way it writes the block (the debugger service,
   `kernel_proc_copyin`): the buffers are ordinary memory now, so that works - the GPU pool did not (above).
   Pictures arrive already in the display format (the payload converts exactly as `md_convert` does: tested against
   `md_convert_fm` bit for bit). Picture `seq` goes into buffer `seq & 1`, only once `shown_seq == seq - 1`.
   `gs_update` checks it (buffer, rect count, rects inside the 30 x 17 tile screen and inside the buffer, format ==
   the display's), `pic_publish`es it, waits with `pic_back` until the present thread is off the other buffer, then
   writes `shown_seq = seq`. A malformed picture hides the layer and is acknowledged; nothing is converted or copied
   in the game.
5. 5 s without a heartbeat: hidden. A payload started again finds `READY` and goes on.

Cost in the game: the menu thread reads the block each pass (20 ms idle); the present thread blends at most 8 extra
rects per shown frame with the menu's own tile blend (only while a subtitle is up).

## Build (WSL Ubuntu, as the official release: module clang 18, loader clang/LLD 22)

```
sudo apt install clang-18 lld-18 llvm-18 clang-22 lld-22 llvm-22 glslang-tools zlib1g-dev python3-pil python3-numpy
# the module, then the loader, then the auto-launcher with it embedded
PATH=/usr/lib/llvm-18/bin:$PATH AR=llvm-ar bash toolchain/build-all.sh
PATH=/usr/lib/llvm-22/bin:$PATH VARIANT=120 TESTER=1 bash native/one/build.sh
PS5_PAYLOAD_SDK=$PWD/toolchain/ps5-payload-sdk LLVM_BIN=/usr/lib/llvm-22/bin \
  PAYLOAD=$PWD/native/one/ps5-fg-tester.elf OUT=auto-gamesub.elf bash native/auto/build.sh
```

Gotchas: check the tree out with LF line endings (a Windows checkout with `core.autocrlf=true` breaks the shell
scripts), and set `AR=llvm-ar` (without it the Mesa table is not stripped and the module overflows its 32 MiB region).

## Tests (on a Windows PC, in ps5-gamesub)

- `tests/mvfg_e2e.cpp`: the payload's HUD and bridge against this fork's `gssub.inc`, `menu.inc`'s `menu_pic` /
  `pic_*` (cut out verbatim) and `menu_draw.h`'s `md_copy_frame`: bring-up (96 tiles in ordinary memory, nothing of
  the game touched), SDR and HDR pixel-exact, a slow menu thread, SDR -> HDR switch, malformed pictures, heartbeat
  loss, a new payload, and a game capped to 48 tiles (`g_gs_cap_tiles`) where the lean payload's captions still show
  whole. The pictures only ever land in the buffers, the block writes only in the block.
- `tests/display_format_eq.cpp`: the payload's conversion against `md_convert_fm`, 14 million texels.
