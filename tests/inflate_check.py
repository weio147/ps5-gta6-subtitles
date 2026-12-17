"""Compare tests/inflate_check.cpp's output (stdin) with Python's zlib on the same police packets.
    inflate_check.exe <dir> N | python tests/inflate_check.py <dir>"""
import sys, zlib
import numpy as np
d = sys.argv[1]
de = np.fromfile(d + "/dct.entries.bin", dtype=np.dtype([("offset", "<u8"), ("bytes", "<u4")]))
se = np.fromfile(d + "/spectral.entries.bin", dtype=np.dtype([("track", "<u4"), ("offset", "<u4"), ("bytes", "<u4")]))
sp = open(d + "/spectral.packets.bin", "rb").read()
dp = open(d + "/dct.packets.bin", "rb")
def fnv(b):
    h = 1469598103934665603
    for x in b:
        h = ((h ^ x) * 1099511628211) & 0xFFFFFFFFFFFFFFFF
    return h
n = bad = 0
for line in sys.stdin:
    kind, i, ok, size, h = line.split()
    i = int(i)
    if kind == "d":
        dp.seek(int(de[i]["offset"])); pkt = dp.read(int(de[i]["bytes"])); want = zlib.decompress(pkt[20:])
    else:
        o, b = int(se[i]["offset"]), int(se[i]["bytes"]); want = zlib.decompress(sp[o + 9:o + b])
    n += 1
    if ok != "1" or int(size) != len(want) or int(h, 16) != fnv(want):
        bad += 1
        print("MISMATCH", kind, i, ok, size, len(want))
print(f"{n} packets compared, {bad} mismatches")
