// WP-64 (R-72, ADR-0048): WP-60's spike case h9_keep_helper as it was written, a kept `static` helper in the edited file itself.
// o2_ksame_step() inlines ksame_name() (__forceinline), whose `static O2Name ks` has no procedure of its own. Until WP-64 any
// reload of this file decided the patch's `ks` new: the patched caller constructed it again (ksame back to 990001, ksmade 2). WP-60's
// patch proof cannot hold here (the helper's source file is the edited one), so the record the planner finds in o2_ksame_step() is
// kept by WP-57's proof instead: ksame_10 changes o2_ksame_mark() only, o2_ksame_step() is the old code and refers to `ks`, and the
// reload applies with `ks` kept. ksame_11 edits o2_ksame_step() itself: nothing proves the record then, refused (CML3207).
#include "o2.h"

int g_ksame_value = 0;
int g_ksame_made = 0;

namespace {
int s_ksame_calls = 0;

__declspec(noinline) O2Name ksame_make(int id)
{
    ++g_ksame_made;
    O2Name n;
    n.id = id;
    n.hits = 0;
    return n;
}

}  // namespace

static __forceinline O2Name& ksame_name()
{
    static O2Name ks = ksame_make(990000);
    return ks;
}

void o2_ksame_step()
{
    ++s_ksame_calls;
    O2Name& n = ksame_name();
    n.hits += 1;
    g_ksame_value = n.id + n.hits;
}

int o2_ksame_value()
{
    return g_ksame_value + (s_ksame_calls > 0 ? 0 : 1);
}

int o2_ksame_made()
{
    return g_ksame_made;
}

int o2_ksame_mark()
{
    return 1;
}
