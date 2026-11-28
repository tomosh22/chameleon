// WP-65 (R-73 / R-75): the checked-in scenario guard_bits_eh, which must show what the work package promises: an inline
// function that keeps `static int calls = 0;` gains a static whose initialiser changes the EH state inside its guard's
// region. clang-cl must apply the reload; cl may refuse it with CML3600 only (its log is the evidence); calls keeps counting.
#include <filesystem>
#include <string>

#include "doctest.h"
#include "scenario.h"

using namespace cmltest;

#ifdef CML_HARNESS_SCENARIOS_DIR
TEST_CASE("scenario guard_bits_eh (WP-65): the EH-heavy edit applies under clang-cl, cl may refuse it with CML3600 only, calls keeps counting") {
    cml::Result<Scenario> r = load_scenario(std::filesystem::path(CML_HARNESS_SCENARIOS_DIR) / "guard_bits_eh.toml");
    REQUIRE_MESSAGE(r.has_value(), r.error().format());
    const Scenario& s = *r;
    CHECK(s.fixture == "guard_bits");
    std::size_t reloads = 0;
    std::size_t clang_results = 0;
    std::string continued;
    std::string edits;
    for (const Step& step : s.steps) {
        if (step.kind == StepKind::Reload) {
            ++reloads;
            CHECK(step.allow_error == "CML3600");
            CHECK(step.expect_error.empty());
        }
        if (step.kind == StepKind::ExpectReloadResult) {
            ++clang_results;
            CHECK(reloads == 1);
            CHECK(step.compiler == "clang-cl");
            CHECK(step.key == "patched");
            CHECK(step.result_value == 1);
        }
        if (step.kind == StepKind::ExpectMonotonic && step.since_reload > 0) {
            continued += step.key + ";";
        }
        if (step.kind == StepKind::Edit) {
            edits += step.patch + ";";
        }
    }
    CHECK(reloads == 1);
    CHECK(clang_results == 1);
    CHECK(continued == "eh;");
    CHECK(edits == "edits/eh_3.edit;");
}
#endif
