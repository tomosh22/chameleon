#include "common.h"
namespace { int s_count = 0; }
static __declspec(noinline) int h(int v) { return v + 1; }
static __declspec(noinline) int h(long long v) { static int y = 0; y += static_cast<int>(v); return y; }
void f(int* p, int n) { ++s_count; sink(h(p[0]) + h(static_cast<long long>(p[1])) + s_count); (void)n; }
void g() { sink(1); }
void k(int* p) { sink(p[1]); }
