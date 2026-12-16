// LOCAL DIAGNOSTIC (RX 580): a per-draw frame capture, off unless LEONIDA_DRAW_CAPTURE=<dir> is set.
//
// What it answers: does a draw's render target come out the same with the pack's pixel shader and with a variant of it
// (LEONIDA_PS_SWAP)? RenderDoc cannot run the runtime on this GPU (it hides bufferDeviceAddress, which the runtime needs),
// so this is the stand-in. For the draws of ONE frame whose pixel shader name contains LEONIDA_DRAW_CAPTURE_PS (unset:
// the shaders that have a variant in the LEONIDA_PS_SWAP folder; "*" = any) and whose ordinal in the frame lies in
// LEONIDA_DRAW_CAPTURE_RANGE (a-b, default all),
// at most LEONIDA_DRAW_CAPTURE_MAX (default 6):
//   1. copy the bound colour targets (and the depth/stencil planes) aside,       "pre"
//   2. draw with the variant pixel shader, copy the colour targets out,          "variant"
//   3. restore the targets from the copies,
//   4. draw with the pack's pixel shader (as the game would), copy them out.     "normal"
// The frame goes on with the pack's picture. After the frame the host writes, per draw and colour slot, the cropped
// pictures (normal, variant, |difference| x8, and coverage: red = the normal draw changed the texel, green = the variant
// did) and one line of numbers per slot. Only the picture of the render targets is compared; what a pixel shader writes
// elsewhere (storage buffers or images) is not restored between the two runs.
//
// Which frame: the presenter's disk captures (LEONIDA_CAPTURE with LEONIDA_CAPTURE_EVERY/RING) feed note_presented();
// the frame is the one after the first picture, at least LEONIDA_DRAW_CAPTURE_AFTER_S seconds into the run, whose
// last LEONIDA_DRAW_CAPTURE_STEADY (default 3) neighbours all look alike (small thumbnail differences, not blank).
// If that frame has no matching draw it tries again after the next steady one, up to 5 times.
//
// The staging memory is a slice of the runtime's host-visible arena (configure()). Pure host logic here, no Vulkan calls.
#pragma once

#include <vulkan/vulkan.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <tuple>

#include "sload_range_log.h"
#include <deque>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace leonida::draw_capture {

struct Config {
    std::string dir;                 // LEONIDA_DRAW_CAPTURE
    std::string ps;                  // LEONIDA_DRAW_CAPTURE_PS: a substring of the pixel shader's name; "*" any; empty: those with a variant
    std::uint32_t first = 0, last = 0xffffffffu;  // LEONIDA_DRAW_CAPTURE_RANGE=a-b: draw ordinals within the frame
    double after_s = 0;              // LEONIDA_DRAW_CAPTURE_AFTER_S
    std::uint32_t steady = 3;        // LEONIDA_DRAW_CAPTURE_STEADY: neighbouring picture pairs that must look alike
    double steady_diff = 0.04;       // LEONIDA_DRAW_CAPTURE_STEADY_DIFF: share of thumbnail cells allowed to differ
    std::uint32_t max_draws = 6;     // LEONIDA_DRAW_CAPTURE_MAX
    std::uint64_t budget = 512ull << 20;  // LEONIDA_DRAW_CAPTURE_MB: staging memory (the depth backup comes out of it)
    std::uint32_t tries = 12;        // LEONIDA_DRAW_CAPTURE_TRIES: frames to try before giving up
    double wait_s = 90;              // LEONIDA_DRAW_CAPTURE_WAIT_S: how long after the settle to wait for the GPU's copies
    double settle_s = 8;             // LEONIDA_DRAW_CAPTURE_SETTLE_S: how long after the frame the GPU gets before the host reads
};

// "a-b" (both inclusive), "a-" (from a on), "-b" or "a" (just that one). False on anything else.
inline bool parse_range(const char* text, std::uint32_t& first, std::uint32_t& last) {
    if (!text || !*text) return false;
    char* end = nullptr;
    const char* p = text;
    std::uint32_t a = 0, b = 0xffffffffu;
    bool has_a = false;
    if (*p != '-') {
        const unsigned long v = std::strtoul(p, &end, 10);
        if (end == p) return false;
        a = static_cast<std::uint32_t>(v), has_a = true, p = end;
    }
    if (*p == 0) {
        if (!has_a) return false;
        first = last = a;
        return true;
    }
    if (*p != '-') return false;
    ++p;
    if (!has_a && !*p) return false;  // just "-"
    if (*p) {
        const unsigned long v = std::strtoul(p, &end, 10);
        if (end == p || *end) return false;
        b = static_cast<std::uint32_t>(v);
    }
    if (b < a) return false;
    first = a, last = b;
    return true;
}

inline Config read_config() {
    Config c;
    const auto text = [](const char* name) { const char* v = std::getenv(name); return v && *v ? v : nullptr; };
    if (const char* v = text("LEONIDA_DRAW_CAPTURE")) c.dir = v;
    if (const char* v = text("LEONIDA_DRAW_CAPTURE_PS")) c.ps = v;
    if (const char* v = text("LEONIDA_DRAW_CAPTURE_RANGE")) parse_range(v, c.first, c.last);
    if (const char* v = text("LEONIDA_DRAW_CAPTURE_AFTER_S")) c.after_s = std::max(0.0, std::atof(v));
    if (const char* v = text("LEONIDA_DRAW_CAPTURE_STEADY")) c.steady = std::uint32_t(std::clamp(std::atoi(v), 1, 20));
    if (const char* v = text("LEONIDA_DRAW_CAPTURE_STEADY_DIFF")) c.steady_diff = std::clamp(std::atof(v), 0.0, 1.0);
    if (const char* v = text("LEONIDA_DRAW_CAPTURE_MAX")) c.max_draws = std::uint32_t(std::clamp(std::atoi(v), 1, 64));
    if (const char* v = text("LEONIDA_DRAW_CAPTURE_MB")) c.budget = std::uint64_t(std::clamp(std::atoi(v), 16, 4096)) << 20;
    if (const char* v = text("LEONIDA_DRAW_CAPTURE_TRIES")) c.tries = std::uint32_t(std::clamp(std::atoi(v), 1, 100));
    if (const char* v = text("LEONIDA_DRAW_CAPTURE_WAIT_S")) c.wait_s = std::clamp(std::atof(v), 0.0, 600.0);
    if (const char* v = text("LEONIDA_DRAW_CAPTURE_SETTLE_S")) c.settle_s = std::clamp(std::atof(v), 0.0, 120.0);
    return c;
}
inline const Config& config() {
    static const Config c = read_config();
    return c;
}
inline bool enabled() { return !config().dir.empty(); }

// Does `shader` (a pixel shader's name) pass the name filter?
inline bool name_matches(const std::string& filter, const std::string& shader) {
    if (filter == "*") return true;
    return !filter.empty() && !shader.empty() && shader.find(filter) != std::string::npos;
}
// The draw's shader passes the filter; with no filter set, a shader that has a variant to compare against does.
inline bool wanted(const std::string& filter, const std::string& shader, bool has_variant) {
    return filter.empty() ? has_variant : name_matches(filter, shader);
}

// ---- texel formats ---------------------------------------------------------------------------------------------------

inline std::uint32_t bytes_per_texel(VkFormat f) {
    switch (f) {
    case VK_FORMAT_R8_UNORM: case VK_FORMAT_R8_SNORM: case VK_FORMAT_R8_UINT: case VK_FORMAT_R8_SINT: return 1;
    case VK_FORMAT_R8G8_UNORM: case VK_FORMAT_R8G8_SNORM: case VK_FORMAT_R8G8_UINT: case VK_FORMAT_R16_SFLOAT:
    case VK_FORMAT_R16_UNORM: case VK_FORMAT_R16_UINT: return 2;
    case VK_FORMAT_R8G8B8A8_UNORM: case VK_FORMAT_R8G8B8A8_SRGB: case VK_FORMAT_R8G8B8A8_SNORM:
    case VK_FORMAT_R8G8B8A8_UINT: case VK_FORMAT_B8G8R8A8_UNORM: case VK_FORMAT_B8G8R8A8_SRGB:
    case VK_FORMAT_A2B10G10R10_UNORM_PACK32: case VK_FORMAT_A2R10G10B10_UNORM_PACK32:
    case VK_FORMAT_B10G11R11_UFLOAT_PACK32: case VK_FORMAT_R16G16_SFLOAT: case VK_FORMAT_R16G16_UNORM:
    case VK_FORMAT_R32_SFLOAT: case VK_FORMAT_R32_UINT: return 4;
    case VK_FORMAT_R16G16B16A16_SFLOAT: case VK_FORMAT_R16G16B16A16_UNORM: case VK_FORMAT_R32G32_SFLOAT: return 8;
    case VK_FORMAT_R32G32B32A32_SFLOAT: return 16;
    default: return 0;
    }
}

inline float half_to_float(std::uint16_t h) {
    const std::uint32_t sign = (h >> 15) & 1u, exp = (h >> 10) & 31u, man = h & 1023u;
    float v;
    if (exp == 0) v = std::ldexp(float(man), -24);
    else if (exp == 31) v = man ? std::nanf("") : INFINITY;
    else v = std::ldexp(float(man | 1024u), int(exp) - 25);
    return sign ? -v : v;
}
inline float small_float(std::uint32_t bits, int mantissa_bits) {  // unsigned 5-bit-exponent float (R11G11B10's pieces)
    const std::uint32_t exp = bits >> mantissa_bits, man = bits & ((1u << mantissa_bits) - 1u);
    if (exp == 0) return std::ldexp(float(man), -14 - mantissa_bits);
    if (exp == 31) return man ? std::nanf("") : INFINITY;
    return std::ldexp(float(man | (1u << mantissa_bits)), int(exp) - 15 - mantissa_bits);
}

// One texel as four floats (unused channels 0, alpha 1). UNORM/SRGB bytes come out as byte / 255 without any gamma step.
// False for a format with no decoder (the comparison then falls back to bytes).
inline bool decode_texel(VkFormat f, const std::uint8_t* p, float out[4]) {
    out[0] = out[1] = out[2] = 0.0f, out[3] = 1.0f;
    const auto u16 = [&](std::size_t i) { std::uint16_t v; std::memcpy(&v, p + i * 2, 2); return v; };
    const auto u32 = [&](std::size_t i) { std::uint32_t v; std::memcpy(&v, p + i * 4, 4); return v; };
    const auto f32 = [&](std::size_t i) { float v; std::memcpy(&v, p + i * 4, 4); return v; };
    switch (f) {
    case VK_FORMAT_R8_UNORM: out[0] = p[0] / 255.0f; return true;
    case VK_FORMAT_R8G8_UNORM: out[0] = p[0] / 255.0f, out[1] = p[1] / 255.0f; return true;
    case VK_FORMAT_R8G8B8A8_UNORM: case VK_FORMAT_R8G8B8A8_SRGB:
        for (int i = 0; i < 4; ++i) out[i] = p[i] / 255.0f;
        return true;
    case VK_FORMAT_B8G8R8A8_UNORM: case VK_FORMAT_B8G8R8A8_SRGB:
        out[0] = p[2] / 255.0f, out[1] = p[1] / 255.0f, out[2] = p[0] / 255.0f, out[3] = p[3] / 255.0f;
        return true;
    case VK_FORMAT_A2B10G10R10_UNORM_PACK32: {
        const std::uint32_t w = u32(0);
        out[0] = (w & 1023u) / 1023.0f, out[1] = ((w >> 10) & 1023u) / 1023.0f, out[2] = ((w >> 20) & 1023u) / 1023.0f;
        out[3] = (w >> 30) / 3.0f;
        return true;
    }
    case VK_FORMAT_A2R10G10B10_UNORM_PACK32: {
        const std::uint32_t w = u32(0);
        out[2] = (w & 1023u) / 1023.0f, out[1] = ((w >> 10) & 1023u) / 1023.0f, out[0] = ((w >> 20) & 1023u) / 1023.0f;
        out[3] = (w >> 30) / 3.0f;
        return true;
    }
    case VK_FORMAT_B10G11R11_UFLOAT_PACK32: {
        const std::uint32_t w = u32(0);
        out[0] = small_float(w & 2047u, 6), out[1] = small_float((w >> 11) & 2047u, 6), out[2] = small_float(w >> 22, 5);
        return true;
    }
    case VK_FORMAT_R16_SFLOAT: out[0] = half_to_float(u16(0)); return true;
    case VK_FORMAT_R16_UNORM: out[0] = u16(0) / 65535.0f; return true;
    case VK_FORMAT_R16G16_SFLOAT: out[0] = half_to_float(u16(0)), out[1] = half_to_float(u16(1)); return true;
    case VK_FORMAT_R16G16_UNORM: out[0] = u16(0) / 65535.0f, out[1] = u16(1) / 65535.0f; return true;
    case VK_FORMAT_R16G16B16A16_SFLOAT:
        for (int i = 0; i < 4; ++i) out[i] = half_to_float(u16(i));
        return true;
    case VK_FORMAT_R16G16B16A16_UNORM:
        for (int i = 0; i < 4; ++i) out[i] = u16(i) / 65535.0f;
        return true;
    case VK_FORMAT_R32_SFLOAT: out[0] = f32(0); return true;
    case VK_FORMAT_R32G32_SFLOAT: out[0] = f32(0), out[1] = f32(1); return true;
    case VK_FORMAT_R32G32B32A32_SFLOAT:
        for (int i = 0; i < 4; ++i) out[i] = f32(i);
        return true;
    default: return false;
    }
}

inline std::uint8_t to_byte(float v) {  // floats are shown clamped, with a 1/2.2 curve; UNORM data (already 0..1) too
    if (!(v > 0.0f)) return 0;
    if (v >= 1.0f) return 255;
    return std::uint8_t(std::pow(v, 1.0f / 2.2f) * 255.0f + 0.5f);
}
inline bool is_float_format(VkFormat f) {
    return f == VK_FORMAT_R16G16B16A16_SFLOAT || f == VK_FORMAT_B10G11R11_UFLOAT_PACK32 || f == VK_FORMAT_R16G16_SFLOAT ||
           f == VK_FORMAT_R16_SFLOAT || f == VK_FORMAT_R32_SFLOAT || f == VK_FORMAT_R32G32_SFLOAT ||
           f == VK_FORMAT_R32G32B32A32_SFLOAT;
}

// ---- the comparison --------------------------------------------------------------------------------------------------

struct Diff {
    std::uint64_t texels = 0;
    std::uint64_t normal_changed = 0;    // texels the pack's draw changed (normal != pre)
    std::uint64_t variant_changed = 0;   // texels the variant's draw changed (variant != pre)
    std::uint64_t coverage_differs = 0;  // changed by one and not the other
    std::uint64_t differ = 0;            // normal != variant in any channel by more than `tolerance`
    std::uint64_t differ_exact = 0;      // normal != variant at all (bytes)
    float max_diff = 0;                  // largest channel difference of normal against variant (0..1 for UNORM data)
    double mean_diff = 0;                // mean over the texels that differ
    std::uint32_t x0 = 0xffffffffu, y0 = 0xffffffffu, x1 = 0, y1 = 0;  // box of every texel any of the draws changed
    bool decoded = false;                // the format has a decoder (else the numbers are byte comparisons)
    bool any_change() const { return x0 != 0xffffffffu; }
};

struct Pictures {  // cropped to Diff's box plus a margin; RGB8
    std::uint32_t x = 0, y = 0, w = 0, h = 0;
    std::vector<std::uint8_t> normal, variant, diff, cover;
};

// pre, normal and variant: tightly packed w x h texels of `format`. `tolerance`: in 0..1 channel units (default 2/255).
inline Diff compare(VkFormat format, std::uint32_t w, std::uint32_t h, const std::uint8_t* pre, const std::uint8_t* normal,
                    const std::uint8_t* variant, Pictures* pictures = nullptr, float tolerance = 2.0f / 255.0f) {
    Diff d;
    const std::uint32_t bpp = bytes_per_texel(format) ? bytes_per_texel(format) : 4;
    d.texels = std::uint64_t(w) * h;
    float tmp[4], a[4], b[4];
    d.decoded = decode_texel(format, normal, tmp);
    double sum = 0;
    for (std::uint32_t y = 0; y < h; ++y)
        for (std::uint32_t x = 0; x < w; ++x) {
            const std::size_t at = (std::size_t(y) * w + x) * bpp;
            const bool n_changed = std::memcmp(pre + at, normal + at, bpp) != 0;
            const bool v_changed = std::memcmp(pre + at, variant + at, bpp) != 0;
            const bool exact = std::memcmp(normal + at, variant + at, bpp) != 0;
            d.normal_changed += n_changed, d.variant_changed += v_changed, d.coverage_differs += n_changed != v_changed;
            d.differ_exact += exact;
            float big = 0;
            if (exact) {
                if (d.decoded && decode_texel(format, normal + at, a) && decode_texel(format, variant + at, b)) {
                    for (int c = 0; c < 4; ++c) {
                        const float delta = std::fabs(a[c] - b[c]);
                        if (delta == delta) big = std::max(big, delta);  // a NaN pair counts as no difference here
                    }
                } else big = 1.0f;
                if (big > tolerance) {
                    ++d.differ;
                    sum += big;
                }
                d.max_diff = std::max(d.max_diff, big);
            }
            if (n_changed || v_changed || exact) {
                d.x0 = std::min(d.x0, x), d.y0 = std::min(d.y0, y), d.x1 = std::max(d.x1, x), d.y1 = std::max(d.y1, y);
            }
        }
    d.mean_diff = d.differ ? sum / double(d.differ) : 0.0;
    if (pictures && d.any_change()) {
        constexpr std::uint32_t margin = 8;
        const std::uint32_t x0 = d.x0 > margin ? d.x0 - margin : 0, y0 = d.y0 > margin ? d.y0 - margin : 0;
        const std::uint32_t x1 = std::min(w - 1, d.x1 + margin), y1 = std::min(h - 1, d.y1 + margin);
        pictures->x = x0, pictures->y = y0, pictures->w = x1 - x0 + 1, pictures->h = y1 - y0 + 1;
        const std::size_t cells = std::size_t(pictures->w) * pictures->h * 3;
        pictures->normal.assign(cells, 0), pictures->variant.assign(cells, 0);
        pictures->diff.assign(cells, 0), pictures->cover.assign(cells, 0);
        const bool decoded = d.decoded;
        for (std::uint32_t y = y0; y <= y1; ++y)
            for (std::uint32_t x = x0; x <= x1; ++x) {
                const std::size_t at = (std::size_t(y) * w + x) * bpp;
                const std::size_t out = (std::size_t(y - y0) * pictures->w + (x - x0)) * 3;
                if (decoded && decode_texel(format, normal + at, a) && decode_texel(format, variant + at, b)) {
                    for (int c = 0; c < 3; ++c) {
                        pictures->normal[out + c] = to_byte(a[c]);
                        pictures->variant[out + c] = to_byte(b[c]);
                        pictures->diff[out + c] = std::uint8_t(std::min(255.0f, std::fabs(a[c] - b[c]) * 255.0f * 8.0f));
                    }
                } else {  // no decoder: the first three bytes
                    for (int c = 0; c < 3; ++c) {
                        pictures->normal[out + c] = normal[at + std::min<std::uint32_t>(c, bpp - 1)];
                        pictures->variant[out + c] = variant[at + std::min<std::uint32_t>(c, bpp - 1)];
                        pictures->diff[out + c] = pictures->normal[out + c] != pictures->variant[out + c] ? 255 : 0;
                    }
                }
                pictures->cover[out + 0] = std::memcmp(pre + at, normal + at, bpp) != 0 ? 255 : 0;
                pictures->cover[out + 1] = std::memcmp(pre + at, variant + at, bpp) != 0 ? 255 : 0;
            }
    }
    return d;
}

inline bool write_ppm(const std::string& path, std::uint32_t w, std::uint32_t h, const std::vector<std::uint8_t>& rgb) {
    if (!w || !h || rgb.size() != std::size_t(w) * h * 3) return false;
    std::ofstream f(path, std::ios::binary | std::ios::trunc);
    if (!f) return false;
    f << "P6\n" << w << ' ' << h << "\n255\n";
    f.write(reinterpret_cast<const char*>(rgb.data()), std::streamsize(rgb.size()));
    return bool(f);
}

// ---- which frame: does the picture hold still? ------------------------------------------------------------------------

class Steady {
public:
    static constexpr std::uint32_t cols = 32, rows = 18;
    using Thumb = std::array<std::array<std::uint8_t, 3>, cols * rows>;

    // The thumbnail of an RGB8 picture: the mean of each of the cols x rows cells.
    static Thumb thumbnail(std::uint32_t w, std::uint32_t h, const std::uint8_t* rgb) {
        Thumb t{};
        for (std::uint32_t r = 0; r < rows; ++r)
            for (std::uint32_t c = 0; c < cols; ++c) {
                const std::uint32_t x0 = std::uint64_t(c) * w / cols, x1 = std::max(x0 + 1, std::uint32_t(std::uint64_t(c + 1) * w / cols));
                const std::uint32_t y0 = std::uint64_t(r) * h / rows, y1 = std::max(y0 + 1, std::uint32_t(std::uint64_t(r + 1) * h / rows));
                std::uint64_t sum[3] = {0, 0, 0}, n = 0;
                // At most 8 x 8 samples a cell: the thumbnail is for deciding, not measuring.
                const std::uint32_t sx = std::max(1u, (x1 - x0) / 8), sy = std::max(1u, (y1 - y0) / 8);
                for (std::uint32_t y = y0; y < y1 && y < h; y += sy)
                    for (std::uint32_t x = x0; x < x1 && x < w; x += sx) {
                        const std::uint8_t* p = rgb + (std::size_t(y) * w + x) * 3;
                        sum[0] += p[0], sum[1] += p[1], sum[2] += p[2], ++n;
                    }
                for (int k = 0; k < 3; ++k) t[r * cols + c][k] = std::uint8_t(n ? sum[k] / n : 0);
            }
        return t;
    }
    // The share of cells whose colour differs by more than `cell_threshold` in any channel.
    static double cells_differing(const Thumb& a, const Thumb& b, int cell_threshold = 12) {
        std::uint32_t n = 0;
        for (std::size_t i = 0; i < a.size(); ++i)
            for (int k = 0; k < 3; ++k)
                if (std::abs(int(a[i][k]) - int(b[i][k])) > cell_threshold) { ++n; break; }
        return double(n) / double(a.size());
    }
    // Faded to one colour or all alike (a loading fade, a black screen): not a scene.
    static bool blank(const Thumb& t) {
        int lo = 255, hi = 0;
        for (const auto& cell : t) {
            const int l = (int(cell[0]) * 3 + int(cell[1]) * 6 + int(cell[2])) / 10;
            lo = std::min(lo, l), hi = std::max(hi, l);
        }
        return hi - lo < 24;
    }

    explicit Steady(std::uint32_t pairs = 3, double allowed = 0.04) : pairs_(pairs), allowed_(allowed) {}
    // A new picture. True when the last `pairs` neighbouring pairs, this one included, all look alike and none is blank.
    bool note(std::uint32_t w, std::uint32_t h, const std::uint8_t* rgb) {
        recent_.push_back(thumbnail(w, h, rgb));
        while (recent_.size() > pairs_ + 1) recent_.pop_front();
        if (recent_.size() < pairs_ + 1) return false;
        for (const auto& t : recent_)
            if (blank(t)) return false;
        for (std::size_t i = 1; i < recent_.size(); ++i)
            if (cells_differing(recent_[i - 1], recent_[i]) > allowed_) return false;
        return true;
    }
    void reset() { recent_.clear(); }

private:
    std::uint32_t pairs_;
    double allowed_;
    std::deque<Thumb> recent_;
};

// ---- the controller --------------------------------------------------------------------------------------------------

constexpr std::uint32_t marker_value = 0xa5a5a5a5u;  // the GPU fills a draw's marker with this after its copies
constexpr VkDeviceSize marker_bytes = 256;          // room per draw (16 bytes are filled)
constexpr std::uint8_t sentinel = 0xcd;  // written over the end of every region before the GPU fills it

// One colour target of a captured draw.
struct SlotCapture {
    std::uint32_t slot = 0, width = 0, height = 0;
    VkFormat format = VK_FORMAT_UNDEFINED;
    VkDeviceSize pre = 0, normal = 0, variant = 0;  // offsets in the staging buffer
    VkDeviceSize bytes = 0;
};
struct DrawCapture {
    std::uint32_t ordinal = 0;
    std::uint64_t pipeline = 0;
    std::string ps;
    std::vector<SlotCapture> slots;
    bool ab = true;  // false: only the normal picture (no variant for this pipeline)
    VkDeviceSize marker = 0;  // 16 bytes the GPU fills with marker_value once the draw's copies are recorded to run
};

struct SlotRequest {
    std::uint32_t slot = 0, width = 0, height = 0;
    VkFormat format = VK_FORMAT_UNDEFINED;
};

class Controller {
public:
    static Controller& get() {
        static Controller c;
        return c;
    }
    // The staging slice: `buffer` is the arena's, `base` where the slice starts, `mapped` the host pointer of its start.
    void configure(VkBuffer buffer, VkDeviceSize base, VkDeviceSize bytes, std::uint8_t* mapped) {
        std::lock_guard lock(mutex_);
        buffer_ = buffer, base_ = base, bytes_ = bytes, mapped_ = mapped;
        depth_bytes_ = std::min<VkDeviceSize>(bytes / 4, 96ull << 20);
        started_ = Clock::now();
        steady_ = Steady(config().steady, config().steady_diff);
    }
    bool ready() const { return mapped_ != nullptr; }
    VkBuffer buffer() const { return buffer_; }
    // Where the depth/stencil backup lives (buffer offset) and how many bytes it holds.
    VkDeviceSize depth_offset() const { return base_; }
    VkDeviceSize depth_capacity() const { return depth_bytes_; }

    // The presenter has a picture on the host (RGB8). `serial` is submit_phases' present_serial now.
    void note_presented(std::uint64_t serial, std::uint32_t w, std::uint32_t h, const std::uint8_t* rgb) {
        std::lock_guard lock(mutex_);
        if (!mapped_ || state_ != State::idle) return;
        if (seconds(started_, Clock::now()) < config().after_s || seconds(retry_at_, Clock::now()) < 0) return;
        if (!steady_.note(w, h, rgb)) return;
        state_ = State::capturing, frame_ = serial + 1, ordinal_ = 0, used_ = base_ + depth_bytes_, items_.clear(), refused_ = 0;
        for (auto& n : notes_) n.store(0, std::memory_order_relaxed);
        std::fprintf(stderr, "[rt] draw-capture: the picture holds still; capturing the draws of frame %llu (try %u)\n",
                     static_cast<unsigned long long>(frame_), tries_ + 1);
    }
    // Are the draws being prepared now the ones to capture? Also ends the frame once it is past.
    bool capturing(std::uint64_t serial) {
        if (state_.load(std::memory_order_relaxed) != State::capturing) return false;
        std::lock_guard lock(mutex_);
        if (state_ != State::capturing) return false;
        if (serial > frame_) {  // the frame is over
            finish_locked();
            return false;
        }
        return serial == frame_;
    }
    // Back to waiting for a steady picture (the tests take several frames in one process).
    void restart() {
        std::lock_guard lock(mutex_);
        state_ = State::idle, tries_ = 0, retry_at_ = Clock::now(), items_.clear();
        steady_.reset();
    }
    // Why draws of the frame were left out, for the message when a frame had none (replay's prepare and emit call these).
    enum class Note { seen, no_swap_variant, variant_not_built, not_copyable };
    void note(Note n) { notes_[std::size_t(n)].fetch_add(1, std::memory_order_relaxed); }
    // The next draw of the frame: its ordinal, and whether it is one to capture. `ab`: a variant pipeline exists.
    // On true, `out` has the staging layout (offsets in buffer()).
    bool reserve(std::uint64_t pipeline, const std::string& ps, bool ab, const std::vector<SlotRequest>& slots,
                 VkDeviceSize depth_bytes, DrawCapture& out) {
        std::lock_guard lock(mutex_);
        if (state_ != State::capturing) return false;
        const std::uint32_t ordinal = ordinal_++;
        const Config& c = config();
        if (ordinal < c.first || ordinal > c.last || !wanted(c.ps, ps, ab)) return false;
        if (items_.size() >= c.max_draws) return false;
        if (ab && depth_bytes > depth_bytes_) {
            ++refused_;
            return false;
        }
        const std::uint32_t versions = ab ? 3 : 1;
        VkDeviceSize need = 0;
        for (const auto& s : slots) {
            const VkDeviceSize b = VkDeviceSize(bytes_per_texel(s.format) ? bytes_per_texel(s.format) : 4) * s.width * s.height;
            need += ((b + 255) & ~VkDeviceSize(255)) * versions;
        }
        need += marker_bytes;
        if (slots.empty() || used_ - base_ + need > std::min<VkDeviceSize>(bytes_, config().budget)) {
            ++refused_;
            return false;
        }
        DrawCapture d;
        d.ordinal = ordinal, d.pipeline = pipeline, d.ps = ps, d.ab = ab;
        for (const auto& s : slots) {
            SlotCapture sc;
            sc.slot = s.slot, sc.width = s.width, sc.height = s.height, sc.format = s.format;
            sc.bytes = VkDeviceSize(bytes_per_texel(s.format) ? bytes_per_texel(s.format) : 4) * s.width * s.height;
            const VkDeviceSize padded = (sc.bytes + 255) & ~VkDeviceSize(255);
            if (ab) sc.pre = used_, used_ += padded;
            sc.normal = used_, used_ += padded;
            if (ab) sc.variant = used_, used_ += padded;
            // Mark the ends: a region the GPU has not written yet still shows the mark when the host looks.
            for (VkDeviceSize off : regions(d.ab, sc)) {
                const VkDeviceSize tail = std::min<VkDeviceSize>(64, sc.bytes);
                std::memset(mapped_ + (off - base_) + sc.bytes - tail, sentinel, std::size_t(tail));
                std::memset(mapped_ + (off - base_), sentinel, std::size_t(tail));  // the head too, for the report
            }
            d.slots.push_back(sc);
        }
        d.marker = used_, used_ += marker_bytes;
        std::memset(mapped_ + (d.marker - base_), sentinel, 16);
        out = d;
        items_.push_back(d);
        return true;
    }
    // The offsets of a slot's pictures: pre, normal, variant, or just normal.
    static std::vector<VkDeviceSize> regions(bool ab, const SlotCapture& s) {
        return ab ? std::vector<VkDeviceSize>{s.pre, s.normal, s.variant} : std::vector<VkDeviceSize>{s.normal};
    }
    // The pointer to a staging offset.
    const std::uint8_t* at(VkDeviceSize offset) const { return mapped_ + (offset - base_); }

private:
    using Clock = std::chrono::steady_clock;
    enum class State { idle, capturing, saving, done };
    static double seconds(Clock::time_point a, Clock::time_point b) { return std::chrono::duration<double>(b - a).count(); }

    void finish_locked() {
        if (items_.empty()) {
            const auto n = [&](Note k) { return notes_[std::size_t(k)].load(std::memory_order_relaxed); };
            std::fprintf(stderr,
                         "[rt] draw-capture: frame %llu had no draw to capture (%u draws seen; %u of a pipeline with no swap "
                         "variant; %u whose variant pipeline was not built yet; %u with targets it cannot copy; %u refused for "
                         "room); %s\n",
                         static_cast<unsigned long long>(frame_), n(Note::seen), n(Note::no_swap_variant),
                         n(Note::variant_not_built), n(Note::not_copyable), refused_,
                         ++tries_ < config().tries ? "waiting for the next steady picture" : "giving up");
            state_ = tries_ < config().tries ? State::idle : State::done;
            steady_.reset();
            retry_at_ = Clock::now() + std::chrono::seconds(10);
            return;
        }
        state_ = State::saving;
        std::thread([this, items = items_, frame = frame_] { save(items, frame); }).detach();
    }

    // Wait for the GPU, then write what the frame's draws left.
    void save(std::vector<DrawCapture> items, std::uint64_t frame) {
        const auto start = Clock::now();
        const auto written = [&](const DrawCapture& d) {
            for (const auto& s : d.slots)
                for (VkDeviceSize off : regions(d.ab, s)) {
                    const VkDeviceSize n = std::min<VkDeviceSize>(64, s.bytes);
                    const std::uint8_t* tail = at(off) + s.bytes - n;
                    bool all = true;
                    for (VkDeviceSize i = 0; i < n; ++i) all = all && tail[i] == sentinel;
                    if (all) return false;  // the GPU has not got there yet
                }
            return true;
        };
        std::this_thread::sleep_for(std::chrono::duration<double>(config().settle_s));
        for (;;) {
            bool ready = true;
            for (const auto& d : items) ready = ready && written(d);
            if (ready || seconds(start, Clock::now()) > config().settle_s + config().wait_s) break;
            std::this_thread::sleep_for(std::chrono::seconds(1));
        }
        // A region whose end still carries the mark was never filled: its numbers say nothing, so they are not compared.
        const auto unwritten = [&](VkDeviceSize off, const SlotCapture& s) {
            const VkDeviceSize n = std::min<VkDeviceSize>(64, s.bytes);
            const std::uint8_t* tail = at(off) + s.bytes - n;
            for (VkDeviceSize i = 0; i < n; ++i)
                if (tail[i] != sentinel) return false;
            return true;
        };
        const auto marker_ran = [&](const DrawCapture& d) {
            std::uint32_t v = 0;
            std::memcpy(&v, at(d.marker), sizeof v);
            return v == marker_value;
        };
        // Head and tail bytes of a region, for the report of one the GPU never filled.
        const auto bytes_text = [&](VkDeviceSize off, VkDeviceSize count, bool from_end, VkDeviceSize total) {
            std::string out;
            const std::uint8_t* p = at(off) + (from_end ? total - std::min(count, total) : 0);
            char h[4];
            for (VkDeviceSize i = 0; i < std::min(count, total); ++i) {
                std::snprintf(h, sizeof h, "%02x", p[i]);
                out += h;
                out += ' ';
            }
            return out;
        };
        namespace fs = std::filesystem;
        const std::string dir = config().dir + "/frame" + std::to_string(frame);
        std::error_code ec;
        fs::create_directories(dir, ec);
        std::ofstream log(dir + "/draws.txt", std::ios::trunc);
        log << "# frame " << frame << ", pixel shader filter \"" << config().ps << "\"\n"
            << "# ordinal slot format WxH | normal-changed variant-changed coverage-differs | differ(>2/255) exact-differ "
               "max-diff mean-diff | box x0 y0 x1 y1 | pipeline ps\n";
        // LEONIDA_XLAT_DESC_LOG modules (read with LEONIDA_SLOAD_RANGE_LOG=1): what the frame's probe calls looked up.
        if (const auto& arena = sload_range_log::state(); arena.mapped) {
            const std::string text = sload_range_log::desc_log_text(arena.mapped);
            for (std::size_t i = 0, j; i < text.size(); i = j + 1) {
                j = text.find('\n', i);
                log << "# " << text.substr(i, j - i) << '\n';
                std::fprintf(stderr, "[rt] draw-capture: %s\n", text.substr(i, j - i).c_str());
            }
        }
        std::uint32_t markers_missing = 0;
        for (const auto& d : items) {
            const bool ran = marker_ran(d);
            markers_missing += !ran;
            log << "# draw " << d.ordinal << " marker: "
                << (ran ? "written (the GPU ran this draw's commands to the end)"
                        : "NOT written (the commands holding this draw's copies had not run, or the fill did not land)")
                << '\n';
        }
        std::uint32_t total_differ = 0, compared = 0, never_written = 0;
        for (const auto& d : items)
            for (const auto& s : d.slots) {
                char name[160];
                if (!d.ab) {  // no variant for this pipeline: nothing to compare
                    log << d.ordinal << ' ' << s.slot << " fmt" << int(s.format) << ' ' << s.width << 'x' << s.height
                        << " | no variant for this pipeline, not compared | " << std::hex << d.pipeline << std::dec << ' '
                        << d.ps << '\n';
                    continue;
                }
                const bool no_pre = d.ab && unwritten(s.pre, s), no_normal = unwritten(s.normal, s),
                           no_variant = d.ab && unwritten(s.variant, s);
                if (no_pre || no_normal || no_variant) {
                    ++never_written;
                    log << d.ordinal << ' ' << s.slot << " fmt" << int(s.format) << ' ' << s.width << 'x' << s.height
                        << " | NOT WRITTEN by the GPU, not compared:" << (no_pre ? " before" : "") << (no_normal ? " pack" : "")
                        << (no_variant ? " variant" : "") << " | " << std::hex << d.pipeline << std::dec << ' ' << d.ps << '\n';
                    for (const auto& [name, off, missing] : {std::tuple{"before", s.pre, no_pre}, std::tuple{"pack", s.normal, no_normal},
                                                             std::tuple{"variant", s.variant, no_variant}})
                        if (missing)
                            log << "#   " << name << " head: " << bytes_text(off, 8, false, s.bytes) << " tail: "
                                << bytes_text(off, 8, true, s.bytes) << '\n';
                    continue;
                }
                Pictures pic;
                const Diff diff = compare(s.format, s.width, s.height, at(s.pre), at(s.normal), at(s.variant), &pic);
                ++compared;
                total_differ += diff.differ > 0;
                log << d.ordinal << ' ' << s.slot << " fmt" << int(s.format) << (diff.decoded ? "" : "(bytes)") << ' ' << s.width
                    << 'x' << s.height << " | " << diff.normal_changed << ' ' << diff.variant_changed << ' '
                    << diff.coverage_differs << " | " << diff.differ << ' ' << diff.differ_exact << ' ' << diff.max_diff << ' '
                    << diff.mean_diff << " | ";
                if (diff.any_change()) log << diff.x0 << ' ' << diff.y0 << ' ' << diff.x1 << ' ' << diff.y1;
                else log << "no change by either draw";
                log << " | " << std::hex << d.pipeline << std::dec << ' ' << d.ps << '\n';
                if (!diff.any_change()) continue;
                const char* kinds[4] = {"normal", "variant", "diff", "cover"};
                const std::vector<std::uint8_t>* images[4] = {&pic.normal, &pic.variant, &pic.diff, &pic.cover};
                for (int k = 0; k < 4; ++k) {
                    std::snprintf(name, sizeof name, "/draw%03u_s%u_%s.ppm", d.ordinal, s.slot, kinds[k]);
                    write_ppm(dir + name, pic.w, pic.h, *images[k]);
                }
            }
        log.close();
        std::fprintf(stderr,
                     "[rt] draw-capture: frame %llu: %zu draws, %u slots compared, %u with a different picture, %u never written "
                     "by the GPU, %u draws whose marker was not written; written to %s\n",
                     static_cast<unsigned long long>(frame), items.size(), compared, total_differ, never_written, markers_missing,
                     dir.c_str());
        std::lock_guard lock(mutex_);
        state_ = State::done;
    }

    std::mutex mutex_;
    std::atomic<State> state_{State::idle};
    VkBuffer buffer_ = VK_NULL_HANDLE;
    VkDeviceSize base_ = 0, bytes_ = 0, depth_bytes_ = 0, used_ = 0;
    std::uint8_t* mapped_ = nullptr;
    Steady steady_;
    Clock::time_point started_, retry_at_;
    std::uint64_t frame_ = 0;
    std::uint32_t ordinal_ = 0, tries_ = 0, refused_ = 0;
    std::vector<DrawCapture> items_;
    std::array<std::atomic<std::uint32_t>, 4> notes_{};
};

}  // namespace leonida::draw_capture
