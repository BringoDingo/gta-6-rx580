// The per-module descriptor contract (shader_contract.h), the table serving two hashes (descriptor_table.h) and the
// library refusing what its table cannot serve (shader_library.h), on synthetic SPIR-V. No GPU, no game data.
//
//   shader_contract_test                 the unit tests
//   shader_contract_test --pack <dir>    checks every module of a translated pack for damage and against its
//                                        index.json and the table the runtime would build for it; exit 1 when any is
//                                        damaged, would be refused or disagrees with its index.json
#include "../src/shader_library.h"
#include "test_temp_dir.h"

#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <random>
#include <string>
#include <vector>

#define CHECK(condition) do {                                    \
    if (!(condition)) {                                          \
        std::fprintf(stderr, "line %d: %s\n", __LINE__, #condition); \
        return 1;                                                \
    }                                                            \
} while (0)

using namespace leonida;

namespace {

// The instructions of tools/rdna2spirv.py's probe that the scan follows, as bare SPIR-V words (not a valid module:
// no types, no capabilities).
struct Module {
    std::vector<std::uint32_t> words{0x07230203u, 0x00010500u, 0, 0, 0};
    std::uint32_t next = 1;

    void op(std::uint32_t code, std::initializer_list<std::uint32_t> operands) {
        words.push_back(std::uint32_t(operands.size() + 1) << 16 | code);
        words.insert(words.end(), operands);
    }
    std::uint32_t constant(std::uint32_t value) {
        const std::uint32_t id = next++;
        op(43, {1000, id, value});
        return id;
    }
    std::uint32_t binary(std::uint32_t code, std::uint32_t a, std::uint32_t b) {
        const std::uint32_t id = next++;
        op(code, {1000, id, a, b});
        return id;
    }
    std::uint32_t loaded() {
        const std::uint32_t id = next++;
        op(61, {1000, id, 999});
        return id;
    }
    std::vector<std::uint32_t> finish() {
        op(56, {});  // OpFunctionEnd
        words[3] = 1001;
        return words;
    }
};

enum class Shape { fnv1a, fmix32, unknown_hash, mask_only };

std::vector<std::uint32_t> probe_module(Shape shape, bool tagged, std::uint32_t set = 0, std::uint32_t binding = 2) {
    Module m;
    const std::uint32_t map = 900;
    m.op(71, {map, 34, set});
    m.op(71, {map, 33, binding});
    m.op(54, {1000, 998, 0, 1000});  // OpFunction: the annotations end here
    const std::uint32_t zero = m.constant(0), ten = m.constant(10), prime = m.constant(16777619u);
    const std::uint32_t first = m.constant(0x85EBCA6Bu), last = m.constant(0xC2B2AE35u), sixteen = m.constant(16);
    const std::uint32_t mask_pointer = m.next++;
    m.op(65, {1000, mask_pointer, map, zero, zero});
    const std::uint32_t mask = m.loaded();
    if (shape == Shape::mask_only) return m.finish();
    std::uint32_t h = m.binary(132, m.binary(198, m.constant(2166136261u), m.loaded()), prime);
    if (shape == Shape::fmix32) {
        h = m.binary(132, m.binary(198, h, m.binary(194, h, sixteen)), first);
        h = m.binary(132, m.binary(198, h, m.binary(194, h, sixteen)), last);
        h = m.binary(198, h, m.binary(194, h, sixteen));
    } else if (shape == Shape::unknown_hash) {
        h = m.binary(132, h, sixteen);
    }
    const std::uint32_t slot = m.binary(199, m.binary(128, h, m.loaded()), mask);
    const std::uint32_t base = m.binary(132, slot, ten);
    for (std::uint32_t n = 1; n <= (tagged ? 10u : 9u); ++n) {
        const std::uint32_t offset = m.binary(128, base, m.constant(n));
        const std::uint32_t pointer = m.next++;
        m.op(65, {1000, pointer, map, zero, offset});
    }
    return m.finish();
}

// What a translated shader does with the GPU copy of the table: eight slots from its own hash.
std::uint32_t shader_probe(const std::vector<std::uint32_t>& gpu, const DescriptorKey& key, DescriptorHashKind kind,
                           std::uint32_t* kind_word = nullptr) {
    const std::uint32_t mask = gpu[0], h = hash_descriptor_key(key, kind);
    for (std::uint32_t k = 0; k < kDescriptorProbes; ++k) {
        const std::size_t base = 1 + std::size_t((h + k) & mask) * 10;
        if (std::memcmp(&gpu[base], key.data(), sizeof(DescriptorKey))) continue;
        if (!(gpu[base + 9] & kSlotOccupiedMarker)) continue;
        if (kind_word) *kind_word = gpu[base + 9] & kKindMask;
        return gpu[base + 8];
    }
    return 0;
}

int table_checks() {
    constexpr auto a = DescriptorHashKind::fnv1a, b = DescriptorHashKind::fnv1a_fmix32;
    for (const auto primary : {a, b}) {
        DescriptorTable table(16, primary);
        table.also_serve(primary);  // its own hash: nothing to add
        CHECK(table.serves(primary) && !table.serves(primary == a ? b : a));
        table.also_serve(primary == a ? b : a);
        CHECK(table.serves(a) && table.serves(b));

        // Random keys, and keys that differ only above bit 14 of dword 0: bare FNV-1a keeps them on one slot until
        // the table's mask reaches those bits, so inserts have to relocate and grow around both copies.
        std::mt19937 random(7);
        std::vector<DescriptorKey> keys;
        for (std::uint32_t i = 0; i < 2000; ++i) {
            DescriptorKey key{};
            for (auto& word : key) word = random();
            keys.push_back(key);
        }
        for (std::uint32_t i = 0; i < 64; ++i) keys.push_back(DescriptorKey{i << 14, 1, 2, 3, 4, 5, 6, 7});
        for (std::uint32_t i = 0; i < keys.size(); ++i) table.insert(keys[i], i + 1, i & kKindMask);
        CHECK(table.size() == 2 * keys.size());
        CHECK(table.insert_or_update(keys[5].data(), 6, 5) == DescriptorTable::InsertResult::unchanged);
        CHECK(table.insert_or_update(keys[5].data(), 7777, 5) == DescriptorTable::InsertResult::replaced);
        auto gpu = table.build_gpu_buffer();
        for (std::uint32_t i = 0; i < keys.size(); ++i) {
            const std::uint32_t want = i == 5 ? 7777 : i + 1;
            for (const auto kind : {a, b}) {
                std::uint32_t word = 0;
                CHECK(shader_probe(gpu, keys[i], kind, &word) == want);
                CHECK(word == (i & kKindMask));
            }
            CHECK(table.lookup(keys[i]) == want);
        }
        for (std::uint32_t i = 0; i < keys.size(); i += 2) CHECK(table.erase(keys[i]));
        CHECK(table.size() == keys.size() && !table.erase(keys[0]));
        gpu = table.build_gpu_buffer();
        for (std::uint32_t i = 0; i < keys.size(); ++i)
            for (const auto kind : {a, b})
                CHECK(shader_probe(gpu, keys[i], kind) == (i % 2 == 0 ? 0 : i == 5 ? 7777 : i + 1));
    }
    // A table that serves one hash places one copy, and a filled table cannot take a second hash.
    DescriptorTable one(16, a);
    const DescriptorKey key{1, 2, 3, 4, 5, 6, 7, 8};
    one.insert(key, 3);
    CHECK(one.size() == 1);
    bool refused = false;
    try {
        one.also_serve(b);
    } catch (const std::logic_error&) {
        refused = true;
    }
    CHECK(refused);
    return 0;
}

int scan_checks() {
    for (const bool tagged : {false, true}) {
        const auto bare = scan_descriptor_probe(probe_module(Shape::fnv1a, tagged));
        CHECK(bare.fnv1a && !bare.fnv1a_fmix32 && bare.tagged == tagged && !bare.unrecognised);
        const auto mixed = scan_descriptor_probe(probe_module(Shape::fmix32, tagged));
        CHECK(!mixed.fnv1a && mixed.fnv1a_fmix32 && mixed.tagged == tagged && !mixed.unrecognised);
    }
    const auto unknown = scan_descriptor_probe(probe_module(Shape::unknown_hash, false));
    CHECK(unknown.unrecognised && !unknown.probes());
    const auto mask = scan_descriptor_probe(probe_module(Shape::mask_only, false));
    CHECK(!mask.unrecognised && !mask.probes());
    // Another binding is not the descriptor table.
    const auto elsewhere = scan_descriptor_probe(probe_module(Shape::fnv1a, false, 0, 3));
    CHECK(!elsewhere.unrecognised && !elsewhere.probes());
    CHECK(!scan_descriptor_probe(probe_module(Shape::fnv1a, false, 1, 2)).probes());
    CHECK(!scan_descriptor_probe(std::vector<std::uint32_t>{1, 2, 3}).probes());
    auto cut = probe_module(Shape::fnv1a, false);
    CHECK(spirv_damage(cut).empty());
    cut.resize(cut.size() - 2);  // into the last access chain
    CHECK(scan_descriptor_probe(cut).unrecognised && !spirv_damage(cut).empty());
    // Damage on disk: a tail of other bytes, of zeros, or cut at an instruction boundary.
    auto tail = probe_module(Shape::fnv1a, false);
    tail.insert(tail.end(), {0xFFFFFFFFu, 0x12345678u});
    CHECK(!spirv_damage(tail).empty());
    tail = probe_module(Shape::fnv1a, false);
    tail.back() = 0;
    CHECK(!spirv_damage(tail).empty());
    tail = probe_module(Shape::fnv1a, false);
    tail.pop_back();
    CHECK(!spirv_damage(tail).empty());
    CHECK(spirv_damage(std::vector<std::uint32_t>{0x07230203u, 0, 0, 1, 0}).empty());

    constexpr auto a = DescriptorHashKind::fnv1a, b = DescriptorHashKind::fnv1a_fmix32;
    constexpr auto plain = DescriptorTableLayout::plain, tagged = DescriptorTableLayout::tagged;
    const DescriptorContract fnv_plain{true, false, plain}, fnv_tagged{true, false, tagged}, both{true, true, tagged};
    const auto code = [](Shape shape, bool t) { return scan_descriptor_probe(probe_module(shape, t)); };
    auto v = check_descriptor_contract(a, plain, code(Shape::fnv1a, false), fnv_plain);
    CHECK(v.refusal.empty() && v.mismatch.empty());
    // The silent failure this exists for: a module whose hash the table does not serve.
    CHECK(!check_descriptor_contract(b, plain, code(Shape::fmix32, false), fnv_plain).refusal.empty());
    // ... and the same when its index.json says otherwise: the code decides.
    CHECK(!check_descriptor_contract(a, plain, code(Shape::fmix32, false), fnv_plain).refusal.empty());
    v = check_descriptor_contract(a, plain, code(Shape::fmix32, false), both);
    CHECK(v.refusal.empty() && !v.mismatch.empty());
    CHECK(!check_descriptor_contract(a, tagged, code(Shape::fnv1a, true), fnv_plain).refusal.empty());
    CHECK(check_descriptor_contract(a, tagged, code(Shape::fnv1a, true), fnv_tagged).refusal.empty());
    CHECK(check_descriptor_contract(a, plain, code(Shape::fnv1a, false), fnv_tagged).refusal.empty());
    // A read the scan cannot follow falls back to the declaration.
    CHECK(check_descriptor_contract(a, plain, code(Shape::unknown_hash, false), fnv_plain).refusal.empty());
    CHECK(!check_descriptor_contract(b, plain, code(Shape::unknown_hash, false), fnv_plain).refusal.empty());
    // A module that reads no entry needs nothing of the table.
    CHECK(check_descriptor_contract(b, tagged, code(Shape::mask_only, false), fnv_plain).refusal.empty());
    return 0;
}

int library_checks() {
    const testfiles::ScratchDir scratch("shader_contract_test");
    const auto& dir = scratch.path();
    const auto write_module = [&](const char* name, const std::vector<std::uint32_t>& words) {
        std::ofstream out(dir / (std::string(name) + ".spv"), std::ios::binary);
        out.write(reinterpret_cast<const char*>(words.data()), std::streamsize(words.size() * 4));
    };
    write_module("bare", probe_module(Shape::fnv1a, false));
    write_module("mixed", probe_module(Shape::fmix32, false));
    write_module("mislabeled", probe_module(Shape::fmix32, false));
    write_module("future", probe_module(Shape::fnv1a, false));
    auto damaged = probe_module(Shape::fnv1a, false);
    damaged.back() = 0xFFFFFFFFu;
    write_module("damaged", damaged);
    write_module("sealed", probe_module(Shape::fnv1a, false));
    write_module("altered", probe_module(Shape::fnv1a, false));
    const auto good = probe_module(Shape::fnv1a, false);
    const std::string seal =
        sha256_hex(std::span(reinterpret_cast<const std::uint8_t*>(good.data()), good.size() * 4));
    auto other = good;
    other[2] ^= 1;  // the generator word: still a sound module, but not the one that was sealed
    write_module("altered", other);
    {
        std::ofstream index(dir / "index.json", std::ios::binary);
        index << R"({"bare": {"stage": "cs", "fssm_sha256": "01",
                              "translator": {"revision": "abc", "options": ["--mesh-compute"]}},
                     "mixed": {"stage": "cs", "fssm_sha256": "02", "descriptor_hash": "fnv1a_fmix32"},
                     "mislabeled": {"stage": "cs", "fssm_sha256": "03"},
                     "future": {"stage": "cs", "fssm_sha256": "04", "descriptor_hash": "xxh3"},
                     "damaged": {"stage": "cs", "fssm_sha256": "05"},
                     "sealed": {"stage": "cs", "fssm_sha256": "06", "spv_sha256": ")"
              << seal << R"("},
                     "altered": {"stage": "cs", "fssm_sha256": "07", "spv_sha256": ")"
              << seal << R"("}})";
    }
    ShaderLibrary library;
    std::string error;
    CHECK(library.load(dir, &error));
    CHECK(library.unknown_contracts() == 1);
    CHECK(library.descriptor_hash_census().fnv1a == 5 && library.descriptor_hash_census().fnv1a_fmix32 == 1);
    CHECK(library.translator_census().size() == 1 &&
          library.translator_census().begin()->first == "abc --mesh-compute");
    const auto read = [&](const char* key) { return library.spirv(*library.find("cs", key)).size(); };

    // A mixed library: its own table serves both hashes, so every known module is served, even the mislabeled one.
    CHECK(library.descriptor_contract().fnv1a && library.descriptor_contract().fnv1a_fmix32);
    CHECK(read("01") && read("02") && read("03"));
    CHECK(!read("04"));
    CHECK(library.refused_modules() == 1);
    // A damaged file, and one whose bytes are not the recorded ones, are refused whatever the table serves.
    CHECK(read("06") && !read("05") && !read("07"));
    CHECK(library.refused_modules() == 3);

    // A table narrowed to one hash (LEONIDA_DESCRIPTOR_HASH): modules that need the other are refused, each once.
    library.set_descriptor_contract({true, false, DescriptorTableLayout::plain});
    CHECK(read("01"));
    CHECK(!read("02") && !read("03") && !read("02"));
    CHECK(library.refused_modules() == 5);

    // Loading again forgets the narrowing and the reports.
    CHECK(library.load(dir, &error) && library.refused_modules() == 0 && read("02"));
    return 0;
}

int check_pack(const char* path) {
    ShaderLibrary library;
    std::string error;
    if (!library.load(path, &error)) {
        std::fprintf(stderr, "%s\n", error.c_str());
        return 2;
    }
    const DescriptorContract served = library.descriptor_contract();
    std::size_t modules = 0, missing = 0, none = 0, bare = 0, mixed = 0, tagged = 0, unrecognised = 0, refused = 0,
                mismatched = 0, shown = 0, damaged = 0, sealed = 0;
    for (const char* stage : {"cs", "vs", "ps", "ms", "gs"}) {
        for (const ShaderEntry* entry : library.stage_entries(stage)) {
            ++modules;
            std::ifstream file(library.spirv_file(*entry), std::ios::binary | std::ios::ate);
            const auto words = file ? read_spirv_words(file, file.tellg()) : std::vector<std::uint32_t>{};
            if (words.empty()) {
                ++missing;
                std::printf("  %s: %s\n", entry->name.c_str(),
                            file ? "its file is not SPIR-V (DAMAGED)" : "no .spv file");
                damaged += bool(file);
                continue;
            }
            if (entry->mesh_compute) {
                std::ifstream vs(std::filesystem::path(path) / (entry->name + ".mesh_vs.spv"),
                                 std::ios::binary | std::ios::ate);
                const auto vertex = vs ? read_spirv_words(vs, vs.tellg()) : std::vector<std::uint32_t>{};
                if (const std::string why = vs ? spirv_damage(vertex) : std::string(); !why.empty()) {
                    ++damaged;
                    std::printf("  %s.mesh_vs: DAMAGED: %s\n", entry->name.c_str(), why.c_str());
                }
            }
            sealed += !entry->spv_sha256.empty();
            if (const std::string why = ShaderLibrary::damage(*entry, words); !why.empty()) {
                ++damaged;
                std::printf("  %s: DAMAGED: %s\n", entry->name.c_str(), why.c_str());
                continue;
            }
            const DescriptorProbeScan scan = scan_descriptor_probe(words);
            ContractVerdict verdict;
            if (!entry->contract_error.empty())
                verdict.refusal = entry->contract_error;
            else
                verdict = check_descriptor_contract(entry->descriptor_hash, entry->descriptor_table, scan, served);
            none += !scan.probes() && !scan.unrecognised;
            bare += scan.fnv1a;
            mixed += scan.fnv1a_fmix32;
            tagged += scan.tagged;
            unrecognised += scan.unrecognised;
            refused += !verdict.refusal.empty();
            mismatched += !verdict.mismatch.empty();
            if ((!verdict.refusal.empty() || !verdict.mismatch.empty() || scan.unrecognised) && shown++ < 20)
                std::printf("  %s: %s%s%s\n", entry->name.c_str(), verdict.refusal.c_str(), verdict.mismatch.c_str(),
                            scan.unrecognised ? " (an entry read the scan cannot follow)" : "");
            if (modules % 2000 == 0) {
                std::printf("  ... %zu modules\n", modules);
                std::fflush(stdout);
            }
        }
    }
    std::printf("pack %s\n", path);
    std::printf("  table the runtime builds: %s%s%s, %s\n", served.fnv1a ? "fnv1a" : "",
                served.fnv1a && served.fnv1a_fmix32 ? " + " : "", served.fnv1a_fmix32 ? "fnv1a_fmix32" : "",
                descriptor_table_layout_name(served.layout));
    std::printf("  %zu modules (%zu missing): code probes fnv1a %zu, fnv1a_fmix32 %zu; reads the kind word %zu; "
                "no table read %zu; not followed %zu\n",
                modules, missing, bare, mixed, tagged, none, unrecognised);
    std::printf("  damaged files %zu (checksum recorded for %zu)\n", damaged, sealed);
    std::printf("  refused for the contract %zu, disagreeing with index.json %zu\n", refused, mismatched);
    std::size_t recorded = 0;
    for (const auto& [who, count] : library.translator_census()) {
        recorded += count;
        std::printf("  translator: %zu by %s\n", count, who.c_str());
    }
    std::printf("  translator recorded for %zu of %zu index entries\n", recorded, library.size());
    return damaged || refused || mismatched ? 1 : 0;
}

} // namespace

int main(int argc, char** argv) {
    if (argc == 3 && !std::strcmp(argv[1], "--pack")) return check_pack(argv[2]);
    if (const int line = scan_checks()) return line;
    if (const int line = table_checks()) return line;
    if (const int line = library_checks()) return line;
    std::puts("shader_contract_test passed");
    return 0;
}
