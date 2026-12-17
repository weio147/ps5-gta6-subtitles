#!/usr/bin/env python3
"""GameSub 2.2.x police data -> the PS5 police pack (packs/police).

    python tools/build_police_pack.py <GameSub dir> <out packs/police dir> [--android-tool <build_police_pack.py>]

<GameSub dir> holds police/<edition>/ and .distribution/police/<edition>/ (extracted from the full resource zip).
Output, all read by the payload without SQLite:
    fp_index.bin          GSFPIDX1 inverted index (the Android tool's build_fp_index: needs numba), ~730 MB
    dct.entries.bin       WVT1 waveform template entries (12 B each)
    dct.packets.bin       the templates (decompressed from .zst), ~1.2 GB
    spectral.entries.bin  SPF1 spectral template entries
    spectral.packets.bin
    subs.bin              GSSUB1, kind police: one track slot per police track, tracks of one canonical line share
                          its cue run; SubsCue.reserved = the speaker role (see ROLE below)

Needs numpy, numba, zstandard.
"""
import argparse
import importlib.util
import json
import shutil
import sqlite3
import struct
import sys
import time
from pathlib import Path

import numpy as np
import zstandard

HEADER = struct.Struct("<8sIIII5QI3I")   # 80 bytes (src/common/subs_format.hpp)
TRACK = struct.Struct("<dIIIIII")         # 32 bytes
CUE = struct.Struct("<ffIIII")            # 24 bytes
KIND_POLICE = 3

# The payload's police roles (Veyra PoliceChannelOverlay captionRole / police_metadata.ROLES)
ROLE = {"": 0, "dispatcher": 1, "officer": 2, "air_dispatch": 3, "military": 4, "air_unit": 5}
CATEGORY_ROLE = {"dispatch_central": "dispatcher", "dispatch_heli": "air_dispatch", "police_radio": "officer"}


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


def unzst(src: Path, dst: Path):
    if dst.exists() and dst.stat().st_mtime >= src.stat().st_mtime:
        return
    tmp = dst.with_suffix(dst.suffix + ".part")
    with src.open("rb") as fi, tmp.open("wb") as fo:
        zstandard.ZstdDecompressor().copy_stream(fi, fo, write_size=1 << 22)
    tmp.replace(dst)


def roles_by_asset(meta_db: Path):
    """asset id -> role name, from the verified metadata (ui_annotation.speaker_role, else the category)."""
    db = sqlite3.connect(f"file:{meta_db}?mode=ro", uri=True)
    out = {}
    q = ("select asset_id, json_extract(metadata_json, '$.ui_annotation.speaker_role'), "
         "json_extract(metadata_json, '$.category') from audio_metadata")
    for aid, role, cat in db.execute(q):
        r = role or CATEGORY_ROLE.get(cat or "", "")
        if r in ROLE:
            out[aid] = r
    db.close()
    return out


def build_subs(dist: Path, work: Path, out: Path):
    t0 = time.perf_counter()
    tracks_db = work / "unified.tracks.sqlite"
    subs_db = work / "unified.subtitles.zh-Hans.sqlite"
    meta_db = work / "police-metadata.sqlite"
    unzst(dist / "unified.tracks.sqlite.zst", tracks_db)
    unzst(dist / "unified.subtitles.zh-Hans.sqlite.zst", subs_db)
    unzst(dist / "police-metadata.sqlite.zst", meta_db)
    roles = roles_by_asset(meta_db)
    print(f"      roles from metadata: {len(roles)}")

    t = sqlite3.connect(f"file:{tracks_db}?mode=ro", uri=True)
    s = sqlite3.connect(f"file:{subs_db}?mode=ro", uri=True)
    strings = Strings()
    strings.add("警察")
    # canonical line -> its cue run
    cues = []
    canon_run = {}
    by_canon = {}
    for aid, a, b, src, zh, sp in s.execute("select audio_id, a, b, src, zh, speaker from subtitle_cue"):
        by_canon.setdefault(aid, []).append((float(a or 0.0), float(b if b is not None else a or 0.0), src, zh, sp or ""))
    role_count = {}
    for aid, rows in by_canon.items():
        rows.sort(key=lambda r: (r[0], r[1]))
        begin = len(cues)
        for a, b, src, zh, sp in rows:
            role = sp if sp in ("military", "air_unit") else roles.get(aid, "")
            role_count[role] = role_count.get(role, 0) + 1
            cues.append((a, max(a, b), strings.add(src), strings.add(zh), strings.add(sp), ROLE[role]))
        canon_run[aid] = (begin, len(rows))
    print(f"      cue roles: {role_count}")

    max_n = t.execute("select max(n) from tracks").fetchone()[0]
    slots = max_n + 1
    durations = {n: d for n, d in t.execute("select n, duration from tracks")}
    track_rec = bytearray(slots * TRACK.size)
    with_cues = 0
    for n, src_id, canon in t.execute("select n, source_asset_id, canonical_source_id from reference_sources"):
        run = canon_run.get(canon) or canon_run.get(src_id)
        begin, cnt = run if run else (0, 0)
        with_cues += 1 if cnt else 0
        TRACK.pack_into(track_rec, n * TRACK.size, float(durations.get(n) or 0.0), begin, cnt, 0, 0, 0, 0)

    off_tracks = align8(HEADER.size)
    off_cues = align8(off_tracks + len(track_rec))
    off_strings = align8(off_cues + len(cues) * CUE.size)
    total = off_strings + len(strings.buf)
    buf = bytearray(total)
    HEADER.pack_into(buf, 0, b"GSSUB1\0\0", 1, KIND_POLICE, slots, len(cues), off_tracks, off_cues, off_strings,
                     len(strings.buf), total, 1, 0, 0, 0)
    buf[off_tracks:off_tracks + len(track_rec)] = track_rec
    for i, rec in enumerate(cues):
        CUE.pack_into(buf, off_cues + i * CUE.size, *rec)
    buf[off_strings:] = strings.buf
    tmp = out.with_suffix(".tmp")
    tmp.write_bytes(buf)
    tmp.replace(out)

    # spot check
    b = out.read_bytes()
    strs = b[off_strings:]
    def st(o):
        return strs[o:strs.index(b"\0", o)].decode("utf-8")
    for n, canon in t.execute("select n, canonical_source_id from reference_sources order by random() limit 50"):
        dur, begin, cnt = TRACK.unpack_from(b, off_tracks + n * TRACK.size)[:3]
        want = s.execute("select zh from subtitle_cue where audio_id=? order by a, b", (canon,)).fetchall()
        assert cnt == len(want), (n, cnt, len(want))
        for i, (zh,) in enumerate(want):
            assert st(CUE.unpack_from(b, off_cues + (begin + i) * CUE.size)[3]) == (zh or "").strip()
    print(f"      subs.bin {total / 1048576:.1f} MiB: {slots - 1} tracks ({with_cues} with a line), {len(cues)} cues, "
          f"strings {len(strings.buf) / 1048576:.1f} MiB in {time.perf_counter() - t0:.0f} s")


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("gamesub_dir", type=Path)
    ap.add_argument("out_dir", type=Path)
    ap.add_argument("--android-tool", type=Path,
                    default=Path(__file__).resolve().parents[2] / "gtavi-radio-zh-android-master/tools/build_police_pack.py")
    ap.add_argument("--work", type=Path, help="where the decompressed SQLite files go (default: next to the .zst)")
    ap.add_argument("--skip-index", action="store_true")
    a = ap.parse_args()

    dist = next((a.gamesub_dir / ".distribution/police").glob("*/unified.postings.index.json")).parent
    police = next((a.gamesub_dir / "police").glob("*/unified.dct.entries.npy")).parent
    work = a.work or dist
    out = a.out_dir
    out.mkdir(parents=True, exist_ok=True)
    print(f"police data: {dist.name}")

    if not a.skip_index:
        spec = importlib.util.spec_from_file_location("android_police", a.android_tool)
        mod = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(mod)
        meta = mod.build_fp_index(dist, out / "fp_index.bin")
        print(f"      index: {meta}")

    print("templates ...")
    np.load(police / "unified.dct.entries.npy", allow_pickle=False).tofile(out / "dct.entries.bin")
    np.load(police / "unified.spectral.entries.npy", allow_pickle=False).tofile(out / "spectral.entries.bin")
    shutil.copyfile(police / "unified.spectral.packets.bin", out / "spectral.packets.bin")
    unzst(dist / "unified.dct.packets.bin.zst", out / "dct.packets.bin")
    meta = json.loads((police / "unified.dct.templates.json").read_text(encoding="utf-8"))
    got = (out / "dct.packets.bin").stat().st_size
    assert got == meta["packet_bytes"], (got, meta["packet_bytes"])

    print("subtitles ...")
    build_subs(dist, work, out / "subs.bin")
    total = sum(f.stat().st_size for f in out.iterdir() if f.is_file())
    print(f"done: {out} ({total / 1048576:.0f} MiB)")


if __name__ == "__main__":
    main()
