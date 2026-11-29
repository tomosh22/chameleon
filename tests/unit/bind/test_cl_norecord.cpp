// WP-69 (R-80, ADR-0049): under cl a lambda's static that the old image records nowhere is refused, never reset.
//
// cl /O2 inlines a lambda whose call operator only returns its static's address (`[]() -> int& { static int x = 5; return x; }`)
// without an S_INLINESITE: the caller's procedure lists the call operator in its S_INLINEES record and nothing else. With
// /OPT:REF the out-of-line call operator is dropped with the only record of the static. The static still lives in the
// compiland's .data (constant) or .bss (zero) and the caller's code uses its address, but no record, public or global names it
// (the probe of docs/wp/WP-69.md, cl 19.44 and 19.52: WP-66's d6 and its variants). Until WP-69 the patch's static was decided
// new and the reload reset the running object. Now, under cl, a lambda's static that would be new while its closure's call
// operator was inlined into an old procedure (an inline site, or an S_INLINEES entry) and no procedure of that call operator is
// kept is refused (CML3207). A kept call operator (/OPT:NOREF) records every static of its lambda, so a name it does not record
// is new. A static truly new to the edit in an inlined lambda is refused with the rest: the accepted over-refusal.
//
// The inputs are real: tests/unit/bind/wp69/<case>.{exe,pdb} (cl /O2 /Ob2 /Z7 and link /DEBUG:FULL /OPT:REF /OPT:ICF without a
// CRT; <case>.noref.* with /OPT:NOREF) and <case>.patch.obj, built on windows-2022 by tests/unit/bind/wp69/build.ps1.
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

// The offsets where `pattern` occurs.
std::vector<std::size_t> find_all(const std::vector<std::byte>& bytes, const std::vector<int>& pattern) {
    std::vector<std::size_t> out;
    for (std::size_t k = 0; k + pattern.size() <= bytes.size(); ++k) {
        bool hit = true;
        for (std::size_t j = 0; hit && j < pattern.size(); ++j) {
            hit = static_cast<int>(bytes[k + j]) == pattern[j];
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

void check_new(const Case& c, const std::string& symbol) {
    CAPTURE(symbol);
    CHECK(c.decision(symbol).decision == DecisionKind::PatchNewData);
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

TEST_CASE("WP-69: a lambda's static recorded nowhere under /OPT:REF is refused, not reset") {
    SUBCASE("d6: constant initialiser, f edited (accepted on main: x new, the running object reset)") {
        const Case c("d6_const_edit");
        CAPTURE(c.errors());
        CHECK_FALSE(c.accepted());
        CHECK(c.norecord_refusals(kX) == 1);
        CHECK(c.plan_errors.size() == 1);
        CHECK(contains(c.plan_errors[0].message, "inlined into f"));
        CHECK(contains(c.plan_errors[0].message, "listed in its S_INLINEES"));
        CHECK(contains(c.plan_errors[0].what_to_do, "/OPT:NOREF"));
    }
    SUBCASE("z1: zero initialiser (.bss)") {
        const Case c("z1_zero_edit");
        CAPTURE(c.errors());
        CHECK_FALSE(c.accepted());
        CHECK(c.norecord_refusals(kX) == 1);
    }
    SUBCASE("o1: a class type with a constant aggregate initialiser") {
        const Case c("o1_obj_const_edit");
        CAPTURE(c.errors());
        CHECK_FALSE(c.accepted());
        CHECK(c.norecord_refusals("?x@?1???R<lambda_1>@?1??f@@YAXXZ@QEBAAEAUObj@@XZ@4U3@A") == 1);
    }
    SUBCASE("m1: two lambdas of f, each with a constant x: both refused, each by its own closure") {
        const Case c("m1_two_lambdas_edit");
        CAPTURE(c.errors());
        CHECK_FALSE(c.accepted());
        CHECK(c.norecord_refusals() == 2);
        CHECK(c.norecord_refusals(kX) == 1);
        CHECK(c.norecord_refusals("?x@?1???R<lambda_2>@?1??f@@YAXXZ@QEBAAEAHXZ@4HA") == 1);
    }
    SUBCASE("q1: the static of a nested lambda: f lists only the outer call operator in its S_INLINEES (main: reset)") {
        const Case c("q1_nested_const_edit");
        CAPTURE(c.errors());
        CHECK_FALSE(c.accepted());
        CHECK(c.norecord_refusals("?x@?1???R<lambda_1>@?1???R1?1??f@@YAXXZ@QEBAAEAHXZ@QEBAAEAHXZ@4HA") == 1);
        REQUIRE(c.plan_errors.size() == 1);
        CHECK(contains(c.plan_errors[0].message, "its lambda lies in the lambda <lambda_1>@?1??f@@YAXXZ@"));
    }
    SUBCASE("q2: the call operator inlined into f and into the kept static invoker (its pointer escapes); no operator kept") {
        const Case c("q2_kept_by_pointer_edit");
        CAPTURE(c.errors());
        CHECK_FALSE(c.accepted());
        CHECK(c.norecord_refusals(kX) == 1);
    }
    SUBCASE("q3: the call operator inlined into a kept call<lambda>, not into f") {
        const Case c("q3_in_call_edit");
        CAPTURE(c.errors());
        CHECK_FALSE(c.accepted());
        CHECK(c.norecord_refusals(kX) == 1);
        REQUIRE(c.plan_errors.size() == 1);
        CHECK(contains(c.plan_errors[0].message, "inlined into call<"));
    }
}

TEST_CASE("WP-69: the accepted over-refusals: nothing in the old image tells these from d6") {
    SUBCASE("s1: f unchanged (the patch is the old source)") {
        const Case c("s1_const_same");
        CAPTURE(c.errors());
        CHECK(c.norecord_refusals(kX) == 1);
    }
    SUBCASE("r1: the static renamed (y -> x): f's code is the same, so the old code cannot tell the names either") {
        const Case c("r1_renamed");
        CAPTURE(c.errors());
        CHECK(c.norecord_refusals(kX) == 1);
    }
    SUBCASE("n1: a static new to the edit in a lambda that had none") {
        const Case c("n1_new_static");
        CAPTURE(c.errors());
        CHECK(c.norecord_refusals(kX) == 1);
    }
    SUBCASE("n2: a static new to a lambda with code of its own (an inline site, no record of the name in it)") {
        const Case c("n2_new_static_site");
        CAPTURE(c.errors());
        CHECK(c.norecord_refusals("?x@?1???R<lambda_1>@?1??f@@YAXXZ@QEBAAEAHH@Z@4HA") == 1);
        REQUIRE(c.plan_errors.size() == 1);
        CHECK(contains(c.plan_errors[0].message, "an inline site"));
    }
}

TEST_CASE("WP-69: a static of another lambda of the function is refused while one of its lambdas is inlined unrecorded") {
    // d6's patch with its closure renamed <lambda_1> -> <lambda_7> (every spelling in the object): a lambda the old image does
    // not have. Its static is not that of the inlined <lambda_1>, by name; but a lambda deleted or added renumbers the others,
    // and the old <lambda_1>'s static has no record that could tell. Refused.
    const std::string obj =
        rewritten("d6_const_edit.patch.obj", "wp69_d6_lambda7.patch.obj", [](std::vector<std::byte>& b) { replace_text(b, "<lambda_1>", "<lambda_7>"); });
    const Case c("d6_const_edit", std::string(), std::string(), obj);
    CAPTURE(c.errors());
    const std::string x7 = "?x@?1???R<lambda_7>@?1??f@@YAXXZ@QEBAAEAHXZ@4HA";
    CHECK(c.norecord_refusals(x7) == 1);
    REQUIRE(c.plan_errors.size() == 1);
    CHECK(contains(c.plan_errors[0].message, "another lambda of 'f'"));
    CHECK(contains(c.plan_errors[0].message, "<lambda_1>"));
}

TEST_CASE("WP-69: a kept call operator records its lambda's statics, so nothing changes with /OPT:NOREF") {
    SUBCASE("d6 /OPT:NOREF: x bound to the record in the kept call operator, as on main") {
        const Case c("d6_const_edit", "d6_const_edit.noref");
        CAPTURE(c.errors());
        CHECK(c.accepted());
        const SymbolDecision& d = c.decision(kX);
        CHECK(d.decision == DecisionKind::BindOldData);
        CHECK(d.old_address.rva == 0x3000);
    }
    SUBCASE("n1 /OPT:NOREF: the kept call operator records no x: new, as on main (no over-refusal)") {
        const Case c("n1_new_static", "n1_new_static.noref");
        CAPTURE(c.errors());
        CHECK(c.accepted());
        check_new(c, kX);
        CHECK(c.norecord_refusals() == 0);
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

TEST_CASE("WP-69: what cannot be read is refused; a compiland that is not cl's is left alone") {
    SUBCASE("the S_INLINEES entry names an id that cannot be resolved") {
        const std::string pdb = rewritten("d6_const_edit.pdb", "wp69_d6_badid.pdb", [](std::vector<std::byte>& b) {
            const std::size_t at = inlinees_record(b);
            b[at + 8] = static_cast<std::byte>(0xF0);  // the id: 0x7FF0 (no such IPI record)
            b[at + 9] = static_cast<std::byte>(0x7F);
        });
        const Case c("d6_const_edit", std::string(), pdb);
        CAPTURE(c.errors());
        CHECK(c.norecord_refusals(kX) == 1);
        REQUIRE(c.plan_errors.size() == 1);
        CHECK(contains(c.plan_errors[0].message, "cannot be told"));
    }
    SUBCASE("an S_INLINEES record shorter than its count") {
        const std::string pdb = rewritten("d6_const_edit.pdb", "wp69_d6_count.pdb", [](std::vector<std::byte>& b) {
            b[inlinees_record(b) + 4] = static_cast<std::byte>(0x05);  // count 5 in a record with room for one
        });
        const Case c("d6_const_edit", std::string(), pdb);
        CAPTURE(c.errors());
        CHECK(c.norecord_refusals(kX) == 1);
    }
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
}
