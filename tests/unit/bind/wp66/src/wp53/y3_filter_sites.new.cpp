#include "common.h"
// WP-70 (R-77 item 4): two inlined lambdas with a static x each, f has none; the edit deletes lambda_2 and gives f an own x.
namespace { int s_count = 0; }
void f() { static Obj x = make(9); Obj& a = []() -> Obj& { static Obj x = make(1); return x; }(); a.hits += 1; x.hits += 2; ++s_count; sink(a.hits + x.hits + s_count); }
