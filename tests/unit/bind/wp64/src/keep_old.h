// WP-64 (R-72): k3's helper before the edit.
#pragma once
#include "common.h"
static Obj& kh() { static Obj y = make(1); return y; }
