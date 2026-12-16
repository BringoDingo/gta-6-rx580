// The minidump written by the runtime's fatal-exception filter (src/crash_dump.h): off unless asked, a readable file with the
// right header for a forced exception, the faulting thread's stack, a page around a register, and the full form larger. No game.
#include <windows.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <iterator>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "../src/crash_dump.h"

namespace {
int failures = 0;
#define CHECK(cond)                                                                    \
    do {                                                                               \
        if (!(cond)) {                                                                 \
            std::fprintf(stderr, "line %d: CHECK failed: %s\n", __LINE__, #cond);      \
            ++failures;                                                                \
        }                                                                              \
    } while (0)

namespace cd = leonida::crash_dump;
namespace fs = std::filesystem;

// Runs `body` and, when it raises, writes a dump from the exception's information, as the runtime's filter does.
struct Outcome {
    bool wrote = false;
    fs::path path;
    std::string error;
};
struct FaultContext {
    Outcome* out;
    const fs::path* folder;
    bool full;
};
// No C++ objects here, so __try is allowed; the handler does the writing, as the runtime's filter does.
void fault_with(void (*handler)(EXCEPTION_POINTERS*, FaultContext*), FaultContext* context, volatile char* bad) {
    __try {
        *bad = 1;  // an access violation at a known address
    } __except (handler(GetExceptionInformation(), context), EXCEPTION_EXECUTE_HANDLER) {
    }
}
Outcome dump_after_fault(const fs::path& folder, bool full, volatile char* bad) {
    Outcome out;
    FaultContext context{&out, &folder, full};
    fault_with(
        +[](EXCEPTION_POINTERS* info, FaultContext* c) {
            c->out->wrote = cd::write(*c->folder, info, c->full, &c->out->path, &c->out->error);
        },
        &context, bad);
    return out;
}
}  // namespace

int main() {
    // Off by default; the folder and the full form come from the environment.
    SetEnvironmentVariableW(L"LEONIDA_CRASH_DUMP", nullptr);
    SetEnvironmentVariableW(L"LEONIDA_CRASH_DUMP_FULL", nullptr);
    CHECK(cd::read_settings().folder.empty() && !cd::read_settings().full);
    SetEnvironmentVariableW(L"LEONIDA_CRASH_DUMP", L"D:\\somewhere\\dumps");
    SetEnvironmentVariableW(L"LEONIDA_CRASH_DUMP_FULL", L"1");
    CHECK(cd::read_settings().folder == L"D:\\somewhere\\dumps" && cd::read_settings().full);

    // The pages added around registers and an access violation's address.
    {
        EXCEPTION_RECORD record{};
        record.ExceptionCode = EXCEPTION_ACCESS_VIOLATION;
        record.NumberParameters = 2;
        record.ExceptionInformation[1] = 0x7ff600001234ull;
        CONTEXT context{};
        context.Rcx = 0x7ff6aaaa0000ull;
        context.Rdx = 5;                // not an address
        EXCEPTION_POINTERS info{&record, &context};
        const auto ranges = cd::context_ranges(&info);
        CHECK(ranges.size() == 2);
        CHECK(ranges.size() == 2 && ranges[0].first == 0x7ff6aaa9f800ull && ranges[0].second == 0x1000);
        CHECK(ranges.size() == 2 && ranges[1].first <= 0x7ff600001234ull && 0x7ff600001234ull < ranges[1].first + ranges[1].second);
        CHECK(cd::context_ranges(nullptr).empty());
    }

    const fs::path folder = fs::temp_directory_path() / "leonida_crash_dump_test";
    fs::remove_all(folder);
    // A real page for a register to point at, so the callback range is readable.
    std::vector<char> heap(0x4000, 'q');
    const Outcome little = dump_after_fault(folder, false, reinterpret_cast<volatile char*>(0x10));
    CHECK(little.wrote);
    if (!little.wrote) std::fprintf(stderr, "error: %s\n", little.error.c_str());
    std::uintmax_t little_size = 0;
    if (little.wrote) {
        little_size = fs::file_size(little.path);
        char magic[4] = {};
        std::ifstream f(little.path, std::ios::binary);
        f.read(magic, 4);
        CHECK(std::memcmp(magic, "MDMP", 4) == 0);
        {   // the directory: threads (3), modules (4), memory (5), the exception (6), thread info (17), region info (16)
            std::ifstream g(little.path, std::ios::binary);
            std::vector<char> bytes((std::istreambuf_iterator<char>(g)), {});
            std::uint32_t count = 0, directory = 0;
            std::memcpy(&count, bytes.data() + 8, 4);
            std::memcpy(&directory, bytes.data() + 12, 4);
            std::vector<std::uint32_t> types;
            std::uint32_t exception_code = 0;
            for (std::uint32_t i = 0; i < count && directory + 12 * (i + 1) <= bytes.size(); ++i) {
                std::uint32_t type = 0, rva = 0;
                std::memcpy(&type, bytes.data() + directory + 12 * i, 4);
                std::memcpy(&rva, bytes.data() + directory + 12 * i + 8, 4);
                types.push_back(type);
                if (type == 6 && rva + 16 <= bytes.size()) std::memcpy(&exception_code, bytes.data() + rva + 8, 4);
            }
            const auto has = [&](std::uint32_t t) { return std::find(types.begin(), types.end(), t) != types.end(); };
            CHECK(has(3) && has(4) && has(5) && has(6) && has(16) && has(17));
            CHECK(exception_code == 0xc0000005u);
        }
        CHECK(little_size > 10000 && little_size < (200ull << 20));  // stacks and some memory, not the whole process
        const std::string name = little.path.filename().string();
        CHECK(name.find("c0000005") != std::string::npos && name.find("gta6rt_") == 0);
    }
    const Outcome big = dump_after_fault(folder / "full", true, reinterpret_cast<volatile char*>(0x10));
    CHECK(big.wrote);
    if (big.wrote && little.wrote) CHECK(fs::file_size(big.path) >= little_size);
    // An unwritable folder fails with a message instead of crashing.
    {
        const Outcome bad = dump_after_fault(fs::path("Z:\\no\\such\\drive\\at all"), false, reinterpret_cast<volatile char*>(0x10));
        CHECK(!bad.wrote && !bad.error.empty());
    }
    fs::remove_all(folder);
    if (failures) {
        std::fprintf(stderr, "%d check(s) failed\n", failures);
        return 1;
    }
    std::printf("crash_dump_test: all checks passed\n");
    return 0;
}
