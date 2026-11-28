#include "common.h"
namespace { int s_count = 0; }
static Obj& h() { static Obj x = make(3); return x; }
template <class F> __declspec(noinline) int call(F fn) { return fn(); }
void f() { static Obj x = make(5); Obj& a = []() -> Obj& { static Obj x = make(1); return x; }(); a.hits += call([]() { return h().hits; }) + x.v; ++s_count; sink(a.hits + s_count); }
