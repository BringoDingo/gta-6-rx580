// The title's hang detector (retail 1.0.2.1, the thread at GTAVI+0x2215a60): once a second it checks a table of
// watched sections and a progress counter, and when one has been stalled for too long it ends the thread with
// `mov dword ptr [0], 0` (after a callback slot that is normally empty). On a console a stall that long means a
// real hang; here a boot spends its first half minute compiling shaders and creating pipelines that the console does
// in microseconds, and the detector kills a run that is merely slow.
//
// This replaces what the detector does when it fires, not what it watches: the call at +0x2215c16 that starts its
// fatal path is redirected to a stub that prints one line (rate limited) and rejoins the loop at +0x2215c41, where the
// code that follows its `int3` carries on. Nothing is written to the executable on disk: the 5 bytes are changed in
// the mapped image. It is applied only when the bytes around the site match what was measured in 1.0.2.1, so any
// other build keeps its own detector, and `LEONIDA_WATCHDOG=native` keeps it on this one too.
#pragma once

#include <windows.h>

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace rt::title_watchdog {

constexpr std::uint32_t kFatalCallRva = 0x2215c16;  // `call` that starts the fatal path (5 bytes)
constexpr std::uint32_t kResumeRva = 0x2215c41;     // the instruction after the fatal write and its int3

inline void note() {
    static std::atomic<unsigned> count{0};
    static std::atomic<std::uint64_t> last_tick{0};
    const unsigned n = ++count;
    const std::uint64_t now = GetTickCount64();
    std::uint64_t before = last_tick.load();
    if (n == 1 || now - before >= 5000) {
        last_tick.store(now);
        std::fprintf(stderr,
                     "[rt] title watchdog: the title's hang detector fired (%u time%s so far); its fatal action is "
                     "replaced by this note (LEONIDA_WATCHDOG=native keeps it)\n",
                     n, n == 1 ? "" : "s");
    }
}

// Returns a short status for the log.
inline const char* replace_fatal_action(std::uint8_t* base, std::uint32_t image_size) {
    char mode[16] = {};
    if (GetEnvironmentVariableA("LEONIDA_WATCHDOG", mode, sizeof(mode)) > 0 && std::strcmp(mode, "native") == 0)
        return "kept (LEONIDA_WATCHDOG=native)";
    if (!base || image_size < 0x2216000) return "not applied: not the measured executable";
    // The bytes measured around the site: the start of the fatal path (mov r14,rsi; mov ebx,ebp; lea rsi,[rsp+28h];
    // call rel32), the null write with the int3 after it, and the instruction the loop resumes at.
    static const std::uint8_t head[] = {0x49, 0x89, 0xf6, 0x89, 0xeb, 0x48, 0x8d, 0x74, 0x24, 0x28, 0xe8};
    static const std::uint8_t write[] = {0xc7, 0x04, 0x25, 0, 0, 0, 0, 0, 0, 0, 0, 0xcc, 0x4c, 0x89, 0xf8};
    if (std::memcmp(base + kFatalCallRva - 10, head, sizeof(head)) != 0 ||
        std::memcmp(base + 0x2215c35, write, sizeof(write)) != 0)
        return "not applied: the bytes around the detector are not the measured ones";

    // Stub: align, call note(), rejoin the loop. Within +-2 GiB of the image so the rel32 jmp reaches it.
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    std::uint8_t* stub = nullptr;
    const std::uintptr_t center = reinterpret_cast<std::uintptr_t>(base) & ~(std::uintptr_t(si.dwAllocationGranularity) - 1);
    for (std::uintptr_t delta = si.dwAllocationGranularity; delta < 0x70000000 && !stub; delta += si.dwAllocationGranularity)
        for (int side = 0; side < 2 && !stub; ++side) {
            if (side == 0 && center < delta) continue;
            const std::uintptr_t at = side ? center + delta : center - delta;
            stub = static_cast<std::uint8_t*>(
                VirtualAlloc(reinterpret_cast<void*>(at), 4096, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE));
        }
    if (!stub) return "not applied: no memory near the image for the stub";
    std::size_t i = 0;
    const auto put = [&](std::initializer_list<std::uint8_t> bytes) {
        for (std::uint8_t b : bytes) stub[i++] = b;
    };
    const auto put64 = [&](std::uint64_t v) {
        std::memcpy(stub + i, &v, 8);
        i += 8;
    };
    put({0x48, 0x83, 0xEC, 0x20});  // sub rsp, 20h   (the loop's frame is 16-byte aligned here)
    put({0x48, 0xB8});              // mov rax, note
    put64(reinterpret_cast<std::uint64_t>(&note));
    put({0xFF, 0xD0});              // call rax
    put({0x48, 0x83, 0xC4, 0x20});  // add rsp, 20h
    put({0x48, 0xB8});              // mov rax, resume address (the code there starts with mov rax, r15)
    put64(reinterpret_cast<std::uint64_t>(base + kResumeRva));
    put({0xFF, 0xE0});              // jmp rax
    FlushInstructionCache(GetCurrentProcess(), stub, i);

    std::uint8_t* site = base + kFatalCallRva;
    const std::int64_t rel = reinterpret_cast<std::intptr_t>(stub) - reinterpret_cast<std::intptr_t>(site + 5);
    if (rel > INT32_MAX || rel < INT32_MIN) return "not applied: the stub is out of rel32 range";
    DWORD old = 0;
    if (!VirtualProtect(site, 5, PAGE_EXECUTE_READWRITE, &old)) return "not applied: VirtualProtect failed";
    site[0] = 0xE9;  // jmp rel32
    const auto rel32 = static_cast<std::int32_t>(rel);
    std::memcpy(site + 1, &rel32, 4);
    VirtualProtect(site, 5, old, &old);
    FlushInstructionCache(GetCurrentProcess(), site, 5);
    return "replaced: the fatal action prints a note and the loop carries on";
}

}  // namespace rt::title_watchdog
