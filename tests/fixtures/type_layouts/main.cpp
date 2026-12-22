// Fixture `type_layouts`: prints `TICK n=<k> mark=<version of the code> score=<..> lives=<..>`.
#include <cstdio>

#include "fixture_runtime.h"
#include "logic.h"

int main(int argc, char** argv)
{
    return cml_fixture::run(argc, argv, [](int n) {
        const Player* p = advance();
        std::printf("TICK n=%d mark=%d score=%d lives=%d\n", n, mark(), p->score, lives_of(p));
    });
}
