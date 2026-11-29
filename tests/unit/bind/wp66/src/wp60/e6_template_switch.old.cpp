#include "common.h"
// WP-70 review (finding 1): a `static` function template with a static, fully inlined into f; the edit switches f to ctr<2>.
namespace { int s_count = 0; }
template <int N> static Obj& ctr() { static Obj c = make(N); return c; }
void f(int* a, int n) { ++s_count; Obj& o = ctr<1>(); o.hits += a[0] + s_count; sink(o.hits); (void)n; }
void g() { sink(1); }
