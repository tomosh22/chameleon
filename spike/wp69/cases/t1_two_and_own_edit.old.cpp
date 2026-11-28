// WP-69 probe case (temporary, removed with spike/wp69/)
#include "common.h"
namespace { int s_count = 0; }
void f() { static int z = 3; int& a = []() -> int& { static int x = 5; static int y = 7; y += x; return y; }(); a += 1; z += a; ++s_count; sink(a + z + s_count); }
