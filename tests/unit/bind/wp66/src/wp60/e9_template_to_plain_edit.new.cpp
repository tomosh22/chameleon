#include "common.h"
// WP-70 review of d789264 (finding 1): e8 with f edited too. d789264's site binding bound the plain h::s to h<1>::s's object here,
// where WP-64's code proof refuses (f changed).
namespace { int s_count = 0; }
static Obj& h() { static Obj s = make(1); return s; }
void f(int* a, int n) { ++s_count; Obj& o = h(); o.hits += a[1] + s_count; sink(o.hits); (void)n; }
void g() { sink(1); }
