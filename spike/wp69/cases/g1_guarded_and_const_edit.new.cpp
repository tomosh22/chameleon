// WP-69 probe case (temporary, removed with spike/wp69/)
#include "common.h"
namespace { int s_count = 0; }
void f() { int& a = []() -> int& { static Obj o = make(2); static int c = 5; c += o.v; return c; }(); a += 2; ++s_count; sink(a + s_count); }
