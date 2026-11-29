#include "common.h"
namespace { int s_count = 0; }
namespace { struct F { __declspec(noinline) Obj& operator()() { static Obj y = make(1); return y; } }; }
void f(int* a, int n) { ++s_count; Obj& o = F{}(); o.hits += a[0] + s_count; sink(o.hits); (void)n; }
void g() { sink(2); }
void k(int* a) { sink(a[1]); }
