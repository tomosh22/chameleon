#include "common.h"
namespace { int s_count = 0; }
static Obj mk(int v) { Obj o = make(v); o.hits = v; return o; }
void f() { static Obj y = mk(3); y.hits += 2; ++s_count; sink(y.hits + s_count); }
