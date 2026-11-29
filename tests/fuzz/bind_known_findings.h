#pragma once

// WP-71 (R-41): pairing findings of the `bind` fuzz target that are filed as roadmap items and not fixed yet (a pairing finding
// is filed, not fixed, by the WP that finds it; the planner's rules are not changed there). Every violation has a shape, a
// short name of what makes it wrong, decided from the plan and the records alone (fuzz_bind.cpp, `shape_of_*`):
//
//   pairing  two-statics                        two patch statics bound to one old record (no finer shape)
//   scope    last-component                     both function-local; the functions differ in their qualified names but have
//                                               the same last component (`a::h` / `b::h`, `f(int)` / `f(double)` when an
//                                               overload's scope is spelled alike)
//            file-scope-to-local                the patch's static is at file (namespace) scope, the record lies in a procedure
//            qualified-record-in-procedure      as file-scope-to-local, but the record's own name carries the namespace scope
//                                               (`anonymous namespace'::s): a namespace-scope record nested in a procedure,
//                                               which only a damaged PDB has (a procedure whose S_END was lost)
//            local-to-file-scope                the patch's static is function-local, the record at file scope
//            other-function                     both function-local, in functions whose last components differ
//   determinism  reopened | cache-cold | cache-warm | closure-pairing   which of the replans differed
//
// A violation whose (invariant, shape) is listed here is reported as known (`WP71-INVARIANT ... known=<item>`) and does not
// abort, so that the replay of the seeds and of the reproducers stays green until the item is fixed. Every other violation
// aborts (unless CML_FUZZ_BIND_INVARIANTS=record). The WP that fixes an item removes its line; a line that matches nothing
// any more is harmless (the replay prints `WP71-KNOWN <item> ... matched=0`).
//
// docs/wp/WP-71.md lists each finding with its reproducer.

namespace cml::fuzz::bind {

struct KnownFinding {
    const char* invariant;  // "pairing", "scope" or "determinism"
    const char* shape;      // see above
    const char* item;       // the roadmap item (or the WP-71 finding id until the orchestrator files it)
};

inline constexpr KnownFinding kKnownFindings[] = {
    // The last-component fallback of static_candidates (R-76 (1)): the seed wp64_k12_cross_scope.bin (tests/unit/bind/wp64,
    // test_kept_helpers.cpp marks it KNOWN DEFECT) pairs a::h's new `static int y` with b::h's record `y`.
    {"scope", "last-component", "R-76(1)"},
    // F-71.1 (docs/wp/WP-71.md): a namespace-scope static paired by its qualified name with a record that a damaged PDB nests in
    // a procedure (reproducer tests/fuzz/corpus/bind/found_f71_1_*.bin).
    {"scope", "qualified-record-in-procedure", "F-71.1"},
    // F-71.2 (docs/wp/WP-71.md): a static at global namespace scope, as cl decorates it (`?x@@3HA`, display name `x`), paired
    // with a function's own static `x`: the qualified-name key of static_candidates compares the display name with the record's
    // name, and a function-local record's name carries no scope (reproducer tests/fuzz/corpus/bind/found_f71_2_*.bin).
    {"scope", "file-scope-to-local", "F-71.2"},
};

}  // namespace cml::fuzz::bind
