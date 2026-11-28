#include "common.h"
namespace { int s_count = 0; }
static Obj& h() { static Obj x = make(1); return x; }
void f(int* a, int n) { static Obj y = make(3); ++s_count; Obj& o = h(); o.hits += a[1] + s_count + y.v; sink(o.hits); (void)n; }
void g() { sink(1); }
