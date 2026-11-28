// WP-69 probe case (temporary, removed with spike/wp69/)
#include "common.h"
namespace { int s_count = 0; }
void f() { int& a = []() -> int& { static int y = 5; return y; }(); a += 1; ++s_count; sink(a + s_count); }
