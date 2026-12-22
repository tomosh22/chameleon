#include "pch.h"  // /Yu

#include "logic.h"

// WP-72: an object and an array that the program keeps. Under cl this translation unit keeps /Zi (see overloads.cpp), so the types of
// the patch are in a private copy of the target's compiler PDB, and only the ones the recompile added say what the edit changed.
// Not static: an optimising compiler would fold what nobody writes.
struct PchKept {
    int first = 10;
    PchPoint last = {20, 12};
};
PchKept g_pch_kept;
int g_pch_table[2] = {0, 0};

int pch_kept()
{
    return g_pch_kept.first + g_pch_kept.last.x + g_pch_kept.last.y + g_pch_table[1];
}
