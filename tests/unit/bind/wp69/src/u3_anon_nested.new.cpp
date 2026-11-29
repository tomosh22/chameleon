// WP-69 unit-test input (tests/unit/bind/wp69, built by build.ps1 with cl; not built by CMake)
#include "common.h"
namespace { int s_count = 0; int s_base = 5; }
namespace { __declspec(noinline) int& g() { return []() -> int& { return []() -> int& { static int x = 5; return x; }(); }(); } }
void f() { int& a = g(); a += 1; ++s_count; sink(a + s_count); }
