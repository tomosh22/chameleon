// WP-64 (R-72): the checked-in scenario planner_pairing_o2 must show what the work package promises, in every cell: keep_9 (a kept,
// inlined `static` helper from an unchanged header: the patch proof) and ksame_10 (the helper in the edited file, WP-60's
// h9_keep_helper, its caller unchanged: the caller's code) apply and their statics keep counting; ksame_11 (the caller edited) is
// refused with CML3207 under clang-cl and applied under cl (where ksame_name() keeps an out-of-line procedure that owns `ks`, CI
// 46190338118), its static still counting in both; ksame_back_12 undoes it before the next reload.
#include <filesystem>
#include <string>

#include "doctest.h"
#include "scenario.h"

using namespace cmltest;

#ifdef CML_HARNESS_SCENARIOS_DIR
namespace {

// The reload after `edit` applies in every cell, the TICK line that follows shows `fields`, and `key` keeps counting.
void check_applied(const Scenario& s, std::size_t i, const std::string& fields) {
    const Step& step = s.steps[i];
    CHECK(step.allow_error.empty());
    CHECK(step.expect_error.empty());
    REQUIRE(i + 2 < s.steps.size());
    CHECK(s.steps[i + 1].kind == StepKind::ExpectReloadResult);
    CHECK(s.steps[i + 1].key == "patched");
    CHECK(s.steps[i + 1].result_value == 1);
    CHECK(s.steps[i + 1].compiler.empty());  // every cell
    CHECK(s.steps[i + 2].kind == StepKind::ExpectStdout);
    CHECK(s.steps[i + 2].regex.find(fields) != std::string::npos);
}

}  // namespace

TEST_CASE("scenario planner_pairing_o2 (WP-64): keep_9 and ksame_10 apply in every cell, ksame_11 is refused under clang-cl") {
    cml::Result<Scenario> r = load_scenario(std::filesystem::path(CML_HARNESS_SCENARIOS_DIR) / "planner_pairing_o2.toml");
    REQUIRE_MESSAGE(r.has_value(), r.error().format());
    const Scenario& s = *r;
    std::string last_edit;
    bool keep = false;
    bool ksame = false;
    bool caller = false;
    int keep_monotonic = 0;
    int ksame_monotonic = 0;
    bool back = false;
    std::size_t back_at = 0;
    std::size_t next_reload_after_back = 0;
    for (std::size_t i = 0; i < s.steps.size(); ++i) {
        const Step& step = s.steps[i];
        if (step.kind == StepKind::Edit) {
            last_edit = step.patch;
            if (step.patch == "edits/ksame_back_12.edit") {
                back = true;
                back_at = i;
            }
        }
        if (step.kind == StepKind::ExpectMonotonic && step.since_reload > 0) {
            keep_monotonic += last_edit == "edits/keep_9.edit" && step.key == "keep" ? 1 : 0;
            ksame_monotonic += (last_edit == "edits/ksame_10.edit" || last_edit == "edits/ksame_11.edit") && step.key == "ksame" ? 1 : 0;
        }
        if (step.kind != StepKind::Reload) {
            continue;
        }
        if (back && next_reload_after_back == 0) {
            next_reload_after_back = i;
        }
        if (last_edit == "edits/keep_9.edit") {
            keep = true;
            check_applied(s, i, "keep=98\\d{4} kmade=1 kmark=9");
        }
        if (last_edit == "edits/ksame_10.edit") {
            ksame = true;
            check_applied(s, i, "ksame=99\\d{4} ksmade=1 ksmark=10");
        }
        if (last_edit == "edits/ksame_11.edit") {
            caller = true;
            CHECK(step.expect_error == "CML3207");
            CHECK(step.compiler == "clang-cl");  // under cl the helper owns `ks` by its own procedure: ordinary pairing, applied
            REQUIRE(i + 2 < s.steps.size());
            CHECK(s.steps[i + 1].kind == StepKind::ExpectReloadResult);
            CHECK(s.steps[i + 1].key == "patched");
            CHECK(s.steps[i + 1].result_value == 1);
            CHECK(s.steps[i + 1].compiler == "cl");
            CHECK(s.steps[i + 2].kind == StepKind::ExpectStdout);
            CHECK(s.steps[i + 2].compiler.empty());  // both cells: ksmade stays 1
            CHECK(s.steps[i + 2].regex.find("ksame=99\\d{4} ksmade=1 ksmark=10") != std::string::npos);
        }
    }
    CHECK(keep);
    CHECK(ksame);
    CHECK(caller);
    CHECK(keep_monotonic == 1);
    CHECK(ksame_monotonic == 2);
    CHECK(back);
    CHECK(next_reload_after_back > back_at);  // undone before the next reload compiles keepsame.cpp again
}
#endif
