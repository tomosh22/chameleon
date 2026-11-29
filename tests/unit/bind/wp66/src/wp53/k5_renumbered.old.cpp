#include "common.h"
namespace { int s_count = 0; }
template <class F> __declspec(noinline) int call(F fn) { return fn().hits; }
void f() { const int b = [](int v) { return v + 3; }(s_count); sink(call([]() -> Obj& { static Obj x = make(2); return x; })); ++s_count; sink(b + s_count); }
