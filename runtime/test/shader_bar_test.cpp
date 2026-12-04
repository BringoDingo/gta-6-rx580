// src/shader_bar.h: what a burst of compile work shows and when, its text, and the drawing of the bar into a bitmap.
// No window, GPU or game file. `shader_bar_test <file.bmp>` also saves a picture of the bar in both of its states.
#include "shader_bar.h"

#include <cmath>
#include <cstdio>
#include <string>
#include <vector>

namespace {
int failures = 0;
#define EXPECT(cond)                                                                       \
    do {                                                                                   \
        if (!(cond)) {                                                                     \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);           \
            ++failures;                                                                    \
        }                                                                                  \
    } while (0)

namespace bar = leonida::shader_bar;
using Counts = leonida::dev_status::QueueCounts;

void test_burst() {
    bar::Burst burst;
    EXPECT(!burst.look(Counts{0, 0, 40}, 0.0).show);
    // Work that ends within the delay never shows.
    EXPECT(!burst.look(Counts{3, 3, 40}, 1.0).show);
    EXPECT(!burst.look(Counts{0, 0, 43}, 1.5).show);
    // A longer burst shows after the delay; what was finished before it does not count.
    EXPECT(!burst.look(Counts{100, 2, 43}, 10.0).show);
    bar::View v = burst.look(Counts{75, 2, 68}, 11.0);
    EXPECT(v.show && v.done == 25 && v.left == 75 && v.total == 100 && v.needed == 2);
    EXPECT(std::fabs(v.fraction - 0.25) < 1e-9);
    // More work queued grows the total.
    v = burst.look(Counts{175, 0, 68}, 11.5);
    EXPECT(v.show && v.total == 200 && v.done == 25);
    // Empty: "ready" is held, and work arriving meanwhile continues the burst.
    v = burst.look(Counts{0, 0, 243}, 20.0);
    EXPECT(v.show && v.left == 0 && v.done == 200 && v.fraction == 1.0);
    v = burst.look(Counts{10, 1, 243}, 22.0);
    EXPECT(v.show && v.done == 200 && v.total == 210);
    EXPECT(burst.look(Counts{0, 0, 253}, 23.0).show);
    EXPECT(burst.look(Counts{0, 0, 253}, 23.0 + bar::hold_s - 0.1).show);
    EXPECT(!burst.look(Counts{0, 0, 253}, 23.0 + bar::hold_s).show);
    // The next burst starts from zero.
    EXPECT(!burst.look(Counts{5, 0, 253}, 100.0).show);
    v = burst.look(Counts{4, 0, 254}, 101.0);
    EXPECT(v.show && v.done == 1 && v.total == 5);
}

void test_text() {
    EXPECT(bar::thousands(0) == "0");
    EXPECT(bar::thousands(999) == "999");
    EXPECT(bar::thousands(1000) == "1,000");
    EXPECT(bar::thousands(1234567) == "1,234,567");
    const bar::View working{true, 1204, 1500, 296, 12, 1204.0 / 1500.0};
    EXPECT(bar::headline(working) == "Compiling shaders: 1,204 of 1,500 (80%), 296 left");
    EXPECT(bar::detail(working) == "12 needed now - the picture may be incomplete");
    const bar::View ahead{true, 1, 2, 1, 0, 0.5};
    EXPECT(bar::detail(ahead) == "building ahead of use");
    const bar::View ready{true, 1500, 1500, 0, 0, 1.0};
    EXPECT(bar::headline(ready) == "Shaders ready: 1,500 built");
    EXPECT(bar::detail(ready).empty());
}

#ifdef _WIN32
void test_paint(const char* path) {
    const int width = bar::bar_width, height = bar::bar_height * 2 + 6;
    BITMAPINFO info{};
    info.bmiHeader.biSize = sizeof info.bmiHeader;
    info.bmiHeader.biWidth = width;
    info.bmiHeader.biHeight = -height;  // top down
    info.bmiHeader.biPlanes = 1;
    info.bmiHeader.biBitCount = 32;
    void* bits = nullptr;
    HDC dc = CreateCompatibleDC(nullptr);
    HBITMAP bitmap = CreateDIBSection(dc, &info, DIB_RGB_COLORS, &bits, nullptr, 0);
    EXPECT(dc && bitmap && bits);
    if (!dc || !bitmap || !bits) return;
    HGDIOBJ old = SelectObject(dc, bitmap);
    HFONT font = bar::make_font();
    const bar::View working{true, 1204, 1500, 296, 12, 1204.0 / 1500.0};
    const bar::View ready{true, 1500, 1500, 0, 0, 1.0};
    const RECT top{0, 0, width, bar::bar_height};
    const RECT bottom{0, bar::bar_height + 6, width, height};
    bar::paint(dc, top, working, font);
    bar::paint(dc, bottom, ready, font);
    GdiFlush();
    const auto* pixels = static_cast<const std::uint32_t*>(bits);
    const auto at = [&](int x, int y) { return pixels[y * width + x] & 0xffffff; };  // 0xRRGGBB
    EXPECT(at(0, 0) == 0xebc43e);                              // the yellow border
    EXPECT(at(12, bar::bar_height - 10) == 0xebc43e);          // the filled part of the track
    EXPECT(at(width - 12, bar::bar_height - 10) == 0x30343e);  // the part not yet filled
    EXPECT(at(width - 12, height - 10) == 0x6edc82);           // full and green when ready
    if (path) {
        BITMAPFILEHEADER file{};
        file.bfType = 0x4d42;
        file.bfOffBits = sizeof file + sizeof info.bmiHeader;
        file.bfSize = file.bfOffBits + DWORD(width) * DWORD(height) * 4;
        FILE* out = nullptr;
        if (fopen_s(&out, path, "wb") == 0 && out) {
            std::fwrite(&file, sizeof file, 1, out);
            std::fwrite(&info.bmiHeader, sizeof info.bmiHeader, 1, out);
            std::fwrite(bits, 4, std::size_t(width) * std::size_t(height), out);
            std::fclose(out);
        }
    }
    SelectObject(dc, old);
    DeleteObject(font);
    DeleteObject(bitmap);
    DeleteDC(dc);
}
#endif
}  // namespace

int main(int argc, char** argv) {
    test_burst();
    test_text();
#ifdef _WIN32
    test_paint(argc > 1 ? argv[1] : nullptr);
#else
    (void)argc;
    (void)argv;
#endif
    if (failures) return 1;
    std::puts("shader_bar_test: ok");
    return 0;
}
