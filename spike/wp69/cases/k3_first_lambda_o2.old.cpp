// WP-69 probe case, exemption (d) (temporary, removed with spike/wp69/)
#include "common.h"
namespace { int s_count = 0; }
void f() { ++s_count; sink(s_count); }
