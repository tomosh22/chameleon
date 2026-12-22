// Fixture `norecord_o2` (WP-69, R-80): the statics of two lambdas whose call operators only return their static's address.
// cl /O2 inlines each call operator into its caller and writes no S_INLINESITE for it (the inlined code is just the static's
// address), only an S_INLINEES entry; /OPT:REF then drops the out-of-line call operator, and with it the only record of the
// static. The old PDB names neither `count` nor `zcount` anywhere. Until WP-69 the patch's statics were decided new and the
// reload reset them (count back to 400001); now they are refused (CML3207) under cl. clang-cl records them in the callers.
#include "norecord.h"

namespace {

int s_ticks = 0;

}  // namespace

int nr_step()
{
    int& c = []() -> int& {
        static int count = 400000;  // constant initialiser: .data, no guard, no initialisation code
        return count;
    }();
    c += 1;
    ++s_ticks;
    return c;
}

int nr_zero_step()
{
    int& z = []() -> int& {
        static int zcount;  // zero initialiser: .bss
        return zcount;
    }();
    z += 1;
    return 410000 + z;
}

int nr_ticks()
{
    return s_ticks;
}

int nr_mark()
{
    return 1;
}
