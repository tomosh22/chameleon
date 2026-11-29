// WP-69 probe case, review of e7a8a47 (temporary, removed with spike/wp69/)
#include "common.h"
namespace { int s_count = 0; int s_base = 5; }
namespace { __declspec(noinline) int& g() { return []() -> int& { return []() -> int& { static int x = 5; return x; }(); }(); } }
void f() { int& a = g(); a += 1; ++s_count; sink(a + s_count); }
