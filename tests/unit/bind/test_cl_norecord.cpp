// WP-69 (R-80, ADR-0049): under cl a lambda's static that the old image may record nowhere is refused, never reset.
//
// cl /O2 inlines a lambda whose call operator only returns its static's address (`[]() -> int& { static int x = 5; return x; }`)
// without an S_INLINESITE: the caller's procedure lists the call operator in its S_INLINEES record and nothing else. With
// /OPT:REF the out-of-line call operator is dropped with the only record of the static. The static still lives in the
// compiland's .data (constant) or .bss (zero) and the caller's code uses its address, but no record, public or global names it
// (the probe of docs/wp/WP-69.md, cl 19.44 and 19.52: WP-66's d6 and its variants). Until WP-69 the patch's static was decided
// new and the reload reset the running object. Since review round 1 the rule fails closed: a lambda's static (generic lambdas
// included) that would be new is refused (CML3207) unless the old compiland is provably clang-cl's, or keeps a procedure of the
// static's own call operator and of every call operator it is nested in (a kept call operator records every static of its
// lambda, so a name it does not record is new), or (d, ruling on 6cc3c9d) the old compiland is cl's and its recorded command
// line proves inlining off (/Od, or /Ob0 last): then a lambda without a kept call operator never ran. With inlining on, statics
// new to a lambda whose call operator was dropped, and those of a lambda new to the edit, are refused with the rest: the
// accepted over-refusal.
//
// The inputs are real: tests/unit/bind/wp69/<case>.{exe,pdb} (cl /O2 /Ob2 /Z7 and link /DEBUG:FULL /OPT:REF /OPT:ICF without a
// CRT; <case>.noref.* with /OPT:NOREF; d6_zo with /Zo-; *_od with /Od and *_ob0 with /O2 /Ob0 instead of /O2 /Ob2) and <case>.patch.obj, built on windows-2022 by
// tests/unit/bind/wp69/build.ps1.
#include <algorithm>
#include <cstdio>
#include <fstream>
#include <functional>
#include <iterator>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "cml/coff/coff.h"
#include "cml/core/bind_plan.h"
#include "cml/core/hook_narrowing.h"
#include "cml/pdb/index.h"
#include "cml/pe/pe.h"
#include "doctest.h"

using namespace cml;
using namespace cml::core;
using namespace cml::core::bind;

namespace {

bool contains(const std::string& hay, const std::string& needle) { return hay.find(needle) != std::string::npos; }

std::string path_of(const std::string& name) { return std::string(CML_BIND_WP69_DIR) + "/" + name; }

std::vector<std::byte> read_file(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    REQUIRE_MESSAGE(in.good(), path);
    const std::vector<char> raw((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    std::vector<std::byte> out(raw.size());
    std::transform(raw.begin(), raw.end(), out.begin(), [](char c) { return static_cast<std::byte>(c); });
    return out;
}

// One case planned and proven as the pipeline does (WP-66's harness): `stem` names the image ("<case>" or "<case>.noref"),
// `pdb_path` replaces its PDB (a rewritten copy).
struct Case {
    std::string name;
    std::shared_ptr<const pdb::PdbIndex> pdb;
    std::vector<std::byte> object_bytes;
    std::unique_ptr<coff::Object> object;
    std::unique_ptr<pe::OwnedImage> image;
    bool planned = false;
    BindPlan plan;
    std::vector<Diag> plan_errors;
    std::vector<Diag> lambda_proof;
    std::vector<Diag> owner_proof;

    explicit Case(const std::string& n, const std::string& stem = std::string(), const std::string& pdb_path = std::string(),
                  const std::string& obj_path = std::string())
        : name(n) {
        const std::string image_stem = stem.empty() ? n : stem;
        auto p = pdb::PdbIndex::open_pdb(pdb_path.empty() ? path_of(image_stem + ".pdb") : pdb_path);
        REQUIRE_MESSAGE(p.has_value(), p.error().message);
        pdb = *p;
        object_bytes = read_file(obj_path.empty() ? path_of(n + ".patch.obj") : obj_path);
        auto o = coff::Object::parse(coff::ByteSpan(object_bytes.data(), object_bytes.size()));
        REQUIRE_MESSAGE(o.has_value(), o.error().message);
        object = std::make_unique<coff::Object>(std::move(*o));
        auto img = pe::load_image_file(path_of(image_stem + ".exe"));
        REQUIRE_MESSAGE(img.has_value(), img.error().message);
        image = std::make_unique<pe::OwnedImage>(std::move(*img));

        PlanInput in;
        in.object = object.get();
        in.object_name = n + ".patch.obj";
        in.module_pdb = pdb.get();
        in.module_name = image_stem + ".exe";
        in.module_base = 0x140000000ull;
        in.compiland = n + ".old.obj";
        in.prove_inlined_owners = true;
        BindPlan partial;
        auto r = plan_bind(in, &plan_errors, &partial);
        planned = r.has_value();
        plan = planned ? std::move(*r) : std::move(partial);

        NarrowInput ni;
        ni.object = object.get();
        ni.plan = &plan;
        ni.old_image = &image->image;
        ni.load_base = 0x140000000ull;
        ni.is_hooked = [](std::uint64_t) { return false; };
        const pdb::PdbIndex* index = pdb.get();
        ni.old_proc_size = [index](std::uint32_t rva) -> std::optional<std::uint32_t> {
            const Result<std::optional<pdb::SymbolView>> v = index->find_proc_by_rva(rva);
            if (!v || !v->has_value() || (*v)->rva != rva || (*v)->size == 0) {
                return std::nullopt;
            }
            return (*v)->size;
        };
        InlinedProcVerdicts verdicts;
        lambda_proof = prove_inlined_lambda_statics(ni, &verdicts);
        owner_proof = prove_inlined_owner_statics(ni, &verdicts);
    }

    bool accepted() const { return planned && lambda_proof.empty() && owner_proof.empty(); }
    const SymbolDecision& decision(const std::string& symbol) const {
        const SymbolDecision* d = plan.find_decision(symbol);
        REQUIRE_MESSAGE(d != nullptr, symbol);
        return *d;
    }
    std::string errors() const {
        std::string out;
        for (const std::vector<Diag>* list : {&plan_errors, &lambda_proof, &owner_proof}) {
            for (const Diag& d : *list) {
                out += d.id() + " " + d.message + "\n";
            }
        }
        return out;
    }
    // The planner's WP-69 refusals: CML3207 naming `symbol` and the call operator's missing procedure.
    std::size_t norecord_refusals(const std::string& symbol = std::string()) const {
        return static_cast<std::size_t>(std::count_if(plan_errors.begin(), plan_errors.end(), [&](const Diag& d) {
            return d.code == 3207 && contains(d.message, "cl records the static of an inlined lambda that needs no initialisation code") && (symbol.empty() || contains(d.message, symbol));
        }));
    }
};

// The procedure `proc` of the case's compiland.
pdb::SymbolView proc_of(const pdb::PdbIndex& pdb, const std::string& compiland, const std::string& proc) {
    std::vector<std::uint32_t> cis = pdb.compilands_by_object_name(compiland);
    if (cis.empty()) {
        cis = pdb.compilands_by_object_stem(compiland);
    }
    REQUIRE(cis.size() == 1);
    REQUIRE(pdb.load_compiland(cis[0]).has_value());
    const auto syms = pdb.compiland_symbols(cis[0]);
    REQUIRE(syms.has_value());
    for (const pdb::SymbolView& v : *syms) {
        if (pdb::is_proc_kind(v.kind) && v.name == proc) {
            return v;
        }
    }
    FAIL("no procedure " << proc);
    return {};
}

// A copy of an input with `mutate` applied, written to the work directory; returns its path.
std::string rewritten(const std::string& input, const std::string& out_name, const std::function<void(std::vector<std::byte>&)>& mutate) {
    std::vector<std::byte> bytes = read_file(path_of(input));
    mutate(bytes);
    const std::string path = std::string(CML_BIND_WP69_WORK) + "/" + out_name;
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    REQUIRE(out.good());
    out.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    return path;
}

// The offsets where `pattern` occurs (-1: any byte).
std::vector<std::size_t> find_all(const std::vector<std::byte>& bytes, const std::vector<int>& pattern) {
    std::vector<std::size_t> out;
    for (std::size_t k = 0; k + pattern.size() <= bytes.size(); ++k) {
        bool hit = true;
        for (std::size_t j = 0; hit && j < pattern.size(); ++j) {
            hit = pattern[j] < 0 || static_cast<int>(bytes[k + j]) == pattern[j];
        }
        if (hit) {
            out.push_back(k);
        }
    }
    return out;
}

// Every occurrence of `from` replaced by `to` (same length).
void replace_text(std::vector<std::byte>& b, const std::string& from, const std::string& to) {
    REQUIRE(from.size() == to.size());
    const std::vector<std::size_t> at = find_all(b, std::vector<int>(from.begin(), from.end()));
    REQUIRE(!at.empty());
    for (const std::size_t k : at) {
        for (std::size_t j = 0; j < to.size(); ++j) {
            b[k + j] = static_cast<std::byte>(to[j]);
        }
    }
}

// d6's one S_INLINEES record (reclen 10, kind 0x1168, count 1, then the call operator's id): its offset in the PDB.
std::size_t inlinees_record(const std::vector<std::byte>& b) {
    const std::vector<std::size_t> at = find_all(b, {0x0A, 0x00, 0x68, 0x11, 0x01, 0x00, 0x00, 0x00});
    REQUIRE(at.size() == 1);
    return at[0];
}

const char* const kX = "?x@?1???R<lambda_1>@?1??f@@YAXXZ@QEBAAEAHXZ@4HA";
const char* const kNoProc = "keeps no procedure of its lambda's call operator";

void check_new(const Case& c, const std::string& symbol) {
    CAPTURE(symbol);
    CHECK(c.decision(symbol).decision == DecisionKind::PatchNewData);
}

// The one refusal of a case: WP-69's, naming `symbol`, its message containing `why`.
void check_refused(const Case& c, const std::string& symbol, const std::string& why = kNoProc) {
    CAPTURE(symbol);
    CHECK_FALSE(c.accepted());
    CHECK(c.norecord_refusals(symbol) == 1);
    const auto it = std::find_if(c.plan_errors.begin(), c.plan_errors.end(), [&](const Diag& d) { return contains(d.message, symbol); });
    REQUIRE(it != c.plan_errors.end());
    CHECK(contains(it->message, why));
    CHECK(contains(it->what_to_do, "/OPT:NOREF"));
    CHECK(contains(it->what_to_do, "/Ob0"));
    check_new(c, symbol);
}

}  // namespace

TEST_CASE("WP-69: cml_pdb reads the call operator cl lists in S_INLINEES where it wrote no inline site (d6)") {
    const auto pdb = pdb::PdbIndex::open_pdb(path_of("d6_const_edit.pdb"));
    REQUIRE(pdb.has_value());
    const pdb::SymbolView f = proc_of(**pdb, "d6_const_edit.old.obj", "f");
    const auto pi = (*pdb)->proc_inlinees(f);
    REQUIRE(pi.has_value());
    CHECK(pi->sites == 0);  // no S_INLINESITE: the inlined call operator is only the static's address
    CHECK(pi->inlinees.empty());
    CHECK(pi->listed_readable);
    REQUIRE(pi->listed.size() == 1);
    const pdb::PdbIndex::Inlinee& e = pi->listed[0];
    REQUIRE(e.readable);
    CHECK(e.member);
    CHECK(e.name == "operator()");
    CHECK(contains(e.class_unique, ".?AV<lambda_1>@?1??f@@YAXXZ@"));
    CHECK(e.sites == 0);
    // And the old compiland records no `x` at all (the patch's static has no candidate).
    std::vector<std::uint32_t> cis = (*pdb)->compilands_by_object_name("d6_const_edit.old.obj");
    REQUIRE(cis.size() == 1);
    const auto syms = (*pdb)->compiland_symbols(cis[0]);
    REQUIRE(syms.has_value());
    CHECK(std::none_of(syms->begin(), syms->end(), [](const pdb::SymbolView& v) { return pdb::is_data_kind(v.kind) && v.name == "x"; }));
}

TEST_CASE("WP-69: the S_INLINEES reader marks what it cannot read") {
    const auto listed = [](const std::string& pdb_path) {
        const auto pdb = pdb::PdbIndex::open_pdb(pdb_path);
        REQUIRE(pdb.has_value());
        const pdb::SymbolView f = proc_of(**pdb, "d6_const_edit.old.obj", "f");
        const auto pi = (*pdb)->proc_inlinees(f);
        REQUIRE(pi.has_value());
        return *pi;
    };
    SUBCASE("an id with no IPI record: listed, unreadable") {
        const std::string pdb = rewritten("d6_const_edit.pdb", "wp69_d6_badid.pdb", [](std::vector<std::byte>& b) {
            const std::size_t at = inlinees_record(b);
            b[at + 8] = static_cast<std::byte>(0xF0);  // the id: 0x7FF0 (no such IPI record)
            b[at + 9] = static_cast<std::byte>(0x7F);
        });
        const pdb::PdbIndex::ProcInlinees pi = listed(pdb);
        REQUIRE(pi.listed.size() == 1);
        CHECK_FALSE(pi.listed[0].readable);
        // The plan does not depend on the list (it refuses for want of a kept call operator either way).
        const Case c("d6_const_edit", std::string(), pdb);
        CAPTURE(c.errors());
        check_refused(c, kX);
    }
    SUBCASE("a record shorter than its count: cut, and not readable") {
        const std::string pdb = rewritten("d6_const_edit.pdb", "wp69_d6_count.pdb", [](std::vector<std::byte>& b) {
            b[inlinees_record(b) + 4] = static_cast<std::byte>(0x05);  // count 5 in a record with room for one
        });
        const pdb::PdbIndex::ProcInlinees pi = listed(pdb);
        CHECK_FALSE(pi.listed_readable);
        CHECK(pi.listed.size() == 1);
        const Case c("d6_const_edit", std::string(), pdb);
        CAPTURE(c.errors());
        check_refused(c, kX);
    }
    SUBCASE("an S_INLINEES below the procedure's own level (review of 14a7e81): not read, and the list is not readable") {
        // f's S_FRAMEPROC (right in front of the S_INLINEES) becomes an S_BLOCK32 and the S_UDT behind it an S_END: the
        // S_INLINEES then lies in a block of f.
        const std::string pdb = rewritten("d6_const_edit.pdb", "wp69_d6_nested.pdb", [](std::vector<std::byte>& b) {
            const std::size_t at = inlinees_record(b);
            REQUIRE(at >= 32);
            REQUIRE(static_cast<int>(b[at - 32]) == 0x1E);
            REQUIRE(static_cast<int>(b[at - 30]) == 0x12);
            REQUIRE(static_cast<int>(b[at - 29]) == 0x10);
            b[at - 30] = static_cast<std::byte>(0x03);  // S_BLOCK32 (0x1103)
            b[at - 29] = static_cast<std::byte>(0x11);
            REQUIRE(static_cast<int>(b[at + 14]) == 0x08);
            REQUIRE(static_cast<int>(b[at + 15]) == 0x11);
            b[at + 14] = static_cast<std::byte>(0x06);  // S_END (0x0006)
            b[at + 15] = static_cast<std::byte>(0x00);
        });
        const pdb::PdbIndex::ProcInlinees pi = listed(pdb);
        CHECK_FALSE(pi.listed_readable);
        CHECK(pi.listed.empty());
    }
}

TEST_CASE("WP-69: a lambda's static recorded nowhere under /OPT:REF is refused, not reset") {
    for (const char* name : {"d6_const_edit", "z1_zero_edit", "d6_zo", "s1_const_same", "r1_renamed", "n1_new_static", "q2_kept_by_pointer_edit",
                             "q3_in_call_edit", "p2_call_inlined_edit"}) {
        // d6 (constant), z1 (zero, .bss), d6 with /Zo-, s1 (f unchanged), r1 (renamed), n1 (truly new), q2 (inlined into f and the
        // kept static invoker), q3 (inlined into a kept call<L>), p2 (call<L> inlined into f and dropped as well; 14a7e81: reset)
        SUBCASE(name) {
            const Case c(name);
            CAPTURE(c.errors());
            check_refused(c, kX);
        }
    }
    SUBCASE("o1: a class type with a constant aggregate initialiser") {
        const Case c("o1_obj_const_edit");
        CAPTURE(c.errors());
        check_refused(c, "?x@?1???R<lambda_1>@?1??f@@YAXXZ@QEBAAEAUObj@@XZ@4U3@A");
    }
    SUBCASE("m1: two lambdas of f, each with a constant x: both refused") {
        const Case c("m1_two_lambdas_edit");
        CAPTURE(c.errors());
        CHECK(c.norecord_refusals() == 2);
        CHECK(c.norecord_refusals(kX) == 1);
        CHECK(c.norecord_refusals("?x@?1???R<lambda_2>@?1??f@@YAXXZ@QEBAAEAHXZ@4HA") == 1);
    }
    SUBCASE("n2: a static new to a lambda with code of its own (an inline site without a record of the name)") {
        const Case c("n2_new_static_site");
        CAPTURE(c.errors());
        check_refused(c, "?x@?1???R<lambda_1>@?1??f@@YAXXZ@QEBAAEAHH@Z@4HA");
    }
    SUBCASE("p1: the lambda lies in an internal get() that f inlined and /OPT:REF dropped: f lists only get (14a7e81: reset)") {
        const Case c("p1_get_wrapper_edit");
        CAPTURE(c.errors());
        check_refused(c, "?x@?1???R<lambda_1>@?1??get@@YAAEAHXZ@QEBAAEAHXZ@4HA");
    }
    SUBCASE("q1: the static of a nested lambda (f lists only the outer call operator)") {
        const Case c("q1_nested_const_edit");
        CAPTURE(c.errors());
        check_refused(c, "?x@?1???R<lambda_1>@?1???R1?1??f@@YAXXZ@QEBAAEAHXZ@QEBAAEAHXZ@4HA");
    }
    SUBCASE("w1: a generic lambda, `??$?RH@<lambda_1>` (14a7e81: never a candidate, reset)") {
        const Case c("w1_generic_edit");
        CAPTURE(c.errors());
        check_refused(c, "?x@?1???$?RH@<lambda_1>@?1??f@@YAXXZ@QEBAAEAHH@Z@4HA", "a generic lambda");
    }
    SUBCASE("k1: a lambda new to the edit (its closure has no old call operator): refused, the accepted over-refusal") {
        const Case c("k1_new_lambda");
        CAPTURE(c.errors());
        CHECK(c.norecord_refusals() == 2);
        CHECK(c.norecord_refusals("?y@?1???R<lambda_2>@?1??f@@YAXXZ@QEBAAEAHXZ@4HA") == 1);
    }
}

TEST_CASE("WP-69: a kept call operator records its lambda's statics (/OPT:NOREF)") {
    SUBCASE("d6, p1 /OPT:NOREF: x bound to the record in the kept call operator, as on main") {
        for (const char* name : {"d6_const_edit", "p1_get_wrapper_edit"}) {
            CAPTURE(name);
            const Case c(name, std::string(name) + ".noref");
            CAPTURE(c.errors());
            CHECK(c.accepted());
            CHECK(c.norecord_refusals() == 0);
            const std::string x = std::string(name) == "d6_const_edit" ? kX : "?x@?1???R<lambda_1>@?1??get@@YAAEAHXZ@QEBAAEAHXZ@4HA";
            CHECK(c.decision(x).decision == DecisionKind::BindOldData);
            CHECK(c.decision(x).old_address.rva == 0x3000);
        }
    }
    SUBCASE("n1 /OPT:NOREF: the kept call operator records no x: new, as on main (no over-refusal)") {
        const Case c("n1_new_static", "n1_new_static.noref");
        CAPTURE(c.errors());
        CHECK(c.accepted());
        check_new(c, kX);
        CHECK(c.norecord_refusals() == 0);
    }
    SUBCASE("k1 /OPT:NOREF: the new lambda's static is refused even so (its closure has no old call operator)") {
        const Case c("k1_new_lambda", "k1_new_lambda.noref");
        CAPTURE(c.errors());
        CHECK(c.norecord_refusals("?y@?1???R<lambda_2>@?1??f@@YAXXZ@QEBAAEAHXZ@4HA") == 1);
        CHECK(c.decision(kX).decision == DecisionKind::BindOldData);  // the old lambda's x keeps its record
    }
    SUBCASE("w1 /OPT:NOREF: the generic lambda's x is refused by WP-52's reset rule, as on main (not WP-69's)") {
        const Case c("w1_generic_edit", "w1_generic_edit.noref");
        CAPTURE(c.errors());
        CHECK_FALSE(c.accepted());
        CHECK(c.norecord_refusals() == 0);
    }
    // q1 /OPT:NOREF with the patch's inner static renamed x -> w (a static new to the inner lambda): both call operators are
    // kept, so w is new; with the outer one taken away (its procedure's name rewritten so that it is no call operator), w is
    // refused for the call operator of the lambda it is nested in.
    const char* const inner_w = "?w@?1???R<lambda_1>@?1???R1?1??f@@YAXXZ@QEBAAEAHXZ@QEBAAEAHXZ@4HA";
    const std::string obj = rewritten("q1_nested_const_edit.patch.obj", "wp69_q1_w.patch.obj",
                                      [](std::vector<std::byte>& b) { replace_text(b, "?x@?1???R<lambda_1>@?1???R1", "?w@?1???R<lambda_1>@?1???R1"); });
    SUBCASE("q1 /OPT:NOREF, a static new to the inner lambda: both call operators kept, new") {
        const Case c("q1_nested_const_edit", "q1_nested_const_edit.noref", std::string(), obj);
        CAPTURE(c.errors());
        CHECK(c.norecord_refusals() == 0);
        check_new(c, inner_w);
    }
    SUBCASE("q1 /OPT:NOREF without the outer call operator's procedure: refused for the lambda it is nested in") {
        const std::string pdb = rewritten("q1_nested_const_edit.noref.pdb", "wp69_q1_noouter.pdb", [](std::vector<std::byte>& b) {
            // The outer call operator's record names "`f'::`2'::<lambda_1>::operator()" (NUL-terminated); the inner one's name
            // contains it followed by a quote. Only the procedure records' names are rewritten (the globals' S_LPROCREF too).
            const std::string from = std::string("`f'::`2'::<lambda_1>::operator()") + '\0';
            const std::string to = std::string("`f'::`2'::<lambda_1>::operatoX()") + '\0';
            const std::vector<std::size_t> at = find_all(b, std::vector<int>(from.begin(), from.end()));
            REQUIRE(!at.empty());
            for (const std::size_t k : at) {
                REQUIRE(k > 0);
                if (static_cast<char>(b[k - 1]) == '`') {
                    continue;  // (part of the inner name)
                }
                for (std::size_t j = 0; j < to.size(); ++j) {
                    b[k + j] = static_cast<std::byte>(to[j]);
                }
            }
        });
        const Case c("q1_nested_const_edit", "q1_nested_const_edit.noref", pdb, obj);
        CAPTURE(c.errors());
        check_refused(c, inner_w, "the lambda it is nested in");
    }
}

TEST_CASE("WP-69: shapes WP-69 does not act on are decided as on main") {
    SUBCASE("t1: a lambda with code of its own: its constant statics are recorded in its inline site and bound by it") {
        const Case c("t1_two_and_own_edit");
        CAPTURE(c.errors());
        CHECK(c.accepted());
        for (const char* s : {"?x@?1???R<lambda_1>@?1??f@@YAXXZ@QEBAAEAHXZ@4HA", "?y@?1???R<lambda_1>@?1??f@@YAXXZ@QEBAAEAHXZ@4HA"}) {
            CAPTURE(s);
            CHECK(c.decision(s).decision == DecisionKind::BindOldData);
            CHECK(c.decision(s).source == BindSource::CompilandInlineSite);
        }
        CHECK(c.decision("?z@?1??f@@YAXXZ@4HA").decision == DecisionKind::BindOldData);
    }
    SUBCASE("h1: a static helper's constant static, inlined the same way, is not a lambda's: new, as on main (deferred)") {
        const Case c("h1_helper_const_edit");
        CAPTURE(c.errors());
        CHECK(c.accepted());
        check_new(c, "?x@?1??h@@YAAEAHXZ@4HA");
        CHECK(c.norecord_refusals() == 0);
    }
}

TEST_CASE("WP-69: only a compiland that is provably clang-cl's is left alone") {
    SUBCASE("the old compiland's S_COMPILE3 names clang: WP-69 does not run (x new, as on main)") {
        const std::string pdb = rewritten("d6_const_edit.pdb", "wp69_d6_clang.pdb", [](std::vector<std::byte>& b) {
            replace_text(b, "Microsoft (R) Optimizing Compiler", "clang version 18.1.3 (WP-69 test)");
        });
        const Case c("d6_const_edit", std::string(), pdb);
        CAPTURE(c.errors());
        CHECK(c.accepted());
        check_new(c, kX);
        CHECK(c.norecord_refusals() == 0);
    }
    SUBCASE("no S_COMPILE3 at all (the records turned into S_SKIP): refused") {
        const std::string pdb = rewritten("d6_const_edit.pdb", "wp69_d6_nocompile3.pdb", [](std::vector<std::byte>& b) {
            // S_COMPILE3 of cl 19.44 for x64: the kind, the flags (any), machine 0xD0, front end 19.44.
            const std::vector<std::size_t> at = find_all(b, {0x3C, 0x11, -1, -1, -1, -1, 0xD0, 0x00, 0x13, 0x00, 0x2C, 0x00});
            REQUIRE(!at.empty());
            for (const std::size_t k : at) {
                b[k] = static_cast<std::byte>(0x07);  // S_SKIP
                b[k + 1] = static_cast<std::byte>(0x00);
            }
        });
        const Case c("d6_const_edit", std::string(), pdb);
        CAPTURE(c.errors());
        check_refused(c, kX, "without an S_COMPILE3 record");
    }
}

TEST_CASE("WP-69 (d): cl without inlining (/Od, /O2 /Ob0): a lambda new to the edit has a new static") {
    // k2: f gains a second lambda (another signature than the first) with `static int y`. Without inlining every lambda that
    // was called kept its call operator, so a lambda with none never ran.
    const char* const y = "?y@?1???R<lambda_2>@?1??f@@YAXXZ@QEBAAEAHH@Z@4HA";
    for (const char* name : {"k2_new_lambda_sig_od", "k2_new_lambda_sig_ob0"}) {
        for (const bool noref : {false, true}) {
            const std::string stem = std::string(name) + (noref ? ".noref" : "");
            SUBCASE(stem.c_str()) {
                const Case c(name, stem);
                CAPTURE(c.errors());
                // (The plan is refused by WP-37's CML3214 for the second call operator, as on main: a new lambda next to an old
                // one; WP-69 refuses nothing.)
                CHECK(c.norecord_refusals() == 0);
                CHECK(std::all_of(c.plan_errors.begin(), c.plan_errors.end(), [](const Diag& d) { return d.code == 3214; }));
                check_new(c, y);
                CHECK(c.decision(kX).decision == DecisionKind::BindOldData);  // the called old lambda kept its call operator and record
            }
        }
    }
    // k3: f had no lambda and gains one with `static int y` (so WP-37 has no old call operator to pair it with): the whole plan
    // is accepted without inlining, under /OPT:REF and /OPT:NOREF, and refused at /O2.
    const char* const y3 = "?y@?1???R<lambda_1>@?1??f@@YAXXZ@QEBAAEAHXZ@4HA";
    for (const char* name : {"k3_first_lambda_od", "k3_first_lambda_ob0"}) {
        for (const bool noref : {false, true}) {
            const std::string stem = std::string(name) + (noref ? ".noref" : "");
            SUBCASE(stem.c_str()) {
                const Case c(name, stem);
                CAPTURE(c.errors());
                CHECK(c.accepted());
                check_new(c, y3);
            }
        }
    }
    for (const char* stem : {"k3_first_lambda_o2", "k3_first_lambda_o2.noref"}) {
        SUBCASE(stem) {
            const Case c("k3_first_lambda_o2", stem);
            CAPTURE(c.errors());
            check_refused(c, y3);
        }
    }
    SUBCASE("d6 built with /Od: the called lambda's call operator is kept also with /OPT:REF, and records x") {
        for (const char* stem : {"d6_od", "d6_od.noref"}) {
            CAPTURE(stem);
            const Case c("d6_od", stem);
            CAPTURE(c.errors());
            CHECK(c.accepted());
            CHECK(c.decision(kX).decision == DecisionKind::BindOldData);
        }
    }
    SUBCASE("k2 built with /O2 (/Ob2): refused, as k1") {
        const Case c("k2_new_lambda_sig_o2");
        CAPTURE(c.errors());
        CHECK(c.norecord_refusals(y) == 1);
    }
    SUBCASE("k1 built with /Od: WP-69 lets the new lambda's y be new (the plan is refused by WP-37's CML3214, as on main)") {
        const Case c("k1_new_lambda_od", "k1_new_lambda_od");
        CAPTURE(c.errors());
        CHECK(c.norecord_refusals() == 0);
        check_new(c, "?y@?1???R<lambda_2>@?1??f@@YAXXZ@QEBAAEAHXZ@4HA");
    }
    // The recorded command line cannot be read: the S_BUILDINFO records turned into S_SKIP (no command line anywhere), or naming
    // an id the IPI stream does not hold.
    SUBCASE("k2 /Od without an S_BUILDINFO: refused") {
        const std::string pdb = rewritten("k2_new_lambda_sig_od.pdb", "wp69_k2_nobuildinfo.pdb", [](std::vector<std::byte>& b) {
            const std::vector<std::size_t> at = find_all(b, {0x06, 0x00, 0x4C, 0x11});
            REQUIRE(!at.empty());
            for (const std::size_t k : at) {
                b[k + 2] = static_cast<std::byte>(0x07);  // S_SKIP
                b[k + 3] = static_cast<std::byte>(0x00);
            }
        });
        const Case c("k2_new_lambda_sig_od", std::string(), pdb);
        CAPTURE(c.errors());
        check_refused(c, y);
    }
    SUBCASE("k2 /Od with an S_BUILDINFO naming no IPI record: refused") {
        const std::string pdb = rewritten("k2_new_lambda_sig_od.pdb", "wp69_k2_badbuildinfo.pdb", [](std::vector<std::byte>& b) {
            const std::vector<std::size_t> at = find_all(b, {0x06, 0x00, 0x4C, 0x11});
            REQUIRE(!at.empty());
            for (const std::size_t k : at) {
                b[k + 4] = static_cast<std::byte>(0xF0);  // the id: 0x7FF0
                b[k + 5] = static_cast<std::byte>(0x7F);
                b[k + 6] = static_cast<std::byte>(0x00);
                b[k + 7] = static_cast<std::byte>(0x00);
            }
        });
        const Case c("k2_new_lambda_sig_od", std::string(), pdb);
        CAPTURE(c.errors());
        check_refused(c, y);
    }
}
