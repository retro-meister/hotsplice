#include "shlib.h"
#include "shlib_private.h"
#include "shared.h"

static int calls = 900; // Files of the program have a variable with this name too. Each must keep its own.
int shlib_state = 40;   // The program reads this directly.
static thread_local int per_thread = 70;

int shlib_value()
{
    shlib_state++;
    // The library's other file is reached in every way: by a call, through a function's address, and by reading
    // a variable and a table. The last two terms are 0 when each reaches the right thing.
    int (*volatile through_address)() = same_name;
    return 1 + shlib_inner() + header_value() - 1 + (same_name() + through_address() - 14) * 1000 + (shlib_table[1] - 20) * 100;
}

int shlib_calls() { return ++calls; }

int shlib_inner_seen() { return shlib_inner_count; }

int shlib_thread_local() { return ++per_thread; }
