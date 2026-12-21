#include "shared.h"

static int calls;                          // Must keep counting across reloads.
static const int table[] = {10, 20, 30};   // Read-only: an edit must show up.
static thread_local int per_thread = 100;  // Must keep its value across reloads.

// A global with a constructor. A patch must use this object and never construct it a second time. The constructor
// hands the object to another file so that an optimizing compiler has to keep it whole. (Left alone, clang splits
// such an object into its fields, and a patch built without optimization then looks for an object the program
// does not have.)
static int constructed;
struct Registry
{
    int id;
    Registry() : id(36 + other_seed(this) + ++constructed) {}
};
static Registry registry;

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

// Called in a loop by other threads for the whole run, so every patch lands while it is being executed.
int logic_spin(int value)
{
    return value + 1;
}

// 142 as long as the constructor has run exactly once.
int logic_constructed() { return constructed * 100 + registry.id; }
