#pragma once
// LOCAL: a "compiling shaders" bar over the top centre of the title's window, after victory-rx580's loading banner
// (crates/victory-gpu/src/host/panel.rs, GPL-3.0-or-later; the idea, no code of it). It shows how many pipeline builds
// of the current burst are done and how many are left, so a broken or stuttering picture can be told apart from one
// that will not get better. On by default on Windows; LEONIDA_SHADER_BAR=0 turns it off.
//
// Like the dev overlay (dev_overlay.h) it is its own click-through window with its own thread and GDI text: it keeps
// counting while the title shows no frames, it is in no captured frame, and it changes nothing the GPU does. It reads
// the compile queue through dev_status.h. Builds made on the submitting thread (LEONIDA_ASYNC_PIPELINES=0) do not pass
// through that queue and are not counted.
#include "dev_status.h"

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#ifdef _MSC_VER
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "gdi32.lib")
#endif
#endif

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <thread>

namespace leonida::shader_bar {

constexpr double show_after_s = 1.0;  // a burst shorter than this never shows
constexpr double hold_s = 5.0;        // "ready" stays this long; work arriving meanwhile continues the same burst

struct View {
    bool show = false;
    std::uint64_t done = 0, total = 0, left = 0, needed = 0;
    double fraction = 0;
};

// One burst of compile work, from the first build queued until the queue has stayed empty for hold_s. Pure, for the test.
class Burst {
public:
    View look(const dev_status::QueueCounts& counts, double now_s) {
        if (!active_) {
            if (!counts.waiting) return {};
            active_ = true;
            shown_ = false;
            base_ = counts.finished;
            started_ = now_s;
            idle_since_ = -1;
        }
        if (counts.waiting) {
            idle_since_ = -1;
            if (now_s - started_ >= show_after_s) shown_ = true;
        } else {
            if (idle_since_ < 0) idle_since_ = now_s;
            if (!shown_ || now_s - idle_since_ >= hold_s) {
                active_ = false;
                return {};
            }
        }
        View view;
        view.show = shown_;
        view.done = counts.finished >= base_ ? counts.finished - base_ : 0;
        view.left = counts.waiting;
        view.needed = counts.needed;
        view.total = view.done + view.left;
        view.fraction = view.total ? double(view.done) / double(view.total) : 1.0;
        return view;
    }

private:
    bool active_ = false, shown_ = false;
    std::uint64_t base_ = 0;
    double started_ = 0, idle_since_ = -1;
};

inline std::string thousands(std::uint64_t n) {
    std::string text = std::to_string(n);
    for (int at = int(text.size()) - 3; at > 0; at -= 3) text.insert(std::size_t(at), ",");
    return text;
}

inline std::string headline(const View& v) {
    if (!v.left) return "Shaders ready: " + thousands(v.done) + " built";
    return "Compiling shaders: " + thousands(v.done) + " of " + thousands(v.total) + " (" +
           std::to_string(int(v.fraction * 100)) + "%), " + thousands(v.left) + " left";
}

inline std::string detail(const View& v) {
    if (!v.left) return "";
    if (v.needed) return thousands(v.needed) + " needed now - the picture may be incomplete";
    return "building ahead of use";
}

inline bool enabled() {
    static const bool on = [] {
#ifdef _WIN32
        char value[3]{};
        std::size_t length = 0;
        return !(getenv_s(&length, value, sizeof value, "LEONIDA_SHADER_BAR") == 0 && length == 2 && value[0] == '0');
#else
        return false;
#endif
    }();
    return on;
}

#ifdef _WIN32
constexpr int bar_width = 520, bar_height = 58;

// Draws the bar into `area` of `dc`.
inline void paint(HDC dc, const RECT& area, const View& v, HFONT font) {
    const auto fill = [dc](const RECT& r, COLORREF color) {
        HBRUSH brush = CreateSolidBrush(color);
        FillRect(dc, &r, brush);
        DeleteObject(brush);
    };
    const COLORREF accent = v.left ? RGB(235, 196, 62) : RGB(110, 220, 130);
    fill(area, accent);  // a 1 px border
    const RECT inside{area.left + 1, area.top + 1, area.right - 1, area.bottom - 1};
    fill(inside, RGB(12, 14, 18));
    HGDIOBJ old_font = SelectObject(dc, font);
    SetBkMode(dc, TRANSPARENT);
    const std::string first = headline(v), second = detail(v);
    RECT line{area.left + 8, area.top + 5, area.right - 8, area.top + 22};
    SetTextColor(dc, accent);
    DrawTextA(dc, first.c_str(), -1, &line, DT_CENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);
    line.top += 17;
    line.bottom += 17;
    SetTextColor(dc, RGB(205, 205, 205));
    DrawTextA(dc, second.c_str(), -1, &line, DT_CENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);
    const RECT track{area.left + 8, area.bottom - 14, area.right - 8, area.bottom - 7};
    fill(track, RGB(48, 52, 62));
    RECT done = track;
    done.right = track.left + LONG(double(track.right - track.left) * std::clamp(v.fraction, 0.0, 1.0));
    if (done.right > done.left) fill(done, accent);
    SelectObject(dc, old_font);
}

inline HFONT make_font() {
    return CreateFontW(-14, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                       CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, FIXED_PITCH | FF_MODERN, L"Consolas");
}

class Window {
public:
    void run() {
        WNDCLASSW type{};
        type.lpfnWndProc = &Window::procedure;
        type.hInstance = GetModuleHandleW(nullptr);
        type.lpszClassName = L"LeonidaShaderBar";
        if (!RegisterClassW(&type)) return;
        window_ = CreateWindowExW(WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_NOACTIVATE | WS_EX_TOPMOST | WS_EX_TOOLWINDOW,
                                  type.lpszClassName, L"", WS_POPUP, 0, 0, 10, 10, nullptr, nullptr, type.hInstance, this);
        if (!window_) return;
        SetWindowLongPtrW(window_, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(this));
        SetLayeredWindowAttributes(window_, 0, 225, LWA_ALPHA);
        font_ = make_font();
        SetTimer(window_, 1, 500, nullptr);
        MSG message;
        while (GetMessageW(&message, nullptr, 0, 0) > 0) DispatchMessageW(&message);
    }

private:
    static LRESULT CALLBACK procedure(HWND window, UINT message, WPARAM w, LPARAM l) {
        auto* self = reinterpret_cast<Window*>(GetWindowLongPtrW(window, GWLP_USERDATA));
        if (self && message == WM_TIMER) {
            self->look();
            return 0;
        }
        if (self && message == WM_PAINT) {
            PAINTSTRUCT ps;
            HDC dc = BeginPaint(window, &ps);
            RECT area;
            GetClientRect(window, &area);
            paint(dc, area, self->view_, self->font_);
            EndPaint(window, &ps);
            return 0;
        }
        if (message == WM_NCHITTEST) return HTTRANSPARENT;
        return DefWindowProcW(window, message, w, l);
    }

    // The process's largest visible top-level window is the title's.
    struct Search {
        HWND own, found;
        std::int64_t area;
    };
    static BOOL CALLBACK consider(HWND window, LPARAM parameter) {
        auto& search = *reinterpret_cast<Search*>(parameter);
        DWORD process = 0;
        GetWindowThreadProcessId(window, &process);
        RECT r{};
        if (process != GetCurrentProcessId() || window == search.own || !IsWindowVisible(window) || IsIconic(window) ||
            !GetClientRect(window, &r))
            return TRUE;
        const std::int64_t area = std::int64_t(r.right) * r.bottom;
        if (area > search.area) search = {search.own, window, area};
        return TRUE;
    }

    void look() {
        const auto reader = dev_status::queue_reader().load(std::memory_order_acquire);
        const double now = std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
        const bool was = view_.show;
        const std::uint64_t built = view_.done;
        view_ = burst_.look(reader ? reader() : dev_status::QueueCounts{}, now);
        // Two lines a burst in the log, so an unattended run records it too.
        if (view_.show && !was)
            std::fprintf(stderr, "[rt] shader bar: compiling, %llu builds left\n",
                         static_cast<unsigned long long>(view_.left));
        if (!view_.show && was)
            std::fprintf(stderr, "[rt] shader bar: queue empty, %llu built in the burst\n",
                         static_cast<unsigned long long>(built));
        Search search{window_, nullptr, 0};
        EnumWindows(&Window::consider, reinterpret_cast<LPARAM>(&search));
        // Only over the title while it is the window in front.
        RECT client{};
        if (!view_.show || !search.found || GetForegroundWindow() != search.found || !GetClientRect(search.found, &client)) {
            ShowWindow(window_, SW_HIDE);
            return;
        }
        const int width = (std::min)(bar_width, (std::max)(1, int(client.right) - 16));
        POINT corner{(client.right - width) / 2, 8};
        ClientToScreen(search.found, &corner);
        SetWindowPos(window_, HWND_TOPMOST, corner.x, corner.y, width, bar_height, SWP_NOACTIVATE | SWP_SHOWWINDOW);
        InvalidateRect(window_, nullptr, FALSE);
    }

    HWND window_ = nullptr;
    HFONT font_ = nullptr;
    Burst burst_;
    View view_;
};
#endif

// Once per process.
inline void start() {
#ifdef _WIN32
    if (!enabled()) return;
    std::thread([] { static Window window; window.run(); }).detach();
#endif
}

}  // namespace leonida::shader_bar
