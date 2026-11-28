#pragma once

// WP-64 (R-72, ADR-0048): a `static` helper with a function-local static, from a header that no edit of the scenario touches,
// inlined (__forceinline, so that both compilers inline it at /O2) into o2_keep_step() (keep.cpp). The helper has no procedure in
// the image: clang-cl records `ky` as a plain record of o2_keep_step(), cl inside the helper's inline site there.

#include "o2.h"

O2Name keep_make(int id);  // keep.cpp: counts the constructions (o2_keep_made)

static __forceinline O2Name& keep_name()
{
    static O2Name ky = keep_make(980000);
    return ky;
}
