// WP-64 (R-72, ADR-0048): the static of a kept, inlined helper keeps the running object, or the reload is refused.
//
// A `static` helper with a function-local static, inlined into every caller, has no procedure in the old image: clang-cl at /O2
// records its static as a plain record of each calling procedure (`y` in `f`, next to the inline site of `kh`). The patch's
// `?y@?1??kh@@...` found no record in a procedure of `kh` and was decided new; the patched caller then ran the helper's
// initialiser again and the running object was lost (WP-60's spike case h9_keep_helper). The planner now looks for the static in
// the procedures whose inline sites name the helper (WP-51's verdicts, as WP-56 searches the enclosing procedures for a lambda's
// static) and binds the one record found there only on WP-60's patch proof (the patch's procedure still inlines the same helper,
// the only one of its name and signature, from source files with the old checksums, and defines no other static of the name in
// its scope); otherwise the static is refused with CML3207 instead of being reset.
//
// The inputs are real: tests/unit/bind/wp64/<case>.{exe,pdb} (the old image, clang 18 clang-cl -O2 + lld-link) and
// <case>.patch.obj (the edited source), built by tests/unit/bind/wp64/build.sh from src/.
#include <algorithm>
#include <fstream>
#include <iterator>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "cml/coff/coff.h"
#include "cml/core/bind_diag_ids.h"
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

std::string path_of(const std::string& name) { return std::string(CML_BIND_WP64_DIR) + "/" + name; }

std::vector<std::byte> read_file(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    REQUIRE_MESSAGE(in.good(), path);
    const std::vector<char> raw((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    std::vector<std::byte> out(raw.size());
    std::transform(raw.begin(), raw.end(), out.begin(), [](char c) { return static_cast<std::byte>(c); });
    return out;
}

const char* const kHelperY = "?y@?1??kh@@YAAEAUObj@@XZ@4U2@A";
const char* const kHelperGuard = "?$TSS0@?1??kh@@YAAEAUObj@@XZ@4HA";

// One case: the old image, the patch, the plan and both proofs, as the pipeline runs them (WP-60's harness).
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

    // `image_name`: the old image's name when it is not the case's (the fixture's two files share fx.exe).
    explicit Case(const std::string& n, const std::string& image_name = {}) : name(n) {
        const std::string old = image_name.empty() ? n : image_name;
        auto p = pdb::PdbIndex::open_pdb(path_of(old + ".pdb"));
        REQUIRE_MESSAGE(p.has_value(), p.error().message);
        pdb = *p;
        object_bytes = read_file(path_of(n + ".patch.obj"));
        auto o = coff::Object::parse(coff::ByteSpan(object_bytes.data(), object_bytes.size()));
        REQUIRE_MESSAGE(o.has_value(), o.error().message);
        object = std::make_unique<coff::Object>(std::move(*o));
        auto img = pe::load_image_file(path_of(old + ".exe"));
        REQUIRE_MESSAGE(img.has_value(), img.error().message);
        image = std::make_unique<pe::OwnedImage>(std::move(*img));

        PlanInput in;
        in.object = object.get();
        in.object_name = n + ".patch.obj";
        in.module_pdb = pdb.get();
        in.module_name = old + ".exe";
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

    const SymbolDecision& decision(const std::string& symbol) const {
        const SymbolDecision* d = plan.find_decision(symbol);
        REQUIRE_MESSAGE(d != nullptr, symbol);
        return *d;
    }
    // The old record `record` of procedure `proc` (its RVA), read from the old image's PDB.
    std::uint32_t record_rva(const std::string& proc, const std::string& record = "y") const {
        for (std::uint32_t ci = 0; ci < pdb->compiland_count(); ++ci) {
            const auto syms = pdb->compiland_symbols(ci);
            REQUIRE(syms.has_value());
            for (const pdb::SymbolView& v : *syms) {
                if (pdb::is_data_kind(v.kind) && v.name == record && v.parent_proc != pdb::kNoSymbol && v.parent_proc < syms->size() && (*syms)[v.parent_proc].name == proc) {
                    return v.rva;
                }
            }
        }
        FAIL("no record " << record << " in " << proc);
        return kNoRva;
    }
    std::string errors() const {
        std::string out;
        for (const Diag& d : plan_errors) {
            out += d.id() + ": " + d.message + "\n";
        }
        return out;
    }
};

// The plan refuses the helper's static with WP-64's CML3207, naming `why`.
void check_refused(const Case& c, const std::string& why) {
    CAPTURE(c.name);
    const std::string all = c.errors();
    CAPTURE(all);
    CHECK_FALSE(c.planned);
    const Diag* found = nullptr;
    for (const Diag& d : c.plan_errors) {
        if (contains(d.message, kHelperY)) {
            found = &d;
            break;
        }
    }
    REQUIRE(found != nullptr);
    CHECK(found->id() == "CML3207");
    CHECK(contains(found->message, "has no record in a procedure of 'kh'"));
    CHECK(contains(found->message, "as a new static the patch would construct it again"));
    CHECK(contains(found->message, why));
    CHECK(contains(found->what_to_do, "Leave the helper's source file unchanged while the program runs"));
    CHECK(c.decision(kHelperY).decision == DecisionKind::PatchNewData);
}

}  // namespace

TEST_CASE("WP-64 (R-72): a kept helper from an unchanged header keeps its static (k1, WP-60's h9_keep_helper)") {
    const Case c("k1_keep_header");
    const std::string all = c.errors();
    CAPTURE(all);
    REQUIRE(c.planned);
    const SymbolDecision& y = c.decision(kHelperY);
    CHECK(y.decision == DecisionKind::BindOldData);
    CHECK(y.source == BindSource::CompilandHelper);
    CHECK(y.old_address.rva == c.record_rva("f"));
    const SymbolDecision& guard = c.decision(kHelperGuard);
    CHECK(guard.decision == DecisionKind::BindOldData);
    CHECK(c.owner_proof.empty());
    CHECK(c.lambda_proof.empty());
}

TEST_CASE("WP-64 (R-72): a helper in the edited file is not proven: refused instead of reset (k2, WP-60's h9_keep_helper)") {
    // WP-60's spike case as it was written: `static Obj& kh()` in the file whose g is edited. The record `y` of f is found, but the
    // helper's source file is the edited one: its checksum changed, so nothing proves the record is still kh's static.
    const Case c("k2_keep_samefile");
    check_refused(c, "the record 'y' at rva ");
    check_refused(c, "of 'f' (rva ");
    check_refused(c, "the patch does not prove it unchanged (its source file changed");
}

TEST_CASE("WP-64 (R-72): a helper from a header whose content changed is not proven (k3)") {
    const Case c("k3_header_changed");
    check_refused(c, "its source file changed (the checksums its inlinee lines name differ)");
}

TEST_CASE("WP-64 (R-72): a caller with an own static of the name holds two records: refused (k4)") {
    // f's own `y` and kh's `y` are both plain records `y` of f: which one is kh's cannot be told.
    const Case c("k4_own_and_helper");
    check_refused(c, "'f' holds 2 records 'y' (its own statics and those of what it inlined are recorded alike)");
}

TEST_CASE("WP-64 (R-72): a helper inlined into two callers of the patch is not proven (k5)") {
    // The old image records kh's `y` in f and in k at one address; the patch records it in both as well, and WP-60's proof needs
    // the one procedure of the patch that declares the static (an accepted limitation, docs/wp/WP-64.md).
    const Case c("k5_two_callers");
    CHECK(c.record_rva("f") == c.record_rva("k"));
    check_refused(c, "several procedure records of the patch declare the static");
}

TEST_CASE("WP-64 (R-72): a helper the patch no longer inlines is not proven (k6)") {
    // The patch takes kh's address and calls it through a pointer: its static is declared in kh's own procedure, which does not
    // inline kh.
    const Case c("k6_not_inlined");
    check_refused(c, "the patch's function no longer inlines it");
}

TEST_CASE("WP-64 (R-72): the fixture's step keep_9 binds `ky`, ksame_10 is refused (planner_pairing_o2, clang 18)") {
    // tests/fixtures/planner_pairing_o2's keep.cpp and keepsame.cpp, compiled as the fixture's clang-cl cells compile them, the
    // edits applied as the scenario applies them; both files are compilands of one old image, as in the fixture.
    SUBCASE("keep_9: keep_name() from the unchanged keep.h: `ky` and its guard are bound, nothing is refused") {
        const Case c("fx_keep_9", "fx");
        const std::string all = c.errors();
        CAPTURE(all);
        REQUIRE(c.planned);
        const SymbolDecision& ky = c.decision("?ky@?1??keep_name@@YAAEAUO2Name@@XZ@4U2@A");
        CHECK(ky.decision == DecisionKind::BindOldData);
        CHECK(ky.source == BindSource::CompilandHelper);
        CHECK(ky.old_address.rva == c.record_rva("o2_keep_step", "ky"));
        CHECK(c.decision("?$TSS0@?1??keep_name@@YAAEAUO2Name@@XZ@4HA").decision == DecisionKind::BindOldData);
        CHECK(c.owner_proof.empty());
    }
    SUBCASE("ksame_10: ksame_name() in the edited keepsame.cpp: refused (CML3207), `ks` is never constructed again") {
        const Case c("fx_ksame_10", "fx");
        const std::string all = c.errors();
        CAPTURE(all);
        CHECK_FALSE(c.planned);
        REQUIRE_FALSE(c.plan_errors.empty());
        CHECK(c.plan_errors.front().id() == "CML3207");
        CHECK(contains(c.plan_errors.front().message, "static data 'ksame_name::ks'"));
        CHECK(contains(c.plan_errors.front().message, "of 'o2_ksame_step' (rva "));
        CHECK(contains(c.plan_errors.front().message, "its source file changed"));
    }
}
