#pragma once

// WP-64 (R-72, ADR-0048): a `static` helper with a function-local static, from a header that no edit of the scenario touches,
// inlined (__forceinline) into o2_keep_step() (keep.cpp). Under clang-cl the helper has no procedure in the image and `ky` is a
// plain record of o2_keep_step(); cl may keep an out-of-line procedure of it that owns `ky` (then ordinary pairing applies).

#include "o2.h"

O2Name keep_make(int id);  // keep.cpp: counts the constructions (o2_keep_made)

static __forceinline O2Name& keep_name()
{
    static O2Name ky = keep_make(980000);
    return ky;
}
