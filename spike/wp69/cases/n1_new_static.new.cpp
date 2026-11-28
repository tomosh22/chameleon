// WP-69 probe case (temporary, removed with spike/wp69/)
#include "common.h"
namespace { int s_count = 0; int s_base = 5; }
void f() { int& a = []() -> int& { static int x = 5; return x; }(); a += 1; ++s_count; sink(a + s_count); }
