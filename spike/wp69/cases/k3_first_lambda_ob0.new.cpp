// WP-69 probe case, exemption (d) (temporary, removed with spike/wp69/)
#include "common.h"
namespace { int s_count = 0; }
void f() { int& b = []() -> int& { static int y = 9; return y; }(); b += 1; ++s_count; sink(b + s_count); }
