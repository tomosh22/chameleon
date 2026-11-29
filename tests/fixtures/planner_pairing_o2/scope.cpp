// WP-68 (R-76 (1), ADR-0049): a function-local static is paired only with a record of its own function, by its full name. Two
// out-of-line functions share their last name component, `o2sa::scope_h` and `o2sb::scope_h`; only `o2sb::scope_h` has a static,
// `sy`. The edit scope_13 moves it: `o2sb::scope_h` loses its `sy`, `o2sa::scope_h` gains one. Until WP-68 the patch's
// `o2sa::scope_h::sy` was paired with the record `sy` of `o2sb::scope_h` by the procedure's last name component (`scope_h`), so
// the new static took the other function's running object (sa continued from 930000 + n). Now the record is no candidate of
// `o2sa::scope_h::sy`: that function has a procedure of its own (its public name), which holds no `sy`, so the static is new and
// starts from its initialiser (sa = 940000 + the ticks since the reload).
#include "o2.h"

int g_scope_a = 0;
int g_scope_b = 0;

namespace {
int s_scope_calls = 0;  // (each scope_h refers to it, so that no linker folds one with another function)
}  // namespace

namespace o2sa {
__declspec(noinline) int scope_h(int v)
{
    ++s_scope_calls;
    return v;
}
}  // namespace o2sa

namespace o2sb {
__declspec(noinline) int scope_h(int v)
{
    static int sy = 930000;
    ++s_scope_calls;
    sy += v;
    return sy;
}
}  // namespace o2sb

void o2_scope_step()
{
    g_scope_a = o2sa::scope_h(1);
    g_scope_b = o2sb::scope_h(1);
}

int o2_scope_a()
{
    return g_scope_a;
}

int o2_scope_b()
{
    return g_scope_b;
}

int o2_scope_mark()
{
    return s_scope_calls > 0 ? 1 : 0;
}
