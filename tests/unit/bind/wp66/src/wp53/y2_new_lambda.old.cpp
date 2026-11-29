#include "common.h"
// WP-70 (R-77 item 2): f's own x next to an inlined lambda's x; the edit adds a second lambda with a static x.
namespace { int s_count = 0; }
void f() { static Obj x = make(1); Obj& a = []() -> Obj& { static Obj x = make(2); return x; }(); a.hits += 1; x.hits += a.hits; ++s_count; sink(x.hits + s_count); }
