#include "keep.h"
namespace { int s_count = 0; }
Obj& (*volatile g_kh)() = &kh;
void f(int* a, int n) { ++s_count; Obj& o = g_kh(); o.hits += a[0] + s_count; sink(o.hits); (void)n; }
void g() { sink(1); }
void k(int* a) { sink(a[1]); }
