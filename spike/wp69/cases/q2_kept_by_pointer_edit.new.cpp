// WP-69 probe case, round 2 (temporary, removed with spike/wp69/)
#include "common.h"
namespace { int s_count = 0; }
int& (*g_fp)() = nullptr;
void f() { auto l = []() -> int& { static int x = 5; return x; }; g_fp = l; int& a = l(); a += 2; ++s_count; sink(a + s_count + g_fp()); }
