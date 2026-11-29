// Fixture `norecord_o2` (WP-69): prints `TICK n=<k> mark=<nr_mark()> count=<n> zero=<n> ticks=<n>`.
// count is 400000 plus the number of nr_step() calls since its lambda's static was initialised, zero is 410000 plus the
// count of the other lambda's zero-initialised static; neither ever drops (a reset would restart them at 400001 / 410001).
#include <cstdio>

#include "fixture_runtime.h"
#include "norecord.h"

int main(int argc, char** argv)
{
    return cml_fixture::run(argc, argv, [](int n) {
        const int count = nr_step();
        const int zero = nr_zero_step();
        std::printf("TICK n=%d mark=%d count=%d zero=%d ticks=%d\n", n, nr_mark(), count, zero, nr_ticks());
    });
}
