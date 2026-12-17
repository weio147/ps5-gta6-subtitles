"""Subset the HUD fonts to the characters GameSub can show.

Source Han Sans SC is 16.5 MB a weight; the console only needs the glyphs of the subtitle packs plus a safety net
(GB 2312, ASCII, CJK and full-width punctuation). Output keeps the OFL licence files next to the fonts.

    python tools/subset_fonts.py <fonts in> <fonts out> <packs dir> [more packs dirs...]
"""
import os
import shutil
import struct
import sys

from fontTools import subset
from fontTools.ttLib import TTFont

FONTS = ["SourceHanSansSC-Regular.otf", "SourceHanSansSC-Medium.otf",
         "RobotoCondensed-Regular.ttf", "RobotoCondensed-Italic.ttf", "RobotoCondensed-Medium.ttf"]
LICENCES = ["OFL-SourceHanSans.txt", "OFL-RobotoCondensed.txt"]


def subs_strings(path):
    """Every string in a GSSUB1 file's string table (cue text, titles, stations)."""
    data = open(path, "rb").read()
    chars = set()
    # the string table is the tail of NUL-terminated UTF-8; decoding the whole file leniently is enough
    for part in data.split(b"\0"):
        try:
            chars.update(part.decode("utf-8"))
        except UnicodeDecodeError:
            pass
    return chars


def gb2312():
    out = set()
    for hi in range(0xA1, 0xF8):
        for lo in range(0xA1, 0xFF):
            try:
                out.update(bytes([hi, lo]).decode("gb2312"))
            except UnicodeDecodeError:
                pass
    return out


def main():
    src, dst, packs = sys.argv[1], sys.argv[2], sys.argv[3:]
    os.makedirs(dst, exist_ok=True)
    chars = set(chr(c) for c in range(0x20, 0x7F))
    chars |= set(" ·—…‘’“”♪　、。《》「」"
                 "『』【】！（），：；？～éèàñ")
    chars |= set(chr(c) for c in range(0xFF01, 0xFF5F))
    chars |= gb2312()
    from_packs = set()
    for d in packs:
        for root, _, files in os.walk(d):
            for f in files:
                if f == "subs.bin" or f.endswith(".subs.bin"):
                    from_packs |= subs_strings(os.path.join(root, f))
    from_packs = {c for c in from_packs if c.isprintable() and ord(c) >= 0x20}
    chars |= from_packs
    print(f"{len(chars)} characters ({len(from_packs)} from the packs)")
    text = "".join(sorted(chars))
    for name in FONTS:
        p = os.path.join(src, name)
        if not os.path.exists(p):
            print("missing", p)
            continue
        opts = subset.Options()
        opts.layout_features = ["kern", "liga", "vert", "palt"] if name.startswith("Source") else ["kern", "liga"]
        opts.name_IDs = ["*"]
        opts.name_languages = ["*"]
        opts.notdef_outline = True
        opts.hinting = False  # stb_truetype ignores hints
        opts.desubroutinize = False
        font = TTFont(p, lazy=False)
        sub = subset.Subsetter(options=opts)
        sub.populate(text=text)
        sub.subset(font)
        out = os.path.join(dst, name)
        font.save(out)
        print(f"{name}: {os.path.getsize(p) / 1048576:.1f} MB -> {os.path.getsize(out) / 1048576:.2f} MB, "
              f"{len(font.getGlyphOrder())} glyphs")
    for name in LICENCES:
        p = os.path.join(src, name)
        if os.path.exists(p):
            shutil.copy(p, os.path.join(dst, name))


if __name__ == "__main__":
    main()
