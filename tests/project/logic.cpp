#include "shared.h"

static int calls;                          // Must keep counting across reloads.
static const int table[] = {10, 20, 30};   // Read-only: an edit must show up.
static thread_local int per_thread = 100;  // Must keep its value across reloads.

static int twice(int value) { return value * 2; }

int logic_compute()
{
    calls++;
    shared_total++;
    return 1;
}

int logic_calls() { return calls; }

int logic_table() { return table[0]; }

int logic_local()
{
    static int local = 0; // A function-local static must keep counting too.
    return ++local;
}

int logic_thread_local() { return ++per_thread; }

int logic_extra() { return twice(0); }

int Thing::method() const { return base + 7; }

void logic_crash(int *pointer)
{
    *pointer = 1;
}

int logic_header() { return header_value(); }
