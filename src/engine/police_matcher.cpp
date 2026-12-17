#include "police_matcher.hpp"

#include "inflate.hpp" // our own zlib decoder (the PS5 SDK has no userland zlib)

#include <algorithm>
#include <cmath>
#include <cstring>

namespace gamesub {

namespace {

constexpr double kPi = 3.1415926535897932384626433832795;

inline int seek64(std::FILE* f, uint64_t offset) {
#ifdef _WIN32
    return _fseeki64(f, static_cast<__int64>(offset), SEEK_SET);
#else
    return ::fseeko(f, static_cast<off_t>(offset), SEEK_SET);
#endif
}

inline uint64_t file_size64(std::FILE* f) {
#ifdef _WIN32
    _fseeki64(f, 0, SEEK_END);
    const __int64 sz = _ftelli64(f);
    return sz > 0 ? static_cast<uint64_t>(sz) : 0;
#else
    ::fseeko(f, 0, SEEK_END);
    const off_t sz = ::ftello(f);
    return sz > 0 ? static_cast<uint64_t>(sz) : 0;
#endif
}

inline float f16_to_f32(uint16_t h) noexcept {
    const uint32_t sign = static_cast<uint32_t>(h & 0x8000u) << 16;
    const uint32_t exp = (h >> 10) & 0x1Fu;
    const uint32_t mant = h & 0x03FFu;
    uint32_t f32 = 0;
    if (exp == 0) {
        if (mant == 0) {
            f32 = sign;
        } else {
            uint32_t m = mant;
            uint32_t e = 127 - 14;
            while ((m & 0x0400u) == 0) {
                m <<= 1;
                --e;
            }
            m &= 0x03FFu;
            f32 = sign | (e << 23) | (m << 13);
        }
    } else if (exp == 31) {
        f32 = sign | 0x7F800000u | (mant << 13);
    } else {
        f32 = sign | ((exp + (127 - 15)) << 23) | (mant << 13);
    }
    float out = 0.0f;
    std::memcpy(&out, &f32, sizeof(out));
    return out;
}

inline uint32_t read_u32_le(const uint8_t* p) noexcept {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

inline uint16_t read_u16_le(const uint8_t* p) noexcept {
    return static_cast<uint16_t>(p[0]) | (static_cast<uint16_t>(p[1]) << 8);
}

void unpack_lsb_bits(const uint8_t* data, size_t bits_per_val, size_t count, uint32_t* out) noexcept {
    const size_t total_bits = bits_per_val * count;
    size_t bit_idx = 0;
    for (size_t i = 0; i < count; ++i) {
        uint32_t val = 0;
        for (size_t b = 0; b < bits_per_val && bit_idx < total_bits; ++b, ++bit_idx) {
            const uint8_t byte = data[bit_idx >> 3];
            const uint32_t bit = (byte >> (bit_idx & 7)) & 1u;
            val |= (bit << b);
        }
        out[i] = val;
    }
}

void fft512_local(
    std::array<double, 512>& re,
    std::array<double, 512>& im,
    const std::array<double, 512>& cos_t,
    const std::array<double, 512>& sin_t) noexcept {
    constexpr int N = 512;
    for (int i = 1, j = 0; i < N; ++i) {
        int bit = N >> 1;
        for (; j & bit; bit >>= 1) j ^= bit;
        j ^= bit;
        if (i < j) {
            std::swap(re[i], re[j]);
            std::swap(im[i], im[j]);
        }
    }
    for (int len = 2; len <= N; len <<= 1) {
        const int half = len >> 1;
        const int step = N / len;
        for (int i = 0; i < N; i += len) {
            for (int j = 0; j < half; ++j) {
                const int tw = j * step;
                const double wr = cos_t[tw];
                const double wi = sin_t[tw];
                const int u = i + j;
                const int v = u + half;
                const double tr = re[v] * wr - im[v] * wi;
                const double ti = re[v] * wi + im[v] * wr;
                re[v] = re[u] - tr;
                im[v] = im[u] - ti;
                re[u] += tr;
                im[u] += ti;
            }
        }
    }
}

inline float dot_f32(const float* a, const float* b, size_t n) noexcept {
    float s0 = 0.0f, s1 = 0.0f, s2 = 0.0f, s3 = 0.0f;
    size_t i = 0;
    for (; i + 4 <= n; i += 4) {
        s0 += a[i] * b[i];
        s1 += a[i + 1] * b[i + 1];
        s2 += a[i + 2] * b[i + 2];
        s3 += a[i + 3] * b[i + 3];
    }
    float s = (s0 + s1) + (s2 + s3);
    for (; i < n; ++i) s += a[i] * b[i];
    return s;
}

// 2nd-order Butterworth high-pass at 650 Hz @ 11025 Hz (strips car engine roar < 650 Hz)
void highpass_650(const float* in, size_t n, std::vector<float>& out) {
    const double w0 = 2.0 * kPi * 650.0 / 11025.0;
    const double cs = std::cos(w0);
    const double alpha = std::sin(w0) / (2.0 * 0.7071067811865476);
    const double a0 = 1.0 + alpha;
    const double b0 = ((1.0 + cs) * 0.5) / a0;
    const double b1 = (-(1.0 + cs)) / a0;
    const double b2 = b0;
    const double a1 = (-2.0 * cs) / a0;
    const double a2 = (1.0 - alpha) / a0;
    out.resize(n);
    double z1 = 0.0, z2 = 0.0;
    for (size_t i = 0; i < n; ++i) {
        const double x = static_cast<double>(in[i]);
        const double y = b0 * x + z1;
        z1 = b1 * x - a1 * y + z2;
        z2 = b2 * x - a2 * y;
        out[i] = static_cast<float>(y);
    }
}

} // namespace

// ============================================================================
// DctTemplateReader (WVT1)
// ============================================================================

DctTemplateReader::DctTemplateReader() {
    // Precompute 176x176 orthonormal IDCT-II matrix:
    // idct176_[k * 176 + x] = alpha(k) * cos(pi * k * (2x + 1) / (2 * 176))
    constexpr int W = 176;
    idct176_.resize(W * W);
    const double s0 = std::sqrt(1.0 / static_cast<double>(W));
    const double sk = std::sqrt(2.0 / static_cast<double>(W));
    for (int k = 0; k < W; ++k) {
        const double alpha = (k == 0) ? s0 : sk;
        for (int x = 0; x < W; ++x) {
            const double angle = kPi * static_cast<double>(k) * (2.0 * static_cast<double>(x) + 1.0) / (2.0 * static_cast<double>(W));
            idct176_[static_cast<size_t>(k) * W + x] = static_cast<float>(alpha * std::cos(angle));
        }
    }
}

DctTemplateReader::~DctTemplateReader() {
    close();
}

bool DctTemplateReader::open(const std::string& entries_path, const std::string& packets_path, std::string& out_error) {
    close();
    std::FILE* ef = std::fopen(entries_path.c_str(), "rb");
    if (!ef) {
        out_error = "Cannot open dct.entries.bin: " + entries_path;
        return false;
    }
    const uint64_t esz = file_size64(ef);
    if (esz < sizeof(Entry) || (esz % sizeof(Entry)) != 0) {
        std::fclose(ef);
        out_error = "Invalid dct.entries.bin size";
        return false;
    }
    entries_.resize(static_cast<size_t>(esz / sizeof(Entry)));
    seek64(ef, 0);
    if (std::fread(entries_.data(), sizeof(Entry), entries_.size(), ef) != entries_.size()) {
        std::fclose(ef);
        entries_.clear();
        out_error = "Failed reading dct.entries.bin";
        return false;
    }
    std::fclose(ef);

    packets_file_ = std::fopen(packets_path.c_str(), "rb");
    if (!packets_file_) {
        entries_.clear();
        out_error = "Cannot open dct.packets.bin: " + packets_path;
        return false;
    }
    packets_size_ = file_size64(packets_file_);
    return true;
}

void DctTemplateReader::close() {
    if (packets_file_) {
        std::fclose(packets_file_);
        packets_file_ = nullptr;
    }
    packets_size_ = 0;
    entries_.clear();
    cache_map_.clear();
    cache_list_.clear();
}

const std::vector<float>* DctTemplateReader::get(uint32_t track_n) {
    auto it = cache_map_.find(track_n);
    if (it != cache_map_.end()) {
        cache_list_.splice(cache_list_.begin(), cache_list_, it->second);
        return &it->second->pcm;
    }
    if (!is_open() || track_n >= entries_.size()) return nullptr;
    const Entry e = entries_[track_n];
    if (e.bytes < 20 || e.offset + e.bytes > packets_size_) return nullptr;

    compressed_buf_.resize(e.bytes);
    if (seek64(packets_file_, e.offset) != 0) return nullptr;
    if (std::fread(compressed_buf_.data(), 1, e.bytes, packets_file_) != e.bytes) return nullptr;

    std::vector<float> pcm;
    if (!decode_packet(compressed_buf_.data(), compressed_buf_.size(), pcm)) return nullptr;

    cache_list_.push_front({track_n, std::move(pcm)});
    cache_map_[track_n] = cache_list_.begin();
    if (cache_list_.size() > 32) {
        const uint32_t victim = cache_list_.back().track_n;
        cache_map_.erase(victim);
        cache_list_.pop_back();
    }
    return &cache_list_.front().pcm;
}

bool DctTemplateReader::decode_packet(const uint8_t* packet, size_t size, std::vector<float>& out_pcm) {
    // Header: <4sBBHIIHH (20 bytes)
    if (size < 20 || std::memcmp(packet, "WVT1", 4) != 0) return false;
    const uint8_t kind = packet[4];
    const uint8_t levels = packet[5];
    const uint16_t width = read_u16_le(packet + 6);
    const uint32_t n = read_u32_le(packet + 8);
    const uint32_t blocks = read_u32_le(packet + 12);
    const uint16_t keep = read_u16_le(packet + 16);
    const uint16_t bits = read_u16_le(packet + 18);

    if (kind != 0 || levels != 4 || bits != 4 || n == 0) return false;
    if (!((width == 176 && keep == 176) || (width == 352 && keep == 2))) return false;
    if (blocks != (n + width - 1) / width) return false;

    const size_t pos_bytes = (keep == width) ? 0 : ((static_cast<size_t>(blocks) * keep * 9 + 7) / 8);
    const size_t q_bytes = (static_cast<size_t>(blocks) * keep * 4 + 7) / 8;
    const size_t payload_bytes = 4 * static_cast<size_t>(blocks) + pos_bytes + q_bytes;

    payload_buf_.resize(payload_bytes);
    size_t dst_len = payload_bytes;
    if (size < 20 || !zlib_uncompress(payload_buf_.data(), dst_len, packet + 20, size - 20) || dst_len != payload_bytes)
        return false;

    const uint8_t* p = payload_buf_.data();
    const uint8_t* scales_ptr = p + 2 * static_cast<size_t>(blocks);
    const uint8_t* pos_ptr = p + 4 * static_cast<size_t>(blocks);
    const uint8_t* q_ptr = pos_ptr + pos_bytes;

    std::vector<uint32_t> q_vals(static_cast<size_t>(blocks) * keep);
    unpack_lsb_bits(q_ptr, 4, q_vals.size(), q_vals.data());

    std::vector<uint32_t> indices;
    if (keep != width) {
        indices.resize(static_cast<size_t>(blocks) * keep);
        unpack_lsb_bits(pos_ptr, 9, indices.size(), indices.data());
    }

    out_pcm.assign(static_cast<size_t>(blocks) * width, 0.0f);

    if (keep == width && width == 176) {
        for (uint32_t b = 0; b < blocks; ++b) {
            const float scale = f16_to_f32(read_u16_le(scales_ptr + 2 * b));
            float* dst = out_pcm.data() + static_cast<size_t>(b) * 176;
            for (int k = 0; k < 176; ++k) {
                const uint32_t q = q_vals[static_cast<size_t>(b) * 176 + k];
                if (q == 7) continue;
                const float coeff = static_cast<float>(static_cast<int32_t>(q) - 7) * scale;
                const float* basis = &idct176_[static_cast<size_t>(k) * 176];
                for (int x = 0; x < 176; ++x) {
                    dst[x] += coeff * basis[x];
                }
            }
        }
    } else {
        // width == 352, keep == 2: exact 2-term orthonormal IDCT-II
        const double s0 = std::sqrt(1.0 / 352.0);
        const double sk = std::sqrt(2.0 / 352.0);
        for (uint32_t b = 0; b < blocks; ++b) {
            const float scale = f16_to_f32(read_u16_le(scales_ptr + 2 * b));
            float* dst = out_pcm.data() + static_cast<size_t>(b) * 352;
            for (int j = 0; j < 2; ++j) {
                const uint32_t k = indices[static_cast<size_t>(b) * 2 + j];
                if (k >= 352) return false;
                const uint32_t q = q_vals[static_cast<size_t>(b) * 2 + j];
                if (q == 7) continue;
                const double coeff = static_cast<double>(static_cast<int32_t>(q) - 7) * static_cast<double>(scale) * (k == 0 ? s0 : sk);
                const double step = kPi * static_cast<double>(k) / 352.0;
                const double half = step * 0.5;
                for (int x = 0; x < 352; ++x) {
                    dst[x] += static_cast<float>(coeff * std::cos(step * static_cast<double>(x) + half));
                }
            }
        }
    }

    out_pcm.resize(n);
    return true;
}

// ============================================================================
// SpectralTemplateReader (SPF1)
// ============================================================================

SpectralTemplateReader::~SpectralTemplateReader() {
    close();
}

bool SpectralTemplateReader::open(const std::string& entries_path, const std::string& packets_path, std::string& out_error) {
    close();
    std::FILE* ef = std::fopen(entries_path.c_str(), "rb");
    if (!ef) {
        out_error = "Cannot open spectral.entries.bin: " + entries_path;
        return false;
    }
    const uint64_t esz = file_size64(ef);
    if (esz < sizeof(Entry) || (esz % sizeof(Entry)) != 0) {
        std::fclose(ef);
        out_error = "Invalid spectral.entries.bin size";
        return false;
    }
    entries_.resize(static_cast<size_t>(esz / sizeof(Entry)));
    seek64(ef, 0);
    if (std::fread(entries_.data(), sizeof(Entry), entries_.size(), ef) != entries_.size()) {
        std::fclose(ef);
        entries_.clear();
        out_error = "Failed reading spectral.entries.bin";
        return false;
    }
    std::fclose(ef);

    packets_file_ = std::fopen(packets_path.c_str(), "rb");
    if (!packets_file_) {
        entries_.clear();
        out_error = "Cannot open spectral.packets.bin: " + packets_path;
        return false;
    }
    packets_size_ = file_size64(packets_file_);
    return true;
}

void SpectralTemplateReader::close() {
    if (packets_file_) {
        std::fclose(packets_file_);
        packets_file_ = nullptr;
    }
    packets_size_ = 0;
    entries_.clear();
    cache_map_.clear();
    cache_list_.clear();
}

const SpectralTemplateReader::Spectrum* SpectralTemplateReader::get(uint32_t track_n) {
    auto it = cache_map_.find(track_n);
    if (it != cache_map_.end()) {
        cache_list_.splice(cache_list_.begin(), cache_list_, it->second);
        return &it->second->second;
    }
    if (!is_open()) return nullptr;
    auto eit = std::lower_bound(entries_.begin(), entries_.end(), track_n,
        [](const Entry& e, uint32_t t) { return e.track < t; });
    if (eit == entries_.end() || eit->track != track_n) return nullptr;
    if (eit->bytes < 9 || static_cast<uint64_t>(eit->offset) + eit->bytes > packets_size_) return nullptr;

    compressed_buf_.resize(eit->bytes);
    if (seek64(packets_file_, eit->offset) != 0) return nullptr;
    if (std::fread(compressed_buf_.data(), 1, eit->bytes, packets_file_) != eit->bytes) return nullptr;

    Spectrum spec;
    if (!decode_packet(compressed_buf_.data(), compressed_buf_.size(), spec)) return nullptr;

    cache_list_.emplace_front(track_n, std::move(spec));
    cache_map_[track_n] = cache_list_.begin();
    if (cache_list_.size() > 32) {
        const uint32_t victim = cache_list_.back().first;
        cache_map_.erase(victim);
        cache_list_.pop_back();
    }
    return &cache_list_.front().second;
}

bool SpectralTemplateReader::decode_packet(const uint8_t* packet, size_t size, Spectrum& out_spec) {
    // Header: <4sIB (9 bytes)
    if (size < 9 || std::memcmp(packet, "SPF1", 4) != 0) return false;
    const uint32_t length = read_u32_le(packet + 4);
    const uint8_t kind = packet[8];
    if (kind != 2 || length == 0 || length > 3u * 11025u) return false;

    const uint32_t frames = (length >= 176) ? (1u + (length - 176u) / 220u) : 0u;
    const size_t mask_bytes = (frames + 7u) / 8u;
    const size_t expected = mask_bytes + 4u * frames;

    payload_buf_.resize(expected);
    size_t dst_len = expected;
    if (size < 9 || !zlib_uncompress(payload_buf_.data(), dst_len, packet + 9, size - 9) || dst_len != expected)
        return false;

    out_spec.samples = length;
    out_spec.frames = frames;
    out_spec.active.resize(frames);
    out_spec.shape.resize(static_cast<size_t>(frames) * 16);
    out_spec.motion.resize(static_cast<size_t>(frames) * 16);

    for (uint32_t i = 0; i < frames; ++i) {
        out_spec.active[i] = (payload_buf_[i >> 3] >> (i & 7)) & 1u;
        const uint8_t* row = payload_buf_.data() + mask_bytes + static_cast<size_t>(i) * 4;
        for (int b = 0; b < 16; ++b) {
            const uint8_t sb = (row[b >> 3] >> (b & 7)) & 1u;
            const uint8_t mb = (row[2 + (b >> 3)] >> (b & 7)) & 1u;
            out_spec.shape[static_cast<size_t>(i) * 16 + b] = sb ? 1.0f : -1.0f;
            out_spec.motion[static_cast<size_t>(i) * 16 + b] = mb ? 1.0f : -1.0f;
        }
    }
    return true;
}

// ============================================================================
// PoliceMatcher
// ============================================================================

PoliceMatcher::PoliceMatcher() {
    for (int i = 0; i < kSpfWidth; ++i) {
        spf_hann_[i] = static_cast<float>(
            0.5 * (1.0 - std::cos(2.0 * kPi * static_cast<double>(i + 1) / static_cast<double>(kSpfWidth + 1))));
    }
    for (int i = 0; i < kSpfFft / 2; ++i) {
        const double angle = -2.0 * kPi * static_cast<double>(i) / static_cast<double>(kSpfFft);
        spf_cos_[i] = std::cos(angle);
        spf_sin_[i] = std::sin(angle);
    }

    // 17 Bark-like triangular bands over [300, 3500] Hz
    std::array<double, kSpfBands> centers{};
    const double lo = std::asinh(300.0 / 650.0);
    const double hi = std::asinh(3500.0 / 650.0);
    for (int b = 0; b < kSpfBands; ++b) {
        const double t = lo + (hi - lo) * static_cast<double>(b) / static_cast<double>(kSpfBands - 1);
        centers[b] = 650.0 * std::sinh(t);
    }
    const double minimum = 0.95 * static_cast<double>(kRate) / static_cast<double>(kSpfWidth);
    spf_weights_.assign(static_cast<size_t>(kSpfRfft) * kSpfBands, 0.0f);
    std::array<double, kSpfBands> col_sum{};
    for (int f = 0; f < kSpfRfft; ++f) {
        const double hz = static_cast<double>(f) * static_cast<double>(kRate) / static_cast<double>(kSpfFft);
        if (hz < 220.0 || hz > 3800.0) continue;
        for (int b = 0; b < kSpfBands; ++b) {
            const double prev_c = (b == 0) ? 300.0 : centers[b - 1];
            const double next_c = (b + 1 == kSpfBands) ? 3500.0 : centers[b + 1];
            const double left = std::max(minimum, centers[b] - prev_c);
            const double right = std::max(minimum, next_c - centers[b]);
            const double dx = hz - centers[b];
            const double w = std::max(0.0, 1.0 - std::abs(dx) / (dx < 0.0 ? left : right));
            spf_weights_[static_cast<size_t>(f) * kSpfBands + b] = static_cast<float>(w);
            col_sum[b] += w;
        }
    }
    for (int f = 0; f < kSpfRfft; ++f) {
        for (int b = 0; b < kSpfBands; ++b) {
            if (col_sum[b] > 1e-9) {
                spf_weights_[static_cast<size_t>(f) * kSpfBands + b] /= static_cast<float>(col_sum[b]);
            }
        }
    }
}

bool PoliceMatcher::open(
    const std::string& fp_index_path,
    const std::string& pack_dir,
    const std::vector<double>& durations,
    std::string& out_error) {

    close();
    auto idx = std::make_shared<FpIndex>();
    if (!idx->open(fp_index_path, out_error)) return false;
    idx->set_track_durations(durations);

    if (!dct_.open(pack_dir + "/dct.entries.bin", pack_dir + "/dct.packets.bin", out_error)) {
        return false;
    }
    // Spectral bank is optional fallback for < 2s cues; warn-free if missing
    std::string spec_err;
    spectral_.open(pack_dir + "/spectral.entries.bin", pack_dir + "/spectral.packets.bin", spec_err);

    index_ = std::move(idx);
    return true;
}

void PoliceMatcher::close() {
    index_.reset();
    dct_.close();
    spectral_.close();
}

void PoliceMatcher::filter_query_pcm(const float* pcm, size_t count, std::vector<float>& out) {
    // 4th-order Butterworth bandpass [300, 3500] Hz @ 11025 Hz + [1, -0.9] pre-emphasis
    static constexpr double kSos[4][6] = {
        {0.15049729714039098, 0.30099459428078196, 0.15049729714039098, 1.0, 0.35034485777032909, 0.07844557986354192},
        {1.0, 2.0, 1.0, 1.0, 0.6070620404933107, 0.51771702633852157},
        {1.0, -2.0, 1.0, 1.0, -1.6795303655842622, 0.70993716564631248},
        {1.0, -2.0, 1.0, 1.0, -1.8589185225188471, 0.88718267120670746}
    };
    out.resize(count);
    double z1[4]{}, z2[4]{};
    double prev_bp = 0.0;
    for (size_t i = 0; i < count; ++i) {
        double x = static_cast<double>(pcm[i]);
        for (int s = 0; s < 4; ++s) {
            const double y = kSos[s][0] * x + z1[s];
            z1[s] = kSos[s][1] * x - kSos[s][4] * y + z2[s];
            z2[s] = kSos[s][2] * x - kSos[s][5] * y;
            x = y;
        }
        out[i] = static_cast<float>(x - 0.9 * prev_bp);
        prev_bp = x;
    }
}

PoliceMatcher::WvtCheck PoliceMatcher::verify_wvt1(
    const std::vector<float>& q_filt,
    const std::vector<float>& ref_filt,
    double pos_sec) const {

    WvtCheck res;
    const int n = static_cast<int>(q_filt.size());
    const int ref_len = static_cast<int>(ref_filt.size());
    if (n <= 0 || ref_len <= 0) return res;

    const int radius = static_cast<int>(std::llround(0.075 * kRate));
    const int origin = static_cast<int>(std::llround(pos_sec * kRate)) - n;
    const int first = std::max(0, -origin) + radius;
    const int last = std::min(n, ref_len - origin) - radius;
    const double seconds = static_cast<double>(ref_len) / kRate;
    const bool is_short = ref_len < static_cast<int>(std::llround((1.25 + 2.0 * 0.075) * kRate));
    const double minimum = is_short ? std::min(1.25, std::max(0.30, 0.55 * seconds)) : 1.25;
    if (last - first < static_cast<int>(std::llround(minimum * kRate))) return res;

    const int len = last - first;
    const int r_start = origin + first;
    const int t_start = first - radius;
    const int t_end = last + radius;
    if (r_start < 0 || r_start + len > ref_len || t_start < 0 || t_end > n) return res;

    const float* ref = ref_filt.data() + r_start;
    const float* test = q_filt.data() + t_start;
    const int num_lags = 2 * radius + 1;

    const double ref_pow = static_cast<double>(dot_f32(ref, ref, static_cast<size_t>(len)));
    if (ref_pow < 1e-12) return res;

    // Sliding window energy via prefix sum
    const int test_len = t_end - t_start;
    std::vector<double> psum(static_cast<size_t>(test_len) + 1, 0.0);
    for (int i = 0; i < test_len; ++i) {
        const double v = static_cast<double>(test[i]);
        psum[i + 1] = psum[i] + v * v;
    }

    double best_abs = -1.0;
    int best_k = 0;
    for (int k = 0; k < num_lags; ++k) {
        const double e = psum[k + len] - psum[k];
        const double denom = std::sqrt(std::max(1e-20, e * ref_pow));
        const double c = std::abs(static_cast<double>(dot_f32(test + k, ref, static_cast<size_t>(len)))) / denom;
        if (c > best_abs) {
            best_abs = c;
            best_k = k;
        }
    }

    const int lag = best_k - radius;
    const float* aligned = q_filt.data() + first + lag;
    const double aligned_pow = psum[best_k + len] - psum[best_k];
    const double norm = std::sqrt(std::max(1e-20, aligned_pow * ref_pow));

    // Circular-shift decoys: 0.23s, 0.41s, 0.67s, 0.89s
    std::array<double, 4> decoys{};
    constexpr std::array<double, 4> kShifts = {0.23, 0.41, 0.67, 0.89};
    for (size_t di = 0; di < kShifts.size(); ++di) {
        const int sh = static_cast<int>(std::llround(kShifts[di] * kRate)) % len;
        const double d1 = static_cast<double>(dot_f32(aligned, ref + (len - sh), static_cast<size_t>(sh)));
        const double d2 = static_cast<double>(dot_f32(aligned + sh, ref, static_cast<size_t>(len - sh)));
        decoys[di] = std::abs(d1 + d2) / norm;
    }
    std::sort(decoys.begin(), decoys.end());
    const double floor_val = std::max(0.015, 0.5 * (decoys[1] + decoys[2]));

    // Tuned for mobile mic + speaker capture + heavy noise
    const double min_corr = cfg_.extreme_mode ? (is_short ? 0.34 : 0.13) : (is_short ? 0.44 : 0.14);
    const double min_ratio = cfg_.extreme_mode ? (is_short ? 2.6 : 2.15) : (is_short ? 3.2 : 2.4);
    if (best_abs < min_corr || best_abs < min_ratio * floor_val) return res;

    res.ok = true;
    res.correlation = best_abs;
    // the reference position at the query's end: the nominated one, moved by the lag found. (The Android port
    // returned (n - lag) / rate - the query length, not a reference position - so the tracker saw the same position
    // in every window and never confirmed a police lock.)
    res.position = (pos_sec * kRate - static_cast<double>(lag)) / static_cast<double>(kRate);
    res.decoy_floor = floor_val;
    return res;
}

void PoliceMatcher::extract_query_spectral(const float* pcm, size_t count, size_t& out_frames) {
    out_frames = 0;
    if (count < static_cast<size_t>(kSpfWidth)) return;
    const size_t frames = 1 + (count - kSpfWidth) / kSpfGrid;
    out_frames = frames;

    std::vector<float> levels(frames * kSpfBands, 0.0f);
    q_spf_energy_.resize(frames);
    std::array<double, kSpfFft> re{};
    std::array<double, kSpfFft> im{};

    for (size_t fr = 0; fr < frames; ++fr) {
        const float* x = pcm + fr * kSpfGrid;
        re.fill(0.0);
        im.fill(0.0);
        for (int i = 0; i < kSpfWidth; ++i) {
            re[i] = static_cast<double>(x[i]) * spf_hann_[i];
        }
        fft512_local(re, im, spf_cos_, spf_sin_);

        std::array<double, kSpfBands> band_p{};
        for (int f = 0; f < kSpfRfft; ++f) {
            const double p = re[f] * re[f] + im[f] * im[f];
            const float* w = &spf_weights_[static_cast<size_t>(f) * kSpfBands];
            for (int b = 0; b < kSpfBands; ++b) {
                band_p[b] += p * w[b];
            }
        }
        double e = 0.0;
        double max_db = -1e9;
        std::array<double, kSpfBands> db{};
        for (int b = 0; b < kSpfBands; ++b) {
            e += band_p[b];
            db[b] = 10.0 * std::log10(std::max(band_p[b], 1e-19));
            if (db[b] > max_db) max_db = db[b];
        }
        q_spf_energy_[fr] = static_cast<float>(e);
        for (int b = 0; b < kSpfBands; ++b) {
            levels[fr * kSpfBands + b] = static_cast<float>(std::max(-44.0, db[b] - max_db));
        }
    }

    q_spf_shape_.resize(frames * 16);
    q_spf_motion_.assign(frames * 16, 0.0f);
    for (size_t fr = 0; fr < frames; ++fr) {
        for (int b = 0; b < 16; ++b) {
            const float c = levels[fr * kSpfBands + b + 1] - levels[fr * kSpfBands + b];
            q_spf_shape_[fr * 16 + b] = std::clamp(c / 5.0f, -1.0f, 1.0f);
        }
    }
    for (size_t fr = kSpfStride; fr < frames; ++fr) {
        for (int b = 0; b < 16; ++b) {
            const float diff = (levels[fr * kSpfBands + b + 1] - levels[fr * kSpfBands + b]) -
                               (levels[(fr - kSpfStride) * kSpfBands + b + 1] - levels[(fr - kSpfStride) * kSpfBands + b]);
            q_spf_motion_[fr * 16 + b] = std::clamp(diff / 6.0f, -1.0f, 1.0f);
        }
    }
}

PoliceMatcher::SpfCheck PoliceMatcher::verify_spf1(
    size_t q_len,
    size_t q_frames,
    const SpectralTemplateReader::Spectrum& ref,
    double pos_sec,
    double /*age*/) const {

    SpfCheck res;
    if (ref.frames == 0 || q_frames == 0) return res;
    const int n = static_cast<int>(q_len);
    const int ref_samples = static_cast<int>(ref.samples);
    const int radius = static_cast<int>(std::llround(0.075 * kRate));
    const int origin = static_cast<int>(std::llround(pos_sec * kRate)) - n;
    const int first = std::max(0, origin) + radius;
    const int last = std::min(n + origin, ref_samples) - radius;
    const bool is_short = ref_samples < static_cast<int>(std::llround((1.25 + 2.0 * 0.075) * kRate));
    const double minimum = is_short ? std::min(1.25, std::max(0.30, 0.55 * ref_samples / kRate)) : 1.25;
    if (last - first < static_cast<int>(std::llround(minimum * kRate))) return res;

    std::vector<uint32_t> used;
    for (uint32_t r = 0; r < ref.frames; ++r) {
        const int st = static_cast<int>(r) * kSpfHop;
        if (st >= first && st + kSpfWidth <= last && ref.active[r]) {
            used.push_back(r);
        }
    }
    if (used.size() < 8) return res;

    double r_shape_pow = 0.0, r_motion_pow = 0.0;
    for (uint32_t r : used) {
        for (int b = 0; b < 16; ++b) {
            const float rs = ref.shape[r * 16 + b];
            const float rm = ref.motion[r * 16 + b];
            r_shape_pow += rs * rs;
            r_motion_pow += rm * rm;
        }
    }

    const int center = static_cast<int>(std::llround(-static_cast<double>(origin) / kSpfGrid));
    const int r_grid = radius / kSpfGrid;

    auto score_shift = [&](int sh, const std::vector<uint32_t>& r_idx) -> double {
        double num_s = 0.0, ene_s = 0.0, num_m = 0.0, ene_m = 0.0;
        for (uint32_t r : r_idx) {
            const int qi = sh + static_cast<int>(r) * kSpfStride;
            if (qi < 0 || qi >= static_cast<int>(q_frames)) return -1.0;
            for (int b = 0; b < 16; ++b) {
                const float qs = q_spf_shape_[qi * 16 + b];
                const float qm = q_spf_motion_[qi * 16 + b];
                const float rs = ref.shape[r * 16 + b];
                const float rm = ref.motion[r * 16 + b];
                num_s += qs * rs;
                ene_s += qs * qs;
                num_m += qm * rm;
                ene_m += qm * qm;
            }
        }
        const double cs = num_s / std::sqrt(std::max(1e-10, ene_s * r_shape_pow));
        const double cm = num_m / std::sqrt(std::max(1e-10, ene_m * r_motion_pow));
        return 0.70 * cs + 0.30 * cm;
    };

    double best_score = -1.0;
    int best_shift = center;
    for (int sh = center - r_grid; sh <= center + r_grid; ++sh) {
        const double sc = score_shift(sh, used);
        if (sc > best_score) {
            best_score = sc;
            best_shift = sh;
        }
    }
    const double min_spf = cfg_.extreme_mode ? 0.165 : 0.21;
    if (best_score < min_spf) return res;

    const double aligned = static_cast<double>(n - best_shift * kSpfGrid) / static_cast<double>(kRate);
    // Radius is 0.075s; do NOT clamp aligned delta below search radius (fixes SPF1 self-rejection bug)
    if (std::abs(aligned - pos_sec) > 0.078) return res;

    res.ok = true;
    res.quality = best_score;
    res.position = aligned;
    return res;
}

namespace {
struct BandBiquad {
    double b0 = 1, b1 = 0, b2 = 0, a1 = 0, a2 = 0;
    double z1 = 0, z2 = 0;
    static BandBiquad make_hp(double sr, double fc) {
        constexpr double q = 0.70710678;
        const double w0 = 2.0 * 3.14159265358979323846 * fc / sr;
        const double cw = std::cos(w0), sw = std::sin(w0);
        const double alpha = sw / (2.0 * q);
        const double a0 = 1.0 + alpha;
        return {(1.0 + cw) * 0.5 / a0, -(1.0 + cw) / a0, (1.0 + cw) * 0.5 / a0,
                (-2.0 * cw) / a0, (1.0 - alpha) / a0, 0.0, 0.0};
    }
    static BandBiquad make_lp(double sr, double fc) {
        constexpr double q = 0.70710678;
        const double w0 = 2.0 * 3.14159265358979323846 * fc / sr;
        const double cw = std::cos(w0), sw = std::sin(w0);
        const double alpha = sw / (2.0 * q);
        const double a0 = 1.0 + alpha;
        return {(1.0 - cw) * 0.5 / a0, (1.0 - cw) / a0, (1.0 - cw) * 0.5 / a0,
                (-2.0 * cw) / a0, (1.0 - alpha) / a0, 0.0, 0.0};
    }
    inline double step(double x) noexcept {
        const double y = b0 * x + z1;
        z1 = b1 * x - a1 * y + z2;
        z2 = b2 * x - a2 * y;
        return y;
    }
};

void compute_3band_envelopes(
    const float* x, size_t n, int env_step,
    std::array<std::vector<double>, 3>& out_envs) {
    static constexpr std::array<std::pair<double, double>, 3> kBands = {{
        {350.0, 900.0},
        {900.0, 1800.0},
        {1800.0, 3500.0}
    }};
    const size_t frames = n / static_cast<size_t>(env_step);
    for (int b = 0; b < 3; ++b) {
        BandBiquad hp = BandBiquad::make_hp(PoliceMatcher::kRate, kBands[b].first);
        BandBiquad lp = BandBiquad::make_lp(PoliceMatcher::kRate, kBands[b].second);
        out_envs[b].resize(frames);
        for (size_t fr = 0; fr < frames; ++fr) {
            double e = 0.0;
            const float* p = x + fr * static_cast<size_t>(env_step);
            for (int i = 0; i < env_step; ++i) {
                const double y = lp.step(hp.step(static_cast<double>(p[i])));
                e += y * y;
            }
            out_envs[b][fr] = std::log1p(std::sqrt(e / static_cast<double>(env_step)) * 20.0);
        }
    }
}

double env_ncc(const double* a, const double* b, size_t len) noexcept {
    if (len < 6) return 0.0;
    double ma = 0.0, mb = 0.0;
    for (size_t i = 0; i < len; ++i) {
        ma += a[i];
        mb += b[i];
    }
    ma /= static_cast<double>(len);
    mb /= static_cast<double>(len);
    double num = 0.0, da = 0.0, db = 0.0;
    for (size_t i = 0; i < len; ++i) {
        const double va = a[i] - ma;
        const double vb = b[i] - mb;
        num += va * vb;
        da += va * va;
        db += vb * vb;
    }
    const double den = std::sqrt(std::max(1e-18, da * db));
    return std::max(0.0, num / den);
}
} // namespace

PoliceMatcher::EnvCheck PoliceMatcher::verify_band_envelope_ncc(
    const std::vector<float>& q_filt,
    const std::vector<float>& ref_filt,
    double pos_sec,
    bool extreme_mode) {

    EnvCheck res;
    const int n = static_cast<int>(q_filt.size());
    const int ref_len = static_cast<int>(ref_filt.size());
    if (n <= 0 || ref_len <= 0) return res;

    constexpr int kEnvStep = 110; // ~10ms frames @ 11025 Hz
    const int radius = static_cast<int>(std::llround(0.12 * kRate));
    const int origin = static_cast<int>(std::llround(pos_sec * kRate)) - n;
    const int first = std::max(0, -origin) + radius;
    const int last = std::min(n, ref_len - origin) - radius;
    const double seconds = static_cast<double>(ref_len) / kRate;
    const bool is_short = ref_len < static_cast<int>(std::llround((1.10 + 2.0 * 0.12) * kRate));
    const double minimum = is_short ? std::min(1.10, std::max(0.35, 0.55 * seconds)) : 1.10;
    if (last - first < static_cast<int>(std::llround(minimum * kRate))) return res;

    const int len = last - first;
    const int r_start = origin + first;
    const int t_start = first - radius;
    const int t_end = last + radius;
    if (r_start < 0 || r_start + len > ref_len || t_start < 0 || t_end > n) return res;

    std::array<std::vector<double>, 3> ref_env{}, q_env{};
    compute_3band_envelopes(ref_filt.data() + r_start, static_cast<size_t>(len), kEnvStep, ref_env);
    compute_3band_envelopes(q_filt.data() + t_start, static_cast<size_t>(t_end - t_start), kEnvStep, q_env);

    const size_t r_frames = ref_env[0].size();
    const size_t q_frames = q_env[0].size();
    if (r_frames < 12 || q_frames < r_frames) return res;

    const int lag_frames = static_cast<int>(q_frames - r_frames);
    const int radius_frames = radius / kEnvStep;

    double best_score = -1.0;
    int best_k = 0;
    int best_positive_bands = 0;
    for (int k = 0; k <= lag_frames; ++k) {
        double sum = 0.0;
        int pos_bands = 0;
        for (int b = 0; b < 3; ++b) {
            const double c = env_ncc(q_env[b].data() + k, ref_env[b].data(), r_frames);
            sum += c;
            if (c >= 0.28) ++pos_bands;
        }
        const double sc = sum / 3.0;
        if (sc > best_score) {
            best_score = sc;
            best_k = k;
            best_positive_bands = pos_bands;
        }
    }
    if (best_positive_bands < 3) return res;

    // Circular-shift decoy baseline
    std::array<double, 4> decoys{};
    constexpr std::array<double, 4> kShiftsSec = {0.23, 0.41, 0.67, 0.89};
    std::vector<double> shifted(r_frames);
    for (size_t di = 0; di < kShiftsSec.size(); ++di) {
        const size_t sh = static_cast<size_t>(std::llround(kShiftsSec[di] * kRate / kEnvStep)) % r_frames;
        double dsum = 0.0;
        for (int b = 0; b < 3; ++b) {
            for (size_t i = 0; i < r_frames; ++i) {
                shifted[i] = ref_env[b][(i + sh) % r_frames];
            }
            dsum += env_ncc(q_env[b].data() + best_k, shifted.data(), r_frames);
        }
        decoys[di] = dsum / 3.0;
    }
    std::sort(decoys.begin(), decoys.end());
    const double floor_val = std::max(0.05, 0.5 * (decoys[1] + decoys[2]));

    const double min_corr = extreme_mode ? (is_short ? 0.60 : 0.54) : (is_short ? 0.65 : 0.58);
    const double min_ratio = extreme_mode ? 2.6 : 2.8;
    if (best_score < min_corr || best_score < min_ratio * floor_val) return res;

    const int lag_samples = (best_k - radius_frames) * kEnvStep;
    res.ok = true;
    res.correlation = best_score;
    res.position = (pos_sec * kRate - static_cast<double>(lag_samples)) / static_cast<double>(kRate); // as verify_wvt1
    res.decoy_floor = floor_val;
    return res;
}

MatchResult PoliceMatcher::match_window(
    MatcherWorkspace& workspace,
    AudfprintExtractor& extractor,
    const float* pcm,
    size_t count,
    double end_time,
    uint32_t police_lib_index) {

    MatchResult best;
    if (!is_open() || count < 512) return best;

    // Stage 1: TargetExtractor('combined') + multi-phase nomination
    workspace.nominate_candidates(
        *index_, extractor, pcm, count,
        cfg_.nomin_min_votes, cfg_.nomin_fresh_sec, cfg_.nomin_max_candidates,
        candidates_, cfg_.num_phases);
    if (candidates_.empty()) return best;

    filter_query_pcm(pcm, count, filtered_q_);
    std::vector<float> q_hp650;
    std::vector<float> ref_hp650;
    bool hp650_ready = false;
    size_t q_spf_frames = 0;
    bool spf_extracted = false;

    double best_rank = -1.0;
    for (const auto& cand : candidates_) {
        const std::vector<float>* ref = dct_.get(cand.track_n);
        if (!ref) continue;

        uint8_t used_stage = 7;
        WvtCheck wvt = verify_wvt1(filtered_q_, *ref, cand.pos);
        if (!wvt.ok) {
            // Engine roar fallback: strip < 650 Hz on both query and reference
            if (!hp650_ready) {
                highpass_650(filtered_q_.data(), filtered_q_.size(), q_hp650);
                hp650_ready = true;
            }
            highpass_650(ref->data(), ref->size(), ref_hp650);
            wvt = verify_wvt1(q_hp650, ref_hp650, cand.pos);
            used_stage = 8;
        }
        if (wvt.ok) {
            const double rank = cand.score + 4.0 * wvt.correlation;
            if (rank > best_rank) {
                best_rank = rank;
                best.valid = true;
                best.lib_index = police_lib_index;
                best.track_n = cand.track_n;
                best.offset_seconds = std::min(wvt.position, index_->track_duration(cand.track_n));
                best.capture_timestamp = end_time;
                best.confidence = std::min(1.0, 2.0 * wvt.correlation);
                best.matched_hashes = cand.count;
                best.runner_up = 0;
                best.evidence_age = cand.age;
                best.rarity_score = cand.score;
                best.match_stage = used_stage;
            }
            continue;
        }

        // Fallback for < 2.0s short clips using SPF1 binary spectral verification
        if (spectral_.is_open()) {
            const auto* spec = spectral_.get(cand.track_n);
            if (spec) {
                if (!spf_extracted) {
                    extract_query_spectral(pcm, count, q_spf_frames);
                    spf_extracted = true;
                }
                const SpfCheck spf = verify_spf1(count, q_spf_frames, *spec, cand.pos, cand.age);
                if (spf.ok) {
                    const double rank = cand.score + 3.0 * spf.quality;
                    if (rank > best_rank) {
                        best_rank = rank;
                        best.valid = true;
                        best.lib_index = police_lib_index;
                        best.track_n = cand.track_n;
                        best.offset_seconds = std::min(spf.position, index_->track_duration(cand.track_n));
                        best.capture_timestamp = end_time;
                        best.confidence = std::min(1.0, 1.8 * spf.quality);
                        best.matched_hashes = cand.count;
                        best.runner_up = 0;
                        best.evidence_age = cand.age;
                        best.rarity_score = cand.score;
                        best.match_stage = 9;
                    }
                    continue;
                }
            }
        }

        // Stage-2c: Phase-invariant 3-band envelope NCC (only when candidate also has >=6 nomination hashes)
        if (cfg_.extreme_mode && cand.count >= 6) {
            const EnvCheck env = verify_band_envelope_ncc(filtered_q_, *ref, cand.pos, cfg_.extreme_mode);
            if (env.ok) {
                const double rank = cand.score + 2.5 * env.correlation;
                if (rank > best_rank) {
                    best_rank = rank;
                    best.valid = true;
                    best.lib_index = police_lib_index;
                    best.track_n = cand.track_n;
                    best.offset_seconds = std::min(env.position, index_->track_duration(cand.track_n));
                    best.capture_timestamp = end_time;
                    best.confidence = std::min(1.0, 1.5 * env.correlation);
                    best.matched_hashes = cand.count;
                    best.runner_up = 0;
                    best.evidence_age = cand.age;
                    best.rarity_score = cand.score;
                    best.match_stage = 10;
                }
            }
        }
    }

    return best;
}

} // namespace gamesub
