// Fixture `guard_bits` (WP-63): prints
//   TICK n=<k> nts=<n> ntsx=<n> nmark=<n> ts=<n> tsx=<n> tmark=<n> made=<n> eh=<n> ehx=<n> emark=<n>
// nts / ts are 100000 / 200000 plus the calls of two inline functions' constant-initialised statics (they never drop across
// a reload); ntsx / tsx are id + hits of the dynamic statics the edits add (300000 / 400000 + n, 0 before); made counts
// their constructions (0, then 1, then 2); nmark / tmark show the patched code runs. WP-65: eh is 500000 plus the calls of a
// third inline function's constant-initialised static, ehx and emark what its edit eh_3 adds (scenario guard_bits_eh).
#include <cstdio>

#include "fixture_runtime.h"
#include "guard_bits.h"

int main(int argc, char** argv)
{
    return cml_fixture::run(argc, argv, [](int n) {
        gb_nts_step();
        gb_ts_step();
        gb_eh_step();
        std::printf("TICK n=%d nts=%d ntsx=%d nmark=%d ts=%d tsx=%d tmark=%d made=%d eh=%d ehx=%d emark=%d\n", n, gb_nts_value(), gb_nts_extra(), gb_nts_mark(),
                    gb_ts_value(), gb_ts_extra(), gb_ts_mark(), gb_made(), gb_eh_value(), gb_eh_extra(), gb_eh_mark());
    });
}
