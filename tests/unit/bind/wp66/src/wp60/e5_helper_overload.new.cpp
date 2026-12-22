#include "common.h"
namespace { int s_count = 0; }
// WP-70 (R-79): h's signature changed (another function of the same name): its x is not the old h()'s static.
static Obj& h(int k) { static Obj x = make(k); return x; }
void f(int* a, int n) { static Obj y = make(3); ++s_count; Obj& o = h(1); o.hits += a[1] + s_count + y.v; sink(o.hits); (void)n; }
void g() { sink(1); }
