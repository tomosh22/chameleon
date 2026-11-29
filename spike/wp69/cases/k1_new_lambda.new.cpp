// WP-69 probe case, round 3 (temporary, removed with spike/wp69/)
#include "common.h"
namespace { int s_count = 0; }
void f() { int& a = []() -> int& { static int x = 5; return x; }(); int& b = []() -> int& { static int y = 9; return y; }(); a += 1; b += 1; ++s_count; sink(a + b + s_count); }
