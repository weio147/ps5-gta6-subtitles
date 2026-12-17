// The payload's to_display (src/hud/display_format.cpp) against ps5-mvfg's own md_convert_fm (dev HEAD menu_draw.h,
// the stock FM-radio layer's conversion; its tables are v0.9's byte for byte): every texel must come out the same.
// Build (from the ps5-gamesub folder, the dev-HEAD ps5-mvfg checkout next to it):
//   toolchain/llvm-mingw/bin/x86_64-w64-mingw32-clang++ -std=c++20 -O2 -mavx2 -w -I../ps5-mvfg/native/m3b3 -Isrc/hud \
//     tests/display_format_eq.cpp src/hud/display_format.cpp -static -o display_format_eq.exe
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <random>
#include <vector>
#include "display_format.hpp"
#include "menu_draw.h"

int main() {
    // every alpha with every colour code on one channel (the others random), then random premultiplied texels in
    // runs, as text and panels make them (the run cache), and out-of-range ones (a colour above its alpha)
    std::vector<uint32_t> src;
    std::vector<uint8_t> a;
    std::mt19937 rng(12345);
    for (uint32_t al = 0; al < 256; al++)
        for (uint32_t c = 0; c < 256; c++) {
            const uint32_t g = rng() & 0xff, b = rng() & 0xff;
            src.push_back(c | (g << 8) | (b << 16));
            a.push_back((uint8_t)al);
        }
    for (int i = 0; i < 4000000; i++) {
        const uint32_t al = rng() % 256;
        auto ch = [&] { return al ? rng() % (al + 1) : 0u; };
        const uint32_t w = ch() | (ch() << 8) | (ch() << 16);
        const int run = 1 + (int)(rng() % 6);
        for (int k = 0; k < run; k++) src.push_back(w), a.push_back((uint8_t)al);
    }
    const size_t n = src.size();
    long bad = 0;
    for (int hdr = 0; hdr < 2; hdr++) {
        std::vector<uint32_t> c1(n, 0x11111111u), c2(n, 0x11111111u);
        std::vector<uint8_t> a1(n, 0x22), a2(n, 0x22);
        md_convert_fm(src.data(), a.data(), n, false, c1.data(), a1.data(), hdr != 0);
        gamesub::hud::to_display(src.data(), a.data(), n, hdr != 0, c2.data(), a2.data());
        long b = 0;
        for (size_t i = 0; i < n; i++)
            if (c1[i] != c2[i] || a1[i] != a2[i]) {
                if (b < 5)
                    printf("  %s texel %zu (%08x a %u): ps5-mvfg %08x/%u, payload %08x/%u\n", hdr ? "HDR" : "SDR", i,
                           src[i], a[i], c1[i], a1[i], c2[i], a2[i]);
                b++;
            }
        // in place, as the payload converts its cached rects
        std::vector<uint32_t> c3(src);
        std::vector<uint8_t> a3(a);
        gamesub::hud::to_display(c3.data(), a3.data(), n, hdr != 0, c3.data(), a3.data());
        for (size_t i = 0; i < n; i++)
            if (c3[i] != c1[i] || (hdr && a3[i] != a1[i])) b++;
        printf("%s: %zu texels, %ld differ\n", hdr ? "HDR" : "SDR", n, b);
        bad += b;
    }
    printf(bad ? "display format: FAILED\n" : "display format: identical to ps5-mvfg's\n");
    return bad ? 1 : 0;
}
