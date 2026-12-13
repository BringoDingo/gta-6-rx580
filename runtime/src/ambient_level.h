// The level of the indirect-light stand-in pass (LEONIDA_AMBIENT_PASS, docs/rx580/AMBIENT_PASS.md): the R9G9B9E5 word
// the pass writes, made on the host from a level and a tint, and the parse of a level file. Plain functions with no
// Vulkan in them; the same packing as tools/ambient_pass.py (tests/semantic/test_ambient_pass.py), no game data.
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <string>

namespace rt::ambient {

constexpr double kMaxRgb9e5 = 65408.0;  // 511 / 512 * 2^16, the largest value a texel holds
constexpr double kMaxLevel = 1000.0;    // a level file can ask for no more

// Three values as an R9G9B9E5 word (red 8:0, green 17:9, blue 26:18, exponent 31:27). A NaN or negative counts as 0 and
// anything over the format's largest value as that value, so the word is always a valid texel.
inline std::uint32_t e5_pack(double r, double g, double b) {
    const auto clean = [](double x) { return std::isnan(x) || x <= 0.0 ? 0.0 : std::min(x, kMaxRgb9e5); };
    r = clean(r), g = clean(g), b = clean(b);
    const double top = std::max({r, g, b});
    int e = std::clamp(int(std::floor(std::log2(std::max(top, 1e-9)))) + 16, 0, 31);
    double scale = std::ldexp(1.0, 24 - e);
    if (top * scale >= 511.5) {  // the largest mantissa rounds up: the next exponent
        e = std::min(e + 1, 31);
        scale = std::ldexp(1.0, 24 - e);
    }
    const auto m = [&](double c) { return std::uint32_t(std::min(int(c * scale + 0.5), 511)); };
    return m(r) | (m(g) << 9) | (m(b) << 18) | (std::uint32_t(e) << 27);
}

// The bits of a float32: the level times the tint is pushed to the pass as three of these.
inline std::uint32_t float_bits(float x) {
    std::uint32_t b;
    std::memcpy(&b, &x, sizeof b);
    return b;
}

// A level from the text of a level file: one number, in (0, kMaxLevel], surrounded by white space. False for anything
// else (a file caught half written, a NaN, a negative), which leaves the level as it was.
inline bool parse_level(const std::string& text, double& level) {
    const char* begin = text.c_str();
    char* end = nullptr;
    const double v = std::strtod(begin, &end);
    if (end == begin || !std::isfinite(v) || !(v > 0.0) || v > kMaxLevel) return false;
    for (; *end; ++end)
        if (*end != ' ' && *end != '\t' && *end != '\r' && *end != '\n') return false;
    level = v;
    return true;
}

// A level file: the level, then optionally the crease switch, 0 (off) to 1 (the strength set) or more, as "0.15 1". With
// no second number `crease` keeps its value. False for anything else, leaving both as they were.
inline bool parse_level_file(const std::string& text, double& level, double& crease) {
    const char* begin = text.c_str();
    char* end = nullptr;
    const double l = std::strtod(begin, &end);
    if (end == begin || !std::isfinite(l) || !(l > 0.0) || l > kMaxLevel) return false;
    double c = crease;
    const char* rest = end;
    while (*rest == ' ' || *rest == '\t') ++rest;
    if (*rest && *rest != '\r' && *rest != '\n') {
        char* end2 = nullptr;
        c = std::strtod(rest, &end2);
        if (end2 == rest || !std::isfinite(c) || c < 0.0 || c > 10.0) return false;
        end = end2;
    }
    for (; *end; ++end)
        if (*end != ' ' && *end != '\t' && *end != '\r' && *end != '\n') return false;
    level = l;
    crease = c;
    return true;
}

// The tint as "r,g,b" (three finite numbers, none negative); false leaves `out` alone.
inline bool parse_tint(const std::string& text, double out[3]) {
    double v[3];
    const char* p = text.c_str();
    for (int i = 0; i < 3; ++i) {
        char* end = nullptr;
        v[i] = std::strtod(p, &end);
        if (end == p || !std::isfinite(v[i]) || v[i] < 0.0) return false;
        p = end;
        if (i < 2) {
            if (*p != ',') return false;
            ++p;
        }
    }
    if (*p) return false;
    std::copy(v, v + 3, out);
    return true;
}

}  // namespace rt::ambient
