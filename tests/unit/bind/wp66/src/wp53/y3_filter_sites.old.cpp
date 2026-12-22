#include "common.h"
// WP-70 (R-77 item 4): two inlined lambdas with a static x each, f has none; the edit deletes lambda_2 and gives f an own x.
namespace { int s_count = 0; }
void f() { Obj& a = []() -> Obj& { static Obj x = make(1); return x; }(); Obj& b = []() -> Obj& { static Obj x = make(2); return x; }(); a.hits += 1; b.hits += 2; ++s_count; sink(a.hits + b.hits + s_count); }
