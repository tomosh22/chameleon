// Fixture `guard_bits` (WP-65, R-73 / R-75): thread-safe statics and /EHsc, as bits_ts.cpp. gb_eh_counter() is inline and
// keeps its constant-initialised `calls`. Edit eh_3 adds `static GbPair pair(600000);`, whose inlined constructor builds two
// GbBoxes (each with a destructor): between the two constructions the EH state changes inside the region of the new
// static's guard (`?$TSS<n>@?1??gb_eh_counter@@YAHXZ@4HA`), so the compiler's EH tables name places inside it (cl: `$LN`
// labels, clang: ip2state keys), and the funclets destroy `pair.first` and call _Init_thread_abort with the guard. Scenario
// guard_bits_eh: clang-cl must apply the edit (calls kept, the guard new); cl applies it or refuses it with CML3600, and its
// broker log shows which (the evidence R-73 asked for).
#include "guard_bits.h"

#if defined(_MSC_VER)
#pragma warning(disable : 4714)  // GbPair's __forceinline constructor (guard_bits.h): never a build error here
#endif

int g_gb_eh = 0;
int g_gb_eh_extra = 0;

__declspec(noinline) inline int gb_eh_counter()
{
    static int calls = 0;
    calls += 1;
    return 500000 + calls;
}

void gb_eh_step()
{
    g_gb_eh = gb_eh_counter();
}

int gb_eh_value()
{
    return g_gb_eh;
}

int gb_eh_extra()
{
    return g_gb_eh_extra;
}

int gb_eh_mark()
{
    return 1;
}
