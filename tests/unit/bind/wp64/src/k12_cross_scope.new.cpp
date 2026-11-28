#include "common.h"
namespace { int s_count = 0; }
namespace a { __declspec(noinline) int h(int v) { static int y = 0; y += v + 1; return y; } }
namespace b { __declspec(noinline) int h(int v) { return v * 2; } }
void f(int* p, int n) { ++s_count; sink(a::h(p[0]) + b::h(p[1]) + s_count); (void)n; }
void g() { sink(1); }
void k(int* p) { sink(p[1]); }
