// WP-69 unit-test input (tests/unit/bind/wp69, built by build.ps1 with cl; not built by CMake)
#include "common.h"
namespace { int s_count = 0; }
void f() { int& a = []() -> int& { static int x = 5; return x; }(); int& b = [](int k) -> int& { static int y = 9; y += k; return y; }(1); a += 1; b += 1; ++s_count; sink(a + b + s_count); }
