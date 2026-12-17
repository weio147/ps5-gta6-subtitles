// A police test recording for the PC replay: police lines decoded from the pack's WVT1 templates (the filtered
// reference audio, 11025 Hz), upsampled to 48 kHz and laid over a radio capture at a lower level, as the police
// channel sits over the game's other sound.
//   police_wav <packs/police dir> <background.wav (16-bit stereo 48 kHz)> <out.wav> <track n>...
#include "police_matcher.hpp"
#include "subs_db.hpp"
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>
static void wr32(FILE* f, uint32_t v) { std::fwrite(&v, 4, 1, f); }
static void wr16(FILE* f, uint16_t v) { std::fwrite(&v, 2, 1, f); }
int main(int argc, char** argv) {
    if (argc < 5) return 1;
    const std::string dir = argv[1];
    gamesub::DctTemplateReader dct;
    std::string err;
    if (!dct.open(dir + "/dct.entries.bin", dir + "/dct.packets.bin", err)) { std::printf("dct: %s\n", err.c_str()); return 1; }
    gamesub::SubsDb subs;
    if (!subs.open(dir + "/subs.bin", err)) { std::printf("subs: %s\n", err.c_str()); return 1; }
    // background: 16-bit stereo 48 kHz, data chunk found by a scan
    std::vector<int16_t> bg;
    if (std::strcmp(argv[2], "none") != 0) {
        FILE* f = std::fopen(argv[2], "rb");
        if (!f) return 1;
        std::vector<unsigned char> all;
        unsigned char b[65536];
        size_t n;
        while ((n = std::fread(b, 1, sizeof b, f)) > 0) all.insert(all.end(), b, b + n);
        std::fclose(f);
        size_t at = 12;
        while (at + 8 <= all.size() && std::memcmp(&all[at], "data", 4) != 0) at += 8 + (all[at + 4] | all[at + 5] << 8 | all[at + 6] << 16 | all[at + 7] << 24);
        at += 8;
        bg.resize((all.size() - at) / 2);
        std::memcpy(bg.data(), &all[at], bg.size() * 2);
    }
    const double bg_gain = 0.35, gap = 3.0;
    std::vector<float> mono; // 48 kHz
    std::printf("lines:\n");
    double t = 2.0;
    for (int a = 4; a < argc; ++a) {
        const uint32_t n = static_cast<uint32_t>(std::strtoul(argv[a], nullptr, 10));
        const std::vector<float>* pcm = dct.get(n);
        if (!pcm || pcm->empty()) { std::printf("  #%u: no template\n", n); continue; }
        const gamesub::CueView c = subs.cue_by_index(n, 0);
        std::printf("  %5.1f s  #%u (%.2f s, role %u) %s | %s\n", t, n, pcm->size() / 11025.0, c.role, c.zh, c.src);
        const size_t at = static_cast<size_t>(t * 48000);
        const size_t len = static_cast<size_t>(pcm->size() * 48000.0 / 11025.0);
        if (mono.size() < at + len) mono.resize(at + len, 0.f);
        float peak = 1e-6f;
        for (float v : *pcm) peak = std::max(peak, std::fabs(v));
        for (size_t i = 0; i < len; ++i) {
            const double x = i * 11025.0 / 48000.0;
            const size_t k = static_cast<size_t>(x);
            const double fr = x - k;
            const float v0 = (*pcm)[k], v1 = k + 1 < pcm->size() ? (*pcm)[k + 1] : 0.f;
            mono[at + i] += static_cast<float>((v0 + (v1 - v0) * fr) / peak * 0.5);
        }
        t += len / 48000.0 + gap;
    }
    mono.resize(static_cast<size_t>((t + 2.0) * 48000), 0.f);
    FILE* o = std::fopen(argv[3], "wb");
    const uint32_t frames = static_cast<uint32_t>(mono.size());
    std::fwrite("RIFF", 1, 4, o); wr32(o, 36 + frames * 4); std::fwrite("WAVEfmt ", 1, 8, o);
    wr32(o, 16); wr16(o, 1); wr16(o, 2); wr32(o, 48000); wr32(o, 48000 * 4); wr16(o, 4); wr16(o, 16);
    std::fwrite("data", 1, 4, o); wr32(o, frames * 4);
    for (uint32_t i = 0; i < frames; ++i) {
        for (int ch = 0; ch < 2; ++ch) {
            const size_t j = (static_cast<size_t>(i) * 2 + ch) % (bg.empty() ? 1 : bg.size());
            const double v = mono[i] * 32767.0 + (bg.empty() ? 0 : bg[j] * bg_gain);
            wr16(o, static_cast<uint16_t>(static_cast<int16_t>(std::max(-32768.0, std::min(32767.0, v)))));
        }
    }
    std::fclose(o);
    std::printf("%s: %.1f s\n", argv[3], frames / 48000.0);
    return 0;
}
