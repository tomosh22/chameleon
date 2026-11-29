#pragma once

// Fixture `planner_pairing_o2` (WP-40, ADR-0043): built with /O2 /Ob2 in every cell (clang-cl inlines; cl as well, where it
// is harmless). lambdas.cpp: R-48 item 1, the statics of inlined lambdas. parts.cpp: R-48 item 4, an aggregate clang-cl
// splits. nested.cpp: R-60, the static of a nested lambda and its guard. bitmask.cpp: R-67, an inline function's statics
// without thread-safe initialisation (clang-cl's `??_B` bitmask). helpers.cpp and r57.cpp: R-57, inlined `static` helpers.
// keep.cpp and keepsame.cpp: R-72, the static of a kept, inlined `static` helper.

struct O2Name {
    int id;
    int hits;
};
O2Name o2_make(int id);
int o2_made();

void o2_step();
int o2_value(int k);  // id + hits of the k-th lambda's static: 100000 + n, 200000 + 2n, 300000 + 3n
int o2_mark();

void o2_parts_step();
int o2_parts_sum();  // 500000 + 6n
int o2_parts_mark();

// WP-52 (R-60): nested.cpp, a static in a nested lambda (its guard spells the scope with other back-references).
void o2_nest_step();
int o2_nest_value();  // 700000 + n
int o2_nest_made();   // stays 1
int o2_nest_mark();
// WP-56 (R-66): the same nest inlined all the way (no noinline).
void o2_nest2_step();
int o2_nest2_value();  // 600000 + n
int o2_nest2_made();   // stays 1

// WP-59 (R-67): bitmask.cpp (/Zc:threadSafeInit-), the two statics of an inline function share one `??_B` bitmask.
void o2_bits_step();
int o2_bits_value();   // 800000 + n (the first static)
int o2_bits_second();  // 900000 + n (the second static)
int o2_bits_made();    // stays 2
int o2_bits_mark();

// WP-60 (R-57): helpers.cpp, an own static next to an inlined `static` helper without statics.
void o2_help_step();
int o2_help_value();  // 950000 + n
int o2_help_made();   // stays 1
int o2_help_mark();
// WP-60 (R-57): r57.cpp, the static of an inlined `static` helper, which the edit r57_7 deletes (refused).
void o2_r57_step();
int o2_r57_value();  // 960000 + n
int o2_r57_made();   // stays 1
int o2_r57_mark();
// WP-64 (R-72): keep.cpp, the static of a kept `static` helper from an unchanged header (keep.h), inlined; bound on a reload.
void o2_keep_step();
int o2_keep_value();  // 980000 + n
int o2_keep_made();   // stays 1
int o2_keep_mark();
// WP-64 (R-72): keepsame.cpp, the same with the helper in the edited file (WP-60's h9_keep_helper): kept while its caller is
// unchanged (ksame_10); when the caller is edited (ksame_11) refused under clang-cl, kept by ordinary pairing under cl.
void o2_ksame_step();
int o2_ksame_value();  // 990000 + n
int o2_ksame_made();   // stays 1
int o2_ksame_mark();
// WP-68 (R-76 (1)): scope.cpp, two out-of-line functions `o2sa::scope_h` and `o2sb::scope_h` (one last name component); the edit
// scope_13 moves the static `sy` from o2sb's to o2sa's, which must be new (never the other function's running object).
void o2_scope_step();
int o2_scope_a();     // 1; after scope_13 940000 + the ticks since the reload
int o2_scope_b();     // 930000 + n; after scope_13 1
int o2_scope_mark();  // 1; after scope_13 13
