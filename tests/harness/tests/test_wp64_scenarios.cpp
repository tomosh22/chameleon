// WP-64 (R-72): the checked-in scenario planner_pairing_o2 must show what the work package promises: keep_9 (a kept, inlined
// `static` helper from an unchanged header) applies in every cell and its static keeps counting, and ksame_10 (the helper in the
// edited file, WP-60's h9_keep_helper) is refused with CML3207 in every cell, its static still counting; ksame_back_11 undoes it
// before the next reload.
#include <filesystem>
#include <string>

#include "doctest.h"
#include "scenario.h"

using namespace cmltest;

#ifdef CML_HARNESS_SCENARIOS_DIR
TEST_CASE("scenario planner_pairing_o2 (WP-64): keep_9 applies in every cell, ksame_10 is refused in every cell") {
    cml::Result<Scenario> r = load_scenario(std::filesystem::path(CML_HARNESS_SCENARIOS_DIR) / "planner_pairing_o2.toml");
    REQUIRE_MESSAGE(r.has_value(), r.error().format());
    const Scenario& s = *r;
    std::string last_edit;
    bool keep = false;
    bool ksame = false;
    bool keep_monotonic = false;
    bool ksame_monotonic = false;
    bool back = false;
    std::size_t back_at = 0;
    std::size_t next_reload_after_back = 0;
    for (std::size_t i = 0; i < s.steps.size(); ++i) {
        const Step& step = s.steps[i];
        if (step.kind == StepKind::Edit) {
            last_edit = step.patch;
            if (step.patch == "edits/ksame_back_11.edit") {
                back = true;
                back_at = i;
            }
        }
        if (step.kind == StepKind::ExpectMonotonic && step.since_reload > 0) {
            keep_monotonic = keep_monotonic || (last_edit == "edits/keep_9.edit" && step.key == "keep");
            ksame_monotonic = ksame_monotonic || (last_edit == "edits/ksame_10.edit" && step.key == "ksame");
        }
        if (step.kind != StepKind::Reload) {
            continue;
        }
        if (back && next_reload_after_back == 0) {
            next_reload_after_back = i;
        }
        if (last_edit == "edits/keep_9.edit") {
            keep = true;
            CHECK(step.allow_error.empty());
            CHECK(step.expect_error.empty());
            REQUIRE(i + 2 < s.steps.size());
            CHECK(s.steps[i + 1].kind == StepKind::ExpectReloadResult);
            CHECK(s.steps[i + 1].key == "patched");
            CHECK(s.steps[i + 1].result_value == 1);
            CHECK(s.steps[i + 1].compiler.empty());  // every cell
            CHECK(s.steps[i + 2].kind == StepKind::ExpectStdout);
            CHECK(s.steps[i + 2].regex.find("keep=98\\d{4} kmade=1 kmark=9") != std::string::npos);
        }
        if (last_edit == "edits/ksame_10.edit") {
            ksame = true;
            CHECK(step.expect_error == "CML3207");
            CHECK(step.compiler.empty());  // every cell
            REQUIRE(i + 1 < s.steps.size());
            CHECK(s.steps[i + 1].kind == StepKind::ExpectStdout);
            CHECK(s.steps[i + 1].regex.find("ksame=99\\d{4} ksmade=1 ksmark=1") != std::string::npos);
        }
    }
    CHECK(keep);
    CHECK(ksame);
    CHECK(keep_monotonic);
    CHECK(ksame_monotonic);
    CHECK(back);
    CHECK(next_reload_after_back > back_at);  // undone before the next reload compiles keepsame.cpp again
}
#endif
