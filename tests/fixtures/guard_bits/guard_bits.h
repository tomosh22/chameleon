#pragma once

// Fixture `guard_bits` (WP-63, R-69, ADR-0047): an inline function keeps its constant-initialised `static int calls = 0;`
// and gains a dynamically initialised static, without thread-safe statics (bits_nts.cpp, /Zc:threadSafeInit-: one bitmask
// `??_B` per inline function) and with them (bits_ts.cpp: an external `?$TSS<n>` per static). WP-65: bits_eh.cpp, the
// same with a static whose initialiser changes the EH state inside its guard's region (scenario guard_bits_eh).

struct GbName {
    int id;
    int hits;
};
GbName gb_make(int id);  // make.cpp: counts the statics constructed (gb_made)
int gb_made();

// WP-65 (bits_eh.cpp, edit eh_3): a static whose initialiser constructs two members with destructors (make.cpp defines
// GbBox). The constructor is forced inline, so both constructions, and the EH state change between them, sit inside the
// region of the static's guard.
struct GbBox {
    GbName n;
    explicit GbBox(int id);
    ~GbBox();
};
// C4714 "marked as __forceinline not inlined": a shape the scenario reports, never a build error (bits_eh.cpp, the one TU
// that constructs a GbPair, also disables it for its own code, where cl may report it).
#if defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable : 4714)
#endif
struct GbPair {
    GbBox first;
    GbBox second;
    __forceinline explicit GbPair(int id) : first(id), second(id + 1) {}
};
#if defined(_MSC_VER)
#pragma warning(pop)
#endif

void gb_nts_step();
int gb_nts_value();  // 100000 + the calls of gb_nts_counter()
int gb_nts_extra();  // id + hits of its new static (0 until the edit)
int gb_nts_mark();

void gb_ts_step();
int gb_ts_value();  // 200000 + the calls of gb_ts_counter()
int gb_ts_extra();
int gb_ts_mark();

void gb_eh_step();
int gb_eh_value();  // 500000 + the calls of gb_eh_counter()
int gb_eh_extra();  // pair.second's id + pair.first's hits (0 until the edit)
int gb_eh_mark();
