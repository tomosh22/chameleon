#include "keep.h"
namespace { int s_count = 0; }
void f(int* a, int n) { ++s_count; Obj& o = kh(); o.hits += a[0] + s_count; sink(o.hits); (void)n; }
void g() { sink(1); }
void k(int* a) { Obj& o = kh(); o.hits += a[1]; sink(o.hits); }
