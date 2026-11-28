#include "common.h"
namespace { int s_count = 0; }
static Obj& h() { static Obj x = make(1); return x; }
void f(int* a, int n) { static Obj x = make(3); ++s_count; h().hits += a[0]; x.hits += h().hits + s_count; sink(x.hits); (void)n; }
void g() { sink(1); }
