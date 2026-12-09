#pragma once

// The contract between one translated module and the runtime's descriptor table (descriptor_table.h): which hash the
// module probes set 0, binding 2 with, and whether it reads an entry's kind word. A module's index.json meta declares
// both, but a module that disagrees with the table is still valid SPIR-V: its lookups just miss and read fallback
// descriptors, with no error anywhere. So the runtime reads the contract from the module's own code
// (scan_descriptor_probe) and refuses a module its table cannot serve (check_descriptor_contract).

#include "descriptor_table.h"

#include <cstdint>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace leonida {

// Which descriptor-table entry layout a module reads (tools/rdna2spirv.py --descriptor-table). A tagged module also
// reads the kind word next to each index and uses it to tell which array an index belongs to; a plain one reads only
// the index. The runtime fills the kind word for a tagged table, which a plain module ignores.
enum class DescriptorTableLayout : std::uint8_t { plain = 0, tagged = 1 };

inline constexpr const char* descriptor_table_layout_name(DescriptorTableLayout layout) {
    return layout == DescriptorTableLayout::tagged ? "tagged" : "plain";
}

// What the device's one descriptor table serves.
struct DescriptorContract {
    bool fnv1a = true;           // keys are placed where an fnv1a probe finds them
    bool fnv1a_fmix32 = false;   // and where an fnv1a_fmix32 probe finds them
    DescriptorTableLayout layout = DescriptorTableLayout::plain;

    bool serves(DescriptorHashKind kind) const {
        return kind == DescriptorHashKind::fnv1a_fmix32 ? fnv1a_fmix32 : fnv1a;
    }
};

// What a module's code does with set 0, binding 2.
struct DescriptorProbeScan {
    bool fnv1a = false;          // an entry read at a slot computed from a bare FNV-1a hash
    bool fnv1a_fmix32 = false;   // ... from FNV-1a finalized with fmix32
    bool tagged = false;         // an entry's kind word (dword 9 of the entry) is read
    bool unrecognised = false;   // an entry read whose slot this scan cannot follow back to a hash

    bool probes() const { return fnv1a || fnv1a_fmix32; }
};

// Follows each entry read of the descriptor table back to the hash that chose its slot, in the shape
// tools/rdna2spirv.py desc_probe emits:
//     index = ((hash + k) & mask) * 10 + n                 n = 1..8 key, 9 index, 10 kind
//     fnv1a:        hash = (h ^ word) * 16777619
//     fnv1a_fmix32: hash = p ^ (p >> 16), p = x * 0xC2B2AE35
// Anything else reading an entry is reported as unrecognised, never guessed.
inline DescriptorProbeScan scan_descriptor_probe(std::span<const std::uint32_t> words) {
    constexpr std::uint32_t op_constant = 43, op_function = 54, op_access_chain = 65, op_in_bounds_access_chain = 66,
                            op_decorate = 71, op_iadd = 128, op_imul = 132, op_bitwise_xor = 198,
                            op_bitwise_and = 199;
    constexpr std::uint32_t decoration_binding = 33, decoration_descriptor_set = 34;
    constexpr std::uint32_t fnv_prime = 16777619u, fmix_last_multiplier = 0xC2B2AE35u;
    constexpr std::uint32_t entry_dwords = 10, kind_dword = 10;
    DescriptorProbeScan scan;
    if (words.size() < 5 || words[0] != 0x07230203u) return scan;

    // Pass 1, the annotations before the first function: which ids are decorated set 0 and binding 2.
    std::vector<std::uint32_t> set_zero, binding_two;
    for (std::size_t at = 5; at < words.size();) {
        const std::uint32_t count = words[at] >> 16, op = words[at] & 0xFFFFu;
        if (!count || count > words.size() - at || op == op_function) break;
        if (op == op_decorate && count == 4) {
            if (words[at + 2] == decoration_descriptor_set && words[at + 3] == 0) set_zero.push_back(words[at + 1]);
            if (words[at + 2] == decoration_binding && words[at + 3] == 2) binding_two.push_back(words[at + 1]);
        }
        at += count;
    }
    if (set_zero.empty() || binding_two.empty()) return scan;
    const std::uint32_t bound = words[3];
    if (!bound || bound > (1u << 26) || words.size() > 0xFFFFFFFFu) {
        scan.unrecognised = true;
        return scan;
    }
    std::vector<std::uint8_t> marks(bound, 0);
    for (const std::uint32_t id : set_zero)
        if (id < bound) marks[id] = 1;
    bool any = false;
    for (const std::uint32_t id : binding_two)
        if (id < bound && marks[id] == 1) marks[id] = 2, any = true;
    if (!any) return scan;

    // Pass 2: remember where the few opcodes the walk needs define their ids, and walk each entry read as it comes
    // (a definition precedes its uses in the binary).
    std::vector<std::uint32_t> defined(bound, 0);  // word offset of the defining instruction, 0 for none
    const auto instruction = [&](std::uint32_t id, std::uint32_t op, std::uint32_t count) -> const std::uint32_t* {
        if (id >= bound || !defined[id]) return nullptr;
        const std::uint32_t* in = words.data() + defined[id];
        return (in[0] & 0xFFFFu) == op && (in[0] >> 16) == count ? in : nullptr;
    };
    const auto constant = [&](std::uint32_t id, std::uint32_t value) {
        const std::uint32_t* in = instruction(id, op_constant, 4);
        return in && in[3] == value;
    };
    // `id` = x <op> constant(value), in either order: x, else 0.
    const auto with_constant = [&](std::uint32_t id, std::uint32_t op, std::uint32_t value) -> std::uint32_t {
        const std::uint32_t* in = instruction(id, op, 5);
        if (!in) return 0;
        if (constant(in[4], value)) return in[3];
        if (constant(in[3], value)) return in[4];
        return 0;
    };
    const auto classify = [&](std::uint32_t hash) {
        if (with_constant(hash, op_imul, fnv_prime)) {
            scan.fnv1a = true;
            return true;
        }
        if (const std::uint32_t* x = instruction(hash, op_bitwise_xor, 5))
            for (int side = 3; side <= 4; ++side)
                if (with_constant(x[side], op_imul, fmix_last_multiplier)) {
                    scan.fnv1a_fmix32 = true;
                    return true;
                }
        return false;
    };
    const auto walk = [&](std::uint32_t index) {
        if (instruction(index, op_constant, 4)) return;  // the mask in word 0
        const std::uint32_t* add = instruction(index, op_iadd, 5);
        if (add) {
            for (int side = 3; side <= 4; ++side) {
                const std::uint32_t base = add[side], offset = add[7 - side];
                const std::uint32_t slot = with_constant(base, op_imul, entry_dwords);
                const std::uint32_t* masked = slot ? instruction(slot, op_bitwise_and, 5) : nullptr;
                const std::uint32_t* number = instruction(offset, op_constant, 4);
                if (!masked || !number) continue;
                for (int part = 3; part <= 4; ++part) {
                    const std::uint32_t* probe = instruction(masked[part], op_iadd, 5);
                    if (!probe || (!classify(probe[3]) && !classify(probe[4]))) continue;
                    if (number[3] == kind_dword) scan.tagged = true;
                    return;
                }
            }
        }
        scan.unrecognised = true;
    };
    for (std::size_t at = 5; at < words.size();) {
        const std::uint32_t count = words[at] >> 16, op = words[at] & 0xFFFFu;
        if (!count || count > words.size() - at) {
            scan.unrecognised = true;
            break;
        }
        if ((op == op_constant && count == 4) ||
            ((op == op_iadd || op == op_imul || op == op_bitwise_xor || op == op_bitwise_and) && count == 5)) {
            if (words[at + 2] < bound) defined[words[at + 2]] = std::uint32_t(at);
        } else if ((op == op_access_chain || op == op_in_bounds_access_chain) && count >= 6) {
            if (words[at + 3] < bound && marks[words[at + 3]] == 2) walk(words[at + 5]);
        }
        at += count;
    }
    return scan;
}

// Why `words` cannot be the module a translator wrote, or "" when its instruction stream holds together: every word
// count is non-zero and stays inside the file, and a module with a function ends at an OpFunctionEnd. Not validation
// (spirv-val does that); it catches a file damaged on disk, which still carries the SPIR-V magic number and would
// otherwise reach the driver.
inline std::string spirv_damage(std::span<const std::uint32_t> words) {
    constexpr std::uint32_t op_function = 54, op_function_end = 56;
    if (words.size() < 5 || words[0] != 0x07230203u) return "no SPIR-V header";
    bool functions = false;
    std::uint32_t last = 0;
    for (std::size_t at = 5; at < words.size();) {
        const std::uint32_t count = words[at] >> 16;
        last = words[at] & 0xFFFFu;
        if (!count || count > words.size() - at)
            return "the instruction stream breaks at byte " + std::to_string(at * 4) + " of " +
                   std::to_string(words.size() * 4);
        functions |= last == op_function;
        at += count;
    }
    if (functions && last != op_function_end) return "it ends inside a function";
    return {};
}

struct ContractVerdict {
    std::string refusal;    // why the table cannot serve the module; empty when it can
    std::string mismatch;   // how the module's code differs from what its index.json declares; empty when it does not
};

// Whether a table serving `served` serves a module. The code decides when the scan could read it; index.json's
// declaration only stands in for a read the scan could not follow.
inline ContractVerdict check_descriptor_contract(DescriptorHashKind declared_hash,
                                                 DescriptorTableLayout declared_table,
                                                 const DescriptorProbeScan& scan, const DescriptorContract& served) {
    ContractVerdict verdict;
    const auto refuse = [&](std::string why) {
        if (verdict.refusal.empty()) verdict.refusal = std::move(why);
    };
    const auto need_hash = [&](DescriptorHashKind kind, const char* who) {
        if (!served.serves(kind))
            refuse(std::string(who) + " probes the descriptor table with " + descriptor_hash_kind_name(kind) +
                   ", which this device's table does not serve");
    };
    const auto need_tagged = [&](const char* who) {
        if (served.layout != DescriptorTableLayout::tagged)
            refuse(std::string(who) + " reads the descriptor table's kind word, which a plain table leaves empty");
    };
    if (scan.fnv1a) need_hash(DescriptorHashKind::fnv1a, "its code");
    if (scan.fnv1a_fmix32) need_hash(DescriptorHashKind::fnv1a_fmix32, "its code");
    if (scan.tagged) need_tagged("its code");
    if (scan.unrecognised) {
        need_hash(declared_hash, "its index.json says it");
        if (declared_table == DescriptorTableLayout::tagged) need_tagged("its index.json says it");
    } else if (scan.probes()) {
        const DescriptorHashKind other = declared_hash == DescriptorHashKind::fnv1a ? DescriptorHashKind::fnv1a_fmix32
                                                                                    : DescriptorHashKind::fnv1a;
        const bool other_used = other == DescriptorHashKind::fnv1a ? scan.fnv1a : scan.fnv1a_fmix32;
        if (other_used)
            verdict.mismatch = std::string("index.json declares ") + descriptor_hash_kind_name(declared_hash) +
                               ", the code probes with " + descriptor_hash_kind_name(other);
        else if (scan.tagged != (declared_table == DescriptorTableLayout::tagged))
            verdict.mismatch = std::string("index.json declares a ") + descriptor_table_layout_name(declared_table) +
                               " table, the code reads a " +
                               descriptor_table_layout_name(scan.tagged ? DescriptorTableLayout::tagged
                                                                        : DescriptorTableLayout::plain) +
                               " one";
    }
    return verdict;
}

} // namespace leonida
