#include "common.h"
// WP-70 review of d789264 (finding 1): the reverse of e6. f inlined the `static` function template instance h<1>; the edit
// replaces it with a non-template `static` h of the same signature. cl names the old inlinee `h`, as it would name the new one.
namespace { int s_count = 0; }
template <int N> static Obj& h() { static Obj s = make(N); return s; }
void f(int* a, int n) { ++s_count; Obj& o = h<1>(); o.hits += a[0] + s_count; sink(o.hits); (void)n; }
void g() { sink(1); }
