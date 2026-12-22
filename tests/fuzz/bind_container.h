#pragma once

// WP-71 (R-41): the input of the `bind` fuzz target, one planner input in one file:
//
//   offset  size  field
//   0       8     magic "CMLBND02"
//   8       4     flags (bit 0: PlanInput::prove_inlined_owners; bit 1: plan with trace logging into a discarding sink)
//   12      4     PDB size      P
//   16      4     object size   O
//   20      4     image size    I (0: no old image; the narrowing proofs then have nothing to compare)
//   24      4     compiland name size N
//   28      4     label size    L
//   32      P     the old module's PDB
//   32+P    O     the patch object (COFF)
//   ...     I     the old image (PE, as stored on disk)
//   ...     N     the compiland's object name, as PlanInput::compiland takes it ("<case>.old.obj")
//   ...     L     a label "<set>/<case>" ("wp64/fx_ksame_11", "found/f71_2"): the replay counts planned inputs per set by it
//
// All sizes little-endian. gen_bind_seeds.cpp writes one container per triple of tests/unit/bind/wp*/ (the old image, its
// PDB and the patch object the unit tests plan); the structure-aware mutator (bind_mutator.h) keeps the layout and every
// part's size, so a mutated input is a container again (with the label of the seed it came from).

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>
#include <vector>

namespace cml::fuzz::bind {

inline constexpr char kMagic[8] = {'C', 'M', 'L', 'B', 'N', 'D', '0', '2'};
inline constexpr std::size_t kHeaderSize = 32;
inline constexpr std::uint32_t kFlagProveOwners = 1u << 0;
inline constexpr std::uint32_t kFlagTrace = 1u << 1;

inline std::uint32_t get_u32(const std::uint8_t* p) {
    return static_cast<std::uint32_t>(p[0]) | (static_cast<std::uint32_t>(p[1]) << 8) | (static_cast<std::uint32_t>(p[2]) << 16) |
           (static_cast<std::uint32_t>(p[3]) << 24);
}
inline void put_u32(std::uint8_t* p, std::uint32_t v) {
    p[0] = static_cast<std::uint8_t>(v);
    p[1] = static_cast<std::uint8_t>(v >> 8);
    p[2] = static_cast<std::uint8_t>(v >> 16);
    p[3] = static_cast<std::uint8_t>(v >> 24);
}

// Offsets of the parts inside one container (views into the caller's bytes).
struct Layout {
    std::uint32_t flags = 0;
    std::size_t pdb = 0, pdb_size = 0;
    std::size_t obj = 0, obj_size = 0;
    std::size_t exe = 0, exe_size = 0;
    std::size_t name = 0, name_size = 0;
    std::size_t label = 0, label_size = 0;
};

inline bool parse_layout(const std::uint8_t* data, std::size_t size, Layout* out) {
    if (data == nullptr || size < kHeaderSize || std::memcmp(data, kMagic, sizeof(kMagic)) != 0) {
        return false;
    }
    Layout l;
    l.flags = get_u32(data + 8);
    l.pdb_size = get_u32(data + 12);
    l.obj_size = get_u32(data + 16);
    l.exe_size = get_u32(data + 20);
    l.name_size = get_u32(data + 24);
    l.label_size = get_u32(data + 28);
    // In 64-bit arithmetic: five 32-bit sizes cannot overflow it.
    const std::uint64_t total = static_cast<std::uint64_t>(kHeaderSize) + l.pdb_size + l.obj_size + l.exe_size + l.name_size + l.label_size;
    if (total != size) {
        return false;
    }
    l.pdb = kHeaderSize;
    l.obj = l.pdb + l.pdb_size;
    l.exe = l.obj + l.obj_size;
    l.name = l.exe + l.exe_size;
    l.label = l.name + l.name_size;
    *out = l;
    return true;
}

inline void append_text(std::vector<std::uint8_t>& out, std::string_view text) {
    for (const char c : text) {
        out.push_back(static_cast<std::uint8_t>(c));
    }
}

inline std::vector<std::uint8_t> make_container(std::uint32_t flags, const std::vector<std::uint8_t>& pdb, const std::vector<std::uint8_t>& obj,
                                                const std::vector<std::uint8_t>& exe, std::string_view compiland, std::string_view label) {
    std::vector<std::uint8_t> out(kHeaderSize);
    std::memcpy(out.data(), kMagic, sizeof(kMagic));
    put_u32(out.data() + 8, flags);
    put_u32(out.data() + 12, static_cast<std::uint32_t>(pdb.size()));
    put_u32(out.data() + 16, static_cast<std::uint32_t>(obj.size()));
    put_u32(out.data() + 20, static_cast<std::uint32_t>(exe.size()));
    put_u32(out.data() + 24, static_cast<std::uint32_t>(compiland.size()));
    put_u32(out.data() + 28, static_cast<std::uint32_t>(label.size()));
    out.insert(out.end(), pdb.begin(), pdb.end());
    out.insert(out.end(), obj.begin(), obj.end());
    out.insert(out.end(), exe.begin(), exe.end());
    append_text(out, compiland);
    append_text(out, label);
    return out;
}

}  // namespace cml::fuzz::bind
