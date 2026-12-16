// LEONIDA_CRASH_DUMP=<folder> (off by default): a minidump of the process when the title's fatal exception reaches the
// runtime's filter (src/main.cpp, save_caches_on_fatal_exception), written before the caches are saved. The title crashes
// in its own code now and then, on a stale or corrupted object, and Windows' own report carries no stack or memory.
//
// The dump has every thread's stack and context, the module list, thread and memory-region information, the memory the
// stacks point at, and a page of memory around each register and around the faulting address of an access violation,
// so the object a destroy or a list unlink was working on can be read. LEONIDA_CRASH_DUMP_FULL=1 writes all of the
// process's memory instead (gigabytes: put the folder on a big disk). dbghelp is loaded when needed: the executable has
// no import of it. The filter runs on the faulting thread with whatever state the process is in, so this does only what
// it must: no allocation beyond the dump's own and the page list, no logging inside the write.
#pragma once
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <dbghelp.h>

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <vector>

namespace leonida::crash_dump {

struct Settings {
    std::wstring folder;  // empty: off
    bool full = false;
};

inline Settings read_settings() {
    Settings s;
    wchar_t text[MAX_PATH * 2] = {};
    const DWORD n = GetEnvironmentVariableW(L"LEONIDA_CRASH_DUMP", text, DWORD(std::size(text)));
    if (n > 0 && n < std::size(text)) s.folder = text;
    wchar_t flag[4] = {};
    s.full = GetEnvironmentVariableW(L"LEONIDA_CRASH_DUMP_FULL", flag, DWORD(std::size(flag))) > 0 && flag[0] == L'1';
    return s;
}

// The memory ranges to add: a page around each register of the context and around an access violation's address.
inline std::vector<std::pair<std::uint64_t, std::uint32_t>> context_ranges(const EXCEPTION_POINTERS* info) {
    std::vector<std::pair<std::uint64_t, std::uint32_t>> out;
    if (!info) return out;
    const auto add = [&](std::uint64_t address) {
        if (address < 0x10000 || address > 0x7fffffffffffull) return;  // not a user address
        const std::uint64_t start = (address > 0x800 ? address - 0x800 : 0) & ~0xfull;
        out.push_back({start, 0x1000});
    };
    if (const CONTEXT* c = info->ContextRecord) {
        for (std::uint64_t r : {c->Rax, c->Rcx, c->Rdx, c->Rbx, c->Rsi, c->Rdi, c->Rbp, c->R8, c->R9, c->R10, c->R11, c->R12,
                                c->R13, c->R14, c->R15})
            add(r);
    }
    const EXCEPTION_RECORD* e = info->ExceptionRecord;
    if (e && e->ExceptionCode == EXCEPTION_ACCESS_VIOLATION && e->NumberParameters >= 2) add(e->ExceptionInformation[1]);
    return out;
}

namespace detail {
struct CallbackState {
    std::vector<std::pair<std::uint64_t, std::uint32_t>> ranges;
    std::size_t next = 0;
};
inline BOOL CALLBACK callback(PVOID parameter, const PMINIDUMP_CALLBACK_INPUT input, PMINIDUMP_CALLBACK_OUTPUT output) {
    auto* state = static_cast<CallbackState*>(parameter);
    if (!input || !output) return TRUE;
    if (input->CallbackType == MemoryCallback) {  // asked until it says no more
        if (state->next >= state->ranges.size()) return FALSE;
        output->MemoryBase = state->ranges[state->next].first;
        output->MemorySize = state->ranges[state->next].second;
        ++state->next;
        return TRUE;
    }
    // A thread or region that cannot be read must not stop the dump.
    if (input->CallbackType == IncludeThreadCallback || input->CallbackType == IncludeModuleCallback) return TRUE;
    return TRUE;
}
}  // namespace detail

// Writes <folder>/gta6rt_<date>_<time>_pid<pid>_<exception code>.dmp. On false, `error` says why.
inline bool write(const std::filesystem::path& folder, EXCEPTION_POINTERS* info, bool full, std::filesystem::path* written,
                  std::string* error) {
    const auto fail = [&](const char* what) {
        if (error) *error = what;
        return false;
    };
    std::error_code ec;
    std::filesystem::create_directories(folder, ec);
    HMODULE dbghelp = LoadLibraryW(L"dbghelp.dll");
    if (!dbghelp) return fail("dbghelp.dll did not load");
    using WriteDump = BOOL(WINAPI*)(HANDLE, DWORD, HANDLE, MINIDUMP_TYPE, PMINIDUMP_EXCEPTION_INFORMATION,
                                    PMINIDUMP_USER_STREAM_INFORMATION, PMINIDUMP_CALLBACK_INFORMATION);
    const auto write_dump = reinterpret_cast<WriteDump>(GetProcAddress(dbghelp, "MiniDumpWriteDump"));
    if (!write_dump) return fail("MiniDumpWriteDump is missing");
    SYSTEMTIME t;
    GetLocalTime(&t);
    const DWORD code = info && info->ExceptionRecord ? info->ExceptionRecord->ExceptionCode : 0;
    wchar_t name[96];
    swprintf(name, std::size(name), L"gta6rt_%04u%02u%02u_%02u%02u%02u_pid%lu_%08lx.dmp", t.wYear, t.wMonth, t.wDay, t.wHour,
             t.wMinute, t.wSecond, GetCurrentProcessId(), code);
    const std::filesystem::path path = folder / name;
    HANDLE file = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return fail("the dump file could not be created");
    MINIDUMP_EXCEPTION_INFORMATION exception{GetCurrentThreadId(), info, FALSE};
    detail::CallbackState state;
    state.ranges = context_ranges(info);
    MINIDUMP_CALLBACK_INFORMATION callback{detail::callback, &state};
    const auto type = MINIDUMP_TYPE(MiniDumpWithThreadInfo | MiniDumpWithProcessThreadData | MiniDumpWithUnloadedModules |
                                    MiniDumpWithFullMemoryInfo | MiniDumpWithIndirectlyReferencedMemory |
                                    (full ? MiniDumpWithFullMemory | MiniDumpWithHandleData : 0));
    const BOOL ok = write_dump(GetCurrentProcess(), GetCurrentProcessId(), file, type, info ? &exception : nullptr, nullptr,
                               &callback);
    const DWORD last = GetLastError();
    CloseHandle(file);
    if (!ok) {
        if (error) *error = "MiniDumpWriteDump failed, error " + std::to_string(last);
        return false;
    }
    if (written) *written = path;
    return true;
}

}  // namespace leonida::crash_dump
