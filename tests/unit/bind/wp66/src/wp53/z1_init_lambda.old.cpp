#include "common.h"
namespace { int s_count = 0; }
void f() { static Obj y = []() { return make(3); }(); y.hits += 1; ++s_count; sink(y.hits + s_count); }
