// Canonical-Huffman inflate after RFC 1951 (the decoding scheme of Mark Adler's puff.c: codes read bit by bit
// against per-length counts). Small and allocation-free; the police packets it decodes are a few KB each.
#include "inflate.hpp"

#include <cstring>

namespace gamesub {
namespace {

constexpr int kMaxBits = 15;
constexpr int kMaxLCodes = 286, kMaxDCodes = 30, kFixLCodes = 288;

struct State {
    const uint8_t* in;
    size_t in_len, in_pos;
    uint32_t bitbuf;
    int bitcnt;
    uint8_t* out;
    size_t out_len, out_pos;
    bool bad;
};

struct Huffman {
    uint16_t count[kMaxBits + 1];
    uint16_t symbol[kFixLCodes];
};

inline int bits(State& s, int need) {
    uint32_t val = s.bitbuf;
    while (s.bitcnt < need) {
        if (s.in_pos == s.in_len) {
            s.bad = true;
            return 0;
        }
        val |= static_cast<uint32_t>(s.in[s.in_pos++]) << s.bitcnt;
        s.bitcnt += 8;
    }
    s.bitbuf = val >> need;
    s.bitcnt -= need;
    return static_cast<int>(val & ((1u << need) - 1u));
}

bool stored(State& s) {
    s.bitbuf = 0; // to the byte boundary
    s.bitcnt = 0;
    if (s.in_pos + 4 > s.in_len) return false;
    const unsigned len = s.in[s.in_pos] | (s.in[s.in_pos + 1] << 8);
    const unsigned nlen = s.in[s.in_pos + 2] | (s.in[s.in_pos + 3] << 8);
    s.in_pos += 4;
    if (len != (~nlen & 0xFFFFu)) return false;
    if (s.in_pos + len > s.in_len || s.out_pos + len > s.out_len) return false;
    std::memcpy(s.out + s.out_pos, s.in + s.in_pos, len);
    s.in_pos += len;
    s.out_pos += len;
    return true;
}

int decode(State& s, const Huffman& h) {
    int code = 0, first = 0, index = 0;
    for (int len = 1; len <= kMaxBits; ++len) {
        code |= bits(s, 1);
        if (s.bad) return -1;
        const int count = h.count[len];
        if (code - count < first) return h.symbol[index + (code - first)];
        index += count;
        first += count;
        first <<= 1;
        code <<= 1;
    }
    return -1;
}

/** < 0: over-subscribed; 0: complete; > 0: incomplete. */
int construct(Huffman& h, const uint16_t* length, int n) {
    std::memset(h.count, 0, sizeof h.count);
    for (int i = 0; i < n; ++i) h.count[length[i]]++;
    if (h.count[0] == n) return 0;
    int left = 1;
    for (int len = 1; len <= kMaxBits; ++len) {
        left <<= 1;
        left -= h.count[len];
        if (left < 0) return left;
    }
    uint16_t offs[kMaxBits + 1];
    offs[1] = 0;
    for (int len = 1; len < kMaxBits; ++len) offs[len + 1] = static_cast<uint16_t>(offs[len] + h.count[len]);
    for (int i = 0; i < n; ++i)
        if (length[i]) h.symbol[offs[length[i]]++] = static_cast<uint16_t>(i);
    return left;
}

bool codes(State& s, const Huffman& lencode, const Huffman& distcode) {
    static const uint16_t lbase[29] = {3,  4,  5,  6,  7,  8,  9,  10, 11,  13,  15,  17,  19,  23, 27,
                                       31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258};
    static const uint8_t lext[29] = {0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};
    static const uint16_t dbase[30] = {1,   2,   3,   4,   5,   7,    9,    13,   17,   25,   33,   49,   65,    97,    129,
                                       193, 257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577};
    static const uint8_t dext[30] = {0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13};
    for (;;) {
        int sym = decode(s, lencode);
        if (sym < 0) return false;
        if (sym < 256) {
            if (s.out_pos == s.out_len) return false;
            s.out[s.out_pos++] = static_cast<uint8_t>(sym);
        } else if (sym == 256) {
            return true;
        } else {
            sym -= 257;
            if (sym >= 29) return false;
            const size_t len = lbase[sym] + static_cast<size_t>(bits(s, lext[sym]));
            const int dsym = decode(s, distcode);
            if (dsym < 0 || dsym >= 30) return false;
            const size_t dist = dbase[dsym] + static_cast<size_t>(bits(s, dext[dsym]));
            if (s.bad || dist > s.out_pos || s.out_pos + len > s.out_len) return false;
            uint8_t* o = s.out + s.out_pos;
            const uint8_t* from = o - dist;
            for (size_t i = 0; i < len; ++i) o[i] = from[i]; // may overlap: byte by byte
            s.out_pos += len;
        }
    }
}

bool fixed(State& s) {
    static Huffman lencode, distcode;
    static bool built = false; // racy only in building the same tables twice
    if (!built) {
        uint16_t lengths[kFixLCodes];
        int i = 0;
        for (; i < 144; ++i) lengths[i] = 8;
        for (; i < 256; ++i) lengths[i] = 9;
        for (; i < 280; ++i) lengths[i] = 7;
        for (; i < kFixLCodes; ++i) lengths[i] = 8;
        construct(lencode, lengths, kFixLCodes);
        for (i = 0; i < kMaxDCodes; ++i) lengths[i] = 5;
        construct(distcode, lengths, kMaxDCodes);
        built = true;
    }
    return codes(s, lencode, distcode);
}

bool dynamic(State& s) {
    static const uint8_t order[19] = {16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15};
    uint16_t lengths[kMaxLCodes + kMaxDCodes];
    Huffman lencode, distcode;
    const int nlen = bits(s, 5) + 257, ndist = bits(s, 5) + 1, ncode = bits(s, 4) + 4;
    if (s.bad || nlen > kMaxLCodes || ndist > kMaxDCodes) return false;
    int index = 0;
    for (; index < ncode; ++index) lengths[order[index]] = static_cast<uint16_t>(bits(s, 3));
    for (; index < 19; ++index) lengths[order[index]] = 0;
    if (s.bad || construct(lencode, lengths, 19) != 0) return false;
    index = 0;
    while (index < nlen + ndist) {
        int sym = decode(s, lencode);
        if (sym < 0) return false;
        if (sym < 16) {
            lengths[index++] = static_cast<uint16_t>(sym);
        } else {
            uint16_t len = 0;
            if (sym == 16) {
                if (index == 0) return false;
                len = lengths[index - 1];
                sym = 3 + bits(s, 2);
            } else if (sym == 17) {
                sym = 3 + bits(s, 3);
            } else {
                sym = 11 + bits(s, 7);
            }
            if (s.bad || index + sym > nlen + ndist) return false;
            while (sym--) lengths[index++] = len;
        }
    }
    if (lengths[256] == 0) return false;
    int err = construct(lencode, lengths, nlen);
    if (err < 0 || (err > 0 && nlen - lencode.count[0] != 1)) return false;
    err = construct(distcode, lengths + nlen, ndist);
    if (err < 0 || (err > 0 && ndist - distcode.count[0] != 1)) return false;
    return codes(s, lencode, distcode);
}

} // namespace

bool inflate_raw(uint8_t* dst, size_t& dst_len, const uint8_t* src, size_t src_len, size_t* consumed) noexcept {
    State s{src, src_len, 0, 0, 0, dst, dst_len, 0, false};
    int last = 0;
    do {
        last = bits(s, 1);
        const int type = bits(s, 2);
        if (s.bad) return false;
        bool ok = false;
        if (type == 0) ok = stored(s);
        else if (type == 1) ok = fixed(s);
        else if (type == 2) ok = dynamic(s);
        if (!ok || s.bad) return false;
    } while (!last);
    dst_len = s.out_pos;
    if (consumed) *consumed = s.in_pos; // the bits left in bitbuf belong to the last byte taken
    return true;
}

bool zlib_uncompress(uint8_t* dst, size_t& dst_len, const uint8_t* src, size_t src_len) noexcept {
    if (src_len < 6) return false;
    const unsigned cmf = src[0], flg = src[1];
    if ((cmf & 0x0F) != 8 || (cmf >> 4) > 7 || ((cmf << 8) | flg) % 31 != 0 || (flg & 0x20)) return false;
    size_t used = 0, n = dst_len;
    if (!inflate_raw(dst, n, src + 2, src_len - 2, &used)) return false;
    const size_t at = 2 + used;
    if (at + 4 > src_len) return false;
    uint32_t a = 1, b = 0;
    for (size_t i = 0; i < n;) { // adler-32, in runs short enough not to overflow
        const size_t end = i + 5552 < n ? i + 5552 : n;
        for (; i < end; ++i) {
            a += dst[i];
            b += a;
        }
        a %= 65521u;
        b %= 65521u;
    }
    const uint32_t want = (static_cast<uint32_t>(src[at]) << 24) | (static_cast<uint32_t>(src[at + 1]) << 16) |
                          (static_cast<uint32_t>(src[at + 2]) << 8) | src[at + 3];
    if (((b << 16) | a) != want) return false;
    dst_len = n;
    return true;
}

} // namespace gamesub
