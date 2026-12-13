// LOCAL DIAGNOSTIC: a way for a shim to ask the presenter for a few frames now (LEONIDA_CAPTURE must be on).
// gameinput's picker trigger uses it, so a run keeps what was on screen when the script pressed A. Plain numbers;
// no game data.
#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>

namespace rt::capture_trigger {

inline std::atomic<std::int64_t> g_burst_until_ms{0};  // steady-clock milliseconds; 0: no burst

// The stand-in pass's level in thousandths while its level file is in use (0: not), so captures carry it in the name
// (lvl<thousandths>_NNN.ppm: every 6th presented frame, at most 120 files, never the ring).
inline std::atomic<int> g_level_milli{0};

// A pair of captures around a change of the stand-in pass's settings, the same view with the old and with the new: the
// pass asks for one frame (1), the presenter writes pair_<serial>_a_<settings>.ppm and sets 2, the pass applies the
// change and asks again (3), the presenter writes pair_<serial>_b_<settings>.ppm and sets 0.
inline std::atomic<int> g_pair_request{0};
inline std::atomic<int> g_pair_serial{0};

inline std::int64_t now_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

// Frames are written to picker_NNN.ppm (separate from the ring) for the next `seconds`.
inline void request_burst(int seconds) { g_burst_until_ms.store(now_ms() + std::int64_t(seconds) * 1000); }
inline bool burst_active() { return now_ms() < g_burst_until_ms.load(); }

}  // namespace rt::capture_trigger
