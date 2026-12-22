// Fuzz target: the user-hook scanner (WP-71, R-41; agent/src/hook/user_hooks.cpp, compiled into the target as the agent
// compiles it): finding the `.cmlhk` sections in a module's headers, parsing their 24-byte records, and choosing which
// records run (select_hooks).
//
// Input = a module as it lies in memory (offset == RVA; gen_seeds.cpp writes PE32+ images with hook sections, keys and
// padding between contributions). The target reads it as user_hooks_win.cpp reads a loaded module: the headers are the first
// 4096 bytes, each hook section is read up to kMaxSectionBytes and the end of the image, a key is read up to kMaxKeyBytes
// and the end of the image. The records found are the module's; patch images of that module are made from them (the
// last bytes of the input say how many, which records each holds, whether it is committed, and whether it patches the
// module or another one), and select_hooks runs for every kind.
//
// Invariants (a violation aborts):
//   * parse_section: every record kept has a known kind, its function and key inside the image, a key of 1..kMaxKeyBytes-1
//     bytes without NUL; never more than kMaxRecordsPerImage; `too_many` only when that many were kept;
//   * normalize_key is idempotent and keeps the part after the first '|';
//   * select_hooks (user_hooks.h rules): the module's records of the kind come first, all of them, in order; every other
//     record selected is of the kind, comes from a committed patch whose target is an enabled module, has no identity
//     (normalised key) of a record of that kind in the target module, and no two of them share target and identity; the
//     copy chosen for an identity is the one of the newest patch image that has it.
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "fuzz_common.h"
#include "fuzz_expect.h"
#include "hook/user_hooks.h"

namespace {

// What the inputs reached (fuzz_expect.h: the replay of the seeds must reach tests/fuzz/expect/userhooks.txt).
struct Counts {
    std::map<std::string, unsigned long long> n;
    ~Counts() { cml::fuzz::report("userhooks", n); }
};
Counts& counts() {
    static Counts c;
    return c;
}

using namespace cml::agent::user_hooks;

constexpr std::uint64_t kModuleBase = 0x140000000ull;
constexpr std::uint64_t kOtherBase = 0x7FF600000000ull;

[[noreturn]] void bug(const char* what) {
    std::fprintf(stderr, "fuzz_userhooks: %s\n", what);
    std::fflush(stderr);
    std::abort();
}

struct Image {
    const std::uint8_t* bytes = nullptr;
    std::size_t size = 0;
};

// As user_hooks_win.cpp's read_key, over the input instead of the process.
bool read_key(void* context, std::uint64_t address, std::string* out) {
    const Image* image = static_cast<const Image*>(context);
    out->clear();
    if (address < kModuleBase) {
        return false;
    }
    std::uint64_t at = address - kModuleBase;
    while (out->size() < kMaxKeyBytes) {
        if (at >= image->size) {
            return false;
        }
        const char c = static_cast<char>(image->bytes[at++]);
        if (c == '\0') {
            return !out->empty();
        }
        out->push_back(c);
    }
    return false;
}

bool inside(std::uint64_t address, std::uint64_t size) { return address >= kModuleBase && address - kModuleBase < size; }

void check_selection(Kind kind, const std::vector<Source>& sources) {
    const std::vector<Record> chosen = select_hooks(kind, sources);
    counts().n["selected"] += chosen.size();
    std::size_t at = 0;
    for (const Source& s : sources) {
        if (s.patch) continue;
        for (const Record& r : s.records) {
            if (r.kind != kind) continue;
            if (at >= chosen.size() || chosen[at].fn != r.fn || chosen[at].key != r.key) bug("a record of an enabled module is not selected, or not in order");
            ++at;
        }
    }
    std::set<std::pair<std::uint64_t, std::string>> seen;
    for (; at < chosen.size(); ++at) {
        const Record& r = chosen[at];
        if (r.kind != kind) bug("a record of another kind is selected");
        const std::string identity = normalize_key(r.key);
        // The patch image it came from: the newest committed patch that holds it.
        const Source* from = nullptr;
        for (const Source& s : sources) {
            if (!s.patch || !s.committed) continue;
            for (const Record& m : s.records) {
                if (m.kind == kind && m.fn == r.fn && m.key == r.key) from = &s;
            }
        }
        if (from == nullptr) bug("a selected record is in no committed patch image");
        const Source* target = nullptr;
        for (const Source& s : sources) {
            if (!s.patch && s.base == from->target_base) {
                target = &s;
                break;
            }
        }
        if (target == nullptr) bug("a record of a patch whose module is not enabled is selected");
        for (const Record& m : target->records) {
            if (m.kind == kind && normalize_key(m.key) == identity) bug("a patch's copy of a record the module has is selected");
        }
        if (!seen.emplace(from->target_base, identity).second) bug("two copies of one identity are selected");
        // No newer committed patch of the same module has the identity.
        bool after = false;
        for (const Source& s : sources) {
            if (&s == from) {
                after = true;
                continue;
            }
            if (!after || !s.patch || !s.committed || s.target_base != from->target_base) continue;
            for (const Record& m : s.records) {
                if (m.kind == kind && normalize_key(m.key) == identity && !(m.fn == r.fn && m.key == r.key)) bug("an older copy of an identity won");
            }
        }
    }
}

}  // namespace

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
    const Image image{data, size};
    const std::size_t header_bytes = std::min<std::size_t>(size, 4096);
    std::vector<SectionRange> sections;
    const bool pe = find_hook_sections(data, header_bytes, &sections);
    if (!pe && !sections.empty()) bug("sections reported for headers that are not PE32+");
    Source module;
    module.name = "module";
    module.base = kModuleBase;
    for (const SectionRange& section : sections) {
        if (section.rva >= size || section.size == 0) continue;
        const std::size_t n = std::min<std::size_t>({static_cast<std::size_t>(section.size), kMaxSectionBytes, size - section.rva});
        const std::size_t before = module.records.size();
        ParseStats stats;
        parse_section(data + section.rva, n, kModuleBase, size, &read_key, const_cast<Image*>(&image), &module.records, &stats);
        if (module.records.size() > kMaxRecordsPerImage) bug("more than kMaxRecordsPerImage records");
        if (stats.too_many && module.records.size() != kMaxRecordsPerImage) bug("too_many without kMaxRecordsPerImage records");
        for (std::size_t i = before; i < module.records.size(); ++i) {
            const Record& r = module.records[i];
            const auto k = static_cast<std::uint32_t>(r.kind);
            if (k < static_cast<std::uint32_t>(Kind::PrePatch) || k > static_cast<std::uint32_t>(Kind::PreRestart)) bug("a record of an unknown kind is kept");
            if (!inside(r.fn, size)) bug("a record whose function lies outside the image is kept");
            if (r.key.empty() || r.key.size() >= kMaxKeyBytes || r.key.find('\0') != std::string::npos) bug("a kept record's key is empty, too long or has a NUL");
            cml::fuzz::use(std::string_view(to_string(r.kind)).size());
        }
    }
    ++counts().n["inputs"];
    counts().n["pe"] += pe ? 1u : 0u;
    counts().n["with_records"] += module.records.empty() ? 0u : 1u;
    counts().n["records"] += module.records.size();
    for (const Record& r : module.records) {
        const std::string once = normalize_key(r.key);
        if (normalize_key(once) != once) bug("normalize_key is not idempotent");
        const std::size_t bar = r.key.find('|');
        const std::string name = bar == std::string::npos ? r.key : r.key.substr(bar + 1);
        if (once.size() < name.size() || once.compare(once.size() - name.size(), name.size(), name) != 0) bug("normalize_key changed the function part");
    }

    // Patch images of the module, as the last bytes say: count, then per patch {flags, a bitmask of the records it copies}.
    std::vector<Source> sources;
    sources.push_back(module);
    Source other;  // a second enabled module, without records
    other.name = "other";
    other.base = kOtherBase;
    sources.push_back(other);
    const std::uint8_t* tail = size >= 16 ? data + size - 16 : data;
    const std::size_t tail_size = std::min<std::size_t>(size, 16);
    const std::size_t patches = tail_size == 0 ? 0 : tail[0] % 5;
    for (std::size_t p = 0; p < patches && 2 + 3 * p < tail_size; ++p) {
        const std::uint8_t flags = tail[1 + 3 * p];
        const std::uint16_t mask = static_cast<std::uint16_t>(tail[2 + 3 * p] | (tail_size > 3 + 3 * p ? tail[3 + 3 * p] << 8 : 0));
        Source patch;
        patch.patch = true;
        patch.name = "patch" + std::to_string(p);
        patch.base = 0x180000000ull + 0x1000000ull * p;
        patch.target_base = (flags & 1) != 0 ? kOtherBase : (flags & 2) != 0 ? 0x1234 : kModuleBase;
        patch.committed = (flags & 4) == 0;
        for (std::size_t i = 0; i < module.records.size() && i < 16; ++i) {
            if ((mask >> i) & 1u) {
                Record r = module.records[i];
                if ((flags & 8) != 0) r.key = "D:\\other\\" + r.key;  // another spelling of the same file
                if ((flags & 16) != 0 && i % 2 == 0) r.key += "_added";  // a hook the patch added
                r.fn = patch.base + (r.fn - kModuleBase);  // in the patch's own range: check_selection tells patches apart by it
                patch.records.push_back(std::move(r));
            }
        }
        sources.push_back(std::move(patch));
    }
    for (std::uint32_t k = static_cast<std::uint32_t>(Kind::PrePatch); k <= static_cast<std::uint32_t>(Kind::PreRestart); ++k) {
        check_selection(static_cast<Kind>(k), sources);
    }
    return 0;
}
