// WP-69 unit-test input (tests/unit/bind/wp69, built by build.ps1 with cl; not built by CMake)
#include "common.h"
namespace { int s_count = 0; }
int& (*g_fp)() = nullptr;
void f() { auto l = []() -> int& { static int x = 5; return x; }; g_fp = l; int& a = l(); a += 2; ++s_count; sink(a + s_count + g_fp()); }
