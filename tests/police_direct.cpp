// The police matcher on its own: each given track's template (11025 Hz) in 2.35 s windows every 0.25 s - what the
// nomination finds and what the matcher answers.
//   police_direct <packs/police dir> <track n>...
#include "police_matcher.hpp"
#include "subs_db.hpp"
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>
using namespace gamesub;
int main(int argc, char** argv) {
    if (argc < 3) return 1;
    const std::string dir = argv[1];
    std::string err;
    SubsDb subs;
    if (!subs.open(dir + "/subs.bin", err)) { std::printf("%s\n", err.c_str()); return 1; }
    PoliceMatcher pm;
    if (!pm.open(dir + "/fp_index.bin", dir, subs.durations(), err)) { std::printf("%s\n", err.c_str()); return 1; }
    PoliceConfig pc;
    const int phases = std::getenv("PHASES") ? std::atoi(std::getenv("PHASES")) : 4;
    pc.nomin_min_votes = 5; pc.nomin_fresh_sec = 0.9; pc.nomin_max_candidates = 8; pc.num_phases = phases; pc.extreme_mode = true;
    pm.set_config(pc);
    DctTemplateReader dct;
    dct.open(dir + "/dct.entries.bin", dir + "/dct.packets.bin", err);
    MatcherWorkspace ws;
    AudfprintExtractor ex;
    auto idx = std::make_shared<FpIndex>();
    idx->open(dir + "/fp_index.bin", err);
    for (int a = 2; a < argc; ++a) {
        const uint32_t n = static_cast<uint32_t>(std::strtoul(argv[a], nullptr, 10));
        const std::vector<float>* t = dct.get(n);
        if (!t) { std::printf("#%u no template\n", n); continue; }
        std::vector<float> pcm(11025, 0.f); // 1 s of silence first
        pcm.insert(pcm.end(), t->begin(), t->end());
        pcm.resize(pcm.size() + 11025, 0.f);
        float peak = 1e-6f;
        for (float v : pcm) peak = std::max(peak, std::abs(v));
        for (float& v : pcm) v *= 0.5f / peak;
        std::printf("#%u (%.2f s) %s\n", n, t->size() / 11025.0, subs.cue_by_index(n, 0).zh);
        const size_t win = static_cast<size_t>(2.35 * 11025);
        for (size_t end = 11025; end <= pcm.size(); end += 2756) {
            const size_t beg = end > win ? end - win : 0;
            std::vector<Nomination> c;
            const auto t0 = std::chrono::steady_clock::now();
            ws.nominate_candidates(*idx, ex, pcm.data() + beg, end - beg, 5, 0.9, 8, c, phases);
            const auto t1 = std::chrono::steady_clock::now();
            const MatchResult r = pm.match_window(ws, ex, pcm.data() + beg, end - beg, end / 11025.0, 9);
            const auto t2 = std::chrono::steady_clock::now();
            std::printf("  t=%.2f [nominate %.1f ms, match %.1f ms] nominated %zu", end / 11025.0,
                        std::chrono::duration<double, std::milli>(t1 - t0).count(),
                        std::chrono::duration<double, std::milli>(t2 - t1).count(), c.size());
            for (size_t i = 0; i < c.size() && i < 3; ++i) std::printf(" [#%u v%u s%.1f p%.2f]", c[i].track_n, c[i].count, c[i].score, c[i].pos);
            std::printf(" -> %s", r.valid ? "MATCH" : "-");
            if (r.valid) std::printf(" #%u @%.2f stage %d conf %.2f", r.track_n, r.offset_seconds, r.match_stage, r.confidence);
            std::printf("\n");
        }
    }
    return 0;
}
