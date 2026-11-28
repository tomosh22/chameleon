#include "common.h"
namespace { int s_count = 0; }
void f() { if (s_count >= 0) { static Obj y = make(3); Obj& a = []() -> Obj& { static Obj x = make(2); return x; }(); a.hits += y.v + 1; sink(a.hits); } ++s_count; sink(s_count); }
