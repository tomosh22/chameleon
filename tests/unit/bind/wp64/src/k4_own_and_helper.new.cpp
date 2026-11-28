#include "keep.h"
namespace { int s_count = 0; }
void f(int* a, int n) { ++s_count; static Obj y = make(2); Obj& o = kh(); o.hits += a[0] + s_count; y.hits += o.hits; sink(y.hits); (void)n; }
void g() { sink(2); }
void k(int* a) { sink(a[1]); }
