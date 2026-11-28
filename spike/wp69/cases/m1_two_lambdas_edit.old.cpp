// WP-69 probe case (temporary, removed with spike/wp69/)
#include "common.h"
namespace { int s_count = 0; }
void f() { int& a = []() -> int& { static int x = 5; return x; }(); int& b = []() -> int& { static int x = 9; return x; }(); a += 1; b += 3; ++s_count; sink(a + b + s_count); }
