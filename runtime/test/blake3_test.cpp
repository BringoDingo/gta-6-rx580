// leonida::blake3 (src/blake3.h) against the published test vectors of the BLAKE3 repository (input byte i is i % 251),
// including the lengths around one chunk (1023, 1024, 1025) and a multi-chunk tree (2048). Portable, no game data.
#include "../src/blake3.h"

#include <cstdio>
#include <string>
#include <vector>

#define EXPECT(condition) do { \
    if (!(condition)) { std::fprintf(stderr, "line %d: %s\n", __LINE__, #condition); return 1; } \
} while (0)

int main() {
    namespace b3 = leonida::blake3;
    struct Vector { std::size_t len; const char* hex; };
    const Vector vectors[] = {
        {0, "af1349b9f5f9a1a6a0404dea36dcc9499bcb25c9adc112b7cc9a93cae41f3262"},
        {1, "2d3adedff11b61f14c886e35afa036736dcd87a74d27b5c1510225d0f592e213"},
        {2, "7b7015bb92cf0b318037702a6cdd81dee41224f734684c2c122cd6359cb1ee63"},
        {1023, "10108970eeda3eb932baac1428c7a2163b0e924c9a9e25b35bba72b28f70bd11"},
        {1024, "42214739f095a406f3fc83deb889744ac00df831c10daa55189b5d121c855af7"},
        {1025, "d00278ae47eb27b34faecf67b4fe263f82d5412916c1ffd97c8cb7fb814b8444"},
        {2048, "e776b6028c7cd22a4d0ba182a8bf62205d2ef576467e838ed6f2529b85fba24a"},
    };
    int failed = 0;
    for (const Vector& v : vectors) {
        std::vector<std::uint8_t> input(v.len);
        for (std::size_t i = 0; i < v.len; ++i) input[i] = std::uint8_t(i % 251);
        const std::string got = b3::hex(b3::hash(input.data(), input.size()));
        if (got != v.hex) {
            std::fprintf(stderr, "length %zu: got %s want %s\n", v.len, got.c_str(), v.hex);
            ++failed;
        }
    }
    EXPECT(failed == 0);
    // The short form victory's skip lists use: the first 16 hex digits.
    const std::vector<std::uint8_t> none;
    EXPECT(b3::hex(b3::hash(none.data(), 0), 16) == "af1349b9f5f9a1a6");
    std::printf("blake3: ok\n");
    return 0;
}
