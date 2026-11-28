// WP-64 unit-test inputs (R-72): each case is a function `f(int*, int)`, functions `g` and `k`, and an anonymous-namespace
// `s_count` that teaches the section layout; `make`/`sink` and `main` are in support.cpp.
#pragma once
struct Obj { int v; int hits; };
Obj make(int id);
void sink(int);
