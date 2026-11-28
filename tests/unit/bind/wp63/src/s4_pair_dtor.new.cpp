#include "common.h"
#include "pair.h"
// WP-65: counter() gains a dynamic static p whose initialiser constructs two Boxes (/EHsc): its guard ($TSS1) is tied to
// calls and p; the bracket initialises p only, with an EH state change inside it, and the EH funclets destroy `first` and
// call _Init_thread_abort with the guard.
__declspec(noinline) inline int counter() {
  static int calls = 0;
  static Pair p(7);
  calls += 1;
  return calls + p.first.v + p.second.v;
}
int mark() { return 1; }
void f() { sink(counter() + mark() + Box(1).v); }
