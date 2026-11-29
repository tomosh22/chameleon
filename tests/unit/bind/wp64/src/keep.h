// WP-64 (R-72): a `static` helper with a function-local static, from a header the edits leave alone.
#pragma once
#include "common.h"
static Obj& kh() { static Obj y = make(1); return y; }
