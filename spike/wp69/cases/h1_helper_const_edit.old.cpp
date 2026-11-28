// WP-69 probe case (temporary, removed with spike/wp69/)
#include "common.h"
namespace { int s_count = 0; }
static int& h() { static int x = 5; return x; }
void f() { int& a = h(); a += 1; ++s_count; sink(a + s_count); }
