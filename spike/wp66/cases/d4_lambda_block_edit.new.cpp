#include "common.h"
namespace { int s_count = 0; }
void f() { Obj& a = [](int v) -> Obj& { if (v >= 0) { static Obj x = make(2); return x; } static Obj z = make(4); return z; }(s_count); a.hits += 2; ++s_count; sink(a.hits + s_count); }
