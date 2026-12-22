// WP-69 unit-test input (tests/unit/bind/wp69, built by build.ps1 with cl; not built by CMake)
#include "common.h"
namespace { int s_count = 0; int s_base = 5; }
template <class L> static int& call(L l) { static int n = 0; n += l(); return n; }
void f() { int& a = call([]() { return 1; }); ++s_count; sink(a + s_count); }
