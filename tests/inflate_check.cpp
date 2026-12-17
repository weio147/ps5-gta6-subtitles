// Decodes a sample of the police pack's WVT1 / SPF1 packets with src/common/inflate.cpp and prints an FNV-1a hash of
// each payload; tests/inflate_check.py compares them with Python's zlib.
//   inflate_check <packs/police dir> <count>
#include "inflate.hpp"
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>
#pragma pack(push, 1)
struct Dct { uint64_t offset; uint32_t bytes; };
struct Spf { uint32_t track, offset, bytes; };
#pragma pack(pop)
static std::vector<uint8_t> slurp(const char* p) {
    std::vector<uint8_t> v;
    FILE* f = std::fopen(p, "rb");
    if (!f) return v;
    std::fseek(f, 0, SEEK_END);
    v.resize(static_cast<size_t>(_ftelli64(f)));
    std::fseek(f, 0, SEEK_SET);
    if (!v.empty() && std::fread(v.data(), 1, v.size(), f) != v.size()) v.clear();
    std::fclose(f);
    return v;
}
static uint64_t fnv(const uint8_t* p, size_t n) {
    uint64_t h = 1469598103934665603ull;
    for (size_t i = 0; i < n; ++i) h = (h ^ p[i]) * 1099511628211ull;
    return h;
}
int main(int argc, char** argv) {
    if (argc < 3) return 1;
    const std::string dir = argv[1];
    const int count = std::atoi(argv[2]);
    std::vector<uint8_t> de = slurp((dir + "/dct.entries.bin").c_str()), se = slurp((dir + "/spectral.entries.bin").c_str()),
                         sp = slurp((dir + "/spectral.packets.bin").c_str());
    FILE* dp = std::fopen((dir + "/dct.packets.bin").c_str(), "rb");
    const size_t nd = de.size() / sizeof(Dct), ns = se.size() / sizeof(Spf);
    std::vector<uint8_t> pkt, out(1 << 22);
    int bad = 0;
    for (int k = 0; k < count; ++k) {
        const size_t i = (static_cast<size_t>(k) * 2654435761u) % nd;
        const Dct e = reinterpret_cast<const Dct*>(de.data())[i];
        if (!e.bytes) continue;
        pkt.resize(e.bytes);
        _fseeki64(dp, static_cast<long long>(e.offset), SEEK_SET);
        if (std::fread(pkt.data(), 1, e.bytes, dp) != e.bytes) return 2;
        size_t n = out.size();
        const bool ok = gamesub::zlib_uncompress(out.data(), n, pkt.data() + 20, pkt.size() - 20);
        if (!ok) ++bad;
        std::printf("d %zu %d %zu %016llx\n", i, ok, n, static_cast<unsigned long long>(ok ? fnv(out.data(), n) : 0));
    }
    for (int k = 0; k < count; ++k) {
        const size_t i = (static_cast<size_t>(k) * 2246822519u) % ns;
        const Spf e = reinterpret_cast<const Spf*>(se.data())[i];
        if (!e.bytes || e.offset + e.bytes > sp.size()) continue;
        size_t n = out.size();
        const bool ok = gamesub::zlib_uncompress(out.data(), n, sp.data() + e.offset + 9, e.bytes - 9);
        if (!ok) ++bad;
        std::printf("s %zu %d %zu %016llx\n", i, ok, n, static_cast<unsigned long long>(ok ? fnv(out.data(), n) : 0));
    }
    std::fprintf(stderr, "failed %d\n", bad);
    return 0;
}
