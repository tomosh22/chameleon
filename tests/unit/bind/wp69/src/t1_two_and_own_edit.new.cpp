// WP-69 unit-test input (tests/unit/bind/wp69, built by build.ps1 with cl; not built by CMake)
#include "common.h"
namespace { int s_count = 0; }
void f() { static int z = 3; int& a = []() -> int& { static int x = 5; static int y = 7; y += x; return y; }(); a += 2; z += a; ++s_count; sink(a + z + s_count); }
