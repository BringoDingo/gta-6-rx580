// BLAKE3 (default hash mode, 32-byte output), portable and single-threaded, from the published specification
// (https://github.com/BLAKE3-team/BLAKE3-specs). Used only to name a shader container the way another project's skip
// lists do (the first 16 hex digits); it is not on any hot path.
#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

namespace leonida::blake3 {

namespace detail {

constexpr std::uint32_t kIv[8] = {0x6A09E667u, 0xBB67AE85u, 0x3C6EF372u, 0xA54FF53Au,
                                  0x510E527Fu, 0x9B05688Cu, 0x1F83D9ABu, 0x5BE0CD19u};
constexpr std::uint8_t kPermutation[16] = {2, 6, 3, 10, 7, 0, 4, 13, 1, 11, 12, 5, 9, 14, 15, 8};
constexpr std::uint32_t kChunkStart = 1, kChunkEnd = 2, kParent = 4, kRoot = 8;
constexpr std::size_t kBlockLen = 64, kChunkLen = 1024;

inline std::uint32_t rotr(std::uint32_t x, int n) { return (x >> n) | (x << (32 - n)); }

inline void g(std::uint32_t* s, int a, int b, int c, int d, std::uint32_t mx, std::uint32_t my) {
    s[a] = s[a] + s[b] + mx;
    s[d] = rotr(s[d] ^ s[a], 16);
    s[c] = s[c] + s[d];
    s[b] = rotr(s[b] ^ s[c], 12);
    s[a] = s[a] + s[b] + my;
    s[d] = rotr(s[d] ^ s[a], 8);
    s[c] = s[c] + s[d];
    s[b] = rotr(s[b] ^ s[c], 7);
}

// The chaining value (first 8 output words) of one block.
inline std::array<std::uint32_t, 8> compress(const std::array<std::uint32_t, 8>& cv, const std::uint32_t block_words[16],
                                             std::uint64_t counter, std::uint32_t block_len, std::uint32_t flags) {
    std::uint32_t s[16] = {cv[0], cv[1], cv[2], cv[3], cv[4], cv[5], cv[6], cv[7],
                           kIv[0], kIv[1], kIv[2], kIv[3],
                           std::uint32_t(counter), std::uint32_t(counter >> 32), block_len, flags};
    std::uint32_t m[16];
    std::memcpy(m, block_words, sizeof m);
    for (int round = 0; round < 7; ++round) {
        g(s, 0, 4, 8, 12, m[0], m[1]);
        g(s, 1, 5, 9, 13, m[2], m[3]);
        g(s, 2, 6, 10, 14, m[4], m[5]);
        g(s, 3, 7, 11, 15, m[6], m[7]);
        g(s, 0, 5, 10, 15, m[8], m[9]);
        g(s, 1, 6, 11, 12, m[10], m[11]);
        g(s, 2, 7, 8, 13, m[12], m[13]);
        g(s, 3, 4, 9, 14, m[14], m[15]);
        if (round < 6) {
            std::uint32_t p[16];
            for (int i = 0; i < 16; ++i) p[i] = m[kPermutation[i]];
            std::memcpy(m, p, sizeof m);
        }
    }
    std::array<std::uint32_t, 8> out;
    for (int i = 0; i < 8; ++i) out[i] = s[i] ^ s[i + 8];
    return out;
}

inline std::uint32_t load_le32(const std::uint8_t* p) {
    return std::uint32_t(p[0]) | std::uint32_t(p[1]) << 8 | std::uint32_t(p[2]) << 16 | std::uint32_t(p[3]) << 24;
}

// The chaining value of the chunk with this index, its last block carrying ROOT when it is the whole message.
inline std::array<std::uint32_t, 8> chunk_cv(const std::uint8_t* data, std::size_t len, std::uint64_t index, bool root) {
    std::array<std::uint32_t, 8> cv;
    std::copy(std::begin(kIv), std::end(kIv), cv.begin());
    const std::size_t blocks = len == 0 ? 1 : (len + kBlockLen - 1) / kBlockLen;
    for (std::size_t b = 0; b < blocks; ++b) {
        std::uint8_t block[kBlockLen] = {};
        const std::size_t at = b * kBlockLen;
        const std::size_t n = len > at ? (len - at < kBlockLen ? len - at : kBlockLen) : 0;
        if (n) std::memcpy(block, data + at, n);
        std::uint32_t words[16];
        for (int i = 0; i < 16; ++i) words[i] = load_le32(block + 4 * i);
        std::uint32_t flags = (b == 0 ? kChunkStart : 0) | (b + 1 == blocks ? kChunkEnd | (root ? kRoot : 0) : 0);
        cv = compress(cv, words, index, std::uint32_t(n), flags);
    }
    return cv;
}

inline std::array<std::uint32_t, 8> parent_cv(const std::array<std::uint32_t, 8>& left, const std::array<std::uint32_t, 8>& right,
                                              bool root) {
    std::array<std::uint32_t, 8> key;
    std::copy(std::begin(kIv), std::end(kIv), key.begin());
    std::uint32_t words[16];
    std::copy(left.begin(), left.end(), words);
    std::copy(right.begin(), right.end(), words + 8);
    return compress(key, words, 0, std::uint32_t(kBlockLen), kParent | (root ? kRoot : 0));
}

// The chaining value of chunks [lo, hi): the left subtree takes the largest power of two of chunks below the count.
inline std::array<std::uint32_t, 8> subtree(const std::vector<std::array<std::uint32_t, 8>>& chunks, std::size_t lo,
                                            std::size_t hi, bool root) {
    if (hi - lo == 1) return chunks[lo];
    std::size_t split = 1;
    while (split * 2 < hi - lo) split *= 2;
    return parent_cv(subtree(chunks, lo, lo + split, false), subtree(chunks, lo + split, hi, false), root);
}

}  // namespace detail

// The 32-byte hash.
inline std::array<std::uint8_t, 32> hash(const void* data, std::size_t len) {
    const auto* bytes = static_cast<const std::uint8_t*>(data);
    std::array<std::uint32_t, 8> cv;
    if (len <= detail::kChunkLen) {
        cv = detail::chunk_cv(bytes, len, 0, true);
    } else {
        std::vector<std::array<std::uint32_t, 8>> chunks;
        for (std::size_t at = 0, index = 0; at < len; at += detail::kChunkLen, ++index)
            chunks.push_back(detail::chunk_cv(bytes + at, len - at < detail::kChunkLen ? len - at : detail::kChunkLen, index, false));
        cv = detail::subtree(chunks, 0, chunks.size(), true);
    }
    std::array<std::uint8_t, 32> out;
    for (int i = 0; i < 8; ++i)
        for (int j = 0; j < 4; ++j) out[4 * i + j] = std::uint8_t(cv[i] >> (8 * j));
    return out;
}

inline std::string hex(const std::array<std::uint8_t, 32>& h, std::size_t digits = 64) {
    static const char* d = "0123456789abcdef";
    std::string s;
    for (std::size_t i = 0; i < 32 && s.size() < digits; ++i) s += d[h[i] >> 4], s += d[h[i] & 15];
    return s.substr(0, digits);
}

}  // namespace leonida::blake3
