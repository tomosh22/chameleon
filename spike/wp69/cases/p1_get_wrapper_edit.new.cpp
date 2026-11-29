// WP-69 probe case, round 3 (temporary, removed with spike/wp69/)
#include "common.h"
namespace { int s_count = 0; }
static int& get() { return []() -> int& { static int x = 5; return x; }(); }
void f() { int& a = get(); a += 2; ++s_count; sink(a + s_count); }
