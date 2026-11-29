// WP-69 probe case, review of e7a8a47 (temporary, removed with spike/wp69/)
#include "common.h"
namespace { int s_count = 0; int s_base = 5; }
void f() { int& a = [](auto g) -> int& { static int x = 5; x += g(); return x; }([]() { return 1; }); a += 2; ++s_count; sink(a + s_count); }
