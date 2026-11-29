// WP-69 probe case, review of e7a8a47 (temporary, removed with spike/wp69/)
#include "common.h"
namespace { int s_count = 0; int s_base = 5; }
template <class L> static int& call(L l) { static int n = 0; n += l(); return n; }
void f() { int& a = call([]() { return 1; }); ++s_count; sink(a + s_count); }
