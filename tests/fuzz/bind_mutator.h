#pragma once

// WP-71 (R-41): the structure-aware mutator of the `bind` fuzz target (LLVMFuzzerCustomMutator in fuzz_bind.cpp).
//
// A planner input is a container (bind_container.h) of the old module's PDB, the patch object and the old image. Mutating
// such an input byte by byte almost always breaks the MSF directory or the COFF headers, and the readers refuse it before
// the planner sees anything. This mutator changes what the planner reads and keeps everything around it intact; every
// part keeps its size (so the container stays valid and within libFuzzer's max_len):
//
//   PDB      the CodeView records of the module symbol streams (the compiland's procedures, statics, blocks and inline
//            sites), of the global symbol record stream (publics, globals, references) and of the TPI / IPI streams (the
//            types and the ids of functions and inlinees). The streams are found through the MSF directory and the DBI
//            stream's module list and written back block by block. Operations on one record: swap it with another of the
//            same length, overwrite it with another (a duplicate), change its kind within its family (a local static becomes
//            a global one, a procedure an *_ID one, an S_END an S_INLINESITE_END) or to S_SKIP, copy a 16- or 32-bit field
//            from another record of the same kind (an offset: two records at one address; a type, a parent, an end), add a
//            small delta to a field, and edit a name: a character, a digit (lambda_1 -> lambda_2, `?1??` -> `?2??`), the
//            name of another record of the same kind, or a cut.
//   object   the COFF symbol table (swap or copy the names of two symbols, a character of a long name in the string table,
//            the value, the section number, the storage class, the type), the relocations (the symbol a relocation
//            names, its type, its offset) and the CodeView records of every `.debug$S` section (the same record operations
//            as in the PDB: the patch's procedures, statics and inline sites).
//   any      a few bytes of one part, by the byte-level mutator the caller gives (libFuzzer's LLVMFuzzerMutate).
//   flags    PlanInput::prove_inlined_owners and the trace-logging bit.
//
// The mutator never reads or writes outside the input: every structure is bounds-checked, and a structure it cannot walk is
// simply not mutated at that level.

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <iterator>
#include <string>
#include <string_view>
#include <vector>

#include "bind_container.h"

namespace cml::fuzz::bind {

// splitmix64: a small deterministic generator (libFuzzer passes the seed).
class Rng {
public:
    explicit Rng(std::uint64_t seed) : state_(seed) {}
    std::uint64_t next() {
        std::uint64_t z = (state_ += 0x9E3779B97F4A7C15ull);
        z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
        z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
        return z ^ (z >> 31);
    }
    // Uniform in [0, n); 0 for n == 0.
    std::size_t below(std::size_t n) { return n == 0 ? 0 : static_cast<std::size_t>(next() % n); }
    bool chance(unsigned one_in) { return below(one_in) == 0; }

private:
    std::uint64_t state_;
};

inline std::uint16_t get_u16(const std::uint8_t* p) { return static_cast<std::uint16_t>(p[0] | (p[1] << 8)); }
inline void put_u16(std::uint8_t* p, std::uint16_t v) {
    p[0] = static_cast<std::uint8_t>(v);
    p[1] = static_cast<std::uint8_t>(v >> 8);
}

// ---- CodeView records ----------------------------------------------------------------------------------------------

struct Rec {
    std::size_t off = 0;   // of the 2-byte length
    std::size_t size = 0;  // the whole record: 2 + length
    std::uint16_t kind = 0;
};

// The records of [begin, end) of `bytes` (each: u16 length, u16 kind, length - 2 bytes of body). Stops at the first record
// that does not fit.
inline std::vector<Rec> list_records(const std::uint8_t* bytes, std::size_t begin, std::size_t end) {
    std::vector<Rec> out;
    std::size_t p = begin;
    while (p + 4 <= end) {
        const std::size_t len = get_u16(bytes + p);
        if (len < 2 || p + 2 + len > end) {
            break;
        }
        out.push_back(Rec{p, 2 + len, get_u16(bytes + p + 2)});
        p += 2 + len;
    }
    return out;
}

// Symbol kinds by family: a kind is changed to another of its family (S_SKIP stands for "not there").
inline constexpr std::uint16_t kDataKinds[] = {0x110C, 0x110D, 0x1112, 0x1113};  // S_LDATA32 S_GDATA32 S_LTHREAD32 S_GTHREAD32
inline constexpr std::uint16_t kProcKinds[] = {0x110F, 0x1110, 0x1146, 0x1147};  // S_LPROC32 S_GPROC32 S_LPROC32_ID S_GPROC32_ID
inline constexpr std::uint16_t kEndKinds[] = {0x0006, 0x114E, 0x114F};           // S_END S_INLINESITE_END S_PROC_ID_END
inline constexpr std::uint16_t kScopeKinds[] = {0x1103, 0x114D, 0x115D};         // S_BLOCK32 S_INLINESITE S_INLINESITE2
inline constexpr std::uint16_t kRefKinds[] = {0x110E, 0x1125, 0x1127, 0x1108};   // S_PUB32 S_PROCREF S_LPROCREF S_UDT
inline constexpr std::uint16_t kSkip = 0x0007;                                  // S_SKIP

template <std::size_t N>
bool in_family(const std::uint16_t (&family)[N], std::uint16_t kind) {
    return std::find(std::begin(family), std::end(family), kind) != std::end(family);
}

template <std::size_t N>
std::uint16_t pick(Rng& rng, const std::uint16_t (&family)[N]) {
    return family[rng.below(N)];
}

inline std::uint16_t other_kind(Rng& rng, std::uint16_t kind) {
    if (rng.chance(10)) {
        return kSkip;
    }
    if (in_family(kDataKinds, kind)) return pick(rng, kDataKinds);
    if (in_family(kProcKinds, kind)) return pick(rng, kProcKinds);
    if (in_family(kEndKinds, kind)) return pick(rng, kEndKinds);
    if (in_family(kScopeKinds, kind)) return pick(rng, kScopeKinds);
    if (in_family(kRefKinds, kind)) return pick(rng, kRefKinds);
    switch (rng.below(5)) {
        case 0: return pick(rng, kDataKinds);
        case 1: return pick(rng, kProcKinds);
        case 2: return pick(rng, kEndKinds);
        case 3: return pick(rng, kScopeKinds);
        default: return pick(rng, kRefKinds);
    }
}

// Runs of at least two printable characters inside a record's body: the names it carries.
struct Run {
    std::size_t begin = 0;
    std::size_t end = 0;  // exclusive; the byte at `end` (if inside the record) is the terminator or padding
};
inline std::vector<Run> name_runs(const std::uint8_t* bytes, const Rec& r) {
    std::vector<Run> out;
    std::size_t p = r.off + 4;
    const std::size_t end = r.off + r.size;
    while (p < end) {
        if (bytes[p] < 0x21 || bytes[p] > 0x7E) {
            ++p;
            continue;
        }
        std::size_t q = p;
        while (q < end && bytes[q] >= 0x21 && bytes[q] <= 0x7E) {
            ++q;
        }
        if (q - p >= 2) {
            out.push_back(Run{p, q});
        }
        p = q;
    }
    return out;
}

inline constexpr char kNameChars[] = "abfgx_0123456789?@<>:$ANS";

// One mutation of one of `records` in `bytes`. False when nothing could be changed.
inline bool mutate_records(std::uint8_t* bytes, const std::vector<Rec>& records, Rng& rng) {
    if (records.empty()) {
        return false;
    }
    // Prefer the records the planner reads (data, procedures, scopes, ends) over the rest.
    std::vector<std::size_t> hot;
    for (std::size_t i = 0; i < records.size(); ++i) {
        const std::uint16_t k = records[i].kind;
        if (in_family(kDataKinds, k) || in_family(kProcKinds, k) || in_family(kScopeKinds, k) || in_family(kEndKinds, k) ||
            in_family(kRefKinds, k)) {
            hot.push_back(i);
        }
    }
    const std::size_t ai = !hot.empty() && !rng.chance(5) ? hot[rng.below(hot.size())] : rng.below(records.size());
    const Rec& a = records[ai];
    // A peer: another record of the same kind (or of the same size, for the swaps).
    const auto peer = [&](bool same_size) -> const Rec* {
        std::vector<std::size_t> cands;
        for (std::size_t i = 0; i < records.size(); ++i) {
            if (i != ai && (same_size ? records[i].size == a.size : records[i].kind == a.kind)) {
                cands.push_back(i);
            }
        }
        return cands.empty() ? nullptr : &records[cands[rng.below(cands.size())]];
    };
    const std::size_t body = a.size - 4;
    switch (rng.below(8)) {
        case 0: {  // swap with a record of the same size (statics and procedures change places)
            const Rec* b = peer(true);
            if (b == nullptr) return false;
            for (std::size_t k = 2; k < a.size; ++k) std::swap(bytes[a.off + k], bytes[b->off + k]);
            return true;
        }
        case 1: {  // a duplicate of a record of the same size
            const Rec* b = peer(true);
            if (b == nullptr) return false;
            std::memmove(bytes + a.off + 2, bytes + b->off + 2, a.size - 2);
            return true;
        }
        case 2:  // another kind of the family
            put_u16(bytes + a.off + 2, other_kind(rng, a.kind));
            return true;
        case 3: {  // a field of another record of the same kind
            const Rec* b = peer(false);
            if (b == nullptr || body < 2) return false;
            const std::size_t limit = std::min(body, b->size - 4);
            const std::size_t width = limit >= 4 && rng.chance(2) ? 4 : 2;
            if (limit < width) return false;
            const std::size_t f = (rng.below(limit - width + 1)) & ~static_cast<std::size_t>(1);
            std::memmove(bytes + a.off + 4 + f, bytes + b->off + 4 + f, width);
            return true;
        }
        case 4: {  // a small delta on a field
            if (body < 4) return false;
            const std::size_t f = rng.below(body - 3) & ~static_cast<std::size_t>(1);
            static constexpr std::int32_t kDeltas[] = {1, -1, 2, -2, 4, -4, 8, 16, -16, 0x10, 0x100, -0x100};
            const std::uint32_t v = get_u32(bytes + a.off + 4 + f) + static_cast<std::uint32_t>(kDeltas[rng.below(std::size(kDeltas))]);
            put_u32(bytes + a.off + 4 + f, v);
            return true;
        }
        default: {  // names
            const std::vector<Run> runs = name_runs(bytes, a);
            if (runs.empty()) return false;
            const Run& run = runs[rng.below(runs.size())];
            const std::size_t len = run.end - run.begin;
            switch (rng.below(4)) {
                case 0: {  // a digit up or down, else a character
                    std::vector<std::size_t> digits;
                    for (std::size_t k = run.begin; k < run.end; ++k) {
                        if (bytes[k] >= '0' && bytes[k] <= '9') digits.push_back(k);
                    }
                    if (!digits.empty()) {
                        std::uint8_t& d = bytes[digits[rng.below(digits.size())]];
                        d = static_cast<std::uint8_t>(d == '9' ? '0' : d + 1);
                        return true;
                    }
                    [[fallthrough]];
                }
                case 1:
                    bytes[run.begin + rng.below(len)] = static_cast<std::uint8_t>(kNameChars[rng.below(sizeof(kNameChars) - 1)]);
                    return true;
                case 2: {  // the name of a record of the same kind, cut to fit and NUL-padded
                    const Rec* b = peer(false);
                    if (b == nullptr) return false;
                    const std::vector<Run> theirs = name_runs(bytes, *b);
                    if (theirs.empty()) return false;
                    const Run& t = theirs[rng.below(theirs.size())];
                    // The room of this name: up to the end of the record (its terminator and padding included), keeping one NUL.
                    const std::size_t room = a.off + a.size - run.begin;
                    if (room < 2) return false;
                    const std::size_t n = std::min(t.end - t.begin, room - 1);
                    std::vector<std::uint8_t> copy(bytes + t.begin, bytes + t.begin + n);
                    std::memcpy(bytes + run.begin, copy.data(), n);
                    const std::size_t clear_end = std::min(room, std::max(len, n) + 1);  // the old name and its terminator
                    std::memset(bytes + run.begin + n, 0, clear_end - n);
                    return true;
                }
                default:  // a cut
                    bytes[run.begin + 1 + rng.below(len - 1)] = 0;
                    return true;
            }
        }
    }
}

// ---- MSF (the PDB container) -----------------------------------------------------------------------------------------

struct Msf {
    std::uint32_t block_size = 0;
    std::vector<std::uint32_t> sizes;
    std::vector<std::vector<std::uint32_t>> blocks;
};

inline bool parse_msf(const std::uint8_t* p, std::size_t n, Msf* out) {
    static constexpr char kSig[] = "Microsoft C/C++ MSF 7.00\r\n\x1a" "DS\0\0";
    if (n < 56 || std::memcmp(p, kSig, 32) != 0) {
        return false;
    }
    Msf m;
    m.block_size = get_u32(p + 32);
    const std::uint32_t dir_bytes = get_u32(p + 44);
    const std::uint32_t map_block = get_u32(p + 52);
    const std::uint32_t bs = m.block_size;
    if (bs < 512 || bs > 65536 || (bs & (bs - 1)) != 0 || dir_bytes < 4 || dir_bytes > n) {
        return false;
    }
    const auto block_ok = [&](std::uint64_t b) { return (b + 1) * bs <= n; };
    const std::size_t dir_blocks = (dir_bytes + bs - 1) / bs;
    if (!block_ok(map_block) || dir_blocks * 4 > bs) {
        return false;
    }
    std::vector<std::uint8_t> dir;
    dir.reserve(dir_blocks * bs);
    for (std::size_t i = 0; i < dir_blocks; ++i) {
        const std::uint32_t b = get_u32(p + static_cast<std::size_t>(map_block) * bs + 4 * i);
        if (!block_ok(b)) {
            return false;
        }
        dir.insert(dir.end(), p + static_cast<std::size_t>(b) * bs, p + static_cast<std::size_t>(b + 1) * bs);
    }
    dir.resize(dir_bytes);
    const std::uint32_t streams = get_u32(dir.data());
    if (streams > (dir_bytes - 4) / 4) {
        return false;
    }
    std::size_t at = 4 + 4 * static_cast<std::size_t>(streams);
    for (std::uint32_t s = 0; s < streams; ++s) {
        std::uint32_t size = get_u32(dir.data() + 4 + 4 * s);
        if (size == 0xFFFFFFFFu) {
            size = 0;
        }
        const std::size_t count = (static_cast<std::size_t>(size) + bs - 1) / bs;
        if (at + 4 * count > dir.size()) {
            return false;
        }
        std::vector<std::uint32_t> list(count);
        for (std::size_t k = 0; k < count; ++k) {
            list[k] = get_u32(dir.data() + at + 4 * k);
            if (!block_ok(list[k])) {
                return false;
            }
        }
        at += 4 * count;
        m.sizes.push_back(size);
        m.blocks.push_back(std::move(list));
    }
    *out = std::move(m);
    return true;
}

inline std::vector<std::uint8_t> read_stream(const std::uint8_t* p, const Msf& m, std::size_t s) {
    std::vector<std::uint8_t> out;
    out.reserve(m.sizes[s]);
    for (const std::uint32_t b : m.blocks[s]) {
        const std::size_t want = std::min<std::size_t>(m.block_size, m.sizes[s] - out.size());
        out.insert(out.end(), p + static_cast<std::size_t>(b) * m.block_size, p + static_cast<std::size_t>(b) * m.block_size + want);
    }
    return out;
}

inline void write_stream(std::uint8_t* p, const Msf& m, std::size_t s, const std::vector<std::uint8_t>& bytes) {
    std::size_t done = 0;
    for (const std::uint32_t b : m.blocks[s]) {
        const std::size_t n = std::min<std::size_t>(m.block_size, bytes.size() - done);
        std::memcpy(p + static_cast<std::size_t>(b) * m.block_size, bytes.data() + done, n);
        done += n;
    }
}

// A stream of CodeView records and where its records lie.
struct RecordStream {
    std::size_t stream = 0;
    std::size_t begin = 0;
    std::size_t end = 0;
};

// The module symbol streams (DBI module list), the global symbol records, TPI and IPI.
inline std::vector<RecordStream> record_streams(const std::uint8_t* p, const Msf& m) {
    std::vector<RecordStream> out;
    if (m.sizes.size() > 3) {
        const std::vector<std::uint8_t> dbi = read_stream(p, m, 3);
        if (dbi.size() >= 64 && get_u32(dbi.data()) == 0xFFFFFFFFu) {
            const std::uint16_t symrec = get_u16(dbi.data() + 20);
            const std::uint32_t modinfo = get_u32(dbi.data() + 24);
            if (symrec < m.sizes.size()) {
                out.push_back(RecordStream{symrec, 0, m.sizes[symrec]});
            }
            std::size_t at = 64;
            const std::size_t end = std::min<std::size_t>(dbi.size(), 64 + static_cast<std::size_t>(modinfo));
            while (at + 64 <= end) {
                const std::uint16_t stream = get_u16(dbi.data() + at + 34);
                const std::uint32_t sym_bytes = get_u32(dbi.data() + at + 36);
                std::size_t q = at + 64;
                for (int names = 0; names < 2; ++names) {  // module name, object name
                    while (q < end && dbi[q] != 0) ++q;
                    ++q;
                }
                at = (q + 3) & ~static_cast<std::size_t>(3);
                if (stream != 0xFFFF && stream < m.sizes.size() && sym_bytes >= 4) {
                    out.push_back(RecordStream{stream, 4, std::min<std::size_t>(sym_bytes, m.sizes[stream])});
                }
            }
        }
    }
    for (const std::size_t s : {std::size_t(2), std::size_t(4)}) {  // TPI, IPI
        if (s < m.sizes.size() && m.sizes[s] >= 56) {
            const std::vector<std::uint8_t> head = read_stream(p, m, s);
            const std::uint32_t header = get_u32(head.data() + 4);
            const std::uint32_t bytes = get_u32(head.data() + 16);
            if (header >= 56 && header <= head.size() && bytes <= head.size() - header) {
                out.push_back(RecordStream{s, header, static_cast<std::size_t>(header) + bytes});
            }
        }
    }
    return out;
}

// The object names of the DBI module list (what PdbIndex::compilands_by_object_name matches), in module order; empty when the
// PDB cannot be walked. gen_bind_seeds.cpp checks with it that a seed's compiland is in its PDB.
inline std::vector<std::string> module_object_names(const std::uint8_t* p, std::size_t n) {
    std::vector<std::string> out;
    Msf m;
    if (!parse_msf(p, n, &m) || m.sizes.size() <= 3) {
        return out;
    }
    const std::vector<std::uint8_t> dbi = read_stream(p, m, 3);
    if (dbi.size() < 64 || get_u32(dbi.data()) != 0xFFFFFFFFu) {
        return out;
    }
    const std::size_t end = std::min<std::size_t>(dbi.size(), 64 + static_cast<std::size_t>(get_u32(dbi.data() + 24)));
    std::size_t at = 64;
    while (at + 64 <= end) {
        std::size_t q = at + 64;
        while (q < end && dbi[q] != 0) ++q;  // module name
        ++q;
        const std::size_t obj = q;
        while (q < end && dbi[q] != 0) ++q;  // object name
        if (obj < end) {
            std::string name;
            for (std::size_t k = obj; k < q; ++k) name.push_back(static_cast<char>(dbi[k]));
            out.push_back(std::move(name));
        }
        at = (q + 1 + 3) & ~static_cast<std::size_t>(3);
    }
    return out;
}

inline bool mutate_pdb(std::uint8_t* p, std::size_t n, Rng& rng) {
    Msf m;
    if (!parse_msf(p, n, &m)) {
        return false;
    }
    const std::vector<RecordStream> streams = record_streams(p, m);
    if (streams.empty()) {
        return false;
    }
    // Module streams first (index >= 1 after the global records): they hold the compiland's statics.
    std::vector<std::size_t> modules;
    for (std::size_t i = 0; i < streams.size(); ++i) {
        if (streams[i].begin == 4) modules.push_back(i);
    }
    const RecordStream& rs = !modules.empty() && rng.below(3) != 0 ? streams[modules[rng.below(modules.size())]] : streams[rng.below(streams.size())];
    std::vector<std::uint8_t> bytes = read_stream(p, m, rs.stream);
    const std::vector<Rec> records = list_records(bytes.data(), rs.begin, std::min(rs.end, bytes.size()));
    if (!mutate_records(bytes.data(), records, rng)) {
        return false;
    }
    write_stream(p, m, rs.stream, bytes);
    return true;
}

// ---- COFF ------------------------------------------------------------------------------------------------------------

struct Coff {
    std::size_t sections = 0, section_count = 0;
    std::size_t symbols = 0, symbol_count = 0;
    std::size_t strings = 0;  // offset of the string table (its u32 size)
    std::vector<std::size_t> primary;  // indices of the primary symbols (not aux records)
};

inline bool parse_coff(const std::uint8_t* p, std::size_t n, Coff* out) {
    if (n < 20 || (get_u16(p) == 0 && get_u16(p + 2) == 0xFFFF)) {
        return false;  // bigobj and anonymous objects are not walked here
    }
    Coff c;
    c.section_count = get_u16(p + 2);
    c.symbols = get_u32(p + 8);
    c.symbol_count = get_u32(p + 12);
    c.sections = 20 + static_cast<std::size_t>(get_u16(p + 16));
    if (c.sections + 40 * c.section_count > n || c.symbols > n || c.symbol_count > (n - c.symbols) / 18) {
        return false;
    }
    c.strings = c.symbols + 18 * c.symbol_count;
    for (std::size_t i = 0; i < c.symbol_count;) {
        c.primary.push_back(i);
        i += 1 + p[c.symbols + 18 * i + 17];
    }
    *out = std::move(c);
    return true;
}

inline bool mutate_coff(std::uint8_t* p, std::size_t n, Rng& rng) {
    Coff c;
    if (!parse_coff(p, n, &c) || c.primary.empty()) {
        return false;
    }
    const auto sym = [&](std::size_t index) { return p + c.symbols + 18 * index; };
    const std::size_t a = c.primary[rng.below(c.primary.size())];
    const std::size_t b = c.primary[rng.below(c.primary.size())];
    switch (rng.below(10)) {
        case 0:  // swap two names
            for (std::size_t k = 0; k < 8; ++k) std::swap(sym(a)[k], sym(b)[k]);
            return a != b;
        case 1:  // the name of another symbol
            std::memmove(sym(a), sym(b), 8);
            return a != b;
        case 2: {  // a character of a long name
            if (get_u32(sym(a)) != 0) return false;
            const std::size_t at = c.strings + get_u32(sym(a) + 4);
            std::size_t len = 0;
            while (at + len < n && p[at + len] != 0) ++len;
            if (len < 2) return false;
            std::uint8_t& ch = p[at + rng.below(len)];
            if (ch >= '0' && ch <= '9' && rng.chance(2)) {
                ch = static_cast<std::uint8_t>(ch == '9' ? '0' : ch + 1);
            } else {
                ch = static_cast<std::uint8_t>(kNameChars[rng.below(sizeof(kNameChars) - 1)]);
            }
            return true;
        }
        case 3:  // the value: another symbol's, or a small delta
            if (rng.chance(2)) {
                std::memmove(sym(a) + 8, sym(b) + 8, 4);
            } else {
                put_u32(sym(a) + 8, get_u32(sym(a) + 8) + static_cast<std::uint32_t>(rng.below(32)) - 16u);
            }
            return true;
        case 4: {  // the section number: another section, undefined, absolute or debug
            static constexpr std::int16_t kSpecial[] = {0, -1, -2};
            const std::int16_t v = rng.chance(4) || c.section_count == 0 ? kSpecial[rng.below(3)]
                                                                          : static_cast<std::int16_t>(1 + rng.below(c.section_count));
            put_u16(sym(a) + 12, static_cast<std::uint16_t>(v));
            return true;
        }
        case 5: {  // the storage class: external, static, weak external, label, file
            static constexpr std::uint8_t kClasses[] = {2, 3, 105, 6, 103};
            sym(a)[16] = kClasses[rng.below(std::size(kClasses))];
            return true;
        }
        case 6:  // function <-> data
            put_u16(sym(a) + 14, get_u16(sym(a) + 14) == 0x20 ? 0 : 0x20);
            return true;
        case 7:
        case 8: {  // a relocation
            std::vector<std::size_t> with;
            for (std::size_t s = 0; s < c.section_count; ++s) {
                const std::uint8_t* h = p + c.sections + 40 * s;
                const std::size_t at = get_u32(h + 24);
                const std::size_t count = get_u16(h + 32);
                if (count != 0 && at <= n && count <= (n - at) / 10) with.push_back(s);
            }
            if (with.empty()) return false;
            const std::uint8_t* h = p + c.sections + 40 * with[rng.below(with.size())];
            std::uint8_t* r = p + get_u32(h + 24) + 10 * rng.below(get_u16(h + 32));
            switch (rng.below(3)) {
                case 0: put_u32(r + 4, static_cast<std::uint32_t>(b)); break;  // another symbol
                case 1: {
                    static constexpr std::uint16_t kTypes[] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 0xA, 0xB};  // ADDR64 .. SECREL (AMD64)
                    put_u16(r + 8, kTypes[rng.below(std::size(kTypes))]);
                    break;
                }
                default: put_u32(r, get_u32(r) + static_cast<std::uint32_t>(rng.below(16)) - 8u); break;
            }
            return true;
        }
        default: {  // the CodeView records of a .debug$S section
            std::vector<std::size_t> debug;
            for (std::size_t s = 0; s < c.section_count; ++s) {
                const std::uint8_t* h = p + c.sections + 40 * s;
                if (std::memcmp(h, ".debug$S", 8) == 0 && get_u32(h + 20) <= n && get_u32(h + 16) <= n - get_u32(h + 20)) debug.push_back(s);
            }
            if (debug.empty()) return false;
            const std::uint8_t* h = p + c.sections + 40 * debug[rng.below(debug.size())];
            const std::size_t begin = get_u32(h + 20);
            const std::size_t end = begin + get_u32(h + 16);
            std::vector<Rec> records;
            for (std::size_t at = begin + 4; at + 8 <= end;) {  // u32 signature, then subsections {u32 type, u32 size, data}
                const std::uint32_t type = get_u32(p + at);
                const std::size_t size = get_u32(p + at + 4);
                if (size > end - at - 8) break;
                if (type == 0xF1) {  // DEBUG_S_SYMBOLS
                    const std::vector<Rec> more = list_records(p, at + 8, at + 8 + size);
                    records.insert(records.end(), more.begin(), more.end());
                }
                at += 8 + ((size + 3) & ~static_cast<std::size_t>(3));
            }
            return mutate_records(p, records, rng);
        }
    }
}

// ---- the container -------------------------------------------------------------------------------------------------

// The byte-level mutator of the caller (libFuzzer's LLVMFuzzerMutate): mutates `size` bytes in place, returns the new size
// (at most `max_size`).
using ByteMutator = std::size_t (*)(std::uint8_t* data, std::size_t size, std::size_t max_size);

// Mutates a container in place; returns its size (unchanged) or 0 when `data` is no container.
inline std::size_t mutate_container(std::uint8_t* data, std::size_t size, std::uint64_t seed, ByteMutator bytes) {
    Layout l;
    if (!parse_layout(data, size, &l)) {
        return 0;
    }
    Rng rng(seed);
    // Several mutations at once now and then (a pairing defect may need two records to change together).
    const std::size_t rounds = rng.chance(4) ? 2 + rng.below(3) : 1;
    for (std::size_t round = 0; round < rounds; ++round) {
        bool done = false;
        for (int attempt = 0; attempt < 8 && !done; ++attempt) {
            const std::size_t what = rng.below(20);
            if (what < 9) {
                done = mutate_pdb(data + l.pdb, l.pdb_size, rng);
            } else if (what < 17) {
                done = mutate_coff(data + l.obj, l.obj_size, rng);
            } else if (what < 18) {
                const std::uint32_t flags = get_u32(data + 8) ^ (rng.chance(2) ? kFlagProveOwners : kFlagTrace);
                put_u32(data + 8, flags);
                done = true;
            } else if (bytes != nullptr) {
                // A window of one part, mutated in place by the byte-level mutator.
                const std::size_t part = rng.below(3);
                const std::size_t base = part == 0 ? l.pdb : part == 1 ? l.obj : l.exe;
                const std::size_t len = part == 0 ? l.pdb_size : part == 1 ? l.obj_size : l.exe_size;
                if (len == 0) continue;
                const std::size_t window = std::min<std::size_t>(len, 1 + rng.below(64));
                const std::size_t at = rng.below(len - window + 1);
                std::vector<std::uint8_t> tmp(data + base + at, data + base + at + window);
                const std::size_t got = bytes(tmp.data(), window, window);
                std::memcpy(data + base + at, tmp.data(), std::min(got, window));
                done = true;
            }
        }
    }
    return size;
}

}  // namespace cml::fuzz::bind
