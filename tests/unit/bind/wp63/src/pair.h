// WP-65 (R-75, R-73): the s4_pair_dtor case's types. A static whose initialiser constructs two members with destructors:
// between the two constructions the EH state changes inside the region of its guard's header (an unwind action that
// destroys `first` if `second`'s constructor throws, then the _Init_thread_abort of the guard).
struct Box { int v; explicit Box(int x); ~Box(); };
struct Pair {
  Box first;
  Box second;
  __forceinline explicit Pair(int x) : first(x), second(x + 1) {}  // inlined: both constructions in the region
};
