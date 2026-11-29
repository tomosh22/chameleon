// WP-69 probe case, round 3 (temporary, removed with spike/wp69/)
#include "common.h"
namespace { int s_count = 0; }
void f() { auto l = [](auto v) -> int& { static int x = 5; (void)v; return x; }; int& a = l(1); int& b = l(2.0); a += 1; b += 3; ++s_count; sink(a + b + s_count); }
