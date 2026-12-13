// The stand-in pass's host packing (src/ambient_level.h) against words made by tools/ambient_pass.py.
#include "../src/ambient_level.h"

#include <cmath>
#include <cstdio>
#include <limits>

static int failures = 0;
#define CHECK(c)                                                              \
    do {                                                                      \
        if (!(c)) {                                                           \
            std::fprintf(stderr, "ambient_level_test: FAILED %s (line %d)\n", #c, __LINE__); \
            ++failures;                                                       \
        }                                                                     \
    } while (0)

static void level_file_cases() {
    double level = 0.5, crease = 1.0;
    CHECK(rt::ambient::parse_level_file("0.15 0\n", level, crease) && level == 0.15 && crease == 0.0);
    CHECK(rt::ambient::parse_level_file("0.2\n", level, crease) && level == 0.2 && crease == 0.0);  // crease kept
    CHECK(rt::ambient::parse_level_file(" 0.1   1 \r\n", level, crease) && level == 0.1 && crease == 1.0);
    level = 0.3;
    crease = 0.7;
    CHECK(!rt::ambient::parse_level_file("0.15 x", level, crease) && level == 0.3 && crease == 0.7);
    CHECK(!rt::ambient::parse_level_file("0.15 -1", level, crease));
    CHECK(!rt::ambient::parse_level_file("0.15 1 2", level, crease));
    CHECK(!rt::ambient::parse_level_file("", level, crease));
    CHECK(!rt::ambient::parse_level_file("0 1", level, crease));
}

int main() {
    level_file_cases();
    using namespace rt::ambient;
    const double nan = std::numeric_limits<double>::quiet_NaN(), inf = std::numeric_limits<double>::infinity();
    // The same words tools/ambient_pass.py makes (e5_pack).
    CHECK(e5_pack(0.3 * 1.0, 0.3 * 0.98, 0.3 * 0.94) == 0x74865b33u);
    CHECK(e5_pack(0, 30, 0) == 0xa003c000u);
    CHECK(e5_pack(0, 0, 0) == 0u);
    // never an exponent over 31, never garbage
    CHECK((e5_pack(1e30, 1e30, 1e30) >> 27) <= 31u);
    CHECK(e5_pack(inf, 0, 0) == e5_pack(1e30, 0, 0));
    CHECK(e5_pack(nan, nan, nan) == 0u);
    CHECK(e5_pack(-1, -5, -0.0) == 0u);
    CHECK(e5_pack(1e-30, 1e-30, 1e-30) >> 27 == 0u);  // tiny: the exponent floor, no underflow into garbage
    CHECK(float_bits(1.0f) == 0x3f800000u && float_bits(0.5f) == 0x3f000000u && float_bits(0.0f) == 0u);
    // level files
    double level = 0.5;
    CHECK(parse_level("0.3\n", level) && level == 0.3);
    CHECK(parse_level("  1 \r\n", level) && level == 1.0);
    level = 2.0;
    CHECK(!parse_level("", level) && level == 2.0);
    CHECK(!parse_level("nan", level) && level == 2.0);
    CHECK(!parse_level("inf", level) && level == 2.0);
    CHECK(!parse_level("-1", level) && level == 2.0);
    CHECK(!parse_level("0", level) && level == 2.0);
    CHECK(!parse_level("0.3x", level) && level == 2.0);
    CHECK(!parse_level("1001", level) && level == 2.0);
    CHECK(!parse_level("0.", level) && level == 2.0);
    // tint
    double tint[3] = {1, 1, 1};
    CHECK(parse_tint("1,0.98,0.94", tint) && tint[1] == 0.98);
    CHECK(!parse_tint("1,2", tint));
    CHECK(!parse_tint("1,2,-3", tint));
    CHECK(!parse_tint("1,2,3,4", tint));
    if (!failures) std::puts("ambient_level: ok");
    return failures ? 1 : 0;
}
