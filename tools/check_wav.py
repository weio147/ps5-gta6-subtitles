#!/usr/bin/env python3
"""Can a recording be recognised against the GameSub packs? (PC-side sanity check)

Slides a window over a WAV, extracts audfprint landmarks with GameSub's own Python
analyzer (Veyra-LocalizationPlus scripts/gamesub/python/gamesub/vendor/landmark.py),
looks each hash up in packs/<kind>/fp_index.bin (GSFPIDX1) and votes on
(track, time offset), like the engine's first stage. Prints the best candidates
per window with the subtitle cue at that position.

usage: python check_wav.py capture.wav <packs dir> <Veyra scripts/gamesub/python dir>
       [--window 5] [--step 2.5] [--kinds radio music npc]
"""
import argparse
import sqlite3
import struct
import sys
import wave
from pathlib import Path

import numpy as np
from scipy.signal import resample_poly

RATE = 11025
HOP = 256


def load_wav(path):
    with wave.open(str(path), "rb") as w:
        ch, sw, sr, n = w.getnchannels(), w.getsampwidth(), w.getframerate(), w.getnframes()
        raw = w.readframes(n)
    if sw != 2:
        raise SystemExit("expects 16-bit PCM")
    y = np.frombuffer(raw, dtype="<i2").astype(np.float32).reshape(-1, ch) / 32768.0
    mono = y.mean(axis=1)
    from math import gcd
    g = gcd(sr, RATE)
    return resample_poly(mono, RATE // g, sr // g).astype(np.float32), sr, ch


class Index:
    def __init__(self, pack):
        fp = pack / "fp_index.bin"
        with fp.open("rb") as f:
            h = struct.unpack("<8s10I2Q", f.read(64))
        self.hash_bits, self.frame_bits, self.max_postings = h[6], h[7], h[8]
        total, post_off = h[11], h[12]
        self.offsets = np.memmap(fp, dtype="<u4", mode="r", offset=64, shape=((1 << self.hash_bits) + 1,))
        self.postings = np.memmap(fp, dtype="<u4", mode="r", offset=post_off, shape=(total,))
        self.db = sqlite3.connect(f"file:{pack / 'subtitles.sqlite'}?mode=ro", uri=True)

    def vote(self, hashes):
        """hashes: (N, 2) [time_frame, hash] -> list of (votes, track, offset_frames)"""
        if len(hashes) == 0:
            return []
        t = hashes[:, 0].astype(np.int64)
        h = hashes[:, 1].astype(np.int64) & ((1 << self.hash_bits) - 1)
        lo = self.offsets[h].astype(np.int64)
        hi = self.offsets[h + 1].astype(np.int64)
        cnt = hi - lo
        keep = (cnt > 0) & (cnt <= self.max_postings)
        t, lo, cnt = t[keep], lo[keep], cnt[keep]
        if len(t) == 0:
            return []
        idx = np.repeat(lo, cnt) + (np.arange(cnt.sum()) - np.repeat(np.cumsum(cnt) - cnt, cnt))
        p = self.postings[idx].astype(np.int64)
        tq = np.repeat(t, cnt)
        track = p >> self.frame_bits
        frame = p & ((1 << self.frame_bits) - 1)
        key = (track << 32) | ((frame - tq) & 0xFFFFFFFF)
        u, c = np.unique(key, return_counts=True)
        order = np.argsort(-c)[:5]
        out = []
        for i in order:
            off = int(u[i] & 0xFFFFFFFF)
            if off >= 1 << 31:
                off -= 1 << 32
            out.append((int(c[i]), int(u[i] >> 32), off))
        return out

    def describe(self, track, pos):
        r = self.db.execute("select title, duration, station_zh from tracks where n=?", (track,)).fetchone()
        cue = self.db.execute("select a, b, src, zh, speaker from cue where n=? and a<=? order by a desc limit 1",
                              (track, pos)).fetchone()
        return r, cue


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("wav", type=Path)
    ap.add_argument("packs", type=Path)
    ap.add_argument("gamesub_python", type=Path)
    ap.add_argument("--window", type=float, default=5.0)
    ap.add_argument("--step", type=float, default=2.5)
    ap.add_argument("--kinds", nargs="+", default=["radio", "music", "npc"])
    ap.add_argument("--min-votes", type=int, default=9)
    a = ap.parse_args()

    sys.path.insert(0, str(a.gamesub_python))
    from gamesub.vendor.landmark import Analyzer, landmarks2hashes

    y, sr, ch = load_wav(a.wav)
    print(f"{a.wav.name}: {len(y) / RATE:.1f} s ({sr} Hz, {ch} ch -> mono {RATE} Hz)")
    an = Analyzer(70)
    an.target_sr = RATE
    idx = {k: Index(a.packs / k) for k in a.kinds}

    win, step = int(a.window * RATE), int(a.step * RATE)
    for s in range(0, max(1, len(y) - win + 1), step):
        seg = y[s:s + win]
        hashes = np.asarray(landmarks2hashes(an.peaks2landmarks(an.find_peaks(seg, RATE))))
        line = f"[{s / RATE:5.1f}-{(s + len(seg)) / RATE:5.1f}s] {len(hashes):4d} hashes"
        print(line)
        for k, ix in idx.items():
            top = ix.vote(hashes)
            if not top:
                print(f"    {k:5s}: -")
                continue
            v, tr, off = top[0]
            runner = top[1][0] if len(top) > 1 else 0
            pos = (off + len(seg) / HOP) * HOP / RATE  # track position at the window's end
            mark = "HIT " if v >= a.min_votes and v >= 1.55 * max(runner, 1) else "    "
            info, cue = ix.describe(tr, pos)
            title = (info[0] if info else "?")
            station = f" [{info[2]}]" if info and info[2] else ""
            text = f" | {cue[3] or cue[2]}" if cue else ""
            print(f"  {mark}{k:5s}: votes {v:3d} (next {runner:3d}) track {tr} '{title}'{station} @ {pos:6.1f}s{text}")


if __name__ == "__main__":
    main()
