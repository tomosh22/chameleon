#include "common.h"
namespace { int s_count = 0; }
template <int N> static __declspec(noinline) int kt(int v) { static int y = N; y += v; return y; }
void f(int* p, int n) { ++s_count; sink(kt<2>(p[0]) + s_count); (void)n; }
void g() { sink(1); }
void k(int* p) { sink(p[1]); }
