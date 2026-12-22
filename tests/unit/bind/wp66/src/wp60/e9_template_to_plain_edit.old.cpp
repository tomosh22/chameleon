#include "common.h"
// WP-70 review of d789264 (finding 1): e8 with f edited too. d789264's site binding bound the plain h::s to h<1>::s's object here,
// where WP-64's code proof refuses (f changed).
namespace { int s_count = 0; }
template <int N> static Obj& h() { static Obj s = make(N); return s; }
void f(int* a, int n) { ++s_count; Obj& o = h<1>(); o.hits += a[0] + s_count; sink(o.hits); (void)n; }
void g() { sink(1); }
