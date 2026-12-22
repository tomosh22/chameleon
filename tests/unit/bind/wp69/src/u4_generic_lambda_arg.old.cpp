// WP-69 unit-test input (tests/unit/bind/wp69, built by build.ps1 with cl; not built by CMake)
#include "common.h"
namespace { int s_count = 0; int s_base = 5; }
void f() { int& a = [](auto g) -> int& { static int x = 5; x += g(); return x; }([]() { return 1; }); a += 1; ++s_count; sink(a + s_count); }
