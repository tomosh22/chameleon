#include "common.h"
// WP-70 (R-77 item 1): f inlines nothing (no inline site in f); its lambda is kept as its own call operator. g inlines hs, so the
// compiland records inline sites (/Zo): f's own x lies outside every site.
namespace { int s_count = 0; }
static int hs(int v) { return v * 3 + 1; }
void g() { sink(hs(s_count)); }
#pragma inline_depth(0)
void f() { static Obj x = make(1); auto l = []() -> Obj& { static Obj x = make(2); return x; }; Obj& o = l(); o.hits += 1; x.hits += o.hits + 1; ++s_count; sink(x.hits + s_count); g(); }
#pragma inline_depth()
