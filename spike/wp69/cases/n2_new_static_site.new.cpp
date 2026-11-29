// WP-69 probe case, round 2 (temporary, removed with spike/wp69/)
#include "common.h"
namespace { int s_count = 0; int s_base = 5; }
void f() { int& a = [](int v) -> int& { static int x = 5; x += v; s_base += x; return s_base; }(s_count); a += 1; ++s_count; sink(a + s_count); }
