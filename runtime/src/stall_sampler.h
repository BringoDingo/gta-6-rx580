// A debugging aid for boots that stall: LEONIDA_STALL_SAMPLE=1 starts a thread that, once a second, looks at every
// other thread of the process and prints the call chain of the ones that used CPU since the last look. The chain is
// unwound with the x64 unwind tables (the loader registers each mapped image's .pdata, so game frames unwind too) and
// printed as module+offset; the game's image prints as GTAVI-style "image+RVA" against its base.
//
// It suspends a thread for the length of one unwind (microseconds), so it changes timing slightly; it never runs
// unless asked for. Nothing here reads or writes game data: addresses only.
#pragma once

#include <windows.h>
#include <tlhelp32.h>

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <csignal>
#include <cstring>
#include <exception>
#include <map>
#include <string>

namespace rt::stall {

inline std::string describe(std::uint64_t address) {
    HMODULE module = nullptr;
    char name[MAX_PATH] = {};
    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<LPCSTR>(address), &module) &&
        GetModuleFileNameA(module, name, sizeof(name))) {
        const char* base = name;
        for (const char* c = name; *c; ++c)
            if (*c == '\\' || *c == '/') base = c + 1;
        char text[MAX_PATH + 32];
        std::snprintf(text, sizeof(text), "%s+0x%llx", base,
                      static_cast<unsigned long long>(address - reinterpret_cast<std::uint64_t>(module)));
        return text;
    }
    // A mapped image is not a Windows module: report it against the allocation base VirtualQuery knows.
    MEMORY_BASIC_INFORMATION info{};
    if (VirtualQuery(reinterpret_cast<void*>(address), &info, sizeof(info)) && info.AllocationBase) {
        char text[64];
        std::snprintf(text, sizeof(text), "mapped@%p+0x%llx", info.AllocationBase,
                      static_cast<unsigned long long>(address - reinterpret_cast<std::uint64_t>(info.AllocationBase)));
        return text;
    }
    char text[32];
    std::snprintf(text, sizeof(text), "0x%llx", static_cast<unsigned long long>(address));
    return text;
}

inline std::uint64_t cpu_100ns(HANDLE thread) {
    FILETIME create, exit, kernel, user;
    if (!GetThreadTimes(thread, &create, &exit, &kernel, &user)) return 0;
    auto to64 = [](const FILETIME& f) { return (static_cast<std::uint64_t>(f.dwHighDateTime) << 32) | f.dwLowDateTime; };
    return to64(kernel) + to64(user);
}

inline void unwind_and_print(HANDLE thread, DWORD tid) {
    CONTEXT context{};
    context.ContextFlags = CONTEXT_FULL;
    if (!GetThreadContext(thread, &context)) return;
    std::string chain;
    for (int depth = 0; depth < 18 && context.Rip; ++depth) {
        chain += describe(context.Rip);
        chain += depth == 17 ? "" : " <- ";
        DWORD64 image_base = 0;
        const RUNTIME_FUNCTION* function = RtlLookupFunctionEntry(context.Rip, &image_base, nullptr);
        if (!function) {  // a leaf without unwind data: the return address is at [rsp]
            if (!context.Rsp) break;
            context.Rip = *reinterpret_cast<const DWORD64*>(context.Rsp);
            context.Rsp += 8;
            continue;
        }
        void* handler_data = nullptr;
        DWORD64 establisher = 0;
        RtlVirtualUnwind(UNW_FLAG_NHANDLER, image_base, context.Rip, const_cast<RUNTIME_FUNCTION*>(function), &context,
                         &handler_data, &establisher, nullptr);
    }
    std::fprintf(stderr, "[stall] tid %lu: %s\n", static_cast<unsigned long>(tid), chain.c_str());
}

inline DWORD WINAPI sampler_main(void*) {
    std::map<DWORD, std::uint64_t> last;
    const DWORD self = GetCurrentThreadId();
    const DWORD pid = GetCurrentProcessId();
    // LEONIDA_PEEK_RVA=<hex>: print the qword at <image base 0x140000000> + RVA once a second (a counter the title
    // keeps, to see when it stops moving).
    std::uint64_t peek_address = 0;
    {
        char text[32] = {};
        if (GetEnvironmentVariableA("LEONIDA_PEEK_RVA", text, sizeof(text)) > 0)
            peek_address = 0x140000000ull + std::strtoull(text, nullptr, 16);
    }
    int dump_all_at = 0;  // LEONIDA_STALL_ALL=<second>: dump every thread's call chain at that second
    {
        char text[16] = {};
        if (GetEnvironmentVariableA("LEONIDA_STALL_ALL", text, sizeof(text)) > 0) dump_all_at = std::atoi(text);
    }
    char watch_text[8] = {};
    const bool watch_table = GetEnvironmentVariableA("LEONIDA_PEEK_WATCH", watch_text, sizeof(watch_text)) > 0 &&
                             watch_text[0] == '1';
    for (int second = 0; second < 120; ++second) {
        Sleep(1000);
        const auto readable = [](std::uint64_t address, std::size_t bytes) {
            MEMORY_BASIC_INFORMATION info{};
            return VirtualQuery(reinterpret_cast<void*>(address), &info, sizeof(info)) && info.State == MEM_COMMIT &&
                   !(info.Protect & (PAGE_NOACCESS | PAGE_GUARD)) &&
                   address + bytes <= reinterpret_cast<std::uint64_t>(info.BaseAddress) + info.RegionSize;
        };
        if (watch_table && readable(0x140000000ull + 0x6844a20, 64 * 0x48 + 16)) {
            // The title's watchdog table (retail 1.0.2.1, GTAVI+0x2215b88): 64 groups of 0x48 bytes, each with a count
            // at +4 of the group header table and up to 8 start timestamps; print the live ones with their age.
            LARGE_INTEGER now{}, freq{};
            QueryPerformanceCounter(&now);
            QueryPerformanceFrequency(&freq);
            const auto* header = reinterpret_cast<const std::uint8_t*>(0x140000000ull + 0x6844a20);
            const auto* slots = reinterpret_cast<const std::uint8_t*>(0x140000000ull + 0x6844a28);
            for (int group = 0; group < 64; ++group) {
                std::uint32_t count = 0;
                std::memcpy(&count, header + group * 0x48 + 4, 4);
                for (std::uint32_t i = 0; i < count && i < 8; ++i) {
                    std::uint64_t stamp = 0;
                    std::memcpy(&stamp, slots + group * 0x48 + i * 8, 8);
                    if (stamp)
                        std::fprintf(stderr, "[stall] t=%ds watch group %d entry %u age %.0f ms\n", second + 1, group, i,
                                     1000.0 * static_cast<double>(now.QuadPart - static_cast<long long>(stamp)) /
                                         static_cast<double>(freq.QuadPart));
                }
            }
        }
        if (peek_address) {
            MEMORY_BASIC_INFORMATION info{};
            if (VirtualQuery(reinterpret_cast<void*>(peek_address), &info, sizeof(info)) && info.State == MEM_COMMIT)
                std::fprintf(stderr, "[stall] t=%ds peek 0x%llx = %llu\n", second + 1,
                             static_cast<unsigned long long>(peek_address),
                             static_cast<unsigned long long>(*reinterpret_cast<volatile std::uint64_t*>(peek_address)));
        }
        HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
        if (snapshot == INVALID_HANDLE_VALUE) continue;
        THREADENTRY32 entry{};
        entry.dwSize = sizeof(entry);
        for (BOOL ok = Thread32First(snapshot, &entry); ok; ok = Thread32Next(snapshot, &entry)) {
            if (entry.th32OwnerProcessID != pid || entry.th32ThreadID == self) continue;
            HANDLE thread = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE,
                                       entry.th32ThreadID);
            if (!thread) continue;
            const std::uint64_t now = cpu_100ns(thread);
            const std::uint64_t before = last.count(entry.th32ThreadID) ? last[entry.th32ThreadID] : now;
            last[entry.th32ThreadID] = now;
            if (dump_all_at && second + 1 == dump_all_at) {  // every thread once, busy or not
                if (SuspendThread(thread) != static_cast<DWORD>(-1)) {
                    std::fprintf(stderr, "[stall] t=%ds (all threads) ", second + 1);
                    unwind_and_print(thread, entry.th32ThreadID);
                    ResumeThread(thread);
                }
            } else if (now - before > 3000000) {  // more than 300 ms of CPU in the last second
                if (SuspendThread(thread) != static_cast<DWORD>(-1)) {
                    std::fprintf(stderr, "[stall] t=%ds ", second + 1);
                    unwind_and_print(thread, entry.th32ThreadID);
                    ResumeThread(thread);
                }
            }
            CloseHandle(thread);
        }
        CloseHandle(snapshot);
    }
    return 0;
}

// abort() and an unhandled C++ exception end the process with a fast fail (0xc0000409) that no exception handler sees,
// leaving only a fault offset inside ucrtbase. SIGABRT and the terminate handler run first: print the call chain.
inline void print_abort_chain(const char* why) {
    void* frames[48] = {};
    const USHORT n = CaptureStackBackTrace(1, 48, frames, nullptr);
    std::fprintf(stderr, "[rt] %s; call chain:", why);
    for (USHORT i = 0; i < n; ++i)
        std::fprintf(stderr, " %s", describe(reinterpret_cast<std::uint64_t>(frames[i])).c_str());
    std::fprintf(stderr, "\n");
    std::fflush(stderr);
}

inline void install_abort_trace() {
    std::signal(SIGABRT, [](int) { print_abort_chain("abort()"); });
    std::set_terminate([] {
        print_abort_chain("std::terminate (an unhandled C++ exception)");
        std::abort();
    });
}

inline void start_if_requested() {
    install_abort_trace();
    char value[8] = {};
    if (GetEnvironmentVariableA("LEONIDA_STALL_SAMPLE", value, sizeof(value)) == 0 || value[0] != '1') return;
    if (HANDLE thread = CreateThread(nullptr, 0, sampler_main, nullptr, 0, nullptr)) CloseHandle(thread);
}

}  // namespace rt::stall
