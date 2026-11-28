#include "common.h"
namespace { int s_count = 0; }
template <class F> __declspec(noinline) int call(F fn) { return fn().hits; }
void f() { sink(call([]() -> Obj& { static Obj x = make(2); return x; })); ++s_count; sink(s_count); }
