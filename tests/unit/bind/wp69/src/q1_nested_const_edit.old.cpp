// WP-69 unit-test input (tests/unit/bind/wp69, built by build.ps1 with cl; not built by CMake)
#include "common.h"
namespace { int s_count = 0; }
void f() { int& a = []() -> int& { return []() -> int& { static int x = 5; return x; }(); }(); a += 1; ++s_count; sink(a + s_count); }
