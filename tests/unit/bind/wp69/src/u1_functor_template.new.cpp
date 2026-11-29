// WP-69 unit-test input (tests/unit/bind/wp69, built by build.ps1 with cl; not built by CMake)
#include "common.h"
namespace { int s_count = 0; int s_base = 5; }
struct Run { template <class F> int& operator()(F fn) { static int n = 0; n += fn(); return n; } };
void f() { int& a = Run{}([]() { return 1; }); ++s_count; sink(a + s_count); }
