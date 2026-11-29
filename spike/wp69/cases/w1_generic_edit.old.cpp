// WP-69 probe case, round 3 (temporary, removed with spike/wp69/)
#include "common.h"
namespace { int s_count = 0; }
void f() { int& a = [](auto v) -> int& { static int x = 5; (void)v; return x; }(1); a += 1; ++s_count; sink(a + s_count); }
