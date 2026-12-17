#pragma once
// A small zlib (RFC 1950) / deflate (RFC 1951) decoder for the police templates (WVT1 / SPF1 packets): the PS5
// payload SDK has no userland zlib. Decodes into a caller buffer; no allocation, no global state.

#include <cstddef>
#include <cstdint>

namespace gamesub {

/** zlib's uncompress(): src (a whole zlib stream) -> dst. dst_len: in the capacity, out the bytes written. false on a
 *  corrupt or truncated stream, a wrong checksum, or output that does not fit. */
bool zlib_uncompress(uint8_t* dst, size_t& dst_len, const uint8_t* src, size_t src_len) noexcept;

/** Raw deflate (no zlib header). consumed: input bytes used. */
bool inflate_raw(uint8_t* dst, size_t& dst_len, const uint8_t* src, size_t src_len, size_t* consumed = nullptr) noexcept;

} // namespace gamesub
