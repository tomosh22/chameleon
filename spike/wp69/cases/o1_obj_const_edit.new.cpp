// WP-69 probe case (temporary, removed with spike/wp69/)
#include "common.h"
namespace { int s_count = 0; }
void f() { Obj& a = []() -> Obj& { static Obj x = {2, 0}; return x; }(); a.hits += 2; ++s_count; sink(a.hits + s_count); }
