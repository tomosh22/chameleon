// Fuzz target: the bind planner (WP-71, R-41; broker/cml_core bind_plan, and the proofs of hook_narrowing that judge its
// pairings).
//
// Input = a container (bind_container.h): the old module's PDB, the patch object and the old image, as the unit tests of
// tests/unit/bind/wp*/ plan them. gen_bind_seeds.cpp writes the seeds from those triples; bind_mutator.h mutates them at
// the level of CodeView records (PDB module streams, global records, TPI / IPI, the object's .debug$S) and of COFF symbols
// and relocations, so that most mutated inputs reach the planner. Anything that is not a container is taken as the patch
// object alone, planned against no PDB (the planner must refuse it, not crash).
//
// Each input runs as the pipeline runs it (pipeline.cpp, "plan"): plan_bind with prove_inlined_owners as the flags say;
// with lambda_sets, pair_lambdas_by_code and, when it pairs across the numbers, a second plan with that closure pairing;
// prove_hashed_lambdas, prove_bitmask_guards, prove_inlined_lambda_statics + prove_inlined_owner_statics; narrow_hooks and
// bound_data_changes; then make_fixup_triples on a made-up layout, the JSON form and the binding symbols.
//
// Invariants beyond "no crash, no hang", on every input that plans (ADR-0049; R-41):
//   pairing   no two statics of the patch are paired with one old record: two data decisions bound to the same old RVA by
//             a compiland step (BindSource::Compiland*) never have different names, unless the patch defines both at the same
//             place (one object of the patch under two names: counted as `aliases`), or each has a record of its own at that
//             address (two records of the old image at one RVA, as identical constants the linker folded: `shared_address`);
//   scope     no static is paired with a record of another scope unless the plan names the proof that bound it. The record
//             judged is the one the planner paired: of the compiland's data records at the bound RVA, the ones named like the
//             static when the planner's record is so named, else that record (the only one at the RVA), else every record
//             there. It must be function-local exactly when the patch's static is, and lie in the same function (qualified
//             names, spelling normalised: blanks, anonymous namespaces, cl's scope numbers, lambda numbers). Where the
//             compiland has no record at the RVA, every other compiland and the global records (S_GDATA32 / S_GTHREAD32,
//             attributed to a compiland by the section contribution at the RVA) are searched, failing closed: a record of
//             another compiland is a pairing with another translation unit's object (other-compiland); a global record no
//             contribution attributes is other-compiland-unattributed; a global record of the plan's own compiland is at file
//             scope and judged so (local-to-file-scope for a function-local static, else counted as `global_own`); when any
//             compiland or the global records cannot be read, or the static's name gives nothing to look them up by, the
//             pairing is record-lookup-failed. Only an RVA without any record in a PDB read completely (a guard the section
//             layout placed) is counted as `scope_no_record`. A static whose
//             decorated name the name reader reads only in part is not judged. Exempt: a static the plan lists for a proof
//             (inlined_lambda_statics, inlined_owner_statics, lambda_sets, hashed_lambdas, bitmask_guards) or bound by the
//             closure or the inline-site step (CompilandClosure, CompilandInlineSite);
//   determinism  the same input plans the same way twice: the plan (its JSON with addresses, every list, the warnings and
//             the errors) is the same from a PDB opened again, and with an inline-verdict cache (WP-55) empty and filled.
// A violation prints `WP71-INVARIANT <kind> shape=<shape> ...` with the symbols and addresses. One that bind_known_findings.h
// lists (a finding filed as a roadmap item, not fixed yet; matched by shape, BindSource, the patch's static and the record) is
// counted as known and the run goes on; the replay's expectations (tests/fuzz/expect/bind.txt) bound how often each item may
// match. Any other aborts by default (libFuzzer keeps the input as crash-*; the replay fails). With
// CML_FUZZ_BIND_INVARIANTS=record (fuzz.yml) it does not: the input is written to the directory CML_FUZZ_BIND_FINDINGS (the
// first 64 of each kind; the first 4 inputs of each known item go to its subdirectory known/) and counted, so that a pairing
// finding, which is filed as an R-item rather than fixed by the WP that finds it, neither hides a crash behind it nor fails the
// job; the job's summary and artefact carry it. CML_FUZZ_BIND_VERBOSE=1 prints every pairing checked (`WP71-PAIR ...`).
//
// When the process ends normally it prints:
//   WP71-BIND inputs=N containers=N opened=N planned=N pairs=N scope_checked=N scope_proven=N scope_no_record=N aliases=N
//             shared_address=N violations_pairing=N violations_scope=N violations_determinism=N known=N
//   WP71-KNOWN <item> key=<key> invariant=<kind> shape=<shape> patch=<static> matched=N   (one per bind_known_findings.h entry; N = distinct inputs)
//   WP71-COUNT target=bind <key>=N    (inputs, planned, inputs.<set>, planned.<set> by the containers' labels, known.<key> per
//                                      entry, violations, and the statistics above)
//   WP71-EXPECT target=bind result=pass|fail   (with CML_FUZZ_EXPECT, see fuzz_expect.h)
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#include "bind_container.h"
#include "bind_known_findings.h"
#include "bind_mutator.h"
#include "cml/coff/coff.h"
#include "cml/core/bind_names.h"
#include "cml/core/bind_plan.h"
#include "cml/core/hook_narrowing.h"
#include "cml/core/type_layouts.h"
#include "cml/pdb/pdb.h"
#include "cml/pe/pe.h"
#include "cml/util/log.h"
#include "fuzz_common.h"
#include "fuzz_expect.h"

#if defined(_WIN32)
#include <process.h>
#define CML_FUZZ_GETPID _getpid
#else
#include <unistd.h>
#define CML_FUZZ_GETPID getpid
#endif

#if defined(CML_FUZZ_LIBFUZZER)
extern "C" std::size_t LLVMFuzzerMutate(std::uint8_t* data, std::size_t size, std::size_t max_size);
#endif

namespace {

using namespace cml;
using namespace cml::core;
using namespace cml::core::bind;

constexpr std::uint64_t kBase = 0x140000000ull;

struct Counters {
    unsigned long long inputs = 0;
    unsigned long long containers = 0;
    unsigned long long opened = 0;
    unsigned long long planned = 0;
    unsigned long long pairs = 0;
    unsigned long long scope_checked = 0;
    unsigned long long scope_proven = 0;
    unsigned long long scope_no_record = 0;
    unsigned long long aliases = 0;
    unsigned long long shared_address = 0;
    unsigned long long global_own = 0;  // pairings whose only record is a global one of the plan's own compiland, scope-consistent
    unsigned long long violations[3] = {0, 0, 0};  // not known (pairing, scope, determinism)
    unsigned long long known = 0;
    unsigned long long matched[std::size(fuzz::bind::kKnownFindings)] = {};
    std::set<std::uint64_t> matched_inputs[std::size(fuzz::bind::kKnownFindings)];  // hashes of the inputs counted in `matched`
    std::map<std::string, unsigned long long> counts;  // fuzz_expect.h: inputs.<set>, planned.<set>
    ~Counters() {
        std::fprintf(stderr,
                     "WP71-BIND inputs=%llu containers=%llu opened=%llu planned=%llu pairs=%llu scope_checked=%llu scope_proven=%llu "
                     "scope_no_record=%llu aliases=%llu shared_address=%llu violations_pairing=%llu violations_scope=%llu violations_determinism=%llu known=%llu\n",
                     inputs, containers, opened, planned, pairs, scope_checked, scope_proven, scope_no_record, aliases, shared_address, violations[0], violations[1],
                     violations[2], known);
        counts["inputs"] = inputs;
        counts["planned"] = planned;
        counts["violations"] = violations[0] + violations[1] + violations[2];
        counts["global_own"] = global_own;
        for (std::size_t i = 0; i < std::size(fuzz::bind::kKnownFindings); ++i) {
            const fuzz::bind::KnownFinding& k = fuzz::bind::kKnownFindings[i];
            std::fprintf(stderr, "WP71-KNOWN %s key=%s invariant=%s shape=%s patch=%s matched=%llu\n", k.item, k.key, k.invariant, k.shape, k.patch, matched[i]);
            counts[std::string("known.") + k.key] = matched[i];
        }
        fuzz::report("bind", counts);
    }
};
Counters& counters() {
    static Counters c;
    return c;
}

enum class Violation { Pairing = 0, Scope = 1, Determinism = 2 };
const char* to_string(Violation v) {
    switch (v) {
        case Violation::Pairing: return "pairing";
        case Violation::Scope: return "scope";
        case Violation::Determinism: return "determinism";
    }
    return "?";
}

const std::string& scratch_path() {
    static const std::string path = [] {
        std::error_code ec;
        std::filesystem::path dir = std::filesystem::temp_directory_path(ec);
        if (ec) {
            dir = ".";
        }
        return (dir / ("cml_fuzz_bind_" + std::to_string(CML_FUZZ_GETPID()) + ".pdb")).string();
    }();
    return path;
}

struct ScratchCleanup {
    ~ScratchCleanup() {
        std::error_code ec;
        std::filesystem::remove(scratch_path(), ec);
    }
};

bool write_scratch(const std::uint8_t* data, std::size_t size) {
    const std::string& path = scratch_path();  // before the cleanup (see fuzz_pdb.cpp)
    static const ScratchCleanup cleanup;
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out) {
        return false;
    }
    out.write(reinterpret_cast<const char*>(data), static_cast<std::streamsize>(size));
    out.close();
    return static_cast<bool>(out);
}

// What to do with a violated invariant.
struct Mode {
    bool record = fuzz::env_value("CML_FUZZ_BIND_INVARIANTS") == "record";
    bool verbose = fuzz::env_value("CML_FUZZ_BIND_VERBOSE") == "1";
    std::string findings = fuzz::env_value("CML_FUZZ_BIND_FINDINGS");
};
const Mode& mode() {
    static const Mode m;
    return m;
}

std::uint64_t fnv1a(const std::uint8_t* data, std::size_t size) {
    std::uint64_t h = 0xCBF29CE484222325ull;
    for (std::size_t i = 0; i < size; ++i) {
        h = (h ^ data[i]) * 0x100000001B3ull;
    }
    return h;
}

// The input being judged (for the findings directory).
const std::uint8_t* g_input = nullptr;
std::size_t g_input_size = 0;

// Writes the input being judged to the findings directory (record mode), as <dir>/<prefix>-<shape>-<hash>.bin.
void save_input(const std::filesystem::path& dir, const char* prefix, const char* shape) {
    if (mode().findings.empty() || g_input == nullptr) {
        return;
    }
    char name[160];
    std::snprintf(name, sizeof(name), "%s-%s-%016llx.bin", prefix, shape, static_cast<unsigned long long>(fnv1a(g_input, g_input_size)));
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    std::ofstream out(dir / name, std::ios::binary | std::ios::trunc);
    out.write(reinterpret_cast<const char*>(g_input), static_cast<std::streamsize>(g_input_size));
}

// What a violation is about, for bind_known_findings.h: the pairing step, the patch's static, the record and its procedure.
struct Subject {
    const char* source = "";
    std::string patch;
    std::string record;
    std::string proc;  // "-" for a record at file scope
};

// bind_known_findings.h: every field of an entry is compared exactly (the reproducer's names).
bool known_matches(const fuzz::bind::KnownFinding& k, Violation kind, const char* shape, const Subject& s) {
    return std::string_view(k.invariant) == to_string(kind) && std::string_view(k.shape) == shape && std::string_view(k.source) == s.source &&
           s.patch == k.patch && s.record == k.record && s.proc == k.proc;
}

// `shape`: what makes it wrong (bind_known_findings.h lists the shapes); `subject`: what it is about.
void violated(Violation kind, const char* shape, const Subject& subject, const std::string& what) {
    Counters& c = counters();
    for (std::size_t i = 0; i < std::size(fuzz::bind::kKnownFindings); ++i) {
        const fuzz::bind::KnownFinding& k = fuzz::bind::kKnownFindings[i];
        if (known_matches(k, kind, shape, subject)) {
            // libFuzzer runs some inputs more than once (also under -runs=0): an entry counts the inputs that match it, not the runs.
            if (!c.matched_inputs[i].insert(fnv1a(g_input, g_input_size)).second) {
                return;
            }
            ++c.known;
            if (c.matched[i]++ < 4) {
                std::fprintf(stderr, "WP71-INVARIANT %s shape=%s %s known=%s\n", to_string(kind), shape, what.c_str(), k.item);
                if (mode().record) {
                    // Evidence of a known item, apart from the new findings (fuzz.yml counts only the top level as new).
                    save_input(std::filesystem::path(mode().findings) / "known", k.item, shape);
                }
            }
            return;
        }
    }
    const unsigned long long n = ++c.violations[static_cast<int>(kind)];
    std::fprintf(stderr, "WP71-INVARIANT %s shape=%s %s\n", to_string(kind), shape, what.c_str());
    std::fflush(stderr);
    if (!mode().record) {
        std::abort();
    }
    if (n <= 64) {
        save_input(mode().findings, to_string(kind), shape);
    }
}

void discard_log(void*, LogLevel, const char*, int, const char*) {}

// ---- the plan as text, for the determinism check -------------------------------------------------------------------

std::string canonical(bool planned, const BindPlan& plan, const std::vector<Diag>& errors, const std::string& first_error) {
    JsonOptions o;
    o.pretty = false;
    o.addresses = true;
    std::string out = planned ? "planned\n" : "failed " + first_error + "\n";
    out += to_json(plan, o);
    const auto line = [&out](std::string_view a, std::string_view b) {
        out += a;
        out += ' ';
        out += b;
        out += '\n';
    };
    for (const LambdaSet& s : plan.lambda_sets) {
        for (const LambdaEntry& e : s.lambdas) {
            std::string statics;
            for (const std::string& st : e.statics) statics += st + ",";
            line("lambda", s.function + "|" + e.closure + "|" + e.old_closure + "|" + e.call_operator + "|" + statics);
        }
    }
    for (const BitmaskGuard& g : plan.bitmask_guards) line("bitmask", g.guard + "|" + g.function);
    for (const HashedLambda& h : plan.hashed_lambdas) {
        std::string list;
        for (const std::string& f : h.functions) list += f + ",";
        list += "|";
        for (const std::string& s : h.statics) list += s + ",";
        line("hashed", h.closure + "|" + h.old_closure + "|" + list);
    }
    for (const InlinedLambdaStatic& s : plan.inlined_lambda_statics) {
        line("inlined-lambda", s.symbol + "|" + std::to_string(s.record_rva) + "|" + s.proc + "|" + std::to_string(s.proc_rva) + "|" + to_string(s.how));
    }
    for (const InlinedOwnerStatic& s : plan.inlined_owner_statics) {
        line("inlined-owner", s.symbol + "|" + std::to_string(s.record_rva) + "|" + s.record + "|" + s.proc + "|" + std::to_string(s.proc_rva) + "|" +
                                  s.risk + "|" + s.step + "|" + s.helper);
    }
    for (const Fixup& f : plan.fixups) {
        line("fixup", std::to_string(f.section_index) + ":" + std::to_string(f.offset) + ":" + to_string(f.kind) + ":" + std::to_string(f.target_va) +
                          ":" + std::to_string(f.addend) + ":" + f.symbol);
    }
    for (const Diag& w : plan.warnings) line("warning", w.id() + " " + w.message);
    for (const Diag& e : errors) line("error", e.id() + " " + e.message);
    line("imgrel", std::to_string(plan.imgrel_sites) + "/" + std::to_string(plan.imgrel_verified));
    return out;
}

// ---- scopes --------------------------------------------------------------------------------------------------------

// Spelling differences that do not make another scope: blanks, the two spellings of an anonymous namespace, and the numbers of
// lambdas (which lambda a static belongs to is the closure proofs' business, and those are named in the plan).
std::string normalise_scope(std::string_view s) {
    std::string out;
    for (std::size_t i = 0; i < s.size();) {
        if (s[i] == ' ') {
            ++i;
            continue;
        }
        if (s.substr(i).starts_with("`anonymous namespace'")) {
            out += "{anon}";
            i += std::string_view("`anonymous namespace'").size();
            continue;
        }
        if (s[i] == '`') {
            // cl's procedure names quote the function a local entity lives in and number its scope: "`f'::`2'::<lambda_1>".
            const std::size_t close = s.find('\'', i);
            if (close != std::string_view::npos) {
                const std::string_view inner = s.substr(i + 1, close - i - 1);
                const bool number = !inner.empty() && inner.find_first_not_of("0123456789") == std::string_view::npos;
                i = close + 1;
                if (number && s.substr(i).starts_with("::")) {
                    i += 2;
                } else if (!number) {
                    out += inner;
                }
                continue;
            }
        }
        if (s.substr(i).starts_with("(anonymous namespace)")) {
            out += "{anon}";
            i += std::string_view("(anonymous namespace)").size();
            continue;
        }
        if (s.substr(i).starts_with("<lambda_")) {
            const std::size_t close = s.find('>', i);
            if (close != std::string_view::npos) {
                out += "<lambda>";
                i = close + 1;
                continue;
            }
        }
        out += s[i++];
    }
    return out;
}

struct PatchScope {
    bool known = false;
    bool local = false;
    std::string function;  // the enclosing function, qualified (local only)
};

PatchScope patch_scope(const std::string& name) {
    PatchScope s;
    if (name.empty()) {
        return s;
    }
    if (name.front() != '?') {
        // A C static as clang-cl names it ("platform", "next.counter", "next.counter.1").
        const CStaticName c = c_static_name(name);
        if (c.base.empty()) {
            return s;
        }
        s.known = true;
        s.local = !c.encl.empty();
        s.function = c.encl;
        return s;
    }
    const std::string display = display_name(name);
    if (display == name || display.find_first_of("?@") != std::string::npos) {
        return s;  // not readable, or only in part: never a guess
    }
    s.known = true;
    s.local = !enclosing_function(name).empty();
    if (s.local) {
        const std::size_t sep = display.rfind("::");
        if (sep == std::string::npos) {
            s.known = false;
            return s;
        }
        s.function = display.substr(0, sep);
    }
    return s;
}

// The last component of a qualified name, outside template arguments ("a::h" -> "h", "f<a::b>" -> "f<a::b>").
std::string last_of(std::string_view q) {
    int depth = 0;
    std::size_t start = 0;
    for (std::size_t i = 0; i < q.size(); ++i) {
        if (q[i] == '<') {
            ++depth;
        } else if (q[i] == '>') {
            depth = depth > 0 ? depth - 1 : 0;
        } else if (depth == 0 && q[i] == ':' && i + 1 < q.size() && q[i + 1] == ':') {
            start = i + 2;
        }
    }
    return std::string(q.substr(start));
}

// The identifier a static's record carries: the base identifier of a decorated name, the source name of a C static.
std::string static_base(const std::string& name) {
    if (!name.empty() && name.front() != '?') {
        return c_static_name(name).base;
    }
    return base_identifier(name);
}

// Which of the records at a pairing's RVA the scope invariant judges: the records named like the static when the planner's record
// (`mine`, record_of()) is itself so named (clang can record an inlined helper's static under one name in two procedures at one
// address); `mine` alone when it is the only record there under another name (a guard the layout placed where a renamed record
// sits); every record when there is no such record.
std::vector<const pdb::SymbolView*> records_to_judge(const std::vector<const pdb::SymbolView*>& at_rva, const pdb::SymbolView* mine,
                                                     const std::string& base) {
    if (mine == nullptr) {
        return at_rva;
    }
    if (base.empty() || last_of(mine->name) != base) {
        return {mine};
    }
    std::vector<const pdb::SymbolView*> out;
    for (const pdb::SymbolView* v : at_rva) {
        if (last_of(v->name) == base) {
            out.push_back(v);
        }
    }
    return out;
}

// A check of records_to_judge() run once by every replay and fuzzing run: a renamed record that record_of() takes as the only one
// at the RVA must be judged (review of 9fe0200: it was filtered out by the name, and the violation had no shape).
void self_check_records_to_judge() {
    pdb::SymbolView renamed;
    renamed.name = "renamed";
    pdb::SymbolView x_in_f;
    x_in_f.name = "x";
    pdb::SymbolView x_in_h;
    x_in_h.name = "x";
    pdb::SymbolView other;
    other.name = "other";
    const std::vector<const pdb::SymbolView*> only_renamed = {&renamed};
    const std::vector<const pdb::SymbolView*> two_x = {&x_in_f, &other, &x_in_h};
    const bool ok = records_to_judge(only_renamed, &renamed, "$TSS0") == std::vector<const pdb::SymbolView*>{&renamed} &&
                    records_to_judge(two_x, &x_in_f, "x") == std::vector<const pdb::SymbolView*>{&x_in_f, &x_in_h} &&
                    records_to_judge(two_x, nullptr, "x") == two_x && records_to_judge(only_renamed, &renamed, "") == only_renamed;
    if (!ok) {
        std::fprintf(stderr, "fuzz_bind: self-check of records_to_judge failed\n");
        std::abort();
    }
}

// bind_known_findings.h: the shape of a scope violation, from the patch's static and the record it was paired with.
const char* scope_shape(const PatchScope& ps, const pdb::SymbolView& v) {
    const bool local = v.parent_proc != pdb::kNoSymbol;
    if (!ps.local && local) {
        return std::string_view(v.name).find("::") != std::string_view::npos ? "qualified-record-in-procedure" : "file-scope-to-local";
    }
    if (ps.local && !local) {
        return "local-to-file-scope";
    }
    return last_of(normalise_scope(ps.function)) == last_of(normalise_scope(v.parent_name)) ? "last-component" : "other-function";
}

bool pairing_source(BindSource s) {
    switch (s) {
        case BindSource::CompilandStatic:
        case BindSource::CompilandOrdinal:
        case BindSource::CompilandRva:
        case BindSource::CompilandLayout:
        case BindSource::CompilandSignature:
        case BindSource::CompilandClosure:
        case BindSource::CompilandProcedure:
        case BindSource::CompilandInlineSite:
            return true;
        default:
            return false;
    }
}

std::string hex(std::uint64_t v) {
    char b[24];
    std::snprintf(b, sizeof(b), "0x%llx", static_cast<unsigned long long>(v));
    return b;
}

using RecordMap = std::multimap<std::uint32_t, const pdb::SymbolView*>;

// The data records of compiland `ci` by RVA (into `keep`, which owns the views); false when its records cannot be read.
bool data_records(const pdb::PdbIndex& pdb, std::uint32_t ci, std::vector<pdb::SymbolView>* keep, RecordMap* out) {
    Result<std::vector<pdb::SymbolView>> syms = pdb.compiland_symbols(ci);
    if (!syms) {
        return false;
    }
    *keep = std::move(*syms);
    for (const pdb::SymbolView& v : *keep) {
        if (pdb::is_data_kind(v.kind) && v.rva != pdb::kNoRva) {
            out->emplace(v.rva, &v);
        }
    }
    return true;
}

std::string describe(const pdb::SymbolView& v) {
    return "'" + std::string(v.name) + "' in " + (v.parent_proc != pdb::kNoSymbol ? "'" + std::string(v.parent_name) + "'" : std::string("file scope"));
}

Subject subject_of(const SymbolDecision& d, const pdb::SymbolView* record) {
    Subject s;
    s.source = to_string(d.source);
    s.patch = d.name;
    if (record != nullptr) {
        s.record = std::string(record->name);
        s.proc = record->parent_proc != pdb::kNoSymbol ? std::string(record->parent_name) : std::string("-");
    }
    return s;
}

// `accepted`: what the pipeline would do with the plan (false: a proof refused it, so nothing of it is applied).
void check_pairings(const BindPlan& plan, const pdb::PdbIndex& pdb, bool accepted, const std::string& label) {
    Counters& c = counters();
    const char* verdict = accepted ? "pipeline=accepts" : "pipeline=refuses";
    std::set<std::string> proven;
    for (const InlinedLambdaStatic& s : plan.inlined_lambda_statics) proven.insert(s.symbol);
    for (const InlinedOwnerStatic& s : plan.inlined_owner_statics) proven.insert(s.symbol);
    for (const LambdaSet& set : plan.lambda_sets) {
        for (const LambdaEntry& e : set.lambdas) proven.insert(e.statics.begin(), e.statics.end());
    }
    for (const HashedLambda& h : plan.hashed_lambdas) proven.insert(h.statics.begin(), h.statics.end());
    for (const BitmaskGuard& g : plan.bitmask_guards) proven.insert(g.guard);

    const auto judged_here = [](const SymbolDecision& d) {
        return d.type == SymbolType::Data && d.decision == DecisionKind::BindOldData && pairing_source(d.source) && d.old_address.valid &&
               d.old_address.rva != kNoRva;
    };
    if (std::none_of(plan.decisions.begin(), plan.decisions.end(), judged_here)) {
        return;  // nothing paired by a compiland step (the planner may not even have read the compiland's records)
    }
    std::vector<pdb::SymbolView> own_keep;
    RecordMap records;  // the compiland's data records by RVA
    if (!data_records(pdb, plan.compiland_index, &own_keep, &records)) {
        // The planner read these records to make the plan: they must be readable to judge it.
        violated(Violation::Scope, "record-lookup-failed", Subject{}, label + " " + verdict + " the records of the plan's compiland " +
                                                                          std::to_string(plan.compiland_index) + " cannot be read");
        return;
    }
    // The other compilands' records, read once and only when a pairing has no record in its own compiland.
    bool others_read = false;
    std::vector<std::vector<pdb::SymbolView>> other_keep;
    RecordMap others;
    std::vector<std::uint32_t> unreadable;
    const auto read_others = [&]() {
        if (others_read) {
            return;
        }
        others_read = true;
        other_keep.resize(pdb.compiland_count());
        for (std::uint32_t ci = 0; ci < pdb.compiland_count(); ++ci) {
            if (ci != plan.compiland_index && !data_records(pdb, ci, &other_keep[ci], &others)) {
                unreadable.push_back(ci);
            }
        }
    };
    // The record a decision was paired with: of the compiland's data records at its RVA, the one named like the static, else
    // the only one (none: the address has no record, as a guard the layout placed).
    const auto record_of = [&records](const SymbolDecision& d) -> const pdb::SymbolView* {
        const auto [lo, hi] = records.equal_range(d.old_address.rva);
        const std::string base = static_base(d.name);
        for (auto r = lo; r != hi; ++r) {
            if (!base.empty() && last_of(r->second->name) == base) {
                return r->second;
            }
        }
        return lo != hi && std::next(lo) == hi ? lo->second : nullptr;
    };
    std::map<std::uint32_t, std::vector<const SymbolDecision*>> by_rva;
    for (const SymbolDecision& d : plan.decisions) {
        if (!judged_here(d)) {
            continue;
        }
        ++c.pairs;
        const std::uint32_t rva = d.old_address.rva;
        const pdb::SymbolView* mine = record_of(d);
        std::vector<const SymbolDecision*>& at_rva = by_rva[rva];
        for (const SymbolDecision* other : at_rva) {
            if (other->name == d.name) {
                continue;
            }
            // Two names the patch itself defines at one place (same section and offset) are one object of the patch: binding
            // both to one record is no two-to-one pairing (a damaged object does this; real ones never do for two statics).
            if (other->defined && d.defined && other->section == d.section && other->value == d.value) {
                ++c.aliases;
                continue;
            }
            // Two records of the old image at one address (identical constants the linker folded, or a damaged PDB): each static
            // has a record of its own.
            const pdb::SymbolView* other_record = record_of(*other);
            if (mine != nullptr && other_record != nullptr && mine != other_record) {
                ++c.shared_address;
                continue;
            }
            violated(Violation::Pairing, "two-statics", subject_of(d, mine),
                     label + " " + verdict + " '" + other->name + "' (" + to_string(other->source) + ") and '" + d.name + "' (" + to_string(d.source) +
                         ") are both paired with the old record at rva " + hex(rva) + (mine != nullptr ? " (" + describe(*mine) + ")" : std::string(" (no record there)")));
        }
        at_rva.push_back(&d);
        const PatchScope ps = patch_scope(d.name);
        if (!ps.known) {
            continue;
        }
        const bool by_proof = proven.count(d.name) != 0 || d.source == BindSource::CompilandClosure || d.source == BindSource::CompilandInlineSite;
        const auto [lo, hi] = records.equal_range(rva);
        if (lo == hi) {
            // No record of the compiland there: the whole PDB is searched, since a record of another compiland (or a global
            // record that another compiland contributes) would be a pairing with another translation unit's object. Fail closed
            // (review of d5bf53f): what cannot be fully judged is a violation, never only a statistic, and the RVA counts as
            // having no record only when every compiland and the global records were read.
            read_others();
            const std::optional<std::uint32_t> owner = pdb.compiland_for_rva(rva);
            const auto [olo, ohi] = others.equal_range(rva);
            std::string found;
            const pdb::SymbolView* first = olo != ohi ? olo->second : nullptr;
            for (auto r = olo; r != ohi; ++r) {
                found += (found.empty() ? "" : ", ") + describe(*r->second) + " of compiland " + std::to_string(r->second->compiland);
            }
            // Global records (S_GDATA32 / S_GTHREAD32: cml_pdb indexes no other kind of the globals stream) carry no compiland:
            // attributed by the section contribution at the RVA. One of the plan's own compiland is at file scope and judged so;
            // one no contribution holds cannot be attributed and is a violation.
            std::string unattributed;
            bool own_global = false;
            std::string lookup_failure;
            const std::string base = static_base(d.name);
            if (base.empty()) {
                lookup_failure = "its name gives no identifier to look the global records up by";
            } else {
                const Result<std::vector<pdb::SymbolView>> globals = pdb.find_global_data(base);
                if (!globals) {
                    lookup_failure = "the global records cannot be read (" + globals.error().id() + ")";
                } else {
                    for (const pdb::SymbolView& g : *globals) {
                        if (g.rva != rva) {
                            continue;
                        }
                        if (!owner.has_value()) {
                            unattributed += (unattributed.empty() ? "" : ", ") + std::string("global '") + std::string(g.name) + "'";
                        } else if (*owner == plan.compiland_index) {
                            own_global = true;
                        } else {
                            found += (found.empty() ? "" : ", ") + std::string("global '") + std::string(g.name) + "' of compiland " + std::to_string(*owner);
                        }
                    }
                }
            }
            if (!unreadable.empty() && lookup_failure.empty()) {
                lookup_failure = "the records of " + std::to_string(unreadable.size()) + " other compiland(s) cannot be read";
            }
            const char* outcome = !found.empty()                ? "other-compiland"
                                  : !unattributed.empty()       ? "other-compiland-unattributed"
                                  : own_global && ps.local      ? "local-to-file-scope"
                                  : own_global                  ? "global-own"
                                  : !lookup_failure.empty()     ? "record-lookup-failed"
                                                                : "no-record";
            if (mode().verbose) {
                std::fprintf(stderr, "WP71-PAIR %s %s by %s rva %s scope=%s%s%s\n", label.c_str(), d.name.c_str(), to_string(d.source), hex(rva).c_str(),
                             by_proof && std::string_view(outcome) != "no-record" && std::string_view(outcome) != "global-own" ? "proven:" : "", outcome,
                             found.empty() ? "" : (": " + found).c_str());
            }
            const std::string what = label + " " + verdict + " '" + d.name + "' (" + (ps.local ? "in '" + ps.function + "'" : std::string("file scope")) +
                                     ") is paired by " + to_string(d.source) + " with rva " + hex(rva) + ", where its compiland has no record";
            const std::string_view o(outcome);
            if (o == "no-record") {
                ++c.scope_no_record;
                continue;
            }
            if (o == "global-own") {
                ++c.scope_checked;
                ++c.global_own;  // a global record of the plan's own compiland, at file scope like the static
                continue;
            }
            if (o == "record-lookup-failed") {
                violated(Violation::Scope, outcome, subject_of(d, nullptr), what + " and the rest of the PDB cannot be judged: " + lookup_failure);
                continue;
            }
            ++c.scope_checked;
            if (by_proof) {
                ++c.scope_proven;
                continue;
            }
            if (o == "local-to-file-scope") {
                violated(Violation::Scope, outcome, subject_of(d, nullptr), what + "; the PDB has a global record of its compiland there (file scope)");
            } else if (o == "other-compiland-unattributed") {
                violated(Violation::Scope, outcome, subject_of(d, nullptr),
                         what + "; the PDB has " + unattributed + " there, which no section contribution attributes to a compiland");
            } else {
                violated(Violation::Scope, outcome, subject_of(d, first), what + " but the PDB has: " + found);
            }
            continue;
        }
        ++c.scope_checked;
        // The records judged: the ones the planner can have paired (named like the static; clang can record an inlined
        // helper's static under the same name in two procedures at one address); every record there only when none is.
        bool same = false;
        std::string theirs;
        const char* shape = "";
        const pdb::SymbolView* judged = mine;
        const std::string base = static_base(d.name);
        std::vector<const pdb::SymbolView*> at_rva_records;
        for (auto r = lo; r != hi; ++r) {
            at_rva_records.push_back(r->second);
        }
        for (const pdb::SymbolView* candidate : records_to_judge(at_rva_records, mine, base)) {
            if (same) {
                break;
            }
            const pdb::SymbolView& v = *candidate;
            const bool local = v.parent_proc != pdb::kNoSymbol;
            same = local == ps.local && (!local || normalise_scope(v.parent_name) == normalise_scope(ps.function));
            theirs += (theirs.empty() ? "" : ", ") + describe(v);
            if (!same && *shape == 0) {
                shape = scope_shape(ps, v);
                judged = &v;
            }
        }
        if (!same && *shape == 0) {
            shape = "unjudged";  // no record was compared: a harness error, never expected (bind_known_findings.h)
        }
        if (mode().verbose) {
            std::fprintf(stderr, "WP71-PAIR %s %s by %s rva %s scope=%s: %s\n", label.c_str(), d.name.c_str(), to_string(d.source), hex(rva).c_str(),
                         same ? "same" : by_proof ? "proven" : "other", theirs.c_str());
        }
        if (same) {
            continue;
        }
        if (by_proof) {
            ++c.scope_proven;
            continue;
        }
        violated(Violation::Scope, shape, subject_of(d, judged),
                 label + " " + verdict + " '" + d.name + "' (" + (ps.local ? "in '" + ps.function + "'" : std::string("file scope")) + ") is paired by " +
                     to_string(d.source) + " with the record at rva " + hex(rva) + ": " + theirs);
    }
}

// ---- running one input as the pipeline does --------------------------------------------------------------------------

struct Inputs {
    std::shared_ptr<const pdb::PdbIndex> pdb;
    const coff::Object* object = nullptr;
    const pe::Image* image = nullptr;
    std::string object_name;
    std::string module_name;
    std::string compiland;
    bool prove_owners = false;
};

struct Planned {
    bool ok = false;
    BindPlan plan;
    std::vector<Diag> errors;
    std::string first_error;
};

Planned plan_once(const Inputs& in, const pdb::PdbIndex& index, InlineVerdictCache* cache, const std::map<std::string, std::string>& closures) {
    PlanInput p;
    p.object = in.object;
    p.object_name = in.object_name;
    p.module_pdb = &index;
    p.module_name = in.module_name;
    p.module_base = kBase;
    p.compiland = in.compiland;
    p.prove_inlined_owners = in.prove_owners;
    p.inline_verdicts = cache;
    p.closure_pairing = closures;
    Planned out;
    BindPlan partial;
    Result<BindPlan> r = plan_bind(p, &out.errors, &partial);
    out.ok = r.has_value();
    if (out.ok) {
        out.plan = std::move(*r);
    } else {
        out.first_error = r.error().id() + " " + r.error().message;
        out.plan = std::move(partial);
    }
    out.plan.stage_ms = PlanStageTimes{};  // evidence only, and never equal twice
    return out;
}

NarrowInput narrow_input(const Inputs& in, const BindPlan& plan) {
    NarrowInput ni;
    ni.object = in.object;
    ni.plan = &plan;
    ni.old_image = in.image;
    ni.load_base = kBase;
    ni.is_hooked = [](std::uint64_t) { return false; };
    const pdb::PdbIndex* index = in.pdb.get();
    ni.old_proc_size = [index](std::uint32_t rva) -> std::optional<std::uint32_t> {
        const Result<std::optional<pdb::SymbolView>> v = index->find_proc_by_rva(rva);
        if (!v || !v->has_value() || (*v)->rva != rva || (*v)->size == 0) {
            return std::nullopt;
        }
        return (*v)->size;
    };
    return ni;
}

void exercise_plan(const BindPlan& plan) {
    std::uint64_t acc = to_json(plan).size() + plan.summary_line("fuzz").size() + plan.imgrel_line("fuzz").size() + plan.binding_symbols().size();
    // A layout that places every section and slot the plan needs (the triples' range checks and lookups run on it).
    PatchLayout layout;
    layout.patch_base = kBase + 0x10000000ull;
    std::uint32_t at = 0x1000;
    for (const Fixup& f : plan.fixups) {
        if (f.section_index != 0 && layout.section_rva.emplace(f.section_index, at).second) {
            at += 0x10000;
        }
    }
    for (const ThunkEntry& t : plan.thunks) layout.symbol_rva.emplace(t.slot, at += 8);
    for (const PlaceholderEntry& p : plan.placeholders) layout.symbol_rva.emplace(p.name, at += 8);
    Result<std::vector<FixupTriple>> triples = make_fixup_triples(plan, layout);
    acc += triples ? to_json(*triples).size() : triples.error().code;
    fuzz::use(acc);
}

// Plans as pipeline.cpp does; returns the final plan and whether the pipeline would accept it.
Planned run_pipeline(const Inputs& in, bool* accepted) {
    Planned first = plan_once(in, *in.pdb, nullptr, {});
    *accepted = false;
    if (!first.ok) {
        return first;
    }
    if (!first.plan.lambda_sets.empty()) {
        LambdaPairing lambdas = pair_lambdas_by_code(narrow_input(in, first.plan));
        if (!lambdas.errors.empty()) {
            return first;
        }
        if (!lambdas.closure_pairing.empty()) {
            Planned again = plan_once(in, *in.pdb, nullptr, lambdas.closure_pairing);
            // The second plan is deterministic too.
            Planned twice = plan_once(in, *in.pdb, nullptr, lambdas.closure_pairing);
            if (canonical(again.ok, again.plan, again.errors, again.first_error) != canonical(twice.ok, twice.plan, twice.errors, twice.first_error)) {
                violated(Violation::Determinism, "closure-pairing", Subject{}, "the plan with the closure pairing of pair_lambdas_by_code differs between two runs");
            }
            if (!again.ok) {
                return again;
            }
            first = std::move(again);
        }
    }
    const NarrowInput ni = narrow_input(in, first.plan);
    bool refused = false;
    if (!first.plan.hashed_lambdas.empty()) {
        refused = !prove_hashed_lambdas(ni).empty() || refused;
    }
    if (!first.plan.bitmask_guards.empty()) {
        refused = !prove_bitmask_guards(ni).empty() || refused;
    }
    if (!first.plan.inlined_lambda_statics.empty() || !first.plan.inlined_owner_statics.empty()) {
        InlinedProcVerdicts verdicts;
        NarrowInput proof = ni;
        proof.follow_new_callees = true;
        const std::vector<Diag> lambdas = prove_inlined_lambda_statics(proof, &verdicts);
        const std::vector<Diag> owners = prove_inlined_owner_statics(proof, &verdicts);
        refused = refused || !lambdas.empty() || !owners.empty();
    }
    const NarrowResult narrowed = narrow_hooks(ni);
    fuzz::use(narrowed.hooks.size() + narrowed.decisions.size() + narrowed.planned + narrowed.dropped + bound_data_changes(ni).size());
    *accepted = !refused;
    return first;
}

// WP-72: the comparison of the object's types and variables with the PDB's, as the pipeline runs it after the plan; then the same again
// with what it introduced remembered, as the next reload would see it: nothing may differ from itself.
void check_layouts(const Inputs& in, const BindPlan& plan, Counters& c) {
    TypeLayoutInput li;
    li.object = in.object;
    li.object_name = in.object_name;
    li.module_pdb = in.pdb.get();
    li.plan = &plan;
    const TypeLayoutCheck first = check_type_layouts(li);
    c.counts["layouts.compared"] += first.types + first.variables != 0 ? 1 : 0;
    c.counts["layouts.refused"] += first.changes.empty() ? 0 : 1;
    const TypeLayoutCheck again = check_type_layouts(li);
    const auto text = [](const TypeLayoutCheck& k) {
        std::string out = std::to_string(k.types) + "/" + std::to_string(k.variables);
        for (const std::vector<Diag>* list : {&k.changes, &k.warnings}) {
            for (const Diag& d : *list) out += "\n" + d.format();
        }
        return out;
    };
    if (text(first) != text(again)) {
        violated(Violation::Determinism, "type-layouts", Subject{}, "the type comparison differs between two runs: " + text(first) + " | " + text(again));
    }
    li.patched.add(first.introduced);
    fuzz::use(check_type_layouts(li).types);
}

void run_container(const std::uint8_t* data, const fuzz::bind::Layout& l) {
    Counters& c = counters();
    ++c.containers;
    // The seed set the input comes from ("wp64" of "wp64/fx_ksame_11"): the replay's expectations count planned inputs per set.
    const std::string label(reinterpret_cast<const char*>(data + l.label), l.label_size);
    const std::string set = label.empty() ? std::string("unlabelled") : label.substr(0, label.find('/'));
    ++c.counts["inputs." + set];
    if (!write_scratch(data + l.pdb, l.pdb_size)) {
        return;
    }
    pdb::OpenOptions options;
    options.use_cache = false;
    Result<std::shared_ptr<const pdb::PdbIndex>> opened = pdb::PdbIndex::open_pdb(scratch_path(), options);
    if (!opened) {
        fuzz::use(opened.error().code);
        return;
    }
    const coff::ByteSpan obj_bytes(reinterpret_cast<const std::byte*>(data + l.obj), l.obj_size);
    Result<coff::Object> object = coff::Object::parse(obj_bytes);
    if (!object) {
        fuzz::use(object.error().code);
        return;
    }
    ++c.opened;
    std::optional<pe::Image> image;
    if (l.exe_size != 0) {
        Result<pe::Image> parsed = pe::Image::parse(pe::ByteSpan(reinterpret_cast<const std::byte*>(data + l.exe), l.exe_size), pe::ImageKind::OnDisk);
        if (parsed) {
            image.emplace(std::move(*parsed));
        }
    }
    Inputs in;
    in.pdb = *opened;
    in.object = &*object;
    in.image = image ? &*image : nullptr;
    in.compiland.assign(reinterpret_cast<const char*>(data + l.name), l.name_size);
    in.object_name = "patch.obj";
    in.module_name = "old.exe";
    in.prove_owners = (l.flags & fuzz::bind::kFlagProveOwners) != 0;

    const bool trace = (l.flags & fuzz::bind::kFlagTrace) != 0;
    if (trace) {
        set_log_level(LogLevel::Trace);  // every decision is formatted (into a sink that drops it)
    }
    bool accepted = false;
    const Planned final_plan = run_pipeline(in, &accepted);
    if (trace) {
        set_log_level(LogLevel::Off);
    }

    // Determinism: the first plan again, from the PDB opened anew, and with an inline-verdict cache empty and then filled.
    const Planned a = plan_once(in, *in.pdb, nullptr, {});
    const std::string ca = canonical(a.ok, a.plan, a.errors, a.first_error);
    {
        Result<std::shared_ptr<const pdb::PdbIndex>> again = pdb::PdbIndex::open_pdb(scratch_path(), options);
        if (again) {
            const Planned b = plan_once(in, **again, nullptr, {});
            if (canonical(b.ok, b.plan, b.errors, b.first_error) != ca) {
                violated(Violation::Determinism, "reopened", Subject{}, "the plan differs when the same PDB is opened again (first: " + (a.ok ? std::string("planned") : a.first_error) +
                                                     "; second: " + (b.ok ? std::string("planned") : b.first_error) + ")");
            }
        }
    }
    InlineVerdictCache cache;
    const Planned cold = plan_once(in, *in.pdb, &cache, {});
    const Planned warm = plan_once(in, *in.pdb, &cache, {});
    if (canonical(cold.ok, cold.plan, cold.errors, cold.first_error) != ca) {
        violated(Violation::Determinism, "cache-cold", Subject{}, "the plan differs with an empty inline-verdict cache");
    }
    if (canonical(warm.ok, warm.plan, warm.errors, warm.first_error) != ca) {
        violated(Violation::Determinism, "cache-warm", Subject{}, "the plan differs with an inline-verdict cache filled by the same input (" + std::to_string(cache.size()) + " verdicts)");
    }

    exercise_plan(final_plan.plan);
    if (!final_plan.ok) {
        if (mode().verbose) {
            std::fprintf(stderr, "WP71-REFUSED %s %s\n", label.c_str(), final_plan.first_error.c_str());
        }
        return;
    }
    ++c.planned;
    ++c.counts["planned." + set];
    if (mode().verbose) {
        std::fprintf(stderr, "WP71-PLANNED %s\n", label.c_str());
    }
    check_layouts(in, final_plan.plan, c);
    check_pairings(final_plan.plan, *in.pdb, accepted, "input='" + label + "' compiland='" + in.compiland + "'");
}

}  // namespace

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
    static const bool quiet = [] {
        set_log_sink(&discard_log, nullptr);
        set_log_level(LogLevel::Off);
        self_check_records_to_judge();
        return true;
    }();
    fuzz::use(quiet ? 1 : 0);
    ++counters().inputs;
    g_input = data;
    g_input_size = size;
    fuzz::bind::Layout l;
    if (fuzz::bind::parse_layout(data, size, &l)) {
        run_container(data, l);
    } else {
        // Not a container: the bytes as a patch object, planned against nothing (the planner refuses without a PDB).
        Result<coff::Object> object = coff::Object::parse(coff::ByteSpan(reinterpret_cast<const std::byte*>(data), size));
        if (object) {
            PlanInput p;
            p.object = &*object;
            p.object_name = "patch.obj";
            Result<BindPlan> r = plan_bind(p);
            fuzz::use(r ? 1 : r.error().code);
        }
    }
    g_input = nullptr;
    g_input_size = 0;
    return 0;
}

// The structure-aware mutator (bind_mutator.h). Inputs that are no container are mutated by libFuzzer's own mutator.
#if defined(CML_FUZZ_LIBFUZZER)
extern "C" std::size_t LLVMFuzzerCustomMutator(std::uint8_t* data, std::size_t size, std::size_t max_size, unsigned int seed) {
    const std::size_t n = cml::fuzz::bind::mutate_container(data, size, seed, &LLVMFuzzerMutate);
    return n != 0 ? n : LLVMFuzzerMutate(data, size, max_size);
}
#endif
