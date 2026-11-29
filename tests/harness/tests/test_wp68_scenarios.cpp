// WP-68 (R-76 (1)): the checked-in scenario planner_pairing_o2 must show what the work package promises, in every cell: scope_13
// (the static `sy` moves from o2sb::scope_h to o2sa::scope_h, which share their last name component) applies, and o2sa's static is
// new (sa 94xxxx, never o2sb's running 93xxxx) and keeps counting; the reload compiles no file another step left changed.
#include <filesystem>
#include <string>

#include "doctest.h"
#include "scenario.h"

using namespace cmltest;

#ifdef CML_HARNESS_SCENARIOS_DIR
TEST_CASE("scenario planner_pairing_o2 (WP-68): scope_13 applies in every cell and o2sa::scope_h's static is new") {
    cml::Result<Scenario> r = load_scenario(std::filesystem::path(CML_HARNESS_SCENARIOS_DIR) / "planner_pairing_o2.toml");
    REQUIRE_MESSAGE(r.has_value(), r.error().format());
    const Scenario& s = *r;
    std::string last_edit;
    std::string edit_before;  // the edit in front of scope_13
    std::string reload_before;  // the last edit whose reload came before scope_13's
    bool seen = false;
    int monotonic = 0;
    for (std::size_t i = 0; i < s.steps.size(); ++i) {
        const Step& step = s.steps[i];
        if (step.kind == StepKind::Edit) {
            if (step.patch == "edits/scope_13.edit") {
                edit_before = last_edit;
            }
            last_edit = step.patch;
        }
        if (step.kind == StepKind::ExpectMonotonic && step.since_reload > 0 && last_edit == "edits/scope_13.edit" && step.key == "sa") {
            ++monotonic;
        }
        if (step.kind != StepKind::Reload) {
            continue;
        }
        if (last_edit != "edits/scope_13.edit") {
            if (!seen) {
                reload_before = last_edit;
            }
            continue;
        }
        seen = true;
        CHECK(step.allow_error.empty());
        CHECK(step.expect_error.empty());
        CHECK(step.compiler.empty());
        REQUIRE(i + 2 < s.steps.size());
        CHECK(s.steps[i + 1].kind == StepKind::ExpectReloadResult);
        CHECK(s.steps[i + 1].key == "patched");
        CHECK(s.steps[i + 1].result_value == 1);
        CHECK(s.steps[i + 1].compiler.empty());  // every cell
        CHECK(s.steps[i + 2].kind == StepKind::ExpectStdout);
        CHECK(s.steps[i + 2].compiler.empty());
        CHECK(s.steps[i + 2].regex.find("sa=94\\d{4} sb=1 smark=13") != std::string::npos);
    }
    CHECK(seen);
    CHECK(monotonic == 1);
    // The edit right in front is keep_9, whose reload applied in every cell: this reload compiles scope.cpp only.
    CHECK(edit_before == "edits/keep_9.edit");
    CHECK(reload_before == "edits/keep_9.edit");
}
#endif
