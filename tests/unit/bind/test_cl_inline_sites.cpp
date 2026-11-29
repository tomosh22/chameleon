// WP-66 (R-65, ADR-0048): under cl the position of a record among the inline sites of its procedure proves whose static it is.
//
// cl (19.44 and 19.52, the probe of docs/wp/WP-66.md) records the static and `$TSS` guard of a function it inlined (a lambda's
// call operator, a static helper, a member of an internal class) between that inlinee's S_INLINESITE and S_INLINESITE_END in
// the calling procedure, and the procedure's own statics outside every site; the static of an external inline function is not
// recorded in the caller at all (its public symbol is the static's). clang-cl records both alike, directly in the procedure
// (WP-51, WP-53, WP-60), which is why those work packages refuse (CML3207) where the code does not prove the pairing. Under cl
// (both the old compiland and the patch object, by their S_COMPILE3) the planner now reads the position:
//   * a lambda's static paired with the record in the inline site of its own closure's call operator, at depth 1, with every
//     lambda of the function that holds a static of the name present on both sides and the same call operator signature
//     (BindSource::CompilandInlineSite; not listed for WP-53's proof);
//   * an own static whose record lies outside every site of a procedure whose sites were all read, with no other public symbol
//     at its address: the procedure's own (not listed for WP-51/57/60's proof); records of the function in an inlinee's site are
//     no candidates of its own statics;
//   * a static that would be new while a record of its name lies in the inline site of its function elsewhere: refused, it is
//     that record's live object.
// Anything else (nested sites, sites that cannot be read, lambdas named by a hash) is decided as before.
//
// The inputs are real: tests/unit/bind/wp66/<case>.{exe,pdb} (cl /O2 /Ob2 /Z7 and link /DEBUG:FULL /OPT:REF /OPT:ICF without a
// CRT; <case>.noref.* with /OPT:NOREF) and <case>.patch.obj, built on windows-2022 by tests/unit/bind/wp66/build.ps1.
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

std::string path_of(const std::string& name) { return std::string(CML_BIND_WP66_DIR) + "/" + name; }

std::vector<std::byte> read_file(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    REQUIRE_MESSAGE(in.good(), path);
    const std::vector<char> raw((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    std::vector<std::byte> out(raw.size());
    std::transform(raw.begin(), raw.end(), out.begin(), [](char c) { return static_cast<std::byte>(c); });
    return out;
}

// One case: the old image, the patch, the plan and both proofs, as the pipeline runs them (WP-57's harness). `stem` names the
// image ("<case>" or "<case>.noref"); `pdb_path` replaces the image's PDB (a modified copy).
struct Case {
    std::string name;
    std::shared_ptr<const pdb::PdbIndex> pdb;
    std::vector<std::byte> object_bytes;
    std::unique_ptr<coff::Object> object;
    std::unique_ptr<pe::OwnedImage> image;
    bool planned = false;
    BindPlan plan;
    std::vector<Diag> plan_errors;
    std::vector<Diag> lambda_proof;  // WP-53
    std::vector<Diag> owner_proof;   // WP-57 / WP-60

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
    bool owner_listed(const std::string& symbol) const {
        return std::any_of(plan.inlined_owner_statics.begin(), plan.inlined_owner_statics.end(), [&](const InlinedOwnerStatic& s) { return s.symbol == symbol; });
    }
    std::size_t by_site() const {
        return static_cast<std::size_t>(std::count_if(plan.decisions.begin(), plan.decisions.end(), [](const SymbolDecision& d) {
            return d.source == BindSource::CompilandInlineSite;
        }));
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
};

// The old procedure `proc` of the case's compiland and its data records as proc_statics reads them.
std::vector<pdb::ProcStatic> statics_of(const pdb::PdbIndex& pdb, const std::string& compiland, const std::string& proc) {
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
            const auto st = pdb.proc_statics(v);
            REQUIRE(st.has_value());
            return *st;
        }
    }
    FAIL("no procedure " << proc);
    return {};
}

// The RVA of the record `name` in the inline site (depth 1) of the call operator of closure `lambda` ("<lambda_2>") in f.
std::uint32_t site_rva(const pdb::PdbIndex& pdb, const std::string& compiland, const std::string& name, const std::string& lambda) {
    for (const pdb::ProcStatic& s : statics_of(pdb, compiland, "f")) {
        if (s.name != name || !s.site_known || s.site_depth != 1) {
            continue;
        }
        pdb::PdbIndex::Inlinee e;
        e.id = s.site_inlinee;
        pdb::PdbIndex::resolve_inlinee(pdb.types(), e);
        if (e.readable && contains(e.class_unique, lambda + "@")) {
            return s.rva;
        }
    }
    return pdb::kNoRva;
}

const char* const kX = "?x@?1???R<lambda_1>@?1??f@@YAXXZ@QEBAAEAUObj@@XZ@4U3@A";
const char* const kGuard = "?$TSS0@?1???R<lambda_1>@?1??f@@YAXXZ@QEBAAEAUObj@@XZ@4HA";
const char* const kOwnX = "?x@?1??f@@YAXXZ@4UObj@@A";
const char* const kOwnGuard = "?$TSS0@?1??f@@YAXXZ@4HA";

void check_by_site(const Case& c, const std::string& symbol, std::uint32_t rva) {
    CAPTURE(symbol);
    const SymbolDecision& d = c.decision(symbol);
    CHECK(d.decision == DecisionKind::BindOldData);
    CHECK(d.source == BindSource::CompilandInlineSite);
    CHECK(d.old_address.rva == rva);
}

}  // namespace

TEST_CASE("WP-66: proc_statics reads where cl recorded each static among the inline sites (c9: an own x and a lambda's x)") {
    const auto pdb = pdb::PdbIndex::open_pdb(path_of("c9_own_and_lambda.pdb"));
    REQUIRE(pdb.has_value());
    const std::vector<pdb::ProcStatic> st = statics_of(**pdb, "c9_own_and_lambda.old.obj", "f");
    REQUIRE(st.size() == 4);
    // The lambda's x and its guard in the site of its call operator, then f's own x and guard outside it.
    CHECK(st[0].name == "x");
    CHECK(st[1].name == "$TSS0");
    CHECK(st[2].name == "x");
    CHECK(st[3].name == "$TSS0");
    for (const pdb::ProcStatic& s : st) {
        CHECK(s.site_known);
        CHECK(s.plain_scopes == (s.site_depth == 0));
    }
    CHECK(st[0].site_depth == 1);
    CHECK(st[1].site_depth == 1);
    CHECK(st[0].site_inlinee == st[1].site_inlinee);
    CHECK(st[2].site_depth == 0);
    CHECK(st[3].site_depth == 0);
    CHECK(st[0].rva == 0x3020);
    CHECK(st[2].rva == 0x3010);
    pdb::PdbIndex::Inlinee e;
    e.id = st[0].site_inlinee;
    pdb::PdbIndex::resolve_inlinee((*pdb)->types(), e);
    REQUIRE(e.readable);
    CHECK(e.member);
    CHECK(e.name == "operator()");
    CHECK(contains(e.class_unique, ".?AV<lambda_1>@?1??f@@YAXXZ@"));
}

TEST_CASE("WP-66: WP-40's lambda statics inlined with /OPT:REF are paired by the inline site of their closure (c1, c2, c8, c11)") {
    SUBCASE("c1: f edited, one lambda (refused on main: 'does not say which lambda each belongs to')") {
        const Case c("c1_wp40_once");
        CAPTURE(c.errors());
        CHECK(c.accepted());
        check_by_site(c, kX, 0x3010);
        check_by_site(c, kGuard, 0x3018);
        CHECK(c.plan.inlined_lambda_statics.empty());  // proven by the position, not listed for WP-53's proof
    }
    SUBCASE("c2: the lambda inlined at two call sites (two records at one address; WP-40's count refused it)") {
        const Case c("c2_wp40_twice");
        CAPTURE(c.errors());
        CHECK(c.accepted());
        check_by_site(c, kX, 0x3010);
        check_by_site(c, kGuard, 0x3018);
    }
    for (const char* name : {"c8_wp40_three", "c11_wp40_other"}) {
        SUBCASE(name) {
            // Three macro lambdas with a static each; c8 edits f, c11 another function. Each lambda takes the record of its own
            // closure's site, not one by the order of the records.
            const Case c(name);
            CAPTURE(c.errors());
            CHECK(c.accepted());
            CHECK(c.by_site() == 6);
            for (const char* n : {"1", "2", "3"}) {
                const std::string lambda = std::string("<lambda_") + n + ">";
                const std::uint32_t rva = site_rva(*c.pdb, c.name + ".old.obj", "x", lambda);
                REQUIRE(rva != pdb::kNoRva);
                check_by_site(c, "?x@?1???R" + lambda + "@?1??f@@YAXXZ@QEBAAEAUObj@@XZ@4U3@A", rva);
                check_by_site(c, "?$TSS0@?1???R" + lambda + "@?1??f@@YAXXZ@QEBAAEAUObj@@XZ@4HA", site_rva(*c.pdb, c.name + ".old.obj", "$TSS0", lambda));
            }
            CHECK(c.plan.inlined_lambda_statics.empty());
        }
    }
}

TEST_CASE("WP-66: a lambda's static and f's own static of one name are told apart by their place (c9, d1)") {
    SUBCASE("c9: f's own x deleted, the lambda's kept: the lambda takes its record in the site, not f's (/OPT:REF and /OPT:NOREF)") {
        for (const char* stem : {"c9_own_and_lambda", "c9_own_and_lambda.noref"}) {
            CAPTURE(stem);
            const Case c("c9_own_and_lambda", stem);
            CAPTURE(c.errors());
            CHECK(c.accepted());
            check_by_site(c, kX, 0x3020);
            check_by_site(c, kGuard, 0x3028);
        }
    }
    SUBCASE("d1: both kept, f edited: f's x takes the record outside the site, the lambda's the one inside") {
        const Case c("d1_both_edit");
        CAPTURE(c.errors());
        CHECK(c.accepted());
        CHECK(c.decision(kOwnX).decision == DecisionKind::BindOldData);
        CHECK(c.decision(kOwnX).old_address.rva == 0x3010);
        CHECK(c.decision(kOwnGuard).old_address.rva == 0x3018);
        check_by_site(c, kX, 0x3020);
        check_by_site(c, kGuard, 0x3028);
        CHECK_FALSE(c.owner_listed(kOwnX));
    }
}

TEST_CASE("WP-66: an own static next to inlined code is proven the procedure's own by its place (WP-51/57/60 under cl)") {
    SUBCASE("d2: f's own y next to an inlined lambda's x, f edited (refused on main by the code of f)") {
        const Case c("d2_own_next_edit");
        CAPTURE(c.errors());
        CHECK(c.accepted());
        const char* const y = "?y@?1??f@@YAXXZ@4UObj@@A";
        CHECK(c.decision(y).old_address.rva == 0x3010);
        CHECK(c.decision(kOwnGuard).old_address.rva == 0x3018);  // the record outside the site, not the lambda's guard
        CHECK_FALSE(c.owner_listed(y));
    }
    for (const char* name : {"h4_helper_edit", "h13_external_global"}) {
        SUBCASE(name) {
            // f inlined a helper (h4: `static int hs(int)` without statics; h13: the external inline `ext_glob`, whose static is a
            // public of its own), f's own x outside every site, f edited: WP-60 refused it on main.
            const Case c(name);
            CAPTURE(c.errors());
            CHECK(c.accepted());
            CHECK(c.decision("?x@?1??f@@YAXPEAHH@Z@4UObj@@A").old_address.rva == 0x3018);
            CHECK_FALSE(c.owner_listed("?x@?1??f@@YAXPEAHH@Z@4UObj@@A"));
        }
    }
}

TEST_CASE("WP-66: what the position does not prove stays refused") {
    for (const char* name : {"c3_r61", "c7_r61_const", "c10_r61_block"}) {
        SUBCASE(name) {
            // R-61: f's own x deleted and declared in the lambda. The old record lies outside every site (f's own): it is no record
            // of the lambda's static, which WP-40/WP-53 refuse (CML3207) as on main.
            const Case c(name);
            CAPTURE(c.errors());
            CHECK_FALSE(c.accepted());
            CHECK(c.by_site() == 0);
            CHECK(contains(c.errors(), "CML3207"));
        }
    }
    SUBCASE("d5: a nested lambda's static lies in two nested sites, not in exactly one: refused as on main") {
        const Case c("d5_nested_edit");
        CHECK_FALSE(c.accepted());
        CHECK(c.by_site() == 0);
        CHECK(contains(c.errors(), "CML3207"));
    }
    SUBCASE("h1 (R-57): the helper's x lies in h's site; f's new x is not proven its own and the code of f refuses it") {
        const Case c("h1_r57");
        CHECK_FALSE(c.accepted());
        CHECK(c.owner_listed("?x@?1??f@@YAXPEAHH@Z@4UObj@@A"));
        REQUIRE(c.owner_proof.size() == 1);
        CHECK(c.owner_proof.front().id() == "CML3207");
    }
    SUBCASE("s12 (R-54, a lambda named by a hash): f's new x paired with the lambda's record in its site is listed and refused") {
        const Case c("s12_r54_layout");
        CHECK_FALSE(c.accepted());
        CHECK(c.owner_listed("?x@?1??f@@YAXPEAHH@Z@4UObj@@A"));
        CHECK_FALSE(c.owner_proof.empty());
    }
    SUBCASE("e1: the helper h kept, fully inlined; its x would be new while f's site of h records it: refused, not reset") {
        const Case c("e1_helper_static_edit");
        CAPTURE(c.errors());
        CHECK_FALSE(c.accepted());
        CHECK(contains(c.errors(), "CML3207 static data 'h::x'"));
        // (Merge of WP-64, R-72) h has no procedure of its own and f holds a record `x`: WP-64 never decides h::x new. It is listed
        // for f's code, which changed (the edit is in f), so the proof refuses it with CML3207: the same verdict as WP-66's reset
        // refusal ("... the inline site of 'h' there"), reached by WP-64's path first.
        CHECK(contains(c.errors(), "'f' (rva 0x1070) holds a record 'x' of the static's name"));
        CHECK(contains(c.errors(), "the code of 'f' changed"));
        // f's own y lies outside the site: proven f's own (not listed).
        CHECK_FALSE(c.owner_listed("?y@?1??f@@YAXPEAHH@Z@4UObj@@A"));
    }
}

TEST_CASE("WP-66: an inline site that does not close where it says leaves every record of its procedure unproven") {
    // c1's PDB with the end offset of f's inline site moved by 4: the site's S_INLINESITE_END is no longer where the site says
    // it ends, so the sites are not read, and the planner refuses c1 as main does.
    std::vector<std::byte> bytes = read_file(path_of("c1_wp40_once.pdb"));
    // S_INLINESITE (0x114D): reclen, kind, pParent = 176 (f), pEnd = 300, as the probe's dump shows.
    const std::uint8_t pattern[] = {0x4D, 0x11, 0xB0, 0x00, 0x00, 0x00, 0x2C, 0x01, 0x00, 0x00};
    std::size_t hits = 0;
    std::size_t at = 0;
    for (std::size_t k = 0; k + sizeof(pattern) <= bytes.size(); ++k) {
        if (std::equal(std::begin(pattern), std::end(pattern), bytes.begin() + static_cast<std::ptrdiff_t>(k),
                       [](std::uint8_t p, std::byte b) { return static_cast<std::uint8_t>(b) == p; })) {
            ++hits;
            at = k;
        }
    }
    REQUIRE(hits == 1);
    bytes[at + 6] = static_cast<std::byte>(0x28);  // pEnd 300 -> 296
    const std::string path = std::string(CML_BIND_WP66_WORK) + "/c1_bad_site_end.pdb";
    {
        std::ofstream out(path, std::ios::binary | std::ios::trunc);
        REQUIRE(out.good());
        out.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    }
    {
        const auto pdb = pdb::PdbIndex::open_pdb(path);
        REQUIRE(pdb.has_value());
        for (const pdb::ProcStatic& s : statics_of(**pdb, "c1_wp40_once.old.obj", "f")) {
            CHECK_FALSE(s.site_known);
        }
    }
    {
        const Case c("c1_wp40_once", std::string(), path);
        CHECK_FALSE(c.accepted());
        CHECK(c.by_site() == 0);
        CHECK(contains(c.errors(), "does not say which lambda each belongs to"));
    }
    std::remove(path.c_str());
}

TEST_CASE("WP-66: clang-cl's records are never read by position (WP-53's c1, clang 18)") {
    // The same source as cl's c1, built by clang-cl: the record of the lambda's x lies directly in f (clang-cl writes no static
    // into a site). WP-53's in-caller pairing and its proof decide, unchanged: nothing is paired by an inline site.
    auto p = pdb::PdbIndex::open_pdb(std::string(CML_BIND_WP53_DIR) + "/c1_wp40_once.pdb");
    REQUIRE(p.has_value());
    const std::vector<pdb::ProcStatic> st = statics_of(**p, "c1_wp40_once.old.obj", "f");
    REQUIRE(st.size() == 1);
    CHECK(st[0].site_depth == 0);  // read, but under clang-cl a record outside the sites proves nothing
    const std::vector<std::byte> obj = read_file(std::string(CML_BIND_WP53_DIR) + "/c1_wp40_once.patch.obj");
    auto o = coff::Object::parse(coff::ByteSpan(obj.data(), obj.size()));
    REQUIRE(o.has_value());
    PlanInput in;
    in.object = &*o;
    in.object_name = "c1_wp40_once.patch.obj";
    in.module_pdb = p->get();
    in.module_name = "c1_wp40_once.exe";
    in.module_base = 0x140000000ull;
    in.compiland = "c1_wp40_once.old.obj";
    std::vector<Diag> errors;
    BindPlan partial;
    auto r = plan_bind(in, &errors, &partial);
    REQUIRE(r.has_value());
    for (const SymbolDecision& d : r->decisions) {
        CHECK(d.source != BindSource::CompilandInlineSite);
    }
    CHECK(r->inlined_lambda_statics.size() == 1);  // listed for WP-53's proof, as before
}

// ---- review of 3dcdbd3: the fixes, each on a rewritten copy of a real cl input that the planner refuses ------------------

namespace {

// A copy of an input with `mutate` applied, written to the work directory; returns its path.
std::string rewritten(const std::string& input, const std::string& out_name, const std::function<void(std::vector<std::byte>&)>& mutate) {
    std::vector<std::byte> bytes = read_file(path_of(input));
    mutate(bytes);
    const std::string path = std::string(CML_BIND_WP66_WORK) + "/" + out_name;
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

// S_COMPILE3 of cl 19.44 for x64: the kind, the flags (any), machine 0xD0, front end 19.44.
const std::vector<int> kCompile3_19_44 = {0x3C, 0x11, -1, -1, -1, -1, 0xD0, 0x00, 0x13, 0x00, 0x2C, 0x00};

void set_front_end_minor(std::vector<std::byte>& b, int minor) {
    const std::vector<std::size_t> at = find_all(b, kCompile3_19_44);
    REQUIRE(!at.empty());
    for (const std::size_t k : at) {
        b[k + 10] = static_cast<std::byte>(minor);
    }
}

void set_ltcg(std::vector<std::byte>& b) {
    const std::vector<std::size_t> at = find_all(b, kCompile3_19_44);
    REQUIRE(!at.empty());
    for (const std::size_t k : at) {
        b[k + 3] = static_cast<std::byte>(static_cast<int>(b[k + 3]) | 0x04);  // flags bit 10: fLTCG
    }
}

// The S_INLINESITE of f whose parent and end offsets are given, and its S_INLINESITE_END `end - site` bytes further (both in one
// MSF block in these small PDBs), turned into S_SKIP (0x0007) records: the procedure then records no inline site at all, as cl
// writes it without /Zo.
void remove_site(std::vector<std::byte>& b, std::uint32_t site, std::uint32_t parent, std::uint32_t end) {
    const std::vector<std::size_t> at = find_all(b, {0x4D, 0x11, static_cast<int>(parent & 0xFF), static_cast<int>(parent >> 8), 0, 0, static_cast<int>(end & 0xFF),
                                                     static_cast<int>(end >> 8), 0, 0});
    REQUIRE(at.size() == 1);
    const std::size_t k = at[0];
    const std::size_t closer = k + (end - site);
    REQUIRE(closer + 2 <= b.size());
    REQUIRE(static_cast<int>(b[closer - 2]) == 0x02);
    REQUIRE(static_cast<int>(b[closer]) == 0x4E);
    REQUIRE(static_cast<int>(b[closer + 1]) == 0x11);
    for (const std::size_t r : {k, closer}) {
        b[r] = static_cast<std::byte>(0x07);
        b[r + 1] = static_cast<std::byte>(0x00);
    }
}

void replace_text(std::vector<std::byte>& b, const std::string& from, const std::string& to) {
    REQUIRE(from.size() == to.size());
    const std::vector<int> pattern(from.begin(), from.end());
    const std::vector<std::size_t> at = find_all(b, pattern);
    REQUIRE(!at.empty());
    for (const std::size_t k : at) {
        for (std::size_t j = 0; j < to.size(); ++j) {
            b[k + j] = static_cast<std::byte>(to[j]);
        }
    }
}

}  // namespace

TEST_CASE("WP-66 review (5): positions are read only for a cl front end of 19.44 or later and without /GL") {
    // c1 binds by site as it is (above); each rewrite takes the gate away and c1 is refused as on main.
    SUBCASE("the old compiland's front end 19.43") {
        const std::string pdb = rewritten("c1_wp40_once.pdb", "c1_fe43.pdb", [](std::vector<std::byte>& b) { set_front_end_minor(b, 43); });
        const Case c("c1_wp40_once", std::string(), pdb);
        CHECK_FALSE(c.accepted());
        CHECK(c.by_site() == 0);
        CHECK(contains(c.errors(), "does not say which lambda each belongs to"));
    }
    SUBCASE("the patch's front end 19.43") {
        const std::string obj = rewritten("c1_wp40_once.patch.obj", "c1_fe43.patch.obj", [](std::vector<std::byte>& b) { set_front_end_minor(b, 43); });
        const Case c("c1_wp40_once", std::string(), std::string(), obj);
        CHECK_FALSE(c.accepted());
        CHECK(c.by_site() == 0);
    }
    SUBCASE("the old compiland compiled with /GL (S_COMPILE3's LTCG flag)") {
        const std::string pdb = rewritten("c1_wp40_once.pdb", "c1_ltcg.pdb", [](std::vector<std::byte>& b) { set_ltcg(b); });
        const Case c("c1_wp40_once", std::string(), pdb);
        CHECK_FALSE(c.accepted());
        CHECK(c.by_site() == 0);
    }
    SUBCASE("the patch compiled with /GL") {
        const std::string obj = rewritten("c1_wp40_once.patch.obj", "c1_ltcg.patch.obj", [](std::vector<std::byte>& b) { set_ltcg(b); });
        const Case c("c1_wp40_once", std::string(), std::string(), obj);
        CHECK_FALSE(c.accepted());
        CHECK(c.by_site() == 0);
    }
}

TEST_CASE("WP-66 review (2): a procedure without any inline site proves nothing by position (cl without /Zo)") {
    SUBCASE("c1: f's site removed: the lambda's x is no longer paired by site") {
        const std::string pdb = rewritten("c1_wp40_once.pdb", "c1_nosite.pdb", [](std::vector<std::byte>& b) { remove_site(b, 220, 176, 300); });
        {
            const auto index = pdb::PdbIndex::open_pdb(pdb);
            REQUIRE(index.has_value());
            const std::vector<pdb::ProcStatic> st = statics_of(**index, "c1_wp40_once.old.obj", "f");
            REQUIRE(st.size() == 2);
            for (const pdb::ProcStatic& s : st) {
                CHECK(s.site_depth == 0);
                CHECK_FALSE(s.site_known);
            }
        }
        const Case c("c1_wp40_once", std::string(), pdb);
        CHECK_FALSE(c.accepted());
        CHECK(c.by_site() == 0);
    }
    SUBCASE("d1: f's site removed: both records of x lie directly in f, and neither is proven f's own (the lambda's code is not seen)") {
        // Read as before the review, both records would be "outside every site" and WP-40's own-static risk cleared: f's own x
        // would be left to the place and layout steps with the lambda's record among its candidates. Now the risk stands.
        const std::string pdb = rewritten("d1_both_edit.pdb", "d1_nosite.pdb", [](std::vector<std::byte>& b) { remove_site(b, 220, 176, 332); });
        const Case c("d1_both_edit", std::string(), pdb);
        CAPTURE(c.errors());
        CHECK_FALSE(c.accepted());
        CHECK(c.by_site() == 0);
        CHECK(c.decision(kOwnX).decision != DecisionKind::BindOldData);
        CHECK(contains(c.errors(), "static data 'f::x' (?x@?1??f@@YAXXZ@4UObj@@A)"));
        CHECK(contains(c.errors(), "a lambda of 'f' in the patch has a static named 'x'"));
    }
}

TEST_CASE("WP-66 review (6): a record in an inlinee's site is dropped from the own static's candidates only with the patch's evidence") {
    // d2's patch with the guard of the lambda renamed to a closure that does not exist: the patch no longer shows that the
    // lambda's call operator defines a `$TSS0`, so f's two `$TSS0` records both stay candidates of f's own guard, which is then
    // ambiguous (CML3207), as on main.
    const std::string obj = rewritten("d2_own_next_edit.patch.obj", "d2_guard9.patch.obj", [](std::vector<std::byte>& b) {
        replace_text(b, "?$TSS0@?1???R<lambda_1>@?1??f@@YAXXZ@QEBAAEAUObj@@XZ@4HA", "?$TSS0@?1???R<lambda_9>@?1??f@@YAXXZ@QEBAAEAUObj@@XZ@4HA");
    });
    const Case c("d2_own_next_edit", std::string(), std::string(), obj);
    CAPTURE(c.errors());
    CHECK_FALSE(c.accepted());
    CHECK(c.decision(kOwnGuard).decision != DecisionKind::BindOldData);
    CHECK(contains(c.errors(), "'f::$TSS0'"));
}

// ---- review of 3dcdbd3, items 1, 3 and 4, and the shape of item 6: real cl inputs of the round-3 probe (run 46186189574) -------

namespace {

// The data records of the first procedure whose name begins with `prefix`, as proc_statics reads them.
std::vector<pdb::ProcStatic> statics_of_prefix(const pdb::PdbIndex& pdb, const std::string& compiland, const std::string& prefix) {
    std::vector<std::uint32_t> cis = pdb.compilands_by_object_name(compiland);
    if (cis.empty()) {
        cis = pdb.compilands_by_object_stem(compiland);
    }
    REQUIRE(cis.size() == 1);
    REQUIRE(pdb.load_compiland(cis[0]).has_value());
    const auto syms = pdb.compiland_symbols(cis[0]);
    REQUIRE(syms.has_value());
    for (const pdb::SymbolView& v : *syms) {
        if (pdb::is_proc_kind(v.kind) && v.name.substr(0, prefix.size()) == prefix) {
            const auto st = pdb.proc_statics(v);
            REQUIRE(st.has_value());
            return *st;
        }
    }
    FAIL("no procedure " << prefix);
    return {};
}

bool bound(const Case& c, const std::string& symbol) {
    const SymbolDecision* d = c.plan.find_decision(symbol);
    return d != nullptr && d->decision == DecisionKind::BindOldData;
}

}  // namespace

TEST_CASE("WP-66 review (1): a lambda of f inlined into another procedure is seen, so a renumbered lambda takes no deleted one's record") {
    // k1: lambda_1 inlined into f, lambda_2 into the kept `call<lambda_2>`; the edit deletes lambda_1, so the old lambda_2 is the
    // patch's lambda_1 (same signature). Read only in f's sites, the patch's lambda_1 would take the deleted lambda_1's record.
    const auto pdb = pdb::PdbIndex::open_pdb(path_of("k1_elsewhere.pdb"));
    REQUIRE(pdb.has_value());
    const std::vector<pdb::ProcStatic> elsewhere = statics_of_prefix(**pdb, "k1_elsewhere.old.obj", "call<");
    REQUIRE(elsewhere.size() == 2);
    CHECK(elsewhere[0].name == "x");
    CHECK(elsewhere[0].site_known);
    CHECK(elsewhere[0].site_depth == 1);
    for (const char* stem : {"k1_elsewhere", "k1_elsewhere.noref"}) {
        CAPTURE(stem);
        const Case c("k1_elsewhere", stem);
        CAPTURE(c.errors());
        CHECK_FALSE(c.accepted());
        CHECK(c.by_site() == 0);
        CHECK_FALSE(bound(c, kX));
        CHECK(contains(c.errors(), "CML3207"));
    }
}

TEST_CASE("WP-66 review (3): a record of the closure's call operator in a helper's site there is the helper's, not the lambda's") {
    // k3 (/OPT:NOREF): lambda_2's call operator inlined h, whose static x lies in h's site there; the edit declares x in lambda_2
    // itself. Not paired by site (and never taught to the layout); WP-40's rules and the code proof refuse it.
    const char* const x2 = "?x@?1???R<lambda_2>@?1??f@@YAXXZ@QEBA@XZ@4UObj@@A";
    const auto pdb = pdb::PdbIndex::open_pdb(path_of("k3_op_helper.noref.pdb"));
    REQUIRE(pdb.has_value());
    const std::vector<pdb::ProcStatic> op = statics_of_prefix(**pdb, "k3_op_helper.old.obj", "`f'::`2'::<lambda_2>::operator()");
    REQUIRE(op.size() == 2);
    CHECK(op[0].site_known);
    CHECK(op[0].site_depth == 1);
    for (const char* stem : {"k3_op_helper", "k3_op_helper.noref"}) {
        CAPTURE(stem);
        const Case c("k3_op_helper", stem);
        CAPTURE(c.errors());
        CHECK_FALSE(c.accepted());
        CHECK(c.by_site() == 0);
        CHECK_FALSE(bound(c, x2));
    }
}

TEST_CASE("WP-66 review (4): inner lambdas tied to their closures by resolved names only are not paired by site") {
    // k4 (/OPT:NOREF): two inner lambdas with a static x each, inlined into the kept outer call operator, which has an x of its
    // own; cl spells the inner statics' scopes with back-references (WP-56). The by-site step gives up; WP-40/56 refuse them.
    const char* const inner1 = "?x@?1???R<lambda_1>@?1???R1?1??f@@YAXXZ@QEBAHXZ@QEBAAEAUObj@@XZ@4U3@A";
    const char* const inner2 = "?x@?1???R<lambda_2>@?1???R<lambda_1>@?1??f@@YAXXZ@QEBAHXZ@QEBAAEAUObj@@XZ@4U4@A";
    const Case c("k4_resolved", "k4_resolved.noref");
    CAPTURE(c.errors());
    CHECK_FALSE(c.accepted());
    CHECK(c.by_site() == 0);
    CHECK_FALSE(bound(c, inner1));
    CHECK_FALSE(bound(c, inner2));
}

TEST_CASE("WP-66 (round 3): a lambda's static recorded in its site in another procedure is not made new (k4, /OPT:REF)") {
    // The outer lambda of f is inlined into the kept `call<lambda_1>` with its x, the inner lambdas' x two sites deep: none has a
    // candidate, and on main all six statics were made new (the live objects reset). Under cl the records lie in the sites of
    // the statics' own closures: refused (CML3207).
    const Case c("k4_resolved");
    CAPTURE(c.errors());
    CHECK_FALSE(c.accepted());
    for (const char* name : {"?x@?1???R<lambda_1>@?1??f@@YAXXZ@QEBAHXZ@4UObj@@A", "?x@?1???R<lambda_1>@?1???R1?1??f@@YAXXZ@QEBAHXZ@QEBAAEAUObj@@XZ@4U3@A",
                             "?x@?1???R<lambda_2>@?1???R<lambda_1>@?1??f@@YAXXZ@QEBAHXZ@QEBAAEAUObj@@XZ@4U4@A"}) {
        CAPTURE(name);
        CHECK(contains(c.errors(), std::string("('") + name + "') in k4_resolved.patch.obj would be new in the patch"));
    }
    CHECK(contains(c.errors(), "the inline site of 'f::__l2::<lambda_1>::operator()' there"));
}

TEST_CASE("WP-66 (round 3): an own static whose initialiser is inlined code lies outside that code's site (z1, z2)") {
    // The shape item 6 asked about: `static Obj y = []{ ... }();` (z1) and `static Obj y = mk(3);` with mk inlined (z2). cl
    // records y and its guard directly in f, outside the initialiser's site: y is f's own, and the edit of f binds it.
    for (const char* name : {"z1_init_lambda", "z2_init_helper"}) {
        CAPTURE(name);
        const auto pdb = pdb::PdbIndex::open_pdb(path_of(std::string(name) + ".pdb"));
        REQUIRE(pdb.has_value());
        const std::vector<pdb::ProcStatic> st = statics_of(**pdb, std::string(name) + ".old.obj", "f");
        REQUIRE(st.size() == 2);
        for (const pdb::ProcStatic& s : st) {
            CHECK(s.site_known);
            CHECK(s.site_depth == 0);
        }
        const Case c(name);
        CAPTURE(c.errors());
        CHECK(c.accepted());
        CHECK(c.decision("?y@?1??f@@YAXXZ@4UObj@@A").old_address.rva == 0x3010);
    }
}

// ---- WP-68 (R-76 (3), ADR-0049): a renumbered lambda's only record in a site of its closure elsewhere (k5, probe run 46204622620) -------

TEST_CASE("WP-68 (R-76 (3)): a lambda renumbered by the edit whose only record lies in a kept call<lambda_2> is not made new (k5)") {
    // Old f: lambda_1 (no static) inlined into f, lambda_2 with `static Obj x` inlined into the kept `call<lambda_2>`. The edit
    // deletes lambda_1, so the old lambda_2 is the patch's lambda_1. With /OPT:REF lambda_2's call operator is gone and its x (and
    // $TSS0) lie only in its site in `call<lambda_2>`. On main (the probe's plan) x had no candidate and was made new: WP66-RESET
    // compared the closure's number (lambda_2 against lambda_1). Now the site of any closure of f that no bound static claims
    // refuses it (CML3207).
    const char* const x = "?x@?1???R<lambda_1>@?1??f@@YAXXZ@QEBAAEAUObj@@XZ@4U3@A";
    const auto pdb = pdb::PdbIndex::open_pdb(path_of("k5_renumbered.pdb"));
    REQUIRE(pdb.has_value());
    const std::vector<pdb::ProcStatic> elsewhere = statics_of_prefix(**pdb, "k5_renumbered.old.obj", "call<");
    REQUIRE(elsewhere.size() == 2);
    CHECK(elsewhere[0].name == "x");
    CHECK(elsewhere[0].site_known);
    CHECK(elsewhere[0].site_depth == 1);
    const Case c("k5_renumbered");
    CAPTURE(c.errors());
    CHECK_FALSE(c.accepted());
    CHECK(contains(c.errors(), std::string("CML3207 static data 'f::<lambda_1>::operator()::x' ('") + x + "') in k5_renumbered.patch.obj would be new in the patch"));
    CHECK(contains(c.errors(), "the inline site of '"));
    CHECK_FALSE(bound(c, x));
}

TEST_CASE("WP-68 (R-76 (3)): with /OPT:NOREF the renumbered lambda's call operator holds x, and x is bound to it (k5.noref)") {
    // The old call operator of lambda_2 is a procedure with x: the patch's lambda_1::x pairs with it (one record, one static); the
    // reload is still refused, for the call operator itself (CML3214: its signature is neither old operator()'s), as on main.
    const char* const x = "?x@?1???R<lambda_1>@?1??f@@YAXXZ@QEBAAEAUObj@@XZ@4U3@A";
    const Case c("k5_renumbered", "k5_renumbered.noref");
    CAPTURE(c.errors());
    CHECK(bound(c, x));
    CHECK(c.decision(x).old_address.rva == 0x3010);
    CHECK_FALSE(contains(c.errors(), std::string("('") + x + "') in k5_renumbered.patch.obj would be new in the patch"));
}

TEST_CASE("WP-68 (R-76 (1), (2)): cl's objects of k11, k12 and the fixture's scope_13 (probe run 46205918731)") {
    // The same sources as the clang cases (tests/unit/bind/wp64/src, the fixture's scope.cpp), built by cl /O2 /Ob2: on main the
    // probe's plans bound o2sa::scope_h::sy to o2sb::scope_h's record (run 46204622620), as under clang-cl.
    SUBCASE("k11_functor: the functor's operator() inlined into f, its `y` a record of f: listed for f's code and kept") {
        const char* const y = "?y@?1???RF@?A0x87b98a5b@@QEAAAEAUObj@@XZ@4U3@A";
        const Case c("k11_functor", "k11_functor.cl", std::string(), path_of("k11_functor.cl.patch.obj"));
        CAPTURE(c.errors());
        CHECK(c.accepted());
        CHECK(bound(c, y));
        CHECK(c.decision(y).source == BindSource::CompilandHelper);
        CHECK(c.owner_listed(y));
    }
    SUBCASE("k12_cross_scope: a::h's new `y` is new, never b::h's record") {
        const Case c("k12_cross_scope", "k12_cross_scope.cl", std::string(), path_of("k12_cross_scope.cl.patch.obj"));
        CAPTURE(c.errors());
        CHECK(c.accepted());
        CHECK(c.decision("?y@?1??h@a@@YAHH@Z@4HA").decision == DecisionKind::PatchNewData);
    }
    SUBCASE("fx_scope (scope_13): o2sa::scope_h's `sy` is new, never o2sb::scope_h's record") {
        const Case c("fx_scope", "fx_scope.cl", std::string(), path_of("fx_scope.cl.patch.obj"));
        CAPTURE(c.errors());
        CHECK(c.accepted());
        CHECK(c.decision("?sy@?1??scope_h@o2sa@@YAHH@Z@4HA").decision == DecisionKind::PatchNewData);
    }
}
