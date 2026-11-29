// WP-69 probe case, round 2 (temporary, removed with spike/wp69/)
#include "common.h"
namespace { int s_count = 0; }
void f() { int& a = []() -> int& { return []() -> int& { static int x = 5; return x; }(); }(); a += 1; ++s_count; sink(a + s_count); }
