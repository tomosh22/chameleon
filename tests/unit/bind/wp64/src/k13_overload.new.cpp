#include "common.h"
namespace { int s_count = 0; }
static __declspec(noinline) int h(int v) { static int y = 0; y += v + 1; return y; }
static __declspec(noinline) int h(long long v) { return static_cast<int>(v) * 2; }
void f(int* p, int n) { ++s_count; sink(h(p[0]) + h(static_cast<long long>(p[1])) + s_count); (void)n; }
void g() { sink(1); }
void k(int* p) { sink(p[1]); }
