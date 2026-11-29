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
#include "cml/util/log.h"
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

// A rewritten copy of an input in the work directory, removed again when the test case is done, also when it fails (WP-70, R-77
// item 7: the copies were left behind).
struct Rewritten {
    std::string path;
    explicit Rewritten(std::string p) : path(std::move(p)) {}
    Rewritten(Rewritten&& other) noexcept : path(std::move(other.path)) { other.path.clear(); }
    Rewritten(const Rewritten&) = delete;
    Rewritten& operator=(const Rewritten&) = delete;
    Rewritten& operator=(Rewritten&&) = delete;
    ~Rewritten() {
        if (!path.empty()) {
            std::remove(path.c_str());
        }
    }
    operator const std::string&() const { return path; }  // NOLINT(google-explicit-constructor): passed where an input path is
};

// `bytes` written to the work directory as `name`.
Rewritten written(const std::vector<std::byte>& bytes, const std::string& name) {
    Rewritten file(std::string(CML_BIND_WP66_WORK) + "/" + name);
    std::ofstream out(file.path, std::ios::binary | std::ios::trunc);
    REQUIRE(out.good());
    out.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    out.close();
    return file;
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
    // (d5, a nested lambda's static two sites deep, was refused here until WP-70 (R-78) read the innermost site of the nest: it is
    // now bound, below.)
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
    // (e1, the kept helper h fully inlined with f edited, is refused by WP-64's code proof as on main: in the WP-70 R-79 case
    // below.)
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
    const Rewritten path = written(bytes, "c1_bad_site_end.pdb");
    {
        const auto pdb = pdb::PdbIndex::open_pdb(path.path);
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

// A copy of an input with `mutate` applied, written to the work directory.
Rewritten rewritten(const std::string& input, const std::string& out_name, const std::function<void(std::vector<std::byte>&)>& mutate) {
    std::vector<std::byte> bytes = read_file(path_of(input));
    mutate(bytes);
    return written(bytes, out_name);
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
        const Rewritten pdb = rewritten("c1_wp40_once.pdb", "c1_fe43.pdb", [](std::vector<std::byte>& b) { set_front_end_minor(b, 43); });
        const Case c("c1_wp40_once", std::string(), pdb);
        CHECK_FALSE(c.accepted());
        CHECK(c.by_site() == 0);
        CHECK(contains(c.errors(), "does not say which lambda each belongs to"));
    }
    SUBCASE("the patch's front end 19.43") {
        const Rewritten obj = rewritten("c1_wp40_once.patch.obj", "c1_fe43.patch.obj", [](std::vector<std::byte>& b) { set_front_end_minor(b, 43); });
        const Case c("c1_wp40_once", std::string(), std::string(), obj);
        CHECK_FALSE(c.accepted());
        CHECK(c.by_site() == 0);
    }
    SUBCASE("the old compiland compiled with /GL (S_COMPILE3's LTCG flag)") {
        const Rewritten pdb = rewritten("c1_wp40_once.pdb", "c1_ltcg.pdb", [](std::vector<std::byte>& b) { set_ltcg(b); });
        const Case c("c1_wp40_once", std::string(), pdb);
        CHECK_FALSE(c.accepted());
        CHECK(c.by_site() == 0);
    }
    SUBCASE("the patch compiled with /GL") {
        const Rewritten obj = rewritten("c1_wp40_once.patch.obj", "c1_ltcg.patch.obj", [](std::vector<std::byte>& b) { set_ltcg(b); });
        const Case c("c1_wp40_once", std::string(), std::string(), obj);
        CHECK_FALSE(c.accepted());
        CHECK(c.by_site() == 0);
    }
}

TEST_CASE("WP-66 review (2): a procedure without any inline site proves nothing by position (cl without /Zo)") {
    SUBCASE("c1: f's site removed: the lambda's x is no longer paired by site") {
        const Rewritten pdb = rewritten("c1_wp40_once.pdb", "c1_nosite.pdb", [](std::vector<std::byte>& b) { remove_site(b, 220, 176, 300); });
        {
            const auto index = pdb::PdbIndex::open_pdb(pdb.path);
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
        const Rewritten pdb = rewritten("d1_both_edit.pdb", "d1_nosite.pdb", [](std::vector<std::byte>& b) { remove_site(b, 220, 176, 332); });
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
    const Rewritten obj = rewritten("d2_own_next_edit.patch.obj", "d2_guard9.patch.obj", [](std::vector<std::byte>& b) {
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

// ---- WP-70 (R-77, R-78, R-79): real cl inputs of WP-70's probe (n1, n2, e4, e5, y1-y3; windows-2022, docs/wp/WP-70.md) -------

namespace {

// The planner's trace while a case is planned (WP66-SITES labels, WP70 lines).
struct TraceLog {
    std::vector<std::string> lines;
    LogLevel old_level = log_level();
    TraceLog() {
        set_log_sink(&TraceLog::sink, this);
        set_log_level(LogLevel::Trace);
    }
    TraceLog(const TraceLog&) = delete;
    TraceLog& operator=(const TraceLog&) = delete;
    ~TraceLog() {
        set_log_level(old_level);
        set_log_sink(nullptr, nullptr);
    }
    static void sink(void* user, LogLevel, const char*, int, const char* message) { static_cast<TraceLog*>(user)->lines.emplace_back(message); }
    bool has(const std::string& a, const std::string& b = std::string()) const {
        return std::any_of(lines.begin(), lines.end(), [&](const std::string& l) { return contains(l, a) && contains(l, b); });
    }
};

const char* const kD5X = "?x@?1???R<lambda_1>@?1???R1?1??f@@YAXXZ@QEBAAEAUObj@@XZ@QEBAAEAU3@XZ@4U3@A";
const char* const kD5Guard = "?$TSS0@?1???R<lambda_1>@?1???R1?1??f@@YAXXZ@QEBAAEAUObj@@XZ@QEBAAEAU3@XZ@4HA";
const char* const kNested = "?nested@?1???R<lambda_1>@?1???R1?1??f@@YAXXZ@QEBA@XZ@QEBA@XZ@4UObj@@A";
const char* const kNestedGuard = "?$TSS0@?1???R<lambda_1>@?1???R1?1??f@@YAXXZ@QEBA@XZ@QEBA@XZ@4HA";
const char* const kHx = "?x@?1??h@@YAAEAUObj@@XZ@4U2@A";
const char* const kHGuard = "?$TSS0@?1??h@@YAAEAUObj@@XZ@4HA";
const char* const kFy = "?y@?1??f@@YAXPEAHH@Z@4UObj@@A";

}  // namespace

TEST_CASE("WP-70 (R-78): a nested lambda inlined all the way is paired by the innermost site of the nest (d5, n1, n2 with /OPT:REF)") {
    SUBCASE("the reader: d5's x lies in the inner call operator's site inside the outer's") {
        const auto pdb = pdb::PdbIndex::open_pdb(path_of("d5_nested_edit.pdb"));
        REQUIRE(pdb.has_value());
        const std::vector<pdb::ProcStatic> st = statics_of(**pdb, "d5_nested_edit.old.obj", "f");
        REQUIRE(st.size() == 2);
        for (const pdb::ProcStatic& s : st) {
            CHECK(s.site_known);
            CHECK(s.site_depth == 2);
            REQUIRE(s.site_nest.size() == 2);
            CHECK(s.site_nest.back() == s.site_inlinee);
            pdb::PdbIndex::Inlinee outer;
            outer.id = s.site_nest.front();
            pdb::PdbIndex::resolve_inlinee((*pdb)->types(), outer);
            pdb::PdbIndex::Inlinee inner;
            inner.id = s.site_nest.back();
            pdb::PdbIndex::resolve_inlinee((*pdb)->types(), inner);
            CHECK(outer.name == "operator()");
            CHECK(contains(outer.class_unique, ".?AV<lambda_1>@?1??f@@YAXXZ@"));
            CHECK(inner.name == "operator()");
            CHECK(contains(inner.class_unique, ".?AV<lambda_1>@?1???R0?1??f@@YAXXZ@"));
        }
    }
    SUBCASE("d5 (f edited; refused on main: 'it lies in 2 nested inline sites')") {
        const Case c("d5_nested_edit");
        CAPTURE(c.errors());
        CHECK(c.accepted());
        check_by_site(c, kD5X, 0x3010);
        check_by_site(c, kD5Guard, 0x3018);
        CHECK(c.plan.inlined_lambda_statics.empty());
    }
    for (const char* name : {"n1_r66_other", "n2_r66_edited"}) {
        SUBCASE(name) {
            // WP-56's nested lambdas under cl: n1 edits another function, n2 f itself. Refused on main with /OPT:REF.
            const Case c(name);
            CAPTURE(c.errors());
            CHECK(c.accepted());
            check_by_site(c, kNested, 0x3000);
            check_by_site(c, kNestedGuard, 0x301C);
            // With /OPT:NOREF the inner call operator is kept: its twin pairs them (WP-40), as on main.
            const Case n(name, std::string(name) + ".noref");
            CAPTURE(n.errors());
            CHECK(n.accepted());
            CHECK(n.decision(kNested).old_address.rva == 0x3000);
            CHECK(n.decision(kNested).source == BindSource::CompilandClosure);
        }
    }
    SUBCASE("a nest whose outer site is not the call operator the inner closure is declared in is not read") {
        // d5's PDB with the outer site's inlinee (0x1018, the outer call operator) replaced by the inner one (0x1012): the inner
        // closure is not declared in the call operator around it, so the nest is not read and d5 is refused as on main.
        const Rewritten pdb = rewritten("d5_nested_edit.pdb", "d5_bad_nest.pdb", [](std::vector<std::byte>& b) {
            // S_INLINESITE: kind, pParent = 176 (f), pEnd = 328, inlinee = 0x1018.
            const std::vector<std::size_t> at = find_all(b, {0x4D, 0x11, 0xB0, 0x00, 0x00, 0x00, 0x48, 0x01, 0x00, 0x00, 0x18, 0x10, 0x00, 0x00});
            REQUIRE(at.size() == 1);
            b[at[0] + 10] = static_cast<std::byte>(0x12);
        });
        const TraceLog logged;
        const Case c("d5_nested_edit", std::string(), pdb);
        CHECK_FALSE(c.accepted());
        CHECK(c.by_site() == 0);
        CHECK(contains(c.errors(), "CML3207"));
        CHECK(logged.has("WP66-SITE-NO", "is not shown to be declared in the call operator of"));
    }
}

TEST_CASE("WP-70 (R-79, deferred): a kept, fully inlined helper's static is left to WP-64's proof by the callers' code (e1, e4, e5)") {
    // R-79's binding by the site was removed (review of d789264, ruling: subtract): cl names a template instance's inlinee plainly
    // (h<1> -> `h`), so nothing in the site proves the inlinee is not a template instance of another function of the name.
    SUBCASE("e4: f unchanged: listed, kept by f's code (the shape R-79 asked to test)") {
        const Case c("e4_helper_same");
        CAPTURE(c.errors());
        CHECK(c.accepted());
        CHECK(c.owner_listed(kHx));
        CHECK(c.decision(kHx).decision == DecisionKind::BindOldData);
        CHECK(c.decision(kHx).old_address.rva == 0x3018);
        CHECK(c.decision(kHGuard).old_address.rva == 0x3020);
        CHECK(c.decision(kFy).old_address.rva == 0x3028);
        CHECK_FALSE(c.owner_listed(kFy));
    }
    SUBCASE("e1: f edited: listed and refused by f's code, as on main") {
        const Case c("e1_helper_static_edit");
        CHECK_FALSE(c.accepted());
        CHECK(c.owner_listed(kHx));
        CHECK(contains(c.errors(), "CML3207 static data 'h::x'"));
        CHECK(contains(c.errors(), "'f' (rva 0x1070) holds a record 'x' of the static's name"));
        CHECK(contains(c.errors(), "the code of 'f' changed"));
        CHECK_FALSE(c.owner_listed(kFy));  // f's own y lies outside the site: proven f's own
    }
    SUBCASE("e5: h's signature changed (h(int)): listed and refused by f's code, as on main") {
        const Case c("e5_helper_overload");
        CHECK_FALSE(c.accepted());
        CHECK(c.owner_listed("?x@?1??h@@YAAEAUObj@@H@Z@4U2@A"));
        CHECK(contains(c.errors(), "CML3207 static data 'h::x'"));
        CHECK(contains(c.errors(), "the code of 'f' changed"));
    }
}

TEST_CASE("WP-70 (R-77 item 1): a procedure without inline sites is read per compiland (y1)") {
    // y1: f inlines nothing (no site in f; its lambda is kept as its own call operator), g inlines hs, so the compiland records
    // sites. On main f's records were unknown ("sites-unreadable") and f's own x was refused by the lambda's static of the name.
    {
        const auto pdb = pdb::PdbIndex::open_pdb(path_of("y1_own_nosite.pdb"));
        REQUIRE(pdb.has_value());
        const std::vector<pdb::ProcStatic> st = statics_of(**pdb, "y1_own_nosite.old.obj", "f");
        REQUIRE(st.size() == 2);
        for (const pdb::ProcStatic& s : st) {
            CHECK_FALSE(s.site_known);
            CHECK(s.site_none);
            CHECK(s.site_depth == 0);
        }
        std::vector<std::uint32_t> cis = (*pdb)->compilands_by_object_name("y1_own_nosite.old.obj");
        if (cis.empty()) {
            cis = (*pdb)->compilands_by_object_stem("y1_own_nosite.old.obj");
        }
        REQUIRE(cis.size() == 1);
        const auto sites = (*pdb)->compiland_inline_sites(cis[0]);
        REQUIRE(sites.has_value());
        CHECK(sites->readable);
        CHECK(sites->sites >= 1);
    }
    for (const char* stem : {"y1_own_nosite", "y1_own_nosite.noref"}) {
        CAPTURE(stem);
        const TraceLog logged;
        const Case c("y1_own_nosite", stem);
        CAPTURE(c.errors());
        CHECK(c.accepted());
        CHECK(c.decision(kOwnX).decision == DecisionKind::BindOldData);
        CHECK(c.decision(kOwnX).old_address.rva == 0x3010);
        CHECK(c.decision(kOwnGuard).old_address.rva == 0x3018);
        CHECK(c.decision(kX).old_address.rva == 0x3020);
        CHECK(c.decision(kGuard).old_address.rva == 0x3028);
        // (R-77 item 6) the label of a procedure without any site in a compiland that records sites
        CHECK(logged.has("WP66-SITES proc='f'", " no-sites"));
    }
    SUBCASE("a compiland without any site proves nothing by it (c1 with f's only site removed)") {
        const Rewritten pdb = rewritten("c1_wp40_once.pdb", "c1_nosite70.pdb", [](std::vector<std::byte>& b) { remove_site(b, 220, 176, 300); });
        const TraceLog logged;
        const Case c("c1_wp40_once", std::string(), pdb);
        CHECK_FALSE(c.accepted());
        CHECK(c.by_site() == 0);
        CHECK(logged.has("WP66-SITES proc='f'", "no-sites compiland-without-sites"));
    }
}

TEST_CASE("WP-70 (R-77 item 2): a lambda new to the edit does not keep f's own static from its proof (y2)") {
    // y2: f's own x next to an inlined lambda_1's x; the edit adds lambda_2 with an x. On main lambdas_visible refused f's x
    // ("the lambda of ...lambda_2... is neither inlined into the candidates' procedures nor a call operator").
    const TraceLog logged;
    const Case c("y2_new_lambda");
    CAPTURE(c.errors());
    CHECK(c.decision(kOwnX).decision == DecisionKind::BindOldData);
    CHECK(c.decision(kOwnX).old_address.rva == 0x3010);
    CHECK(c.decision(kOwnGuard).old_address.rva == 0x3018);
    CHECK_FALSE(contains(c.errors(), "static data 'f::x'"));
    CHECK(logged.has("WP70-NEW-LAMBDA", "<lambda_2>"));
    // The lambdas' statics stay WP-40's: a lambda added changes the set, refused as on main.
    CHECK_FALSE(c.accepted());
    CHECK(contains(c.errors(), "static data 'f::<lambda_1>::operator()::x'"));
    CHECK_FALSE(bound(c, kX));
}

TEST_CASE("WP-70 (R-77 item 3): the cross-procedure check resolves the closures of a procedure whose sites cannot be read") {
    // k1's PDB with the end of call<lambda_2>'s site moved: its records are unknown, so the check reads the closures it inlined
    // (keys resolved on the unique names as recorded) and gives up on lambda_2 of f. k1 is refused, as it is with the sites read.
    const Rewritten pdb = rewritten("k1_elsewhere.pdb", "k1_bad_call.pdb", [](std::vector<std::byte>& b) {
        // S_INLINESITE: kind, pParent = 176 (call<lambda_2>), pEnd = 364.
        const std::vector<std::size_t> at = find_all(b, {0x4D, 0x11, 0xB0, 0x00, 0x00, 0x00, 0x6C, 0x01, 0x00, 0x00});
        REQUIRE(at.size() == 1);
        b[at[0] + 6] = static_cast<std::byte>(0x68);  // pEnd 364 -> 360
    });
    const TraceLog logged;
    const Case c("k1_elsewhere", std::string(), pdb);
    CAPTURE(c.errors());
    CHECK_FALSE(c.accepted());
    CHECK(c.by_site() == 0);
    CHECK_FALSE(bound(c, kX));
    CHECK(logged.has("WP66-SITE-NO", "inlined the lambda <lambda_2>@?1??f@@YAXXZ@ of 'f'"));
}

TEST_CASE("WP-70 (R-77 item 4): the candidate filter never leaves only records in sites (y3)") {
    // y3: lambda_1 and lambda_2 inlined with an x each, f has none; the edit deletes lambda_2 and gives f an own x. The filter
    // drops lambda_1's record (the patch defines its x) and would leave lambda_2's alone, a record in a site: the whole set stays.
    const TraceLog logged;
    const Case c("y3_filter_sites");
    CAPTURE(c.errors());
    CHECK_FALSE(c.accepted());
    CHECK_FALSE(bound(c, kOwnX));
    CHECK(contains(c.errors(), "static data 'f::x' (?x@?1??f@@YAXXZ@4UObj@@A) in y3_filter_sites.patch.obj cannot be paired with the 2 record(s) named 'x'"));
    CHECK(logged.has("WP70-FILTER-KEPT 'x' of 'f'"));
}

TEST_CASE("WP-70 (R-77 item 5): a later /GL- turns /GL off in the recorded command line") {
    // c1's compile command line rewritten (same length): "-Ob2 -Z7" -> "-GL -GL-" reads positions (main did not: the first /GL
    // won), "-GL- -GL" does not.
    const std::string from = "-nologo -O2 -Ob2 -Z7 -std:c++20 -GS- -c -W0 -MT";
    SUBCASE("/GL then /GL-: read") {
        const Rewritten pdb = rewritten("c1_wp40_once.pdb", "c1_gl_off.pdb", [&](std::vector<std::byte>& b) {
            replace_text(b, from, "-nologo -O2 -GL -GL- -std:c++20 -GS- -c -W0 -MT");
        });
        const Case c("c1_wp40_once", std::string(), pdb);
        CAPTURE(c.errors());
        CHECK(c.accepted());
        CHECK(c.by_site() == 2);
    }
    SUBCASE("/GL- then /GL: not read") {
        const Rewritten pdb = rewritten("c1_wp40_once.pdb", "c1_gl_on.pdb", [&](std::vector<std::byte>& b) {
            replace_text(b, from, "-nologo -O2 -GL- -GL -std:c++20 -GS- -c -W0 -MT");
        });
        const TraceLog logged;
        const Case c("c1_wp40_once", std::string(), pdb);
        CHECK_FALSE(c.accepted());
        CHECK(c.by_site() == 0);
        CHECK(logged.has("WP66-CL", "why=the old compiland was compiled with /GL"));
    }
}

TEST_CASE("WP-70 (R-77 item 7): the rewritten copies of the inputs are removed when the test is done") {
    std::string path;
    {
        const Rewritten copy = rewritten("c1_wp40_once.pdb", "c1_copy70.pdb", [](std::vector<std::byte>&) {});
        path = copy.path;
        CHECK(std::ifstream(path, std::ios::binary).good());
    }
    CHECK_FALSE(std::ifstream(path, std::ios::binary).good());
}

// ---- WP-70, review of 2f03ca1 --------------------------------------------------------------------------------------------

TEST_CASE("WP-70 review (finding 2): a closure whose name cannot be resolved counts as the function's in the cross-procedure check") {
    // k1 with call<lambda_2>'s site end moved (as in item 3) and lambda_2's unique name made unreadable after its first component
    // (`?1?@f` for `?1??f`, its discriminator kept): neither the recorded name nor the stripped tail resolves. main read the
    // stripped tail as written, did not take it for a closure of f, and bound the patch's lambda_1 (the old lambda_2) to the
    // deleted lambda_1's record. Now the check fails closed.
    const Rewritten pdb = rewritten("k1_elsewhere.pdb", "k1_bad_name.pdb", [](std::vector<std::byte>& b) {
        const std::vector<std::size_t> at = find_all(b, {0x4D, 0x11, 0xB0, 0x00, 0x00, 0x00, 0x6C, 0x01, 0x00, 0x00});
        REQUIRE(at.size() == 1);
        b[at[0] + 6] = static_cast<std::byte>(0x68);  // pEnd 364 -> 360
        replace_text(b, "<lambda_2>@?1??f@@YAXXZ@`781f3b47", "<lambda_2>@?1?@f@@YAXXZ@`781f3b47");
    });
    const TraceLog logged;
    const Case c("k1_elsewhere", std::string(), pdb);
    CAPTURE(c.errors());
    CHECK_FALSE(c.accepted());
    CHECK(c.by_site() == 0);
    CHECK_FALSE(bound(c, kX));
    CHECK(logged.has("WP66-SITE-NO", "inlined the lambda <lambda_2>@?1?@f@@YAXXZ@ of 'f'"));
}

TEST_CASE("WP-70 review (finding 3): a recorded command line that cannot be read is not taken for 'no /GL'") {
    // c1's S_BUILDINFO (BuildId 0x1010) pointed at an LF_STRING_ID (0x1000): build_env fails, so positions are not read and c1 is
    // refused as on main before WP-66.
    const Rewritten pdb = rewritten("c1_wp40_once.pdb", "c1_bad_buildinfo.pdb", [](std::vector<std::byte>& b) {
        const std::vector<std::size_t> at = find_all(b, {0x06, 0x00, 0x4C, 0x11, 0x10, 0x10, 0x00, 0x00});
        REQUIRE(at.size() == 1);
        b[at[0] + 4] = static_cast<std::byte>(0x00);  // BuildId 0x1010 -> 0x1000
    });
    const TraceLog logged;
    const Case c("c1_wp40_once", std::string(), pdb);
    CHECK_FALSE(c.accepted());
    CHECK(c.by_site() == 0);
    CHECK(logged.has("WP66-CL", "why=the recorded command line cannot be read"));
}

TEST_CASE("WP-70 reviews (round 1, finding 1; round 2): a function template's static is never bound by its site (e6, e7, e8, e9)") {
    // cl names the inlinee of a template instance plainly (LF_FUNC_ID: ctr<1> -> `ctr`), so a site cannot tell ctr<1> from ctr<2>,
    // nor h<1> from a plain h. 2f03ca1 bound e6's ctr<2>::c to ctr<1>::c's live object; d789264's exact comparison still bound e9's
    // plain h::s to h<1>::s's. R-79's site binding is removed: every case is listed for f's code and decided by it, as on main.
    //   e6: f switches from ctr<1> to ctr<2> (one signature);
    //   e7: ctr<1> kept, f edited (the control);
    //   e8: the template instance h<1> replaced by a non-template h (both internal, one signature), f's code the same;
    //   e9: e8 with f edited too (d789264 bound it).
    {
        const auto pdb = pdb::PdbIndex::open_pdb(path_of("e6_template_switch.pdb"));
        REQUIRE(pdb.has_value());
        const std::vector<pdb::ProcStatic> st = statics_of(**pdb, "e6_template_switch.old.obj", "f");
        REQUIRE(!st.empty());
        CHECK(st.front().site_depth == 1);
        pdb::PdbIndex::Inlinee e;
        e.id = st.front().site_inlinee;
        pdb::PdbIndex::resolve_inlinee((*pdb)->types(), e);
        CHECK(e.name == "ctr");  // the template arguments are not recorded
    }
    for (const char* name : {"e6_template_switch", "e7_template_same", "e9_template_to_plain_edit"}) {
        CAPTURE(name);
        const Case c(name);
        CAPTURE(c.errors());
        CHECK_FALSE(c.accepted());
        CHECK(contains(c.errors(), "CML3207"));
        CHECK(contains(c.errors(), "the code of 'f' changed"));
    }
    {
        // e8 (f's code is the same: h<1>() and the plain h() compile alike): WP-64 lists the plain h::s, and only f's unchanged
        // code keeps it (WP-57's rule), as on main. Nothing pairs it in the planner.
        const Case c("e8_template_to_plain");
        CAPTURE(c.errors());
        CHECK(c.owner_listed("?s@?1??h@@YAAEAUObj@@XZ@4U2@A"));
        CHECK(c.accepted());
    }
}

TEST_CASE("WP-70 review of d789264 (finding 2): the /GL check fails closed on an empty command line or no S_BUILDINFO") {
    SUBCASE("an empty command line (LF_BUILDINFO's CommandLine id 0)") {
        const Rewritten pdb = rewritten("c1_wp40_once.pdb", "c1_empty_cmd.pdb", [](std::vector<std::byte>& b) {
            // LF_BUILDINFO 0x1010: cwd 0x1000, tool 0x1001, source 0x1008, pdb 0x1003, command 0x100F (every copy of the page)
            const std::vector<std::size_t> at = find_all(b, {0x1A, 0x00, 0x03, 0x16, 0x05, 0x00, 0x00, 0x10, 0x00, 0x00, 0x01, 0x10, 0x00, 0x00, 0x08, 0x10, 0x00, 0x00,
                                                             0x03, 0x10, 0x00, 0x00, 0x0F, 0x10, 0x00, 0x00});
            REQUIRE(!at.empty());
            for (const std::size_t k : at) {
                b[k + 22] = static_cast<std::byte>(0x00);
                b[k + 23] = static_cast<std::byte>(0x00);
            }
        });
        const TraceLog logged;
        const Case c("c1_wp40_once", std::string(), pdb);
        CHECK_FALSE(c.accepted());
        CHECK(c.by_site() == 0);
        CHECK(logged.has("WP66-CL", "why=the recorded command line cannot be read (the command line is empty)"));
    }
    SUBCASE("no S_BUILDINFO (the compiland's record turned into S_SKIP)") {
        const Rewritten pdb = rewritten("c1_wp40_once.pdb", "c1_no_buildinfo.pdb", [](std::vector<std::byte>& b) {
            const std::vector<std::size_t> at = find_all(b, {0x06, 0x00, 0x4C, 0x11, 0x10, 0x10, 0x00, 0x00});
            REQUIRE(at.size() == 1);
            b[at[0] + 2] = static_cast<std::byte>(0x07);
            b[at[0] + 3] = static_cast<std::byte>(0x00);
        });
        const TraceLog logged;
        const Case c("c1_wp40_once", std::string(), pdb);
        CHECK_FALSE(c.accepted());
        CHECK(c.by_site() == 0);
        CHECK(logged.has("WP66-CL", "positions=not-read refusals=read why=the recorded command line cannot be read (the compiland has no S_BUILDINFO)"));
        // (Review of 88067b4) Binding by position is off here; the reset refusal still fires without S_BUILDINFO: k4 below.
    }
}

TEST_CASE("WP-70 review of d789264 (finding 3): a record in a known site whose inlinee cannot be read makes the cross-procedure check give up") {
    // k1 with the inlinee of call<lambda_2>'s site (0x1019, lambda_2's call operator) pointed at an id the IPI does not hold.
    const Rewritten pdb = rewritten("k1_elsewhere.pdb", "k1_bad_inlinee.pdb", [](std::vector<std::byte>& b) {
        const std::vector<std::size_t> at = find_all(b, {0x4D, 0x11, 0xB0, 0x00, 0x00, 0x00, 0x6C, 0x01, 0x00, 0x00, 0x19, 0x10, 0x00, 0x00});
        REQUIRE(at.size() == 1);
        b[at[0] + 10] = static_cast<std::byte>(0xFF);
        b[at[0] + 11] = static_cast<std::byte>(0x7F);
    });
    const TraceLog logged;
    const Case c("k1_elsewhere", std::string(), pdb);
    CAPTURE(c.errors());
    CHECK_FALSE(c.accepted());
    CHECK(c.by_site() == 0);
    CHECK_FALSE(bound(c, kX));
    CHECK(logged.has("WP66-SITE-NO", "in an inline site whose inlinee cannot be read"));
}

TEST_CASE("WP-70 review of d84159f (finding 2): a known site of closure code whose closure cannot be named makes the cross-procedure check give up") {
    // k1 with lambda_2's unique name made `.?XV<lambda_2>...` (no `.?A`): call<lambda_2>'s site still reads as closure code, but its
    // closure has no name. main and d84159f skipped it and bound the patch's lambda_1 (the old lambda_2) to the deleted lambda_1's
    // record by site.
    const Rewritten pdb = rewritten("k1_elsewhere.pdb", "k1_no_class.pdb", [](std::vector<std::byte>& b) {
        replace_text(b, ".?AV<lambda_2>@?1??f@@YAXXZ@", ".?XV<lambda_2>@?1??f@@YAXXZ@");
    });
    const TraceLog logged;
    const Case c("k1_elsewhere", std::string(), pdb);
    CAPTURE(c.errors());
    CHECK_FALSE(c.accepted());
    CHECK(c.by_site() == 0);
    CHECK_FALSE(bound(c, kX));
    CHECK(logged.has("WP66-SITE-NO", "closure code whose closure cannot be named"));
}

TEST_CASE("WP-70 review of d84159f (finding 3): a closure whose unique name cannot be resolved is never tied by its written name") {
    SUBCASE("k1, its sites read, lambda_2's unique name unreadable (`?1?@f`): refused; main bound it by site") {
        const Rewritten pdb = rewritten("k1_elsewhere.pdb", "k1_bad_name_known.pdb", [](std::vector<std::byte>& b) {
            replace_text(b, "<lambda_2>@?1??f@@YAXXZ@`781f3b47", "<lambda_2>@?1?@f@@YAXXZ@`781f3b47");
        });
        const Case c("k1_elsewhere", std::string(), pdb);
        CAPTURE(c.errors());
        CHECK_FALSE(c.accepted());
        CHECK(c.by_site() == 0);
        CHECK_FALSE(bound(c, kX));
    }
    SUBCASE("c1, the closure of f's own site unreadable: site pairing gives up for the function") {
        const Rewritten pdb = rewritten("c1_wp40_once.pdb", "c1_bad_name.pdb", [](std::vector<std::byte>& b) {
            replace_text(b, "<lambda_1>@?1??f@@YAXXZ@", "<lambda_1>@?1?@f@@YAXXZ@");
        });
        const TraceLog logged;
        const Case c("c1_wp40_once", std::string(), pdb);
        CHECK_FALSE(c.accepted());
        CHECK(c.by_site() == 0);
        CHECK(logged.has("WP66-SITE-NO", "has a unique name that cannot be resolved"));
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

TEST_CASE("WP-70 review of 88067b4 (the gate split): positions that bind nothing still refuse a reset (k4 /OPT:REF)") {
    // k4: the outer lambda of f inlined into the kept call<lambda_1>, the inner lambdas' x two sites deep there; none of the six
    // statics has a candidate, and WP66-RESET refuses them (above). Each rewrite takes the binding gate away (WP66-CL
    // positions=not-read); the refusal gate stands (refusals=read), so they are still refused, never made new. On 759f30e the
    // reset rule went off with the gate and the six statics were new.
    const auto check = [](const Rewritten& pdb, const std::string& why) {
        const TraceLog logged;
        const Case c("k4_resolved", std::string(), pdb);
        CAPTURE(c.errors());
        CHECK_FALSE(c.accepted());
        CHECK(c.by_site() == 0);
        CHECK(logged.has("WP66-CL", "positions=not-read refusals=read why=" + why));
        CHECK(contains(c.errors(), "would be new in the patch"));
        CHECK(contains(c.errors(), "the inline site of 'f::__l2::<lambda_1>::operator()' there"));
    };
    SUBCASE("no S_BUILDINFO") {
        const Rewritten pdb = rewritten("k4_resolved.pdb", "k4_no_buildinfo.pdb", [](std::vector<std::byte>& b) {
            const std::vector<std::size_t> at = find_all(b, {0x06, 0x00, 0x4C, 0x11, 0x12, 0x10, 0x00, 0x00});
            REQUIRE(at.size() == 1);
            b[at[0] + 2] = static_cast<std::byte>(0x07);
            b[at[0] + 3] = static_cast<std::byte>(0x00);
        });
        check(pdb, "the recorded command line cannot be read (the compiland has no S_BUILDINFO)");
    }
    SUBCASE("the LTCG flag (/GL)") {
        const Rewritten pdb = rewritten("k4_resolved.pdb", "k4_ltcg.pdb", [](std::vector<std::byte>& b) { set_ltcg(b); });
        check(pdb, "the old compiland was compiled with /GL");
    }
    SUBCASE("a cl front end older than 19.44") {
        const Rewritten pdb = rewritten("k4_resolved.pdb", "k4_fe43.pdb", [](std::vector<std::byte>& b) { set_front_end_minor(b, 43); });
        check(pdb, "the old compiland's cl front end 19.43 is older than 19.44");
    }
}
