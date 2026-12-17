#!/usr/bin/env python3
"""subtitles.sqlite (Android pack) -> subs.bin (GSSUB1, see src/common/subs_format.hpp).

The PS5 payload maps subs.bin read-only and needs no SQLite. One file per pack:

    python make_subs.py <packs dir>            converts every <kind>/subtitles.sqlite
    python make_subs.py <subtitles.sqlite> <subs.bin> --kind radio

Layout (little endian, sections 8-byte aligned):
    header (80 B) | SubsTrack[track_slots] (32 B each) | SubsCue[cue_count] (24 B each) | strings
"""
import argparse
import sqlite3
import struct
import sys
from pathlib import Path

KINDS = {"radio": 0, "music": 1, "npc": 2, "police": 3}
HEADER = struct.Struct("<8sIIII5QI3I")   # 80 bytes
TRACK = struct.Struct("<dIIIIII")         # 32 bytes
CUE = struct.Struct("<ffIIII")            # 24 bytes
NAMES = {"radio": "电台", "music": "音乐", "npc": "路人", "police": "警察"}

assert HEADER.size == 80 and TRACK.size == 32 and CUE.size == 24


def align8(n):
    return (n + 7) & ~7


class Strings:
    def __init__(self):
        self.buf = bytearray(b"\0")
        self.seen = {"": 0}

    def add(self, s):
        s = (s or "").strip()
        off = self.seen.get(s)
        if off is None:
            off = len(self.buf)
            self.buf += s.encode("utf-8") + b"\0"
            self.seen[s] = off
        return off


def convert(src: Path, dst: Path, kind: str):
    db = sqlite3.connect(f"file:{src}?mode=ro", uri=True)
    tracks = db.execute("select n, title, duration, station_zh, station_en, category from tracks order by n").fetchall()
    max_n = max((t[0] for t in tracks), default=0)
    slots = max_n + 1
    strings = Strings()
    strings.add(NAMES.get(kind, kind))

    cue_rows = []
    track_rec = [(0.0, 0, 0, 0, 0, 0, 0)] * slots
    cur = db.execute("select n, a, b, src, zh, speaker from cue order by n, a, b")
    by_track = {}
    for n, a, b, s, z, sp in cur:
        by_track.setdefault(n, []).append((a, b, s, z, sp))
    for n, title, dur, st_zh, st_en, cat in tracks:
        if n <= 0:
            continue
        cues = by_track.get(n, [])
        begin = len(cue_rows)
        for a, b, s, z, sp in cues:
            a = float(a or 0.0)
            b = float(b if b is not None else a)
            cue_rows.append((a, max(a, b), strings.add(s), strings.add(z), strings.add(sp), 0))
        track_rec[n] = (float(dur or 0.0), begin, len(cues), strings.add(title), strings.add(st_zh),
                        strings.add(st_en), strings.add(cat))

    off_tracks = align8(HEADER.size)
    off_cues = align8(off_tracks + slots * TRACK.size)
    off_strings = align8(off_cues + len(cue_rows) * CUE.size)
    total = off_strings + len(strings.buf)

    out = bytearray(total)
    HEADER.pack_into(out, 0, b"GSSUB1\0\0", 1, KINDS.get(kind, 4), slots, len(cue_rows),
                     off_tracks, off_cues, off_strings, len(strings.buf), total, 1, 0, 0, 0)
    for n, rec in enumerate(track_rec):
        TRACK.pack_into(out, off_tracks + n * TRACK.size, *rec)
    for i, rec in enumerate(cue_rows):
        CUE.pack_into(out, off_cues + i * CUE.size, *rec)
    out[off_strings:off_strings + len(strings.buf)] = strings.buf

    tmp = dst.with_suffix(".tmp")
    tmp.write_bytes(out)
    tmp.replace(dst)
    verify(dst, db, kind)
    print(f"{kind}: {dst} {total / 1e6:.1f} MB, {len(tracks)} tracks (slots {slots}), {len(cue_rows)} cues, "
          f"strings {len(strings.buf) / 1e6:.1f} MB")


def verify(path: Path, db, kind):
    b = path.read_bytes()
    h = HEADER.unpack_from(b, 0)
    assert h[0] == b"GSSUB1\0\0" and h[1] == 1 and h[9] == len(b)
    slots, ncue, off_t, off_c, off_s, sbytes = h[3], h[4], h[5], h[6], h[7], h[8]
    strs = b[off_s:off_s + sbytes]

    def s(off):
        return strs[off:strs.index(b"\0", off)].decode("utf-8")

    # spot-check a few tracks against SQLite
    rows = db.execute("select n, title from tracks order by random() limit 25").fetchall()
    for n, title in rows:
        dur, begin, cnt, t_off = TRACK.unpack_from(b, off_t + n * TRACK.size)[:4]
        assert s(t_off) == (title or "").strip(), (n, s(t_off), title)
        want = db.execute("select a, zh from cue where n=? order by a, b", (n,)).fetchall()
        assert cnt == len(want), (n, cnt, len(want))
        for i, (a, zh) in enumerate(want[:5]):
            ca, cb, src_off, zh_off = CUE.unpack_from(b, off_c + (begin + i) * CUE.size)[:4]
            assert abs(ca - float(a or 0)) < 1e-3 and s(zh_off) == (zh or "").strip()
        starts = [CUE.unpack_from(b, off_c + (begin + i) * CUE.size)[0] for i in range(cnt)]
        assert starts == sorted(starts), n
    assert ncue <= (len(b) - off_c) // CUE.size


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("src", type=Path)
    ap.add_argument("dst", type=Path, nargs="?")
    ap.add_argument("--kind", choices=sorted(KINDS), help="pack kind when converting one file")
    a = ap.parse_args()
    if a.src.is_dir():
        for kind in ("radio", "music", "npc", "police"):
            src = a.src / kind / "subtitles.sqlite"
            if src.exists():
                convert(src, a.src / kind / "subs.bin", kind)
    else:
        if not a.dst or not a.kind:
            sys.exit("give <subtitles.sqlite> <subs.bin> --kind <kind>")
        convert(a.src, a.dst, a.kind)


if __name__ == "__main__":
    main()
