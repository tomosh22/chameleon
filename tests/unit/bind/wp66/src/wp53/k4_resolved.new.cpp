#include "common.h"
namespace { int s_count = 0; }
template <class F> __declspec(noinline) int call(F fn) { return fn(); }
void f() { sink(call([]() -> int { static Obj x = make(5); Obj& i = []() -> Obj& { static Obj x = make(6); return x; }(); Obj& j = []() -> Obj& { static Obj x = make(7); return x; }(); x.hits += i.hits + j.hits; return x.hits; })); ++s_count; sink(s_count + 1); }
