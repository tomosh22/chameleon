// WP-69 unit-test input (tests/unit/bind/wp69, built by build.ps1 with cl; not built by CMake)
#include "common.h"
namespace { int s_count = 0; }
void f() { Obj& a = []() -> Obj& { static Obj x = {2, 0}; return x; }(); a.hits += 1; ++s_count; sink(a.hits + s_count); }
