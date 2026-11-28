#include "common.h"
#include "pair.h"
// counter()'s only static is constant-initialised: no guard in the old image. Box is defined here, so that the patch binds
// its constructor and destructor to the old image (support.cpp, which every case links, stays as it is).
__declspec(noinline) Box::Box(int x) : v(x) {}
__declspec(noinline) Box::~Box() { v = 0; }
__declspec(noinline) inline int counter() {
  static int calls = 0;
  calls += 1;
  return calls;
}
int mark() { return 1; }
void f() { sink(counter() + mark() + Box(1).v); }
