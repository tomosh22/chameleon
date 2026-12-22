// WP-69 unit-test input (tests/unit/bind/wp69, built by build.ps1 with cl; not built by CMake)
#include "common.h"
namespace { int s_count = 0; }
void f() { int& b = []() -> int& { static int y = 9; return y; }(); b += 1; ++s_count; sink(b + s_count); }
