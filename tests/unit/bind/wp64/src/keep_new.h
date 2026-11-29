// WP-64 (R-72): k3's helper after the edit: its header changed (another initialiser).
#pragma once
#include "common.h"
static Obj& kh() { static Obj y = make(3); return y; }
