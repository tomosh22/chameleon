#pragma once

// WP-71 (R-41): pairing findings of the `bind` fuzz target that are filed as roadmap items and not fixed yet (a pairing finding
// is filed, not fixed, by the WP that finds it; the planner's rules are not changed there). Every violation has a shape, a
// short name of what makes it wrong, decided from the plan and the records alone (fuzz_bind.cpp, `scope_shape`):
//
//   pairing  two-statics                        two patch statics bound to one old record
//   scope    last-component                     both function-local; the functions differ in their qualified names but have
//                                               the same last component (`a::h` / `b::h`)
//            file-scope-to-local                the patch's static is at file (namespace) scope, the record lies in a procedure
//            qualified-record-in-procedure      as file-scope-to-local, but the record's own name carries the namespace scope
//                                               (`anonymous namespace'::s): a namespace-scope record nested in a procedure,
//                                               which only a damaged PDB has (a procedure header moved in front of it)
//            local-to-file-scope                the patch's static is function-local, the record at file scope (also a global
//                                               record of the plan's own compiland, when the compiland has no record there)
//            other-function                     both function-local, in functions whose last components differ
//            other-compiland                    the record lies in another compiland (or is a global record that another
//                                               compiland's section contribution holds)
//            other-compiland-unattributed       a global record at the RVA that no section contribution attributes to a compiland
//            record-lookup-failed               the pairing cannot be fully judged: a compiland or the global records cannot be
//                                               read, or the static's name gives nothing to look the global records up by
//            unjudged                           no record was compared (a harness error; never expected)
//   determinism  reopened | cache-cold | cache-warm | closure-pairing   which of the replans differed
//
// An entry matches a violation narrowly: its invariant, its shape, the BindSource that made the pairing, the patch's static,
// the name of the record it was paired with and that record's procedure, all exactly (the reproducer's names). A matching
// violation is reported as known (`WP71-INVARIANT ... known=<item>`) and does not abort; the replay of the seeds and
// reproducers also fails when an entry matches more often than tests/fuzz/expect/bind.txt allows (`max known.<key> 1`: what the
// unmodified inputs produce), and fuzz.yml's summary lists the entries a fuzzing run matched more often. Every other violation
// aborts (unless CML_FUZZ_BIND_INVARIANTS=record). The WP that fixes an item removes its lines here and in expect/bind.txt.
//
// docs/wp/WP-71.md lists each finding with its reproducer.

namespace cml::fuzz::bind {

struct KnownFinding {
    const char* invariant;  // "pairing", "scope" or "determinism"
    const char* shape;      // see above
    const char* source;     // to_string(BindSource) of the pairing ("compiland-static")
    const char* patch;      // the patch's static, decorated
    const char* record;     // the record's name
    const char* proc;       // the record's procedure ("-" file scope)
    const char* item;       // the roadmap item
    const char* key;        // the entry's own key in the replay's counts (`known.<key>`)
};

inline constexpr KnownFinding kKnownFindings[] = {
    // R-76 (1), the last-component fallback of static_candidates: the seed wp64_k12_cross_scope.bin (tests/unit/bind/wp64,
    // test_kept_helpers.cpp marks it KNOWN DEFECT) pairs a::h's new `static int y` with b::h's record `y`.
    {"scope", "last-component", "compiland-static", "?y@?1??h@a@@YAHH@Z@4HA", "y", "b::h", "R-76(1)", "R-76(1)"},
    // R-83 (F-71.2): a static at global namespace scope as cl decorates it (`?x@@3HA`, display `x`) paired with a function's own
    // static of the same name (reproducer tests/fuzz/corpus/bind/found_f71_2_global_static_takes_local_x.bin).
    {"scope", "file-scope-to-local", "compiland-static", "?x@@3HA", "x", "h", "R-83", "R-83"},
    // R-84 (F-71.1): a namespace-scope static paired by its qualified name with a record that a damaged PDB nests in a procedure
    // (reproducer tests/fuzz/corpus/bind/found_f71_1_namespace_static_in_a_procedure.bin: wp56 n1_r66_other with the header of
    // o2_nest_make moved in front of the anonymous namespace's records).
    {"scope", "qualified-record-in-procedure", "compiland-static", "?s_nest_made@?A0x7A6FEC1F@@3HA", "`anonymous namespace'::s_nest_made",
     "o2_nest_make", "R-84", "R-84.made"},
    {"scope", "qualified-record-in-procedure", "compiland-static", "?s_nest_calls@?A0x7A6FEC1F@@3HA", "`anonymous namespace'::s_nest_calls",
     "o2_nest_make", "R-84", "R-84.calls"},
};

}  // namespace cml::fuzz::bind
