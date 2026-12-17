// LEONIDA_DRAW_CAPTURE's host side (runtime/src/draw_capture.h): the range and name filters, the texel decoders, the
// normal-against-variant comparison and its cropped pictures, the steady-picture detector, and the controller's frame
// choice, staging layout, refusals and the files it writes. No GPU, no game data: every picture is made up here.
#include "test_temp_dir.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
#include <stdlib.h>
static void set_env(const char* k, const char* v) { _putenv_s(k, v); }
#else
static void set_env(const char* k, const char* v) { setenv(k, v, 1); }
#endif

static int failures = 0;
#define CHECK(condition)                                                                       \
    do {                                                                                       \
        if (!(condition)) {                                                                    \
            std::fprintf(stderr, "line %d: CHECK failed: %s\n", __LINE__, #condition);         \
            ++failures;                                                                        \
        }                                                                                      \
    } while (0)

namespace testdir = testfiles;
static const testdir::ScratchDir* g_dir = nullptr;

// The environment must be set before the first use of config(), which reads it once.
static void prepare_environment() {
    static const testdir::ScratchDir dir("draw_capture_test");
    g_dir = &dir;
    set_env("LEONIDA_DRAW_CAPTURE", dir.path().string().c_str());
    set_env("LEONIDA_DRAW_CAPTURE_PS", "abc");
    set_env("LEONIDA_DRAW_CAPTURE_RANGE", "1-5");
    set_env("LEONIDA_DRAW_CAPTURE_MAX", "2");
    set_env("LEONIDA_DRAW_CAPTURE_MB", "64");
    set_env("LEONIDA_DRAW_CAPTURE_SETTLE_S", "0");
    set_env("LEONIDA_DRAW_CAPTURE_WAIT_S", "1");
    set_env("LEONIDA_SLOAD_RANGE_LOG", "1");
    set_env("LEONIDA_DRAW_CAPTURE_STEADY", "3");
}

#include "../src/draw_capture.h"

namespace dc = leonida::draw_capture;

static void test_filters() {
    std::uint32_t a = 7, b = 9;
    CHECK(dc::parse_range("3-10", a, b) && a == 3 && b == 10);
    CHECK(dc::parse_range("4", a, b) && a == 4 && b == 4);
    CHECK(dc::parse_range("5-", a, b) && a == 5 && b == 0xffffffffu);
    CHECK(dc::parse_range("-6", a, b) && a == 0 && b == 6);
    a = 1, b = 2;
    CHECK(!dc::parse_range("9-3", a, b) && a == 1 && b == 2);  // untouched on a bad range
    CHECK(!dc::parse_range("x", a, b));
    CHECK(!dc::parse_range("", a, b));
    CHECK(!dc::parse_range("-", a, b));
    CHECK(!dc::parse_range("3-4z", a, b));
    CHECK(dc::name_matches("ab12", "_PS_Thing_ab12_Wrapped"));
    CHECK(!dc::name_matches("ab12", "_PS_Thing_0000_Wrapped"));
    CHECK(!dc::name_matches("ab12", ""));
    CHECK(dc::name_matches("*", ""));
    CHECK(dc::name_matches("*", "anything"));
    CHECK(!dc::name_matches("", "anything"));
    CHECK(dc::wanted("", "anything", true) && !dc::wanted("", "anything", false));  // no filter: those with a variant
    CHECK(dc::wanted("ab12", "x_ab12_y", false) && !dc::wanted("ab12", "other", true));
    // The environment given in prepare_environment().
    CHECK(dc::enabled());
    CHECK(dc::config().first == 1 && dc::config().last == 5 && dc::config().max_draws == 2);
    CHECK(dc::config().budget == (64ull << 20));
}

static void test_decode() {
    float t[4];
    const std::uint8_t rgba[4] = {255, 128, 0, 64};
    CHECK(dc::decode_texel(VK_FORMAT_R8G8B8A8_UNORM, rgba, t) && t[0] == 1.0f && std::fabs(t[1] - 128 / 255.0f) < 1e-6f &&
          t[2] == 0.0f && std::fabs(t[3] - 64 / 255.0f) < 1e-6f);
    CHECK(dc::decode_texel(VK_FORMAT_B8G8R8A8_UNORM, rgba, t) && t[0] == 0.0f && t[2] == 1.0f);
    // Half floats: 1.0 = 0x3c00, 0.5 = 0x3800, -2.0 = 0xc000, 65504 = 0x7bff, the smallest subnormal = 0x0001.
    const std::uint16_t halves[4] = {0x3c00, 0x3800, 0xc000, 0x7bff};
    CHECK(dc::decode_texel(VK_FORMAT_R16G16B16A16_SFLOAT, reinterpret_cast<const std::uint8_t*>(halves), t));
    CHECK(t[0] == 1.0f && t[1] == 0.5f && t[2] == -2.0f && t[3] == 65504.0f);
    CHECK(dc::half_to_float(1) == std::ldexp(1.0f, -24));
    // R11G11B10: red 1.0 (exponent 15, mantissa 0 -> 0x3c0), green 0.5 (0x380), blue 2.0 (exp 16, 5-bit mantissa -> 0x200).
    const std::uint32_t packed = 0x3c0u | (0x380u << 11) | (0x200u << 22);
    CHECK(dc::decode_texel(VK_FORMAT_B10G11R11_UFLOAT_PACK32, reinterpret_cast<const std::uint8_t*>(&packed), t));
    CHECK(t[0] == 1.0f && t[1] == 0.5f && t[2] == 2.0f);
    const std::uint32_t a2 = 1023u | (0u << 10) | (512u << 20) | (3u << 30);
    CHECK(dc::decode_texel(VK_FORMAT_A2B10G10R10_UNORM_PACK32, reinterpret_cast<const std::uint8_t*>(&a2), t));
    CHECK(t[0] == 1.0f && t[1] == 0.0f && std::fabs(t[2] - 512 / 1023.0f) < 1e-6f && t[3] == 1.0f);
    CHECK(!dc::decode_texel(VK_FORMAT_D32_SFLOAT, rgba, t));
    CHECK(dc::bytes_per_texel(VK_FORMAT_R8G8B8A8_UNORM) == 4 && dc::bytes_per_texel(VK_FORMAT_R16G16B16A16_SFLOAT) == 8 &&
          dc::bytes_per_texel(VK_FORMAT_R32G32B32A32_SFLOAT) == 16 && dc::bytes_per_texel(VK_FORMAT_D32_SFLOAT) == 0);
    CHECK(dc::to_byte(0.0f) == 0 && dc::to_byte(1.0f) == 255 && dc::to_byte(7.0f) == 255 && dc::to_byte(-1.0f) == 0);
}

// 16 x 12 RGBA8 pictures: pre is dark grey; normal paints a 4 x 4 square at (2,3); variant paints the same square, except
// the texel (3,4) which is a different colour, and one more texel at (10,9) that normal did not touch.
struct Pictures3 {
    static constexpr std::uint32_t w = 16, h = 12;
    std::vector<std::uint8_t> pre, normal, variant;
    Pictures3() : pre(w * h * 4, 0), normal(w * h * 4, 0), variant(w * h * 4, 0) {
        for (std::size_t i = 0; i < w * h; ++i) pre[i * 4] = pre[i * 4 + 1] = pre[i * 4 + 2] = 20, pre[i * 4 + 3] = 255;
        normal = pre, variant = pre;
        const auto put = [](std::vector<std::uint8_t>& v, std::uint32_t x, std::uint32_t y, std::uint8_t r, std::uint8_t g,
                            std::uint8_t b) {
            std::uint8_t* p = &v[(y * w + x) * 4];
            p[0] = r, p[1] = g, p[2] = b, p[3] = 255;
        };
        for (std::uint32_t y = 3; y < 7; ++y)
            for (std::uint32_t x = 2; x < 6; ++x) put(normal, x, y, 200, 100, 50), put(variant, x, y, 200, 100, 50);
        put(variant, 3, 4, 40, 100, 50);   // 160/255 off in red
        put(variant, 10, 9, 90, 90, 90);   // coverage the normal draw lacks
    }
};

static void test_compare() {
    const Pictures3 p;
    dc::Pictures pic;
    const dc::Diff d = dc::compare(VK_FORMAT_R8G8B8A8_UNORM, p.w, p.h, p.pre.data(), p.normal.data(), p.variant.data(), &pic);
    CHECK(d.decoded);
    CHECK(d.texels == 16 * 12);
    CHECK(d.normal_changed == 16);
    CHECK(d.variant_changed == 17);
    CHECK(d.coverage_differs == 1);            // (10,9)
    CHECK(d.differ == 2 && d.differ_exact == 2);  // (3,4) and (10,9)
    CHECK(std::fabs(d.max_diff - 160.0f / 255.0f) < 1e-5f || std::fabs(d.max_diff - 70.0f / 255.0f) < 1e-5f);
    CHECK(d.x0 == 2 && d.y0 == 3 && d.x1 == 10 && d.y1 == 9);
    // The crop is the box plus an 8-texel margin, clipped to the picture.
    CHECK(pic.x == 0 && pic.y == 0 && pic.w == 16 && pic.h == 12);
    CHECK(pic.normal.size() == 16 * 12 * 3 && pic.cover.size() == pic.normal.size());
    // The coverage picture: red where the normal draw changed the texel, green where the variant did.
    const auto cover_at = [&](std::uint32_t x, std::uint32_t y, int c) { return pic.cover[((y - pic.y) * pic.w + (x - pic.x)) * 3 + c]; };
    CHECK(cover_at(2, 3, 0) == 255 && cover_at(2, 3, 1) == 255);
    CHECK(cover_at(10, 9, 0) == 0 && cover_at(10, 9, 1) == 255);
    CHECK(cover_at(0, 0, 0) == 0 && cover_at(0, 0, 1) == 0);
    // The difference picture is 8 x the channel difference, saturated.
    CHECK(pic.diff[((4 - pic.y) * pic.w + (3 - pic.x)) * 3 + 0] == 255);
    CHECK(pic.diff[((3 - pic.y) * pic.w + (2 - pic.x)) * 3 + 0] == 0);

    // Identical pictures: no difference at all.
    const dc::Diff same = dc::compare(VK_FORMAT_R8G8B8A8_UNORM, p.w, p.h, p.pre.data(), p.normal.data(), p.normal.data());
    CHECK(same.differ == 0 && same.differ_exact == 0 && same.coverage_differs == 0 && same.normal_changed == 16);
    // A difference inside the tolerance counts as exact but not as a difference.
    Pictures3 q;
    q.variant = q.normal;
    q.variant[(3 * q.w + 2) * 4] += 1;
    const dc::Diff tiny = dc::compare(VK_FORMAT_R8G8B8A8_UNORM, q.w, q.h, q.pre.data(), q.normal.data(), q.variant.data());
    CHECK(tiny.differ_exact == 1 && tiny.differ == 0);
    // Nothing changed by any draw: no box, no pictures.
    dc::Pictures none;
    const dc::Diff idle = dc::compare(VK_FORMAT_R8G8B8A8_UNORM, p.w, p.h, p.pre.data(), p.pre.data(), p.pre.data(), &none);
    CHECK(!idle.any_change() && none.w == 0);
    // A format with no decoder is compared by bytes.
    const dc::Diff raw = dc::compare(VK_FORMAT_R32_UINT, 2, 1, reinterpret_cast<const std::uint8_t*>("\0\0\0\0\0\0\0\0"),
                                     reinterpret_cast<const std::uint8_t*>("\1\0\0\0\0\0\0\0"),
                                     reinterpret_cast<const std::uint8_t*>("\2\0\0\0\0\0\0\0"));
    CHECK(!raw.decoded && raw.differ == 1);
    // A half-float target: a NaN pair is not a difference, an infinity against a number is.
    const std::uint16_t pre16[4] = {0, 0, 0, 0}, nan16[4] = {0x7e00, 0, 0, 0}, num16[4] = {0x3c00, 0, 0, 0};
    const auto bytes = [](const std::uint16_t* v) { return reinterpret_cast<const std::uint8_t*>(v); };
    const dc::Diff nans = dc::compare(VK_FORMAT_R16G16B16A16_SFLOAT, 1, 1, bytes(pre16), bytes(nan16), bytes(nan16));
    CHECK(nans.differ == 0);
    const dc::Diff nanv = dc::compare(VK_FORMAT_R16G16B16A16_SFLOAT, 1, 1, bytes(pre16), bytes(num16), bytes(pre16));
    CHECK(nanv.differ == 1 && nanv.max_diff == 1.0f && nanv.coverage_differs == 1);
}

static void test_ppm() {
    const std::string path = (g_dir->path() / "t.ppm").string();
    const std::vector<std::uint8_t> rgb = {1, 2, 3, 4, 5, 6};
    CHECK(dc::write_ppm(path, 2, 1, rgb));
    std::ifstream f(path, std::ios::binary);
    std::stringstream s;
    s << f.rdbuf();
    CHECK(s.str() == std::string("P6\n2 1\n255\n") + std::string(rgb.begin(), rgb.end()));
    CHECK(!dc::write_ppm(path, 3, 1, rgb));  // wrong size
    CHECK(!dc::write_ppm(path, 0, 1, {}));
}

// A 64 x 36 picture: a bright left half and a dark right half, a little per-texel noise, plus `shift` columns of change.
static std::vector<std::uint8_t> scene(std::uint32_t seed, int shift = 0, std::uint8_t level = 200) {
    constexpr std::uint32_t w = 64, h = 36;
    std::vector<std::uint8_t> v(w * h * 3);
    for (std::uint32_t y = 0; y < h; ++y)
        for (std::uint32_t x = 0; x < w; ++x)
            for (int c = 0; c < 3; ++c) {
                int value = (int(x) < 32 + shift ? level : 30) + int((x * 7 + y * 13 + seed * 5 + c) % 5);
                v[(y * w + x) * 3 + c] = std::uint8_t(value);
            }
    return v;
}

static void test_steady() {
    dc::Steady steady(3, 0.04);
    CHECK(!steady.note(64, 36, scene(1).data()));
    CHECK(!steady.note(64, 36, scene(2).data()));
    CHECK(!steady.note(64, 36, scene(3).data()));
    CHECK(steady.note(64, 36, scene(4).data()));  // four alike pictures: three pairs
    // A cut to another picture breaks it, and it takes three more pairs to settle.
    CHECK(!steady.note(64, 36, scene(5, 12, 90).data()));
    CHECK(!steady.note(64, 36, scene(6, 12, 90).data()));
    CHECK(!steady.note(64, 36, scene(7, 12, 90).data()));
    CHECK(steady.note(64, 36, scene(8, 12, 90).data()));
    // A black screen, a white one and a flat grey one are never a scene, however still.
    for (std::uint8_t level : {std::uint8_t(0), std::uint8_t(255), std::uint8_t(128)}) {
        dc::Steady flat(2, 0.04);
        const std::vector<std::uint8_t> v(64 * 36 * 3, level);
        bool ever = false;
        for (int i = 0; i < 6; ++i) ever = flat.note(64, 36, v.data()) || ever;
        CHECK(!ever);
    }
    // A slow drift of a few cells stays under the share allowed; a big one does not.
    dc::Steady drift(2, 0.04);
    CHECK(!drift.note(64, 36, scene(1, 0).data()));
    CHECK(!drift.note(64, 36, scene(2, 0).data()));
    CHECK(drift.note(64, 36, scene(3, 0).data()));
    CHECK(!drift.note(64, 36, scene(4, 20).data()));  // 20 of 64 columns changed: far over 4% of cells
    drift.reset();
    CHECK(!drift.note(64, 36, scene(1).data()));
    // Thumbnails of different sizes still work (a picture smaller than the grid).
    const std::vector<std::uint8_t> tiny(8 * 4 * 3, 77);
    CHECK(dc::Steady::cells_differing(dc::Steady::thumbnail(8, 4, tiny.data()), dc::Steady::thumbnail(8, 4, tiny.data())) == 0.0);
}

// Fills a staging region the way the GPU would.
static void fill(std::vector<std::uint8_t>& memory, VkDeviceSize base, VkDeviceSize offset, VkDeviceSize bytes, std::uint8_t value) {
    std::memset(memory.data() + (offset - base), value, std::size_t(bytes));
}

static void test_desc_log() {
    namespace sl = leonida::sload_range_log;
    static std::vector<std::uint8_t> arena(0x80000, 0xff);  // junk the arena's creation must clear; static: the saved files read it later
    sl::set_arena(arena.data(), arena.size());
    CHECK(sl::desc_log_text(arena.data()).empty());  // cleared: nothing logged
    {   // the plain module-id store landed but the atomic adds did not: said so, not silence
        const std::uint32_t lost[4] = {0, 0, 0, 0xfeed0001u};
        std::memcpy(arena.data() + sl::kDescLog, lost, sizeof lost);
        CHECK(sl::desc_log_text(arena.data()).find("no calls counted but module id feed0001") != std::string::npos);
        std::memset(arena.data() + sl::kDescLog, 0, sizeof lost);
        CHECK(sl::desc_log_text(arena.data()).empty());
    }
    // The GPU: 300 texture-sized calls with 3 keys in the table and one collision, 200 sampler-sized calls with 2 keys.
    const auto put = [&](int cls, std::uint32_t calls, std::uint32_t fresh, std::uint32_t clash, std::uint32_t module) {
        const std::uint32_t c[4] = {calls, fresh, clash, module};
        std::memcpy(arena.data() + sl::kDescLog + 16 * cls, c, sizeof c);
    };
    put(0, 300, 3, 1, 0xabcd1234u);
    put(1, 200, 2, 0, 0xabcd1234u);
    for (std::uint32_t slot : {5u, 77u, 400u}) {
        const std::uint32_t key = 0x9e3779b1u | 1u;
        std::memcpy(arena.data() + sl::kDescTables[0] + 4 * slot, &key, 4);
    }
    for (std::uint32_t slot : {1u, 2u}) {
        const std::uint32_t key = 0x12345679u;
        std::memcpy(arena.data() + sl::kDescTables[1] + 4 * slot, &key, 4);
    }
    const sl::DescLogClass t = sl::read_desc_log(arena.data(), 0), s = sl::read_desc_log(arena.data(), 1);
    CHECK(t.calls == 300 && t.occupied == 3 && t.collisions == 1 && t.module == 0xabcd1234u);
    CHECK(s.calls == 200 && s.occupied == 2 && s.collisions == 0);
    const std::string text = sl::desc_log_text(arena.data());
    CHECK(text.find("texture-sized keys (module abcd1234): 300 calls; distinct keys 3 to 4") != std::string::npos);
    CHECK(text.find("sampler-sized keys (module abcd1234): 200 calls; distinct keys 2 to 2") != std::string::npos);
}

static void test_controller() {
    namespace fs = std::filesystem;
    constexpr VkDeviceSize base = 4096, size = 64ull << 20;
    std::vector<std::uint8_t> memory(size);
    auto& c = dc::Controller::get();
    CHECK(!c.ready());
    c.configure(reinterpret_cast<VkBuffer>(std::uintptr_t(0x1234)), base, size, memory.data());
    CHECK(c.ready() && c.depth_offset() == base && c.depth_capacity() > 0);
    CHECK(!c.capturing(11));  // idle

    // Three steady pictures are not enough (three pairs need four), the fourth arms frame serial + 1.
    const auto picture = scene(1);
    for (int i = 0; i < 3; ++i) c.note_presented(10, 64, 36, scene(1 + i).data());
    CHECK(!c.capturing(11));
    c.note_presented(10, 64, 36, scene(4).data());
    CHECK(!c.capturing(10));
    CHECK(c.capturing(11));
    // Further pictures change nothing while it is capturing.
    c.note_presented(10, 64, 36, scene(5).data());
    CHECK(c.capturing(11));

    const std::vector<dc::SlotRequest> slots = {{0, 16, 12, VK_FORMAT_R8G8B8A8_UNORM}, {2, 16, 12, VK_FORMAT_R16G16B16A16_SFLOAT}};
    dc::DrawCapture a, b, rejected;
    // The range is 1-5, so ordinal 0 is outside it; the name filter is "abc"; at most 2 draws.
    CHECK(!c.reserve(1, "xabcx", true, slots, 0, rejected));      // ordinal 0
    CHECK(c.reserve(0x11, "xabcx", true, slots, 1024, a));        // ordinal 1
    CHECK(a.ordinal == 1 && a.ab && a.slots.size() == 2 && a.ps == "xabcx" && a.pipeline == 0x11);
    CHECK(!c.reserve(2, "zzz", true, slots, 0, rejected));        // ordinal 2: wrong shader
    CHECK(c.reserve(0x22, "abc", false, slots, 0, b));            // ordinal 3: without a variant
    CHECK(b.ordinal == 3 && !b.ab && b.slots[0].pre == 0 && b.slots[0].variant == 0 && b.slots[0].normal != 0);
    CHECK(!c.reserve(3, "abc", true, slots, 0, rejected));        // ordinal 4: the limit of 2 draws
    // A draw whose depth backup does not fit is refused for the A/B (no restore possible); the staging is laid out in order.
    CHECK(a.slots[0].pre >= base + c.depth_capacity());
    CHECK(a.slots[0].pre < a.slots[0].normal && a.slots[0].normal < a.slots[0].variant && a.slots[0].variant < a.slots[1].pre);
    CHECK(a.slots[0].bytes == 16 * 12 * 4 && a.slots[1].bytes == 16 * 12 * 8);
    CHECK(a.slots[0].pre % 256 == 0 && a.slots[1].normal % 256 == 0);
    CHECK(b.slots[0].normal > a.slots[1].variant);
    // The ends of the regions carry the "not written yet" mark.
    CHECK(c.at(a.slots[0].normal)[a.slots[0].bytes - 1] == dc::sentinel);

    // The GPU writes the pictures: a pre of 20, a normal of 100 and a variant of 100 with one texel off.
    for (const auto& s : a.slots) {
        fill(memory, base, s.pre, s.bytes, 20), fill(memory, base, s.normal, s.bytes, 100), fill(memory, base, s.variant, s.bytes, 100);
    }
    memory[a.slots[0].variant - base + 5 * 4] = 140;
    fill(memory, base, b.slots[0].normal, b.slots[0].bytes, 7);
    fill(memory, base, b.slots[1].normal, b.slots[1].bytes, 7);
    CHECK(a.marker >= b.slots[1].variant + b.slots[1].bytes && b.marker > a.marker);
    CHECK(c.at(a.marker)[0] == dc::sentinel && c.at(a.marker)[15] == dc::sentinel);  // stamped until the GPU's fill
    for (const auto* draw : {&a, &b})
        for (int i = 0; i < 4; ++i) std::memcpy(memory.data() + (draw->marker - base) + 4 * i, &dc::marker_value, 4);

    // The next frame ends this one: the files appear (the thread waits for settle_s = 0 first).
    CHECK(!c.capturing(12));
    const fs::path frame = g_dir->path() / "frame11";
    for (int i = 0; i < 100 && !fs::exists(frame / "draws.txt"); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(50));
    // draws.txt is written, then closed; the pictures follow it.
    for (int i = 0; i < 100 && !fs::exists(frame / "draw001_s0_cover.ppm"); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(50));
    CHECK(fs::exists(frame / "draws.txt"));
    CHECK(fs::exists(frame / "draw001_s0_normal.ppm") && fs::exists(frame / "draw001_s0_variant.ppm"));
    CHECK(fs::exists(frame / "draw001_s0_diff.ppm") && fs::exists(frame / "draw001_s0_cover.ppm"));
    CHECK(!fs::exists(frame / "draw003_s0_normal.ppm"));  // the pack-only draw writes no pictures, only a line
    std::ifstream f(frame / "draws.txt");
    std::stringstream text;
    text << f.rdbuf();
    const std::string lines = text.str();
    CHECK(lines.find("1 0 fmt37 16x12") != std::string::npos || lines.find("1 0 fmt") != std::string::npos);
    CHECK(lines.find("no variant for this pipeline") != std::string::npos);
    CHECK(lines.find("xabcx") != std::string::npos);
    // Slot 0: normal and variant differ in one texel (140 against 100 in the first channel): a difference.
    CHECK(lines.find(" | 192 192 0 | 1 1 ") != std::string::npos);
    // Slot 2 (half floats, bytes 100 = 0x6464 in every half): identical pictures, no difference.
    CHECK(lines.find(" | 192 192 0 | 0 0 0 0 | ") != std::string::npos);
    CHECK(lines.find("NOT WRITTEN") == std::string::npos);  // everything was filled
    CHECK(lines.find("# draw 1 marker: written") != std::string::npos && lines.find("marker: NOT written") == std::string::npos);

    // A second frame in which the GPU never fills the variant regions (and fills one pack region only): the save waits the
    // settle plus LEONIDA_DRAW_CAPTURE_WAIT_S (1 s here), then says so instead of comparing the mark bytes.
    c.restart();
    for (int i = 0; i < 3; ++i) c.note_presented(20, 64, 36, scene(1 + i).data());
    c.note_presented(20, 64, 36, scene(4).data());
    CHECK(c.capturing(21));
    dc::DrawCapture skipped, d;
    CHECK(!c.reserve(1, "xabcx", true, slots, 0, skipped));  // ordinal 0, outside the range
    CHECK(c.reserve(0x22, "xabcx", true, slots, 1024, d));
    for (const auto& s : d.slots) fill(memory, base, s.pre, s.bytes, 20), fill(memory, base, s.normal, s.bytes, 100);
    const auto begun = std::chrono::steady_clock::now();
    CHECK(!c.capturing(22));
    const fs::path frame2 = g_dir->path() / "frame21";
    for (int i = 0; i < 200 && !fs::exists(frame2 / "draw001_s2_cover.ppm") && !fs::exists(frame2 / "draws.txt"); ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    const double waited = std::chrono::duration<double>(std::chrono::steady_clock::now() - begun).count();
    CHECK(fs::exists(frame2 / "draws.txt") && waited < 10);
    std::ifstream f2(frame2 / "draws.txt");
    std::stringstream text2;
    text2 << f2.rdbuf();
    const std::string lines2 = text2.str();
    CHECK(lines2.find("NOT WRITTEN by the GPU, not compared: variant") != std::string::npos);
    CHECK(lines2.find("no change by either draw") == std::string::npos);
    CHECK(lines2.find("# descriptor probes, texture-sized keys (module abcd1234): 300 calls") != std::string::npos);
    CHECK(lines2.find("# draw 1 marker: NOT written") != std::string::npos);  // no fill: the commands did not run
    CHECK(lines2.find("#   variant head: cd cd cd cd cd cd cd cd  tail: cd cd cd cd cd cd cd cd") != std::string::npos);  // the bytes of what was never filled
    CHECK(lines2.find("#   before head:") == std::string::npos);  // pre was filled
    CHECK(!fs::exists(frame2 / "draw001_s0_normal.ppm"));
}

int main() {
    prepare_environment();
    test_filters();
    test_decode();
    test_compare();
    test_ppm();
    test_steady();
    test_desc_log();   // leaves its arena set: the controller's saved files carry the report
    test_controller();
    if (failures) {
        std::fprintf(stderr, "%d check(s) failed\n", failures);
        return 1;
    }
    std::printf("draw_capture_test: all checks passed\n");
    return 0;
}
