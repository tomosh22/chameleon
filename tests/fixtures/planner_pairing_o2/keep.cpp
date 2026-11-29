// WP-64 (R-72, ADR-0048): a kept, inlined helper's static. o2_keep_step() inlines keep_name() (keep.h, unchanged by every edit).
// Under clang-cl the helper has no procedure, so `ky` has no record of its own function; until WP-64 any reload of this file
// decided the patch's `ky` new and `keep` restarted from 980001 (kmade 2). Now the planner finds the record in o2_keep_step() and
// binds it on WP-60's patch proof: the patch's o2_keep_step() still inlines the same keep_name(), from a header with the old
// checksum. (Under cl the helper may keep an out-of-line procedure that owns `ky`, as ksame_name() does; ordinary pairing then
// binds it.) The edit keep_9 changes o2_keep_mark() only. s_keep_calls is an ordinary static of the file: under clang-cl it (and
// `ky`) teach the layout the record-less guard of `ky` is placed from.
#include "keep.h"

int g_keep_value = 0;
int g_keep_made = 0;

namespace {
int s_keep_calls = 0;
}  // namespace

__declspec(noinline) O2Name keep_make(int id)
{
    ++g_keep_made;
    O2Name n;
    n.id = id;
    n.hits = 0;
    return n;
}

void o2_keep_step()
{
    ++s_keep_calls;
    O2Name& n = keep_name();
    n.hits += 1;
    g_keep_value = n.id + n.hits;
}

int o2_keep_value()
{
    return g_keep_value + (s_keep_calls > 0 ? 0 : 1);
}

int o2_keep_made()
{
    return g_keep_made;
}

int o2_keep_mark()
{
    return 1;
}
