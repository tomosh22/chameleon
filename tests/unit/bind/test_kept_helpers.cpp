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
#include "cml/core/bind_names.h"
#include "cml/core/bind_plan.h"
#include "cml/core/hook_narrowing.h"
#include "cml/pdb/index.h"
#include "cml/pe/pe.h"
#include "cml/util/log.h"
#include "doctest.h"
#include "synth.h"
#include "worlds.h"
#include "../pdb/type_builder.h"

using namespace cml;
using namespace cml::core;
using namespace cml::core::bind;
using namespace cml_bind_test;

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
    // `compiland`: the old compiland's case name when it is not the case's (ksame_11 is planned against keepsame.cpp's).
    explicit Case(const std::string& n, const std::string& image_name = {}, const std::string& compiland = {}) : name(n) {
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
        in.compiland = (compiland.empty() ? n : compiland) + ".old.obj";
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

// The plan refuses the helper's static `symbol` with WP-64's CML3207, naming `why`.
void check_refused(const Case& c, const std::string& why, const std::string& symbol = kHelperY, const std::string& helper = "kh") {
    CAPTURE(c.name);
    const std::string all = c.errors();
    CAPTURE(all);
    CHECK_FALSE(c.planned);
    const Diag* found = nullptr;
    for (const Diag& d : c.plan_errors) {
        if (contains(d.message, symbol)) {
            found = &d;
            break;
        }
    }
    REQUIRE(found != nullptr);
    CHECK(found->id() == "CML3207");
    CHECK(contains(found->message, "and its function '" + helper + "' could not be shown to have a procedure of its own there"));
    CHECK(contains(found->message, "as a new static the patch would construct it again"));
    CHECK(contains(found->message, why));
    CHECK(contains(found->what_to_do, "Leave the helper's source file and its callers unchanged while the program runs"));
    CHECK(c.decision(symbol).decision == DecisionKind::PatchNewData);
}

// Bound to the record of `proc` by WP-60's patch proof: not listed, nothing refused.
void check_bound_by_patch(const Case& c, const std::string& symbol, const std::string& proc, const std::string& record = "y") {
    CAPTURE(c.name);
    const std::string all = c.errors();
    CAPTURE(all);
    REQUIRE(c.planned);
    const SymbolDecision& d = c.decision(symbol);
    CHECK(d.decision == DecisionKind::BindOldData);
    CHECK(d.source == BindSource::CompilandHelper);
    CHECK(d.old_address.rva == c.record_rva(proc, record));
    for (const InlinedOwnerStatic& s : c.plan.inlined_owner_statics) {
        CHECK_FALSE(s.symbol == symbol);
    }
    CHECK(c.owner_proof.empty());
    CHECK(c.lambda_proof.empty());
}

// Paired with the record of `procs` and listed once per procedure for WP-57's proof (`inlinee_static`); `proven`: the proof
// keeps it, else it refuses it with CML3207 naming `why`.
void check_by_code(const Case& c, const std::string& symbol, const std::vector<std::string>& procs, bool proven, const std::string& why = {},
                   const std::string& record = "y") {
    CAPTURE(c.name);
    const std::string all = c.errors();
    CAPTURE(all);
    REQUIRE(c.planned);
    const SymbolDecision& d = c.decision(symbol);
    CHECK(d.decision == DecisionKind::BindOldData);
    CHECK(d.source == BindSource::CompilandHelper);
    CHECK(d.old_address.rva == c.record_rva(procs.front(), record));
    std::vector<std::string> listed;
    for (const InlinedOwnerStatic& s : c.plan.inlined_owner_statics) {
        if (s.symbol == symbol) {
            CHECK(s.inlinee_static);
            CHECK(s.step == "WP-64");
            CHECK(s.record_rva == d.old_address.rva);
            CHECK(contains(s.risk, "holds a record '" + record + "' of the static's name, and '"));
            CHECK(contains(s.risk, "' could not be shown to have a procedure of its own there, and the patch does not prove the record is the static ("));
            listed.push_back(s.proc);
        }
    }
    std::sort(listed.begin(), listed.end());
    std::vector<std::string> want = procs;
    std::sort(want.begin(), want.end());
    CHECK(listed == want);
    if (proven) {
        const std::string proof = c.owner_proof.empty() ? std::string() : c.owner_proof.front().message;
        CAPTURE(proof);
        CHECK(c.owner_proof.empty());
        return;
    }
    REQUIRE(c.owner_proof.size() >= 1);
    const Diag& r = c.owner_proof.front();
    CAPTURE(r.message);
    CHECK(r.id() == "CML3207");
    CHECK(contains(r.message, "static data '"));
    CHECK(contains(r.message, "that refers to the static proves the record is its static"));
    CHECK(contains(r.message, why));
    CHECK(contains(r.what_to_do, "unchanged while the program runs (edit other functions of the file)"));
}

}  // namespace

TEST_CASE("WP-64 (R-72): a kept helper from an unchanged header keeps its static by the patch proof (k1)") {
    const Case c("k1_keep_header");
    check_bound_by_patch(c, kHelperY, "f");
    CHECK(c.decision(kHelperGuard).decision == DecisionKind::BindOldData);  // clang-cl: placed by pass C from the layout
}

TEST_CASE("WP-64 (R-72): a helper in the edited file keeps its static while its caller is unchanged (k2, WP-60's h9_keep_helper)") {
    // WP-60's spike case as written: `static Obj& kh()` in the file whose g is edited. The patch proof fails (the helper's source
    // file changed), and f, which holds the record, is the old code and refers to kh's static: WP-57's proof keeps it.
    const Case c("k2_keep_samefile");
    check_by_code(c, kHelperY, {"f"}, true);
    CHECK(c.decision(kHelperGuard).decision == DecisionKind::BindOldData);
}

TEST_CASE("WP-64 (R-72, review of 2779baf): a helper in the edited file whose caller is edited too is refused (k7)") {
    const Case c("k7_caller_edited");
    check_by_code(c, kHelperY, {"f"}, false, "the code of 'f' changed");
}

TEST_CASE("WP-64 (R-72): a helper from a header whose content changed: the caller's code changed with it, refused (k3)") {
    const Case c("k3_header_changed");
    check_by_code(c, kHelperY, {"f"}, false, "the code of 'f' changed");
    CHECK(contains(c.plan.inlined_owner_statics.front().risk, "its source file changed (the checksums its inlinee lines name differ)"));
}

TEST_CASE("WP-64 (R-72): a caller with an own static of the name holds two records: refused (k4)") {
    // f's own `y` and kh's `y` are both plain records `y` of f: which one is kh's cannot be told.
    const Case c("k4_own_and_helper");
    check_refused(c, "holds records 'y' at 2 addresses (its own statics and those of what it inlined are recorded alike)");
}

TEST_CASE("WP-64 (R-72): a helper inlined into two callers is kept when both are unchanged (k5)") {
    // The old image records kh's `y` in f and in k at one address; the patch records it in both as well, so WP-60's proof (one
    // patch procedure that declares the static) does not hold, and both callers are listed: both are the old code.
    const Case c("k5_two_callers");
    CHECK(c.record_rva("f") == c.record_rva("k"));
    check_by_code(c, kHelperY, {"f", "k"}, true);
    CHECK(contains(c.plan.inlined_owner_statics.front().risk, "several procedure records of the patch declare the static"));
}

TEST_CASE("WP-64 (R-72): a helper the patch no longer inlines: the caller changed, refused (k6)") {
    // The patch takes kh's address and calls it through a pointer: its static is declared in kh's own procedure.
    const Case c("k6_not_inlined");
    check_by_code(c, kHelperY, {"f"}, false, "the code of 'f' changed");
    CHECK(contains(c.plan.inlined_owner_statics.front().risk, "the patch's function no longer inlines it"));
}

TEST_CASE("WP-64 (R-72, review of 2779baf, finding 1): a caller with an own guarded static next to the helper's binds both (k8)") {
    // f's own `static Obj z` (its record and, under cl, its `$TSS0` sit in f) next to kh's `y` from the unchanged keep.h: one
    // address of `y` in f, and the patch's f records `y` at one address, so the patch proof binds it; z pairs as f's own.
    const Case c("k8_own_static");
    check_bound_by_patch(c, kHelperY, "f");
    CHECK(c.decision("?z@?1??f@@YAXPEAHH@Z@4UObj@@A").decision == DecisionKind::BindOldData);
}

TEST_CASE("WP-64 (R-72, review of 2779baf, finding 4): a static function template's static is found although its inlinee is named `kt`") {
    // clang 18 names the inlinee of `kt<1>` `kt` (LF_FUNC_ID without template arguments), the static's display `kt<1>::y`: they
    // are compared without template arguments. (Delta review of 5a29f8c, finding 1) The patch proof cannot tell `kt<1>` from
    // `kt<2>` (one name, one signature, one header), so such a match is proven only by the callers' code: f is unchanged here.
    const Case c("k9_template");
    check_by_code(c, "?y@?1???$kt@$00@@YAAEAUObj@@XZ@4U1@A", {"f"}, true);
    CHECK(contains(c.plan.inlined_owner_statics.front().risk, "inlined 'kt', not named exactly 'kt<1>' (template arguments or scope)"));
}

TEST_CASE("WP-64 (R-72, delta review of 5a29f8c, finding 1): another instantiation never takes the old one's static (k10, kt<1> -> kt<2>)") {
    // The old f inlined kt<1> (its `y` a plain record of f), the patch's f inlines kt<2> from the same unchanged header: both
    // inlinees are `kt` of one signature, so the patch proof would have bound kt<2>'s `y` to kt<1>'s live object. f changed: refused.
    const Case c("k10_template_switch");
    check_by_code(c, "?y@?1???$kt@$01@@YAAEAUObj@@XZ@4U1@A", {"f"}, false, "the code of 'f' changed");
}

TEST_CASE("WP-64 (R-72): the fixture's steps keep_9 and ksame_10 keep their statics, ksame_11 is refused (planner_pairing_o2, clang 18)") {
    // tests/fixtures/planner_pairing_o2's keep.cpp and keepsame.cpp, compiled as the fixture's clang-cl cells compile them, the
    // edits applied as the scenario applies them; both files are compilands of one old image, as in the fixture.
    const char* const ks = "?ks@?1??ksame_name@@YAAEAUO2Name@@XZ@4U2@A";
    SUBCASE("keep_9: keep_name() from the unchanged keep.h: `ky` and its guard are bound by the patch proof") {
        const Case c("fx_keep_9", "fx");
        check_bound_by_patch(c, "?ky@?1??keep_name@@YAAEAUO2Name@@XZ@4U2@A", "o2_keep_step", "ky");
        CHECK(c.decision("?$TSS0@?1??keep_name@@YAAEAUO2Name@@XZ@4HA").decision == DecisionKind::BindOldData);
    }
    SUBCASE("ksame_10: ksame_name() in the edited keepsame.cpp, o2_ksame_step() unchanged: `ks` kept by the caller's code") {
        const Case c("fx_ksame_10", "fx");
        check_by_code(c, ks, {"o2_ksame_step"}, true, {}, "ks");
        CHECK(c.decision("?$TSS0@?1??ksame_name@@YAAEAUO2Name@@XZ@4HA").decision == DecisionKind::BindOldData);
    }
    SUBCASE("ksame_11: o2_ksame_step() itself edited: refused (CML3207), `ks` is never constructed again") {
        const Case c("fx_ksame_11", "fx", "fx_ksame_10");
        check_by_code(c, ks, {"o2_ksame_step"}, false, "the code of 'o2_ksame_step' changed", "ks");
    }
}

// ---- synthetic PDBs: cl's shape (findings 1, delta 4) and the evidence a static needs (delta findings 2, 3) ------------------------------

namespace {

tp::Bytes site(std::uint32_t inlinee) {
    tp::Bytes b;
    tp::put32(b, 0);  // parent
    tp::put32(b, 0);  // end
    tp::put32(b, inlinee);
    b.push_back(0x0B);  // annotations
    b.push_back(0x04);
    return b;
}

struct Synth {
    SynthWorld w = basic_world(false);
    tp::TypeSet tpi;
    std::uint32_t args = 0;
    std::uint32_t fn_void = 0;
    std::uint32_t fn_int = 0;
    std::uint32_t kh = 0;  // LF_FUNC_ID of `int kh()`

    Synth() {
        args = tpi.add(tp::kLfArgList, tp::lf_arglist({}));
        fn_void = tpi.add(tp::kLfProcedure, tp::lf_procedure(tp::kTVoid, args, 0));
        fn_int = tpi.add(tp::kLfProcedure, tp::lf_procedure(tp::kTInt, args, 0));
        kh = w.spec.ipi.record(tp::kLfFuncId, tp::lf_func_id(fn_int, "kh"));
    }
    std::string patch_function;  // a static function the patch defines out of line (its decorated name), or ""
    tp::Records& r() { return w.tu().symbols; }
    // The TU becomes a C compiland (S_COMPILE3 language C); call before adding records.
    void c_language() {
        tp::Records fresh;
        fresh.objname(w.tu().name);
        fresh.compile3(0, 0, 0xD0, "Test Compiler 19.44");
        w.tu().symbols = std::move(fresh);
    }
    // LF_MFUNC_ID of `int cls::name()`, a member of class `cls`.
    std::uint32_t member(const std::string& cls, const std::string& unique, const std::string& name) {
        const std::uint32_t c = tpi.add(tp::kLfClass, tp::lf_udt(cls, unique, true));
        const std::uint32_t this_ptr = tpi.add(tp::kLfPointer, tp::lf_pointer(c, tp::kPtr64 | 0x400));
        const std::uint32_t fn = tpi.add(tp::kLfMFunction, tp::lf_mfunction(tp::kTInt, c, this_ptr, args, 0));
        return w.spec.ipi.record(tp::kLfMFuncId, tp::lf_mfunc_id(c, fn, name));
    }
    // Plans `statics` (name, .bss offset) of the patch, with the flag as the pipeline does (`prove`); the errors go to `errors`.
    BindPlan plan(const std::vector<std::pair<std::string, std::uint32_t>>& statics, std::vector<Diag>* errors, bool prove = true) {
        tpi.add_to(w.spec.tpi);
        w.open();
        SynthObj o;
        const std::int32_t bss = static_cast<std::int32_t>(o.section(".bss", kData, 0x80));
        for (const auto& [name, offset] : statics) {
            o.symbol(name, offset, bss, false, false);
        }
        if (!patch_function.empty()) {
            const std::int32_t text = static_cast<std::int32_t>(o.section(".text$mn", kText, 0x10));
            o.symbol(patch_function, 0, text, true, false);
        }
        Built b = o.build();
        PlanInput in = w.input(b);
        in.prove_inlined_owners = prove;
        BindPlan partial;
        auto res = plan_bind(in, errors, &partial);
        return res.has_value() ? std::move(*res) : std::move(partial);
    }
};

const char* const kSynY = "?y@?1??kh@@YAHXZ@4HA";
const char* const kSynGuard = "?$TSS0@?1??kh@@YAHXZ@4HA";

std::string all_of(const std::vector<Diag>& errors) {
    std::string out;
    for (const Diag& d : errors) {
        out += d.id() + ": " + d.message + "\n";
    }
    return out;
}

}  // namespace

TEST_CASE("WP-64 (R-72, review of 2779baf, finding 1): cl's guard of the helper's static is the `$TSS0` of its inline site") {
    // cl's shape: f has its own thread-safe static `z` and its `$TSS0` (.data 0x20, 0x28), and inlined kh, whose `y` and `$TSS0`
    // sit inside kh's inline site (0x30, 0x38). Both guards are named `$TSS0`: the helper's is the one in the inline site of `y`.
    // (The synthetic patch has no debug records, so the patch proof cannot hold: `y` is listed for f's code.)
    Synth s;
    s.r().proc(0x1110, "f", SynthWorld::kTextSec, 0x60, 0x30, 0, s.fn_void);
    s.r().data(0x110C, "z", SynthWorld::kDataSec, 0x20);
    s.r().data(0x110C, "$TSS0", SynthWorld::kDataSec, 0x28);
    s.r().add(0x114D, site(s.kh));
    s.r().data(0x110C, "y", SynthWorld::kDataSec, 0x30);
    s.r().data(0x110C, "$TSS0", SynthWorld::kDataSec, 0x38);
    s.r().add(0x114E, tp::Bytes());
    s.r().end();
    std::vector<Diag> errors;
    const BindPlan p = s.plan({{"?z@?1??f@@YAXXZ@4HA", 0x20}, {"?$TSS0@?1??f@@YAXXZ@4HA", 0x28}, {kSynY, 0x30}, {kSynGuard, 0x38}}, &errors);
    const std::string all = all_of(errors);
    CAPTURE(all);
    const SymbolDecision* y = p.find_decision(kSynY);
    REQUIRE(y != nullptr);
    CHECK(y->decision == DecisionKind::BindOldData);
    CHECK(y->old_address.rva == 0x3030);
    const SymbolDecision* guard = p.find_decision(kSynGuard);
    REQUIRE(guard != nullptr);
    CHECK(guard->decision == DecisionKind::BindOldData);
    CHECK(guard->old_address.rva == 0x3038);
    CHECK_FALSE(contains(all, kSynY));
    CHECK_FALSE(contains(all, kSynGuard));
}

TEST_CASE("WP-64 (R-72, review of 2779baf, finding 1): a helper's static outside every inline site gives cl's guard no record: refused") {
    Synth s;
    s.r().proc(0x1110, "f", SynthWorld::kTextSec, 0x60, 0x30, 0, s.fn_void);
    s.r().data(0x110C, "y", SynthWorld::kDataSec, 0x30);
    s.r().data(0x110C, "$TSS0", SynthWorld::kDataSec, 0x38);
    s.r().add(0x114D, site(s.kh));
    s.r().add(0x114E, tp::Bytes());
    s.r().end();
    std::vector<Diag> errors;
    const BindPlan p = s.plan({{kSynY, 0x30}, {kSynGuard, 0x38}}, &errors);
    const std::string all = all_of(errors);
    CAPTURE(all);
    CHECK(contains(all, "CML3600: the guard variable"));
    CHECK(contains(all, "is not inside an inline site of the helper"));
    CHECK(p.find_decision(kSynGuard)->decision == DecisionKind::PatchNewData);
}

// (Convergence ruling on 3de0534) The search fails closed: a procedure that could hold the static (its inline sites cannot all be
// read, or an inlinee matches the function by its last name with every template argument list stripped) never lets the static be
// decided new; it is bound only by proof (the patch's, on an exact match; or the code of every such procedure), else refused.

namespace {

// The static of `kh` is listed for the proof by the code of `f` (with the flag), or refused (without it), never decided new.
void check_fail_closed(Synth& with_flag, Synth& without, const std::vector<std::pair<std::string, std::uint32_t>>& statics, const std::string& symbol,
                       const std::string& could, const std::string& proc = "f") {
    std::vector<Diag> errors;
    const BindPlan p = with_flag.plan(statics, &errors);
    std::string all = all_of(errors);
    CAPTURE(all);
    REQUIRE(p.find_decision(symbol) != nullptr);
    CHECK(p.find_decision(symbol)->decision == DecisionKind::BindOldData);
    REQUIRE(p.inlined_owner_statics.size() == 1);
    CHECK(p.inlined_owner_statics.front().inlinee_static);
    CHECK(p.inlined_owner_statics.front().proc == proc);
    CHECK(contains(p.inlined_owner_statics.front().risk, could));
    std::vector<Diag> refused;
    const BindPlan q = without.plan(statics, &refused, false);
    all = all_of(refused);
    CHECK(contains(all, "CML3207: static data '"));
    CHECK(contains(all, symbol));
    CHECK(contains(all, could));
    CHECK(q.find_decision(symbol)->decision == DecisionKind::PatchNewData);
    CHECK(contains(q.find_decision(symbol)->reason, "(CML3207)"));
}

}  // namespace

TEST_CASE("WP-64 (R-72, convergence review of 3de0534, finding 1): a caller with unreadable inline sites could hold the static, wherever the patch declares it") {
    // The old f holds a `y` and an inline site that cannot be read; the patch defines kh out of line (its own procedure would declare
    // kh's `y`). 3de0534 exempted f because the patch declares the static in one other procedure, and the static was decided new.
    const auto build = [](Synth& s) {
        s.r().proc(0x1110, "f", SynthWorld::kTextSec, 0x60, 0x30, 0, s.fn_void);
        s.r().data(0x110C, "y", SynthWorld::kDataSec, 0x30);
        s.r().add(0x114D, site(0x1FFF));  // an inlinee id that is not in the IPI
        s.r().add(0x114E, tp::Bytes());
        s.r().end();
        s.patch_function = "?kh@@YAHXZ";
    };
    Synth a;
    Synth b;
    build(a);
    build(b);
    check_fail_closed(a, b, {{kSynY, 0x40}}, kSynY, "'f' (rva 0x1060) has inline sites that cannot be read");
}

TEST_CASE("WP-64 (R-72, convergence review of 3de0534, finding 2): an inlinee that names the function otherwise could hold the static") {
    SUBCASE("a member of a class template, `Outer<int>::kt`, for the static of `Outer<int>::kt<1>`") {
        const auto build = [](Synth& s) {
            const std::uint32_t kt = s.member("Outer<int>", ".?AU?$Outer@H@@", "kt");
            s.r().proc(0x1110, "f", SynthWorld::kTextSec, 0x60, 0x30, 0, s.fn_void);
            s.r().data(0x110C, "y", SynthWorld::kDataSec, 0x30);
            s.r().add(0x114D, site(kt));
            s.r().add(0x114E, tp::Bytes());
            s.r().end();
        };
        Synth a;
        Synth b;
        build(a);
        build(b);
        const std::string y = "?y@?1???$kt@$00@?$Outer@H@@QEAAHXZ@4HA";
        check_fail_closed(a, b, {{y, 0x40}}, y, "inlined 'Outer<int>::kt', not named exactly 'Outer<int>::kt<1>' (template arguments or scope)");
    }
    SUBCASE("template arguments spelled otherwise: an inlinee `kt<struct Obj>` for the static of `kt<Obj>`") {
        const auto build = [](Synth& s) {
            const std::uint32_t kt = s.w.spec.ipi.record(tp::kLfFuncId, tp::lf_func_id(s.fn_int, "kt<struct Obj>"));
            s.r().proc(0x1110, "f", SynthWorld::kTextSec, 0x60, 0x30, 0, s.fn_void);
            s.r().data(0x110C, "y", SynthWorld::kDataSec, 0x30);
            s.r().add(0x114D, site(kt));
            s.r().add(0x114E, tp::Bytes());
            s.r().end();
        };
        Synth a;
        Synth b;
        build(a);
        build(b);
        const std::string y = "?y@?1???$kt@UObj@@@@YAHXZ@4HA";
        check_fail_closed(a, b, {{y, 0x40}}, y, "inlined 'kt<struct Obj>', not named exactly 'kt<Obj>' (template arguments or scope)");
    }
}

TEST_CASE("WP-64 (R-72, final rule): a new function's static named like another old static is refused unless proven (accepted over-refusal)") {
    // f's inline sites are all readable and name no `kh`, but nothing tries to tell which inlinee could hold a record any more: kh
    // has no procedure of its own and f holds a record `y`, so kh's `y` is never decided new. Listed for f's code (with the flag;
    // the code proof refuses it, since f's patch does not refer to it), refused without it.
    const auto build = [](Synth& s) {
        const std::uint32_t other = s.w.spec.ipi.record(tp::kLfFuncId, tp::lf_func_id(s.fn_int, "other"));
        s.r().proc(0x1110, "f", SynthWorld::kTextSec, 0x60, 0x30, 0, s.fn_void);
        s.r().data(0x110C, "y", SynthWorld::kDataSec, 0x30);
        s.r().add(0x114D, site(other));
        s.r().add(0x114E, tp::Bytes());
        s.r().end();
    };
    Synth a;
    Synth b;
    build(a);
    build(b);
    check_fail_closed(a, b, {{kSynY, 0x40}}, kSynY, "'f' (rva 0x1060) inlined no function named like 'kh'");
}

TEST_CASE("WP-64 (R-72, final rule): the static's own function is found by its exact decorated identity") {
    SUBCASE("a procedure of kh's name whose signature cannot be read is not kh's own: the static is never new") {
        const auto build = [](Synth& s) {
            s.r().proc(0x110F, "kh", SynthWorld::kTextSec, 0x90, 0x10, 0, 0x7777);
            s.r().end();
            s.r().proc(0x1110, "f", SynthWorld::kTextSec, 0x60, 0x30, 0, s.fn_void);
            s.r().data(0x110C, "y", SynthWorld::kDataSec, 0x30);
            s.r().end();
        };
        Synth a;
        Synth b;
        build(a);
        build(b);
        check_fail_closed(a, b, {{kSynY, 0x40}}, kSynY, "'f' (rva 0x1060) inlined no function named like 'kh'");
    }
    SUBCASE("an overload's out-of-line copy (another signature) is not kh's own (convergence of 43ad44a: h(int)::y was reset)") {
        // The patch defines `int kh()` out of line; the old image has a procedure `kh` of signature `void()` (an overload).
        const auto build = [](Synth& s) {
            s.r().proc(0x110F, "kh", SynthWorld::kTextSec, 0x90, 0x10, 0, s.fn_void);
            s.r().end();
            s.r().proc(0x1110, "f", SynthWorld::kTextSec, 0x60, 0x30, 0, s.fn_void);
            s.r().data(0x110C, "y", SynthWorld::kDataSec, 0x30);
            s.r().add(0x114D, site(s.kh));
            s.r().add(0x114E, tp::Bytes());
            s.r().end();
            s.patch_function = "?kh@@YAHXZ";
        };
        Synth a;
        Synth b;
        build(a);
        build(b);
        check_fail_closed(a, b, {{kSynY, 0x30}}, kSynY, "'f' (rva 0x1060) holds a record 'y'");
    }
    SUBCASE("a procedure whose public name is the identity is its own: WP-64 does not act (an external function's new static)") {
        Synth s;
        s.r().proc(0x1110, "kh", SynthWorld::kTextSec, 0x90, 0x10, 0, 0x7777);
        s.r().end();
        s.w.pub_func("?kh@@YAHXZ", 0x90);
        s.r().proc(0x1110, "f", SynthWorld::kTextSec, 0x60, 0x30, 0, s.fn_void);
        s.r().data(0x110C, "y", SynthWorld::kDataSec, 0x30);
        s.r().end();
        std::vector<Diag> errors;
        const BindPlan p = s.plan({{kSynY, 0x40}}, &errors);
        const std::string all = all_of(errors);
        CAPTURE(all);
        CHECK_FALSE(contains(all, kSynY));
        CHECK(p.inlined_owner_statics.empty());
        CHECK(p.find_decision(kSynY)->decision == DecisionKind::PatchNewData);
        CHECK(contains(p.find_decision(kSynY)->reason, "has no record in compiland"));
    }
    SUBCASE("a caller inlined kh and holds `y`, next to a procedure of kh's name with an unreadable signature: listed for the code") {
        Synth s;
        s.r().proc(0x110F, "kh", SynthWorld::kTextSec, 0x90, 0x10, 0, 0x7777);
        s.r().end();
        s.r().proc(0x1110, "f", SynthWorld::kTextSec, 0x60, 0x30, 0, s.fn_void);
        s.r().data(0x110C, "y", SynthWorld::kDataSec, 0x30);
        s.r().add(0x114D, site(s.kh));
        s.r().add(0x114E, tp::Bytes());
        s.r().end();
        std::vector<Diag> errors;
        const BindPlan p = s.plan({{kSynY, 0x30}}, &errors);
        const std::string all = all_of(errors);
        CAPTURE(all);
        CHECK_FALSE(contains(all, kSynY));
        CHECK(p.find_decision(kSynY)->decision == DecisionKind::BindOldData);
        REQUIRE(p.inlined_owner_statics.size() == 1);
        CHECK(p.inlined_owner_statics.front().inlinee_static);
        CHECK(p.inlined_owner_statics.front().proc == "f");
    }
}

TEST_CASE("WP-64 (R-72, final rule): two inlinees of the function's last name in one caller are never proven by the patch (a::h, b::h)") {
    // f inlined `a::h` and `b::h`; the record `y` is b::h's. The patch proof would have bound a::h's `y` to it (convergence review
    // of 43ad44a): with two candidates the patch is not asked, and only f's code can prove it.
    const auto build = [](Synth& s) {
        const std::uint32_t na = s.w.spec.ipi.string_id("a");
        const std::uint32_t nb = s.w.spec.ipi.string_id("b");
        const std::uint32_t ha = s.w.spec.ipi.record(tp::kLfFuncId, tp::lf_func_id(s.fn_int, "h", na));
        const std::uint32_t hb = s.w.spec.ipi.record(tp::kLfFuncId, tp::lf_func_id(s.fn_int, "h", nb));
        s.r().proc(0x1110, "f", SynthWorld::kTextSec, 0x60, 0x30, 0, s.fn_void);
        s.r().data(0x110C, "y", SynthWorld::kDataSec, 0x30);
        s.r().add(0x114D, site(ha));
        s.r().add(0x114E, tp::Bytes());
        s.r().add(0x114D, site(hb));
        s.r().add(0x114E, tp::Bytes());
        s.r().end();
    };
    Synth a;
    Synth b;
    build(a);
    build(b);
    const std::string y = "?y@?1??h@a@@YAHXZ@4HA";
    check_fail_closed(a, b, {{y, 0x40}}, y, "'f' (rva 0x1060) inlined 2 functions named like 'a::h'");
}

TEST_CASE("WP-64 (R-72, delta review of 5a29f8c, finding 4): cl's guard is not tied to a kept static when a new one shares its scope") {
    // kh keeps `y` (with its `$TSS0` in kh's inline site of f) and gains a dynamic `z`: cl numbers kh's guards by its statics, so the
    // patch's `$TSS0` may be z's now, and binding it to the old `$TSS0` would leave z unconstructed. Refused (CML3600).
    Synth s;
    s.r().proc(0x1110, "f", SynthWorld::kTextSec, 0x60, 0x30, 0, s.fn_void);
    s.r().add(0x114D, site(s.kh));
    s.r().data(0x110C, "y", SynthWorld::kDataSec, 0x30);
    s.r().data(0x110C, "$TSS0", SynthWorld::kDataSec, 0x38);
    s.r().add(0x114E, tp::Bytes());
    s.r().end();
    std::vector<Diag> errors;
    const char* const z = "?z@?1??kh@@YAHXZ@4HA";
    const char* const guard1 = "?$TSS1@?1??kh@@YAHXZ@4HA";
    const BindPlan p = s.plan({{kSynY, 0x30}, {kSynGuard, 0x38}, {z, 0x40}, {guard1, 0x48}}, &errors);
    const std::string all = all_of(errors);
    CAPTURE(all);
    CHECK(contains(all, "CML3600: the guard variable"));
    CHECK(contains(all, "its scope also holds"));
    CHECK(p.find_decision(kSynGuard)->decision == DecisionKind::PatchNewData);
    CHECK(p.find_decision(z)->decision == DecisionKind::PatchNewData);
}

TEST_CASE("WP-64 (R-72, check of 5e75711): a function the patch inlined everywhere, without an exact-identity procedure, is refused unless proven") {
    // The old image has `kh` out of line, the only procedure of its name, with a readable signature; the patch defines no function of
    // that name. Being the only procedure of the name proves nothing (an overload's copy can be it): listed for f's code, refused
    // without the flag ("could not be shown to have a procedure of its own"), never new. The accepted over-refusal.
    const auto build = [](Synth& s) {
        s.r().proc(0x110F, "kh", SynthWorld::kTextSec, 0x90, 0x10, 0, s.fn_int);
        s.r().end();
        s.r().proc(0x1110, "f", SynthWorld::kTextSec, 0x60, 0x30, 0, s.fn_void);
        s.r().data(0x110C, "y", SynthWorld::kDataSec, 0x30);
        s.r().end();
    };
    Synth a;
    Synth b;
    build(a);
    build(b);
    check_fail_closed(a, b, {{kSynY, 0x40}}, kSynY, "'f' (rva 0x1060) holds a record 'y'");
    std::vector<Diag> errors;
    Synth c;
    build(c);
    (void)c.plan({{kSynY, 0x40}}, &errors, false);
    CHECK(contains(all_of(errors), "and its function 'kh' could not be shown to have a procedure of its own there"));
}

TEST_CASE("WP-64 (R-72, review of e62324d): two old procedures of the name, or a patch function of it, prove nothing") {
    SUBCASE("two old procedures `kh` (overloads)") {
        const auto build = [](Synth& s) {
            s.r().proc(0x110F, "kh", SynthWorld::kTextSec, 0x90, 0x10, 0, s.fn_int);
            s.r().end();
            s.r().proc(0x110F, "kh", SynthWorld::kTextSec, 0xA0, 0x10, 0, s.fn_void);
            s.r().end();
            s.r().proc(0x1110, "f", SynthWorld::kTextSec, 0x60, 0x30, 0, s.fn_void);
            s.r().data(0x110C, "y", SynthWorld::kDataSec, 0x30);
            s.r().end();
        };
        Synth a;
        Synth b;
        build(a);
        build(b);
        check_fail_closed(a, b, {{kSynY, 0x40}}, kSynY, "'f' (rva 0x1060) holds a record 'y'");
    }
    SUBCASE("the patch defines another function of the name (an overload `void kh()`)") {
        const auto build = [](Synth& s) {
            s.r().proc(0x110F, "kh", SynthWorld::kTextSec, 0x90, 0x10, 0, s.fn_int);
            s.r().end();
            s.r().proc(0x1110, "f", SynthWorld::kTextSec, 0x60, 0x30, 0, s.fn_void);
            s.r().data(0x110C, "y", SynthWorld::kDataSec, 0x30);
            s.r().end();
            s.patch_function = "?kh@@YAXXZ";
        };
        Synth a;
        Synth b;
        build(a);
        build(b);
        check_fail_closed(a, b, {{kSynY, 0x40}}, kSynY, "'f' (rva 0x1060) holds a record 'y'");
    }
}

TEST_CASE("WP-64 (R-72, review of e62324d, finding 1): a function named with a closure is its own only by its exact public name") {
    // kt<lambda_1>'s static; the old image's only procedure of the canonical name `kt<<lambda>>` is kt<lambda_2>'s out-of-line copy
    // (the canonical names collapse lambda numbers). Neither its signature nor "the only procedure of the name" proves it kt<lambda_1>'s:
    // the static is never new (listed or refused), so kt<lambda_1>'s running `y` in f is not reset.
    const std::string y = "?y@?1???$kt@V<lambda_1>@@@@YAHXZ@4HA";
    const auto build = [](Synth& s) {
        s.r().proc(0x110F, "kt<<lambda_2>>", SynthWorld::kTextSec, 0x90, 0x10, 0, s.fn_int);
        s.r().end();
        s.r().proc(0x1110, "f", SynthWorld::kTextSec, 0x60, 0x30, 0, s.fn_void);
        s.r().data(0x110C, "y", SynthWorld::kDataSec, 0x30);
        s.r().end();
    };
    Synth a;
    Synth b;
    build(a);
    build(b);
    check_fail_closed(a, b, {{y, 0x40}}, y, "'f' (rva 0x1060) holds a record 'y'");
}

TEST_CASE("WP-64 (R-72, review of e62324d, finding 2; check of 5e75711): cl's C static `?counter@?1??next@@9@9`") {
    // cl decorates a C function-local static with the scope encoding `9` (C linkage). Only in a C compiland (S_COMPILE3 language
    // C: no overloads, a static function's name unique) is its function found by its name, as clang-cl's `next.counter` is.
    const std::string counter = "?counter@?1??next@@9@9";
    const auto build = [](Synth& s) {
        s.r().proc(0x1110, "next", SynthWorld::kTextSec, 0x50, 0x10, 0, 0x7777);  // (its type unread: only its C name identifies it)
        s.r().end();
        s.r().proc(0x1110, "other", SynthWorld::kTextSec, 0x60, 0x30, 0, s.fn_void);
        s.r().data(0x110C, "counter", SynthWorld::kDataSec, 0x30);
        s.r().end();
    };
    SUBCASE("a C compiland: next's own procedure by its name, the new static is new, as on main") {
        Synth s;
        s.c_language();
        build(s);
        std::vector<Diag> errors;
        const BindPlan p = s.plan({{counter, 0x40}}, &errors);
        const std::string all = all_of(errors);
        CAPTURE(all);
        CHECK_FALSE(contains(all, counter));
        CHECK(p.find_decision(counter)->decision == DecisionKind::PatchNewData);
    }
    SUBCASE("a C++ compiland (an `extern \"C\"` next can share its name with a C++ overload): the exact identity, which fails closed") {
        Synth a;
        Synth b;
        build(a);
        build(b);
        check_fail_closed(a, b, {{counter, 0x40}}, counter, "'other' (rva 0x1060) holds a record 'counter'", "other");
    }
}

TEST_CASE("WP-64 (R-72, check of 5e75711): the reviewer's scenarios refuse or list, never new") {
    SUBCASE("`void kh()` out of line next to an inlined `int kh()` whose `y` the caller holds") {
        const auto build = [](Synth& s) {
            s.r().proc(0x110F, "kh", SynthWorld::kTextSec, 0x90, 0x10, 0, s.fn_void);
            s.r().end();
            s.r().proc(0x1110, "f", SynthWorld::kTextSec, 0x60, 0x30, 0, s.fn_void);
            s.r().data(0x110C, "y", SynthWorld::kDataSec, 0x30);
            s.r().add(0x114D, site(s.kh));
            s.r().add(0x114E, tp::Bytes());
            s.r().end();
        };
        Synth a;
        Synth b;
        build(a);
        build(b);
        check_fail_closed(a, b, {{kSynY, 0x30}}, kSynY, "'f' (rva 0x1060) holds a record 'y'");
    }
    SUBCASE("block-local classes: `f::`2'::S::g`'s static next to `f::`3'::S::g`'s procedure (the canonical names collapse blocks)") {
        const auto build = [](Synth& s) {
            s.r().proc(0x110F, "`f'::`3'::S::g", SynthWorld::kTextSec, 0x90, 0x10, 0, s.fn_int);
            s.r().end();
            s.r().proc(0x1110, "f", SynthWorld::kTextSec, 0x60, 0x30, 0, s.fn_void);
            s.r().data(0x110C, "y", SynthWorld::kDataSec, 0x30);
            s.r().end();
        };
        Synth a;
        Synth b;
        build(a);
        build(b);
        const std::string y = "?y@?1??g@S@?2??f@@YAXXZ@QEAAHXZ@4HA";
        check_fail_closed(a, b, {{y, 0x40}}, y, "'f' (rva 0x1060) holds a record 'y'");
    }
    SUBCASE("`extern \"C\" h` (cl: `?y@?1??h@@9@9`) next to a C++ overload `h(double)` in a C++ compiland") {
        const auto build = [](Synth& s) {
            s.r().proc(0x110F, "h", SynthWorld::kTextSec, 0x90, 0x10, 0, s.fn_int);
            s.r().end();
            s.r().proc(0x1110, "f", SynthWorld::kTextSec, 0x60, 0x30, 0, s.fn_void);
            s.r().data(0x110C, "y", SynthWorld::kDataSec, 0x30);
            s.r().end();
        };
        Synth a;
        Synth b;
        build(a);
        build(b);
        const std::string y = "?y@?1??h@@9@9";
        check_fail_closed(a, b, {{y, 0x40}}, y, "'f' (rva 0x1060) holds a record 'y'");
    }
}

TEST_CASE("WP-64 (R-72, review of e62324d, nit 4; check of 5e75711): a record another static is paired with is never a helper's static's") {
    // Whatever the order of the groups: f's own `y` pairs with its record; a helper static of the same name (`kh::y` after it,
    // or a renamed helper `ah::y` before it) is refused, naming the pairing that stands, which stays bound.
    for (const char* helper : {"?y@?1??kh@@YAHXZ@4HA", "?y@?1??ah@@YAHXZ@4HA"}) {
        CAPTURE(helper);
        Synth s;
        s.r().proc(0x1110, "f", SynthWorld::kTextSec, 0x60, 0x30, 0, s.fn_void);
        s.r().data(0x110C, "y", SynthWorld::kDataSec, 0x30);
        s.r().end();
        std::vector<Diag> errors;
        const std::string own = "?y@?1??f@@YAXXZ@4HA";
        const BindPlan p = s.plan({{own, 0x30}, {helper, 0x40}}, &errors);
        const std::string all = all_of(errors);
        CAPTURE(all);
        CHECK(contains(all, std::string("(") + helper + ") in logic.cpp.obj could be bound only to the record 'y' at rva 0x3030"));
        CHECK(contains(all, "which is already paired with 'f::y'"));
        CHECK_FALSE(contains(all, std::string("'f::y' (") + own + ") and another static"));
        CHECK(p.find_decision(helper)->decision == DecisionKind::PatchNewData);
        CHECK(p.find_decision(own)->decision == DecisionKind::BindOldData);
        for (const InlinedOwnerStatic& l : p.inlined_owner_statics) {
            CHECK_FALSE(l.symbol == helper);
        }
    }
}

// ---- WP-68 (R-76, ADR-0049): the pairing defects WP-64's reviews found, on real clang 18 inputs -------------------------------
// k11 and k12 were WP-64's known-defect tests (k11: decided new, a silent reset; k12: a::h's new static took b::h's live object).
// They now assert the correct verdicts. k13..k16 are WP-68's.

namespace {

const char* const kFunctorY11 = "?y@?1???RF@?A0x76C01D42@@QEAAAEAUObj@@XZ@4U2@A";

// Never bound to a record of `proc` (another function's object).
void check_not_from(const Case& c, const std::string& symbol, const std::string& proc) {
    const SymbolDecision& d = c.decision(symbol);
    CHECK_FALSE((d.decision == DecisionKind::BindOldData && d.old_address.rva == c.record_rva(proc)));
}

}  // namespace

TEST_CASE("WP-68 (R-76 (2)): a functor's inlined operator() static is kept by its caller's code (k11, was decided new)") {
    // `namespace { struct F { Obj& operator()() { static Obj y = make(1); return y; } }; }` inlined into f, g edited. The static's
    // function is a functor's `operator()`, not a closure's: WP-64's search finds the record `y` in f and WP-57's proof keeps it
    // (f is the old code and refers to the static). On main it was decided new: the patched f constructed y again.
    const Case c("k11_functor");
    check_by_code(c, kFunctorY11, {"f"}, true);
    CHECK(contains(c.plan.inlined_owner_statics.front().risk, "'(anonymous namespace)::F::operator()' could not be shown to have a procedure of its own there"));
}

TEST_CASE("WP-68 (R-76 (2)): a functor's inlined operator() static is refused when its caller is edited (k15)") {
    const Case c("k15_functor_edited");
    CHECK(c.decision("?y@?1???RF@?A0xD08907F0@@QEAAAEAUObj@@XZ@4U2@A").decision == DecisionKind::BindOldData);
    check_by_code(c, "?y@?1???RF@?A0xD08907F0@@QEAAAEAUObj@@XZ@4U2@A", {"f"}, false, "the code of 'f' changed");
}

TEST_CASE("WP-68 (R-76 (1)): a functor's out-of-line operator() keeps its static by its full name (k16)") {
    // `__declspec(noinline) Obj& operator()()`: the record `y` lies in the procedure `(anonymous namespace)::F::operator()`, which is
    // the static's function by its full name. Paired as before, not listed.
    const Case c("k16_functor_outofline");
    CAPTURE(c.errors());
    REQUIRE(c.planned);
    const SymbolDecision& d = c.decision("?y@?1???RF@?A0xE722771B@@QEAAAEAUObj@@XZ@4U2@A");
    CHECK(d.decision == DecisionKind::BindOldData);
    CHECK(d.source == BindSource::CompilandStatic);
    CHECK(d.old_address.rva == c.record_rva("`anonymous namespace'::F::operator()"));
    CHECK(c.plan.inlined_owner_statics.empty());
}

TEST_CASE("WP-68 (R-76 (1)): a new a::h::y never takes b::h's record by the last name component (k12, was paired with it)") {
    // a::h and b::h are out-of-line procedures; only b::h had `static int y`. The patch moves it: b::h loses its `y`, a::h gains one.
    // b::h's record is no candidate of a::h's static (its full name is b::h), and a::h has a procedure of its own (its public name),
    // which holds no `y`: the static is new.
    const Case c("k12_cross_scope");
    CAPTURE(c.errors());
    CHECK(c.planned);
    const SymbolDecision& ay = c.decision("?y@?1??h@a@@YAHH@Z@4HA");
    CHECK(ay.decision == DecisionKind::PatchNewData);
    CHECK(contains(ay.reason, "has no record in compiland"));
    check_not_from(c, "?y@?1??h@a@@YAHH@Z@4HA", "b::h");
}

TEST_CASE("WP-68 (R-76 (1)): an overload's static never takes another overload's record (k13: h(int) gains y, h(long long) loses it)") {
    // Two internal overloads `h`, each out of line. The record of h(long long) is no candidate of h(int)'s static (its signature is
    // another's); h(int) has a procedure of its own (its name and the patch's signature), so the static would be new, and WP-52's
    // reset rule then refuses it: the record lies in a procedure of a function of its name (overloads collapse there).
    const Case c("k13_overload");
    CAPTURE(c.errors());
    CHECK_FALSE(c.planned);
    check_not_from(c, "?y@?1??h@@YAHH@Z@4HA", "h");
    CHECK(contains(c.errors(), "CML3207: static data 'h::y' ('?y@?1??h@@YAHH@Z@4HA') in k13_overload.patch.obj would be new in the patch"));
}

TEST_CASE("WP-68 (R-76 (1)): another instantiation's static never takes the old one's record (k14: kt<1> -> kt<2>, out of line)") {
    // `template <int N> static __declspec(noinline) int kt(int)`; the old f calls kt<1>, the patch's kt<2>. kt<1>'s record matched
    // kt<2>'s static by the last component `kt` (template arguments stripped). It is no candidate now (kt<1> is not kt<2>); kt<2>
    // has no procedure of its own in the old image, so WP-64's fail-closed path takes it: listed for kt<1>'s code, which the patch
    // no longer has, and refused.
    const Case c("k14_template_args");
    CAPTURE(c.errors());
    const char* const y2 = "?y@?1???$kt@$01@@YAHH@Z@4HA";
    REQUIRE(c.plan.inlined_owner_statics.size() == 1);
    CHECK(c.plan.inlined_owner_statics.front().proc == "kt<1>");
    REQUIRE(c.owner_proof.size() >= 1);
    CHECK(c.owner_proof.front().id() == "CML3207");
    CHECK(contains(c.owner_proof.front().message, y2));
}

TEST_CASE("WP-68 (R-76 (1)): the fixture's step scope_13 makes o2sa::scope_h's static new, never o2sb::scope_h's object (clang 18)") {
    // tests/fixtures/planner_pairing_o2's scope.cpp before and after scope_13, compiled as the fixture's clang-cl cells compile it.
    const Case c("fx_scope_13", "fxs");
    CAPTURE(c.errors());
    REQUIRE(c.planned);
    const char* const sa = "?sy@?1??scope_h@o2sa@@YAHH@Z@4HA";
    CHECK(c.decision(sa).decision == DecisionKind::PatchNewData);
    CHECK(contains(c.decision(sa).reason, "has no record in compiland"));
    CHECK(c.record_rva("o2sb::scope_h", "sy") != kNoRva);
}

// ---- WP-68, synthetic shapes (review of 98c9cfe) --------------------------------------------------------------------------------

namespace {

// An S_INLINESITE of `inlinee` holding `inner`, closed by its S_INLINESITE_END at the offset the site names (proc_statics reads a
// site's records only where it closes where it says).
void add_site(tp::Records& r, std::uint32_t inlinee, const tp::Records& inner) {
    const std::uint32_t at = static_cast<std::uint32_t>(4 + r.bytes().size());
    tp::Bytes b;
    tp::put32(b, 0);
    tp::put32(b, at + 20 + static_cast<std::uint32_t>(inner.bytes().size()));  // 20: this record, padded
    tp::put32(b, inlinee);
    b.push_back(0x0B);
    b.push_back(0x04);
    r.add(0x114D, b);
    r.raw(inner.bytes());
    r.add(0x114E, tp::Bytes());
}

struct Planned {
    BindPlan plan;
    bool accepted = false;
    std::string errors;
    const SymbolDecision* decision(const std::string& name) const { return plan.find_decision(name); }
};

Planned plan_of(SynthWorld& w, SynthObj& o, bool prove = true) {
    w.open();
    Built built = o.build();
    std::vector<Diag> errors;
    BindPlan partial;
    PlanInput in = w.input(built);
    in.prove_inlined_owners = prove;
    auto res = plan_bind(in, &errors, &partial);
    Planned p;
    p.accepted = res.has_value();
    p.plan = res.has_value() ? std::move(*res) : std::move(partial);
    p.errors = all_of(errors);
    return p;
}

}  // namespace

TEST_CASE("WP-68 (R-76 (3), cl's shape): a site of a closure of f in another procedure refuses a new lambda static, whoever claims the closure") {
    // A synthetic cl compiland (front end 20) shaped like k5_renumbered (test_cl_inline_sites.cpp): the kept `call<lambda_2>`
    // inlined f's lambda_2, whose `x` lies in that site; the patch's lambda_1 has an `x` and no record of its own (an edit deleted
    // the lambda in front of it). The closure's number is not compared: x is refused (CML3207).
    //  - "same": lambda_2's call operator is also a procedure, with a `z`, and the patch's lambda_1::z is bound to it. That shows
    //    lambda_2 IS the patch's lambda_1 (review of 98c9cfe, finding 1: the z/x renumbering), so x is refused too.
    //  - "other": the patch's lambda_3::z is bound to that `z`. Which patch closure the old lambda_2 is cannot be told from a
    //    claim (a lambda nested in the static's own closure claims it too: review of 7d2835c, finding 2), so x is refused in every
    //    variant (the accepted over-refusal for "other", where x may really be new). Only a record whose own address is bound to
    //    another static is exempt.
    for (const char* variant : {"unclaimed", "same", "other"}) {
        CAPTURE(variant);
        const std::string v = variant;
        SynthWorld w = basic_world(false, "Microsoft (R) Optimizing Compiler", 20);
        tp::TypeSet tpi;
        const std::uint32_t args = tpi.add(tp::kLfArgList, tp::lf_arglist({}));
        const std::uint32_t fn_void = tpi.add(tp::kLfProcedure, tp::lf_procedure(tp::kTVoid, args, 0));
        const std::uint32_t cls = tpi.add(tp::kLfClass, tp::lf_udt("`f'::`2'::<lambda_2>", ".?AV<lambda_2>@?1??f@@YAXXZ@", true));
        const std::uint32_t this_ptr = tpi.add(tp::kLfPointer, tp::lf_pointer(cls, tp::kPtr64 | 0x400));
        const std::uint32_t op_type = tpi.add(tp::kLfMFunction, tp::lf_mfunction(tp::kTInt, cls, this_ptr, args, 0));
        const std::uint32_t op_id = w.spec.ipi.record(tp::kLfMFuncId, tp::lf_mfunc_id(cls, op_type, "operator()"));
        tp::Records& r = w.tu().symbols;
        r.proc(0x1110, "f", SynthWorld::kTextSec, 0x60, 0x20, 0, fn_void);
        r.end();
        if (v != "unclaimed") {
            r.proc(0x110F, "`f'::`2'::<lambda_2>::operator()", SynthWorld::kTextSec, 0x80, 0x10, 0, op_type);
            r.data(0x110C, "z", SynthWorld::kDataSec, 0x20);
            r.end();
        }
        r.proc(0x110F, "call<`f'::`2'::<lambda_2> >", SynthWorld::kTextSec, 0x90, 0x30, 0, fn_void);
        tp::Records inner;
        inner.data(0x110C, "x", SynthWorld::kDataSec, 0x10);
        add_site(r, op_id, inner);
        r.end();
        tpi.add_to(w.spec.tpi);
        SynthObj o;
        o.compile3("Microsoft (R) Optimizing Compiler", 20, 0);
        const std::int32_t bss = static_cast<std::int32_t>(o.section(".bss", kData, 0x40));
        const std::string x = "?x@?1???R<lambda_1>@?1??f@@YAXXZ@QEBAHXZ@4HA";
        const std::string z = v == "other" ? "?z@?1???R<lambda_3>@?1??f@@YAXXZ@QEBAHXZ@4HA" : "?z@?1???R<lambda_1>@?1??f@@YAXXZ@QEBAHXZ@4HA";
        o.symbol(x, 0x10, bss, false, false);
        if (v != "unclaimed") {
            o.symbol(z, 0x20, bss, false, false);
        }
        const Planned p = plan_of(w, o);
        CAPTURE(p.errors);
        REQUIRE(p.decision(x) != nullptr);
        CHECK(p.decision(x)->decision == DecisionKind::PatchNewData);
        if (v != "unclaimed") {
            REQUIRE(p.decision(z) != nullptr);
            CHECK(p.decision(z)->decision == DecisionKind::BindOldData);
            CHECK(p.decision(z)->old_address.rva == 0x3020);
        }
        CHECK_FALSE(p.accepted);
        CHECK(contains(p.errors, "CML3207: static data 'f::<lambda_1>::operator()::x' ('" + x + "') in logic.cpp.obj would be new in the patch"));
        CHECK(contains(p.errors, "in 'call<`f'::`2'::<lambda_2> >', the inline site of '"));
    }
}

TEST_CASE("WP-68 (review of 98c9cfe, finding 4, cl's shape): an inlinee's record left alone by R-76's drop is no candidate of f's own static") {
    // f inlined h, whose `y` lies in h's site in f; `ns::f` has a `y` of its own. The patch defines f's own `y` (new) and h's `y`.
    // On main both records were candidates of f::y, WP-66's filter dropped h's (the patch defines h::y) and f::y took ns::f's
    // record. With R-76's drop alone, h's record was the last candidate, the filter (which needs two) did not run, and f::y took
    // h's object. Now the dropped record counts toward the filter, which drops h's too: f::y has no candidate, its function has a
    // procedure of its own (its public name), and WP-52's reset rule refuses it (the site's record lies in f): never paired.
    SynthWorld w = basic_world(false, "Microsoft (R) Optimizing Compiler", 20);
    tp::TypeSet tpi;
    const std::uint32_t args = tpi.add(tp::kLfArgList, tp::lf_arglist({}));
    const std::uint32_t fn_void = tpi.add(tp::kLfProcedure, tp::lf_procedure(tp::kTVoid, args, 0));
    const std::uint32_t fn_int = tpi.add(tp::kLfProcedure, tp::lf_procedure(tp::kTInt, args, 0));
    const std::uint32_t h_id = w.spec.ipi.record(tp::kLfFuncId, tp::lf_func_id(fn_int, "h"));
    tp::Records& r = w.tu().symbols;
    r.proc(0x1110, "f", SynthWorld::kTextSec, 0x60, 0x20, 0, fn_void);
    tp::Records inner;
    inner.data(0x110C, "y", SynthWorld::kDataSec, 0x10);
    add_site(r, h_id, inner);
    r.end();
    r.proc(0x1110, "ns::f", SynthWorld::kTextSec, 0x90, 0x20, 0, fn_void);
    r.data(0x110C, "y", SynthWorld::kDataSec, 0x30);
    r.end();
    // (Review of 64f264b, item 2) A file-scope static whose record is found by its full name: its group comes after f::y's and
    // static_candidates returns early for it, before WP-66's filter. It must add nothing to the counts.
    r.data(0x110C, "zz::s_late", SynthWorld::kDataSec, 0x38);
    w.pub_func("?f@@YAXXZ", 0x60);
    w.pub_func("?f@ns@@YAXXZ", 0x90);
    tpi.add_to(w.spec.tpi);
    SynthObj o;
    o.compile3("Microsoft (R) Optimizing Compiler", 20, 0);
    const std::int32_t bss = static_cast<std::int32_t>(o.section(".bss", kData, 0x40));
    const std::string fy = "?y@?1??f@@YAXXZ@4HA";
    o.symbol(fy, 0x10, bss, false, false);
    o.symbol("?y@?1??h@@YAHXZ@4HA", 0x20, bss, false, false);
    o.symbol("?s_late@zz@@3HA", 0x28, bss, false, false);
    struct Lines {
        std::vector<std::string> pairing;
    } lines;
    const LogLevel old_level = log_level();
    set_log_level(LogLevel::Info);
    set_log_sink([](void* user, LogLevel, const char*, int, const char* message) {
        if (std::string(message).find("R76-PAIRING object=") != std::string::npos) {
            static_cast<Lines*>(user)->pairing.emplace_back(message);
        }
    }, &lines);
    const Planned p = plan_of(w, o);
    set_log_sink(nullptr, nullptr);
    set_log_level(old_level);
    CAPTURE(p.errors);
    REQUIRE(p.decision(fy) != nullptr);
    CHECK(p.decision(fy)->decision == DecisionKind::PatchNewData);
    CHECK_FALSE(p.accepted);
    CHECK(contains(p.errors, "CML3207: static data 'f::y' ('" + fy + "') in logic.cpp.obj would be new in the patch"));
    REQUIRE(p.decision("?s_late@zz@@3HA") != nullptr);
    CHECK(p.decision("?s_late@zz@@3HA")->decision == DecisionKind::BindOldData);
    CHECK(p.decision("?s_late@zz@@3HA")->old_address.rva == 0x3038);
    // One record of another function (ns::f's `y`) dropped for f::y, and with it the one record in h's site: foreign=1, inlinees=1.
    REQUIRE(lines.pairing.size() == 1);
    CAPTURE(lines.pairing.front());
    CHECK(contains(lines.pairing.front(), " foreign=1 inlinees=1 "));
}

TEST_CASE("WP-68 (review of 98c9cfe, finding 2): an undefined static is not bound by name to the one record R-76 left") {
    // The patch refers to a::h's static without defining it; the old compiland records `y` in b::h only. On main the record matched
    // by the last component `h` and the reference was bound to b::h's object. Now it is no candidate, and no record of a::h is
    // bound by name either where one was dropped (`both`: a::h's own `y` next to b::h's): pass A's checks do not run there.
    for (const bool both : {false, true}) {
        CAPTURE(both);
        SynthWorld w = basic_world(false);
        tp::Records& r = w.tu().symbols;
        if (both) {
            w.proc_with_statics(w.tu(), "a::h", 0xA0, {{"y", 0x10}}, 0x10);
        }
        w.proc_with_statics(w.tu(), "b::h", 0xC0, {{"y", 0x20}}, 0x10);
        (void)r;
        w.pub_func("?h@b@@YAHH@Z", 0xC0);
        if (both) {
            w.pub_func("?h@a@@YAHH@Z", 0xA0);
        }
        SynthObj o;
        auto f = o.function("?compute_value@@YAHXZ", true, 0x20);
        const std::string ay = "?y@?1??h@a@@YAHH@Z@4HA";
        const std::uint32_t y = o.undefined(ay, false);
        o.reloc(f.section, 2, y, kRel32);
        const Planned p = plan_of(w, o);
        CAPTURE(p.errors);
        const SymbolDecision* d = p.decision(ay);
        CHECK_FALSE((d != nullptr && d->source == BindSource::CompilandStatic));
        CHECK_FALSE((d != nullptr && d->old_address.rva == 0x3020));
    }
}

TEST_CASE("WP-68 (review of 7d2835c, finding 1): a new functor's static next to any procedure's static of its name is never new") {
    // clang-cl: an anonymous-namespace functor's operator() with a brand-new static `y`, no procedure of its own; an unrelated `g`
    // has a `y` of its own, and (`inlined`) may have inlined an operator(). Every procedure that holds a record of the name is a
    // holder (98c9cfe's rule): listed for g's code with the flag, refused (CML3207) without it, never new. For the unrelated `g` this
    // is the accepted over-refusal (round 1, finding 5): which procedure could hold a functor's static is not told by its inline
    // sites (cl inlines trivial call operators without a site; the functor's own procedure may be missed by the own check).
    for (const bool inlined : {false, true}) {
        for (const bool prove : {true, false}) {
            CAPTURE(inlined);
            CAPTURE(prove);
            SynthWorld w = basic_world(false, "clang version 18.1.3", 18);
            tp::TypeSet tpi;
            const std::uint32_t args = tpi.add(tp::kLfArgList, tp::lf_arglist({}));
            const std::uint32_t fn_void = tpi.add(tp::kLfProcedure, tp::lf_procedure(tp::kTVoid, args, 0));
            const std::uint32_t cls = tpi.add(tp::kLfClass, tp::lf_udt("`anonymous namespace'::F", ".?AUF@?A0x1@@", true));
            const std::uint32_t this_ptr = tpi.add(tp::kLfPointer, tp::lf_pointer(cls, tp::kPtr64 | 0x400));
            const std::uint32_t op_type = tpi.add(tp::kLfMFunction, tp::lf_mfunction(tp::kTInt, cls, this_ptr, args, 0));
            const std::uint32_t op_id = w.spec.ipi.record(tp::kLfMFuncId, tp::lf_mfunc_id(cls, op_type, "operator()"));
            tp::Records& r = w.tu().symbols;
            r.proc(0x1110, "g", SynthWorld::kTextSec, 0x60, 0x20, 0, fn_void);
            r.data(0x110C, "y", SynthWorld::kDataSec, 0x10);
            if (inlined) {
                add_site(r, op_id, tp::Records());
            }
            r.end();
            tpi.add_to(w.spec.tpi);
            SynthObj o;
            const std::int32_t bss = static_cast<std::int32_t>(o.section(".bss", kData, 0x40));
            const std::string y = "?y@?1???RF@?A0x1@@QEAAHXZ@4HA";
            o.symbol(y, 0x20, bss, false, false);
            const Planned p = plan_of(w, o, prove);
            CAPTURE(p.errors);
            REQUIRE(p.decision(y) != nullptr);
            if (prove) {
                CHECK(p.decision(y)->decision == DecisionKind::BindOldData);
                REQUIRE(p.plan.inlined_owner_statics.size() == 1);
                CHECK(p.plan.inlined_owner_statics.front().proc == "g");
            } else {
                CHECK(p.decision(y)->decision == DecisionKind::PatchNewData);
                CHECK_FALSE(p.accepted);
                CHECK(contains(p.errors, "CML3207: static data '(anonymous namespace)::F::operator()::y' (" + y + ")"));
                CHECK(contains(p.errors, "could not be shown to have a procedure of its own there"));
            }
        }
    }
}
