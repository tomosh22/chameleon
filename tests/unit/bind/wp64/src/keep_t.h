// WP-64 (R-72, review of 2779baf, finding 4): a `static` function template with a function-local static, from a header the edits
// leave alone; an inlinee may be named without its template arguments.
#pragma once
#include "common.h"
template <int N>
static Obj& kt() { static Obj y = make(N); return y; }
